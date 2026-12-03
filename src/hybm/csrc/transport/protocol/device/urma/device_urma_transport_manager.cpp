/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * MemFabric_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <chrono>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <new>
#include <numeric>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include <cassert>
#include <cctype>
#include <limits>
#include <string>

#include "vendor/vendor_api.h"
#include "vendor/ascend/dl_hcomm_api.h"
#include "vendor/vendor_api.h"
#include "hybm_batch_transfer.h"
#include "hybm_copy_direction.h"
#include "hybm_logger.h"
#include "hybm_ptracer.h"
#include "hybm_stream_manager.h"
#include "hybm_urma_eid_query.h"
#include "mf_env_define.h"
#include "mf_env_util.h"
#include "urma_topo_common.h"
#include "urma_topo_helper.h"
#include "hybm_va_manager.h"
#include "device_kernel_helper.h"
#include "device_urma_transport_manager.h"
#include "mf_scope_guard.h"

#include "urma_topo_manager.h"

using namespace ock::mf;

namespace ock {
namespace mf {
namespace transport {
namespace device {

namespace {
constexpr uint32_t HCOMM_NORMAL_NOTIFY_NUM = 0;
constexpr uint32_t HCOMM_CHANNEL_QOS_DEFAULT = 0U;
constexpr uint32_t HCOMM_CHANNEL_QOS_MAX = 7U;
constexpr const char *HCOMM_CHANNEL_QOS_ENV = "MF_DEVICE_UB_QOS";
const auto HCOMM_CHANNEL_READY_TIMEOUT_BASE =
    std::chrono::seconds(MfEnvUtil::GetOptionalUintOrDefault(mf::env::MF_QP_READY_CHECK_TIMEOUT_BASE, 100));
constexpr auto HCOMM_CHANNEL_READY_TIMEOUT_PER_RANK = std::chrono::milliseconds(100);
constexpr const char *HYBM_DEVICE_FUNC_TRANSFER = "HybmBatchTransfer";
constexpr uint32_t HYBM_DEVICE_KERNEL_BLOCK_DIM = 1U;
constexpr uint16_t HYBM_DEVICE_KERNEL_TIMEOUT_S = 60U;
constexpr uint32_t HYBM_NOTIFY_DEFAULT_WAIT_TIME_S = 1500U;
uint32_t GetHcommChannelQos()
{
    const char *rawValue = std::getenv(HCOMM_CHANNEL_QOS_ENV);
    if (rawValue == nullptr) {
        return HCOMM_CHANNEL_QOS_DEFAULT;
    }

    uint32_t qos = 0;
    if (!MfEnvUtil::GetOptionalUint(std::string(rawValue), qos) || qos > HCOMM_CHANNEL_QOS_MAX) {
        BM_LOG_WARN("device_urma environment variable " << HCOMM_CHANNEL_QOS_ENV << " has invalid value '" << rawValue
                                                        << "', valid range [0, " << HCOMM_CHANNEL_QOS_MAX
                                                        << "], fallback to default " << HCOMM_CHANNEL_QOS_DEFAULT);
        return HCOMM_CHANNEL_QOS_DEFAULT;
    }
    return qos;
}

static bool GetUboeEnabled()
{
    const char *rawValue = std::getenv(env::MF_DEVICE_URMA_ENABLE_UBOE_ENV);
    if (rawValue == nullptr) {
        return false;
    }

    return MfEnvUtil::GetOptionalUintOrDefault(rawValue, 0U) == 1U;
}

constexpr uint32_t HYBM_NOTIFY_POOL_INVALID_INDEX = UINT32_MAX;
constexpr uint32_t HYBM_NOTIFY_POOL_MAX_SIZE = 65536U;
constexpr size_t HYBM_KERNEL_LAUNCH_BUFFER_MIN_SIZE = 4U * 1024U;

uint64_t PackNotifyFreeHead(uint32_t index, uint32_t version)
{
    return (static_cast<uint64_t>(version) << 32U) | index;
}

uint32_t NotifyFreeHeadIndex(uint64_t head)
{
    return static_cast<uint32_t>(head);
}

uint32_t NotifyFreeHeadVersion(uint64_t head)
{
    return static_cast<uint32_t>(head >> 32U);
}

UrmaMemoryType ToUrmaMemoryType(uint32_t flags)
{
    if (flags & REG_MR_FLAG_HBM) {
        return UrmaMemoryType::DEVICE_HBM;
    }
    return UrmaMemoryType::HOST_DRAM;
}

UrmaCommMem ToUrmaMem(const TransportMemoryRegion &mr)
{
    return UrmaCommMem{mr.addr, mr.size, ToUrmaMemoryType(mr.flags)};
}

// ── Free functions migrated from deleted hcomm_transport_manager.cpp ──

bool IsValidMem(const UrmaCommMem &mem)
{
    uint64_t end = 0;
    return (mem.type == UrmaMemoryType::HOST_DRAM || mem.type == UrmaMemoryType::DEVICE_HBM) && GetRangeEnd(mem, end);
}

bool IsEmptyMemoryKey(const TransportMemoryKey &key)
{
    return std::all_of(std::begin(key.keys), std::end(key.keys), [](uint64_t value) { return value == 0; });
}

bool SameMem(const UrmaCommMem &left, const UrmaCommMem &right)
{
    return left.addr == right.addr && left.size == right.size && left.type == right.type;
}

bool Overlaps(const UrmaCommMem &left, const UrmaCommMem &right)
{
    uint64_t leftEnd = 0;
    uint64_t rightEnd = 0;
    return left.type == right.type && GetRangeEnd(left, leftEnd) && GetRangeEnd(right, rightEnd) &&
           left.addr < rightEnd && right.addr < leftEnd;
}

// Convert HcommCommMem → UrmaCommMem (for HcommApiWrapper migration)
static UrmaCommMem ToUrmaCommMem(const HcommCommMem &mem)
{
    UrmaCommMem urmaMem{};
    urmaMem.addr = reinterpret_cast<uint64_t>(mem.addr);
    urmaMem.size = mem.size;
    urmaMem.type = (mem.type == COMM_MEM_TYPE_DEVICE) ? UrmaMemoryType::DEVICE_HBM : UrmaMemoryType::HOST_DRAM;
    return urmaMem;
}

static bool IsFM16Product(UrmaTopoManager &topoManager)
{
    RootInfo rootInfo{};
    topoManager.GetRootInfo(rootInfo);
    const std::string target = "driver/topo/950/atlas_850_2.json";
    if (!rootInfo.topoFilePath.empty() && rootInfo.topoFilePath.find(target) != std::string::npos) {
        return true;
    }
    return false;
}

static bool CheckAndGetUrmaExportDescInfo(const uint8_t *raw, uint64_t rawLen, int32_t localId,
                                          UrmaExportDesc &exportDesc, uint32_t &exportDescIndex, bool strict = false)
{
    uint64_t offset = 0;
    uint32_t matches = 0;
    while (rawLen - offset >= sizeof(UrmaExportDesc)) {
        UrmaExportDesc desc{};
        std::memcpy(&desc, raw + offset, sizeof(desc));
        if (desc.magic == 0) {
            break;
        }
        uint64_t remaining = rawLen - offset - sizeof(desc);
        if (desc.magic != URMA_EXPORT_DESC_MAGIC || desc.version != URMA_EXPORT_DESC_VERSION ||
            desc.headerSize != sizeof(desc) || desc.hcommDescLen == 0 || desc.size == 0 ||
            desc.hcommDescLen > remaining) {
            BM_LOG_ERROR("device_urma invalid exported memory descriptor, offset=" << offset);
            return false;
        }
        remaining -= desc.hcommDescLen;
        if (desc.deviceMarkerDescLen > remaining) {
            BM_LOG_ERROR("device_urma exported flag exceeds remaining key, offset=" << offset);
            return false;
        }
        if (desc.remoteId == localId || desc.remoteId == -1) {
            exportDesc = desc;
            exportDescIndex = static_cast<uint32_t>(offset + sizeof(desc));
            if (!strict) {
                return true;
            }
            ++matches;
        }
        offset += sizeof(desc) + uint64_t{desc.hcommDescLen} + desc.deviceMarkerDescLen;
    }
    if (matches != 1) {
        BM_LOG_ERROR("device_urma exported memory match count=" << matches << " localId=" << localId);
        return false;
    }
    return true;
}

bool IsSupportedMemoryFlags(uint32_t flags)
{
    const bool hasDram = (flags & (REG_MR_FLAG_DRAM | REG_MR_FLAG_ACL_DRAM)) != 0;
    const bool hasHbm = (flags & REG_MR_FLAG_HBM) != 0;
    return !(hasDram && hasHbm);
}

void RecordUrmaIoMetrics(const std::vector<HcommBatchTransferDesc> &transferDescs, size_t offset, size_t count)
{
    const auto begin = transferDescs.begin() + offset;
    const auto end = begin + count;
    const auto totalSize =
        std::accumulate(begin, end, uint64_t{0}, [](uint64_t total, const HcommBatchTransferDesc &desc) {
            return total + (desc.transType == HCOMM_TRANSFER_TYPE_READ ? desc.transferInfo.read.len
                                                                       : desc.transferInfo.write.len);
        });
    TP_TRACE_RECORD(TP_HYBM_URMA_IO_COUNT, count * 1000ULL, BM_OK);
    TP_TRACE_RECORD(TP_HYBM_URMA_IO_TOTAL_SIZE, totalSize * 1000ULL, BM_OK);
}

// Returns BM_INVALID_PARAM on magic/version/payloadLen/capacity mismatch.
Result ParsePrivateDataToEndpointDesc(const TransportPrivateData &privateData, const int32_t localId,
                                      UrmaEndpointDesc &outDesc, bool strict = false,
                                      UrmaHostEndpointDesc *host = nullptr)
{
    constexpr size_t headerSize = sizeof(UrmaPrivateDataDesc);
    const uint8_t *raw = privateData.key.ByteData();
    if (privateData.key.ByteSize() < headerSize) {
        BM_LOG_ERROR("device_urma truncated endpoint header");
        return BM_INVALID_PARAM;
    }
    UrmaPrivateDataDesc header{};
    std::memcpy(&header, raw, headerSize);
    if (header.magic != URMA_PRIVATE_DATA_MAGIC) {
        BM_LOG_ERROR("device_urma ParsePrivateDataToEndpointDesc invalid magic: 0x"
                     << std::hex << header.magic << " expected: 0x" << URMA_PRIVATE_DATA_MAGIC);
        return BM_INVALID_PARAM;
    }
    if (header.version == URMA_HOST_PRIVATE_DATA_VERSION && host != nullptr) {
        if (header.payloadLen != sizeof(UrmaHostEndpointDesc) ||
            privateData.key.ByteSize() < headerSize + sizeof(UrmaHostEndpointDesc)) {
            BM_LOG_ERROR("device_urma invalid host endpoint payload, bytes: " << header.payloadLen);
            return BM_INVALID_PARAM;
        }
        std::memcpy(host, raw + headerSize, sizeof(*host));
        if (host->hostId == UINT32_MAX || host->listenPort == 0 || host->listenPort > UINT16_MAX) {
            BM_LOG_ERROR("device_urma invalid host endpoint, id: " << host->hostId << " port: " << host->listenPort);
            return BM_INVALID_PARAM;
        }
        outDesc = host->endpoint;
        return BM_OK;
    }
    if (header.version != URMA_PRIVATE_DATA_VERSION) {
        BM_LOG_ERROR("device_urma ParsePrivateDataToEndpointDesc unsupported version: "
                     << header.version << " expected: " << URMA_PRIVATE_DATA_VERSION);
        return BM_INVALID_PARAM;
    }
    if (header.payloadLen % sizeof(UrmaEndpointDesc) != 0) {
        BM_LOG_ERROR("device_urma ParsePrivateDataToEndpointDesc payloadLen mismatch: "
                     << header.payloadLen << " expected: " << sizeof(UrmaEndpointDesc));
        return BM_INVALID_PARAM;
    }
    if (headerSize + header.payloadLen > privateData.key.ByteSize()) {
        BM_LOG_ERROR("device_urma ParsePrivateDataToEndpointDesc payload exceeds key capacity, payloadLen: "
                     << header.payloadLen << " capacity: " << privateData.key.ByteSize());
        return BM_INVALID_PARAM;
    }
    uint32_t matches = 0;
    for (size_t i = 0; i < header.payloadLen / sizeof(UrmaEndpointDesc); ++i) {
        const uint8_t *current_ptr = raw + headerSize + (sizeof(UrmaEndpointDesc) * i);
        UrmaEndpointDesc desc{};
        std::memcpy(&desc, current_ptr, sizeof(UrmaEndpointDesc));
        if (desc.remoteId == localId || desc.remoteId == -1) {
            outDesc = desc;
            if (!strict) {
                return BM_OK;
            }
            ++matches;
        }
    }
    if (matches == 1) {
        return BM_OK;
    }
    BM_LOG_ERROR("device_urma ParsePrivateDataToEndpointDesc match count=" << matches << " localId=" << localId);
    return BM_ERROR;
}

bool ProtocolMatchesRequestedBits(UrmaProtocol protocol, uint32_t protocolBits)
{
    if (protocol == UrmaProtocol::UBC_CTP || protocol == UrmaProtocol::UB_RTP) {
        return (protocolBits & HYBM_DOP_TYPE_DEVICE_URMA) != 0;
    }
    return false;
}

const UrmaProtocolTableEntry *FindUrmaProtocolTableEntry(uint32_t mainboardId)
{
    for (const auto &entry : URMA_PROTOCOL_TABLE) {
        if (entry.mainboardId == mainboardId) {
            return &entry;
        }
    }
    return nullptr;
}

Result SelectUrmaProtocol(uint32_t mainboardId, uint32_t protocolBits, UrmaProtocol &protocol)
{
    const UrmaProtocolTableEntry *entry = FindUrmaProtocolTableEntry(mainboardId);
    if (entry == nullptr) {
        BM_LOG_ERROR("device_urma unsupported mainboardId, mainboardId=" << mainboardId
                                                                         << " protocolBits=" << protocolBits);
        return BM_NOT_SUPPORTED;
    }
    /* UBoE is a URMA sub-protocol enabled by MF_DEVICE_URMA_ENABLE_UBOE; it takes priority when enabled. */
    const bool hasUboe = std::any_of(entry->protocols, entry->protocols + entry->protocolCount,
                                     [](UrmaProtocol p) { return p == UrmaProtocol::UBOE; });
    /* Hardware support first (mainboard table), then the MF_DEVICE_URMA_ENABLE_UBOE toggle. */
    if (hasUboe && GetUboeEnabled()) {
        protocol = UrmaProtocol::UBOE;
        BM_LOG_INFO("device_urma UBoE sub-protocol enabled by environment variable, mainboardId=" << mainboardId);
        return BM_OK;
    } else if (GetUboeEnabled()) {
        BM_LOG_WARN("device_urma UBoE enabled by environment variable but unsupported on this mainboard, mainboardId="
                    << mainboardId);
    }
    for (uint32_t i = 0; i < entry->protocolCount; ++i) {
        if (ProtocolMatchesRequestedBits(entry->protocols[i], protocolBits)) {
            protocol = entry->protocols[i];
            return BM_OK;
        }
    }
    BM_LOG_ERROR("device_urma no protocol matched, mainboardId=" << mainboardId << " protocolBits=" << protocolBits
                                                                 << " rowProtocols=" << entry->protocolCount);
    return BM_NOT_SUPPORTED;
}

std::string FormatEid(const std::array<uint8_t, COMM_ADDR_EID_LEN> &eidData)
{
    constexpr char HEX_DIGITS[] = "0123456789abcdef";
    std::string eid;
    eid.reserve(COMM_ADDR_EID_LEN * 2U);
    for (const auto byte : eidData) {
        eid.push_back(HEX_DIGITS[(byte >> 4U) & 0x0FU]);
        eid.push_back(HEX_DIGITS[byte & 0x0FU]);
    }
    return eid;
}

std::string FormatIpAddress(CommAddrType addrType, const uint8_t *addrData)
{
    int family = AF_UNSPEC;
    if (addrType == COMM_ADDR_TYPE_IP_V4) {
        family = AF_INET;
    } else if (addrType == COMM_ADDR_TYPE_IP_V6) {
        family = AF_INET6;
    } else {
        return "<invalid>";
    }

    char ipText[INET6_ADDRSTRLEN]{};
    if (addrData == nullptr || inet_ntop(family, addrData, ipText, sizeof(ipText)) == nullptr) {
        return "<invalid>";
    }
    return ipText;
}

} // namespace

DeviceUrmaTransportManager::ContextRegistry &DeviceUrmaTransportManager::GetContextRegistry()
{
    static ContextRegistry registry;
    return registry;
}

DeviceUrmaTransportManager::CompletionContext &DeviceUrmaTransportManager::GetTlsContext()
{
    thread_local ThreadContext ctx;
    return ctx.context;
}

DeviceUrmaTransportManager::ThreadContext::ThreadContext()
{
    auto &registry = GetContextRegistry();
    std::lock_guard<std::mutex> guard(registry.mutex);
    next = registry.first;
    registry.first = this;
}

DeviceUrmaTransportManager::ThreadContext::~ThreadContext()
{
    auto &registry = GetContextRegistry();
    std::lock_guard<std::mutex> guard(registry.mutex);
    auto **entry = &registry.first;
    while (*entry != nullptr && *entry != this) {
        entry = &(*entry)->next;
    }
    if (*entry == this) {
        *entry = next;
    }
    if (context.launchBuffers.hostBuffer.get_deleter().pendingStream != nullptr) {
        // The stream's TLS destructor may already have run. Do not access that handle or free DMA inputs.
        BM_LOG_ERROR("device_urma retaining launch buffers with unresolved DMA at thread exit");
        (void)context.launchBuffers.hostBuffer.release();
        return;
    }
    (void)ReleaseDeviceTransferBuffers(context.launchBuffers);
}

void DeviceUrmaTransportManager::ReleaseThreadLocalBuffers()
{
    auto &registry = GetContextRegistry();
    std::lock_guard<std::mutex> guard(registry.mutex);
    for (auto *entry = registry.first; entry != nullptr; entry = entry->next) {
        auto &context = entry->context;
        if (ReleaseDeviceTransferBuffers(context.launchBuffers) == BM_OK) {
            context.pendingTransfers.clear();
            context.initialized = false;
            context.stream = nullptr;
        }
    }
}

thread_local std::unordered_map<uint64_t, std::weak_ptr<DeviceUrmaTransportManager::CompletionContext>>
    DeviceUrmaTransportManager::threadContexts_;

DeviceUrmaTransportManager::CompletionContext &DeviceUrmaTransportManager::GetCompletionContext()
{
    if (!standalone_) {
        return GetTlsContext();
    }
    auto context = threadContexts_[instanceId_].lock();
    if (context == nullptr) {
        context = std::make_shared<CompletionContext>();
        std::lock_guard<std::mutex> guard(pendingMutex_);
        completionContexts_.push_back(context);
        threadContexts_[instanceId_] = context;
    }
    return *context;
}

DeviceUrmaTransportManager::~DeviceUrmaTransportManager()
{
    (void)CloseDevice();
}

Result DeviceUrmaTransportManager::InitLocalDeviceInfoLocked(const TransportOptions &options)
{
    int32_t userId = -1;
    auto ret = VendorApi::Api()->GetDevice(&userId);
    BM_ASSERT_LOG_AND_RETURN(ret == 0 && userId >= 0,
                             "AclrtGetDevice() return=" << ret << ", output deviceId=" << userId,
                             BM_DL_FUNCTION_FAILED);

    options_ = options;
    rankId_ = options.rankId;
    rankCount_ = options.rankCount;
    userDeviceId_ = static_cast<uint32_t>(userId);
    int32_t phyId = 0;
    // 实测需要使用userDeviceId
    ret = VendorApi::Api()->GetPhyDevIdByLogicDevId(userId, &phyId);
    BM_ASSERT_LOG_AND_RETURN(ret == 0, "aclrtGetPhyDevIdByLogicDevId() return=" << ret << ", userDeviceId=" << userId,
                             BM_DL_FUNCTION_FAILED);
    BM_LOG_INFO("aclrtGetPhyDevIdByLogicDevId: userId=" << userId << ", phyId=" << phyId);
    phyDeviceId_ = static_cast<uint32_t>(phyId);

    // Get device location info
    int64_t infoValue = 0;
    ret = VendorApi::Api()->GetDeviceInfo(static_cast<uint32_t>(userId), 0, INFO_TYPE_SDID, &infoValue);
    BM_ASSERT_LOG_AND_RETURN(ret == 0, "RtGetDeviceInfo(INFO_TYPE_SDID) return=" << ret, BM_DL_FUNCTION_FAILED);
    sdid_ = static_cast<uint32_t>(infoValue);

    infoValue = 0;
    ret = VendorApi::Api()->GetDeviceInfo(static_cast<uint32_t>(userId), 0, INFO_TYPE_SERVER_ID, &infoValue);
    BM_ASSERT_LOG_AND_RETURN(ret == 0, "RtGetDeviceInfo(INFO_TYPE_SERVER_ID) return=" << ret, BM_DL_FUNCTION_FAILED);
    serverId_ = static_cast<uint32_t>(infoValue);

    infoValue = 0;
    ret = VendorApi::Api()->GetDeviceInfo(static_cast<uint32_t>(userId), 0, INFO_TYPE_SUPER_POD_ID, &infoValue);
    BM_ASSERT_LOG_AND_RETURN(ret == 0, "RtGetDeviceInfo(INFO_TYPE_SUPER_POD_ID) return=" << ret, BM_DL_FUNCTION_FAILED);
    superPodId_ = static_cast<uint32_t>(infoValue);
    BM_LOG_INFO("local device info: userId=" << userId << ", phyId=" << phyId << " sdid=" << sdid_
                                             << ", server_id=" << serverId_ << ", superpod id=" << superPodId_);

    ret = topoManager_.Initialize(userId, options_.rankId);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma initialize topo failed, deviceId=" << userId << " rankId=" << options_.rankId
                                                                     << " ret=" << ret);
        return ret;
    }
    mainboardId_ = topoManager_.GetMainboardId();
    ret = SelectUrmaProtocol(mainboardId_, options.protocol, protocol_);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma SelectUrmaProtocol failed, deviceId="
                     << userId << " rankId=" << options_.rankId << " mainboardId=" << mainboardId_
                     << " protocolBits=" << options.protocol << " ret=" << ret);
        return ret;
    }
    BM_LOG_INFO("device_urma selected protocol=" << protocol_ << " mainboardId=" << mainboardId_
                                                 << " deviceId=" << userId << " rankId=" << options_.rankId);
    return BM_OK;
}

Result DeviceUrmaTransportManager::InitDeviceTransferFlagLocked()
{
    // Allocate a local flag buffer on device, initialise to 1, and register with Hcomm.
    // It is exported as an Hcomm flag descriptor in the TransportMemoryKey payload,
    // so remote peers can import it and use the resulting address as remote_flag_addr.
    // NOT inserted into localRegistrations_ — not exported/imported as a regular MR.
    const int64_t initialValue = 1;
    void *markerBuffer = nullptr;
    auto ret = VendorApi::Api()->Malloc(&markerBuffer, sizeof(initialValue),
                                        static_cast<uint32_t>(ACL_MEM_MALLOC_NORMAL_ONLY));
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma AclrtMalloc for local flag buffer failed, ret: " << ret);
        return ret;
    }
    ret = VendorApi::Api()->Memcpy(markerBuffer, sizeof(initialValue), &initialValue, sizeof(initialValue),
                                   ACL_MEMCPY_HOST_TO_DEVICE);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma AclrtMemcpy init local flag buffer failed, ret: " << ret);
        (void)VendorApi::Api()->Free(markerBuffer);
        return ret;
    }
    deviceMarkerPtr_ = markerBuffer;
    deviceMarkerSize_ = sizeof(initialValue);
    const UrmaCommMem markerMem{reinterpret_cast<uint64_t>(markerBuffer), deviceMarkerSize_,
                                UrmaMemoryType::DEVICE_HBM};
    auto hcommMarkerMem = ToHcommMem(markerMem);
    for (size_t i = 0; i < localEndpoint_.size(); ++i) {
        HcommMemHandle markerHandle = nullptr;
        ret = hcommApi_.RegisterMemory(localEndpoint_[i], markerMem.addr, hcommMarkerMem, markerHandle);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma HcommMemReg for local flag buffer failed, ret: " << ret);
            return ret;
        }
        deviceMarkerHcommHandle_.push_back(markerHandle);
        BM_LOG_INFO("device_urma local flag buffer allocated and registered, addr: "
                    << VaToStr(markerBuffer) << " size: " << deviceMarkerSize_ << " handle: " << markerHandle
                    << " endpoint:" << localEndpoint_[i] << " localId:" << localIds_[i]);
    }
    return BM_OK;
}

DeviceUrmaTransportManager::DeviceUrmaTransportManager()
{
    static std::atomic<uint64_t> nextInstanceId{
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count())};
    instanceId_ = nextInstanceId.fetch_add(1, std::memory_order_relaxed);
}

Result DeviceUrmaTransportManager::BuildLocalEndpointDescLocked(UrmaProtocol protocol, UrmaEndpointDesc &localDesc)
{
    localDesc = {};
    int32_t localId = -1;
    topoManager_.GetLocalId(localId);
    localDesc.protocol = protocol;
    localDesc.devPhyId = phyDeviceId_;
    localDesc.localId = localId;
    localDesc.remoteId = -1;
    localDesc.superDevId = sdid_;
    localDesc.serverIdx = serverId_;
    localDesc.superPodIdx = superPodId_;
    localDesc.processId = static_cast<uint32_t>(getpid());
    localDesc.instanceId = instanceId_;

    if (protocol == UrmaProtocol::UBC_CTP || protocol == UrmaProtocol::UB_RTP) {
        std::array<uint8_t, COMM_ADDR_EID_LEN> eidData{};
        Result ret;
        if (options_.scene == HYBM_SCENE_OFFLOAD) {
            std::string deviceEid;
            ret = QueryDeviceUrmaEid(phyDeviceId_, deviceEid);
            HexStrToEid(deviceEid, eidData);
        } else {
            ret = topoManager_.GetPeer2NetEid(ToHcommProtocol(protocol), eidData);
        }
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma get local EID failed, protocol=" << protocol << " phyDeviceId=" << phyDeviceId_
                                                                       << " rankId=" << rankId_ << " ret=" << ret);
            return ret;
        }
        localDesc.type = COMM_ADDR_TYPE_EID;
        std::memcpy(localDesc.raws, eidData.data(), COMM_ADDR_EID_LEN);
        BM_LOG_INFO("device_urma local endpoint address protocol=" << protocol << " phyDeviceId=" << phyDeviceId_
                                                                   << " rankId=" << rankId_
                                                                   << " eid=" << FormatEid(eidData));
        return BM_OK;
    }
    if (protocol == UrmaProtocol::UBOE) {
        CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
        std::array<uint8_t, sizeof(localDesc.raws)> addrData{};
        const auto ret = GetDeviceUBoEIpAddr(phyDeviceId_, rankId_, addrType, addrData);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma get UBoE IP addr failed, protocol=UBOE phyDeviceId="
                         << phyDeviceId_ << " rankId=" << rankId_ << " ret=" << ret);
            return ret;
        }
        localDesc.type = addrType;
        const size_t copyLen = (addrType == COMM_ADDR_TYPE_IP_V4) ? sizeof(struct in_addr) : sizeof(struct in6_addr);
        std::memcpy(localDesc.raws, addrData.data(), copyLen);
        BM_LOG_INFO("device_urma local endpoint address protocol=UBOE phyDeviceId="
                    << phyDeviceId_ << " rankId=" << rankId_ << " ip=" << FormatIpAddress(addrType, addrData.data()));
        return BM_OK;
    }
    BM_LOG_ERROR("device_urma unexpected protocol=" << protocol << "(" << static_cast<int>(protocol)
                                                    << ") phyDeviceId=" << phyDeviceId_ << " rankId=" << rankId_);
    return BM_INVALID_PARAM;
}

Result DeviceUrmaTransportManager::BuildLocalEndpointsDescLocked(UrmaProtocol protocol,
                                                                 std::vector<UrmaEndpointDesc> &localDescs)
{
    if (protocol == UrmaProtocol::UBC_CTP) {
        std::unordered_map<int32_t, std::array<uint8_t, COMM_ADDR_EID_LEN>> eidInfos;
        const auto ret = topoManager_.GetPeer2PeerEids(eidInfos);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma GetPeer2PeerEids failed, protocol=UBC_CTP rankId=" << rankId_ << " ret=" << ret);
            return ret;
        }
        int32_t localId = -1;
        topoManager_.GetLocalId(localId);
        for (const auto &[index, eid] : eidInfos) {
            UrmaEndpointDesc localDesc{};
            localDesc.protocol = protocol;
            localDesc.devPhyId = phyDeviceId_;
            localDesc.localId = localId;
            localDesc.remoteId = index;
            localDesc.superDevId = sdid_;
            localDesc.serverIdx = serverId_;
            localDesc.superPodIdx = superPodId_;
            localDesc.processId = static_cast<uint32_t>(getpid());
            localDesc.instanceId = instanceId_;
            localDesc.type = COMM_ADDR_TYPE_IP_V6;
            localIds_.push_back(index);
            std::memcpy(localDesc.raws, eid.data(), COMM_ADDR_EID_LEN);
            BM_LOG_DEBUG("device_urma local endpoint address protocol=UBC_CTP phyDeviceId="
                         << phyDeviceId_ << " rankId=" << rankId_ << " eid=" << FormatEid(eid));
            localDescs.push_back(localDesc);
        }
        return BM_OK;
    }
    BM_LOG_ERROR("device_urma unexpected protocol=" << static_cast<int>(protocol) << " phyDeviceId=" << phyDeviceId_
                                                    << " rankId=" << rankId_);
    return BM_INVALID_PARAM;
}

Result DeviceUrmaTransportManager::CreateEndpointAndInitResourcesLocked(const UrmaEndpointDesc &localDesc)
{
    auto hcommDesc = ToHcommEndpointDesc(localDesc);
    HcommEndpointHandle endpoint = nullptr;
    auto ret = hcommApi_.CreateEndpoint(hcommDesc, endpoint);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma CreateEndpoint failed, protocol=" << localDesc.protocol << " phyDeviceId="
                                                                    << phyDeviceId_ << " rankId=" << rankId_);
        return BM_MALLOC_FAILED;
    }
    localEndpoint_.push_back(endpoint);
    localEndpointDesc_.push_back(localDesc);
    localIds_.push_back(localDesc.localId);

    ret = InitDeviceTransferFlagLocked();
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma CreateEndpointAndInitResourcesLocked InitDeviceTransferFlagLocked failed, rankId="
                     << rankId_ << " protocol=" << localDesc.protocol << " ret=" << ret);
        return ret;
    }
    ret = passive_ ? BM_OK : EnsureDeviceKernelLoadedLocked();
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma CreateEndpointAndInitResourcesLocked EnsureDeviceKernelLoadedLocked failed, rankId="
                     << rankId_ << " protocol=" << localDesc.protocol << " ret=" << ret);
        return ret;
    }
    return BM_OK;
}

Result DeviceUrmaTransportManager::CreateEndpointsAndInitResourcesLocked(const std::vector<UrmaEndpointDesc> &descs)
{
    for (auto &localDesc : descs) {
        auto hcommDesc = ToHcommEndpointDesc(localDesc);
        HcommEndpointHandle endpoint = nullptr;
        auto ret = hcommApi_.CreateEndpoint(hcommDesc, endpoint);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma CreateEndpoint failed, protocol=" << static_cast<int>(localDesc.protocol)
                                                                        << " phyDeviceId=" << phyDeviceId_
                                                                        << " rankId=" << rankId_);
            return BM_MALLOC_FAILED;
        }
        localEndpoint_.push_back(endpoint);
        localEndpointDesc_.push_back(localDesc);
    }

    auto ret = InitDeviceTransferFlagLocked();
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma CreateEndpointsAndInitResourcesLocked InitDeviceTransferFlagLocked failed, rankId="
                     << rankId_ << " endpointCount=" << descs.size() << " ret=" << ret);
        return ret;
    }
    ret = passive_ ? BM_OK : EnsureDeviceKernelLoadedLocked();
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma CreateEndpointsAndInitResourcesLocked EnsureDeviceKernelLoadedLocked failed, rankId="
                     << rankId_ << " endpointCount=" << descs.size() << " ret=" << ret);
        return ret;
    }
    return BM_OK;
}

void DeviceUrmaTransportManager::RollbackOpenDeviceLocked()
{
    auto ret = CloseDeviceCleanupResourcesLocked();
    cleanupFailed_ = ret != BM_OK;
    if (cleanupFailed_) {
        BM_LOG_ERROR("device_urma open rollback retained resources, ret=" << ret);
    }
}

Result DeviceUrmaTransportManager::OpenEndpointResourcesLocked(const TransportOptions &options)
{
    if (protocol_ == UrmaProtocol::RESERVED) {
        BM_LOG_ERROR("device_urma OpenDevice unsupported protocol bits: " << options.protocol << ", rankId=" << rankId_
                                                                          << ", mainboardId=" << mainboardId_);
        return BM_INVALID_PARAM;
    }
    BM_LOG_INFO("device_urma OpenDevice protocol=" << protocol_ << ", rankId=" << rankId_ << ", phyDeviceId="
                                                   << phyDeviceId_ << ", mainboardId=" << mainboardId_);
    static const bool fullMesh = MfEnvUtil::GetOptionalUintOrDefault(env::TEST_MF_TRANSPORT_FULL_MESH, 0u) != 0u;
    const bool useMultiEndpoints = options.scene != HYBM_SCENE_OFFLOAD && (fullMesh || IsFM16Product(topoManager_)) &&
                                   protocol_ == UrmaProtocol::UBC_CTP;
    if (useMultiEndpoints) {
        std::vector<UrmaEndpointDesc> localDescs;
        auto ret = BuildLocalEndpointsDescLocked(protocol_, localDescs);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma build local endpoint descs failed, protocol=" << protocol_ << " rankId="
                                                                                    << rankId_ << " ret=" << ret);
            return ret;
        }
        ret = CreateEndpointsAndInitResourcesLocked(localDescs);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma create endpoints and init resources failed, protocol="
                         << protocol_ << " rankId=" << rankId_ << " endpointCount=" << localDescs.size()
                         << " ret=" << ret);
            (void)RollbackOpenDeviceLocked();
            return ret;
        }
    } else {
        UrmaEndpointDesc localDesc{};
        auto ret = BuildLocalEndpointDescLocked(protocol_, localDesc);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma build local endpoint desc failed, protocol=" << protocol_ << " rankId=" << rankId_
                                                                                   << " ret=" << ret);
            return ret;
        }
        ret = CreateEndpointAndInitResourcesLocked(localDesc);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma create endpoint and init resources failed, protocol="
                         << protocol_ << " rankId=" << rankId_ << " ret=" << ret);
            (void)RollbackOpenDeviceLocked();
            return ret;
        }
    }
    return BM_OK;
}

void DeviceUrmaTransportManager::EnableStandaloneLifecycle(bool passive)
{
    std::lock_guard<std::shared_mutex> guard(mutex_);
    standalone_ = true;
    passive_ = passive;
}

void DeviceUrmaTransportManager::BeginRankDrain(uint32_t rankId)
{
    std::lock_guard<std::mutex> guard(pendingMutex_);
    drainingRanks_.insert(rankId);
}

bool DeviceUrmaTransportManager::IsRankDrained(uint32_t rankId) const
{
    std::lock_guard<std::mutex> guard(pendingMutex_);
    const auto it = pendingCounts_.find(rankId);
    return it == pendingCounts_.end() || it->second == 0;
}

Result DeviceUrmaTransportManager::OpenDeviceOnUserDevice(const TransportOptions &options, uint32_t userDeviceId)
{
    auto ret = VendorApi::Api()->SetDevice(static_cast<int32_t>(userDeviceId));
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma selecting user device failed, device=" << userDeviceId << " ret=" << ret);
        return ret;
    }
    ret = DlHcommApi::RefreshCurrentDevice();
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma refreshing HCCL device failed, device=" << userDeviceId << " ret=" << ret);
        return ret;
    }
    return OpenDevice(options);
}

Result DeviceUrmaTransportManager::WaitRankReady(uint32_t rankId, std::chrono::milliseconds timeout)
{
    constexpr int32_t channelReady = 0;
    constexpr int32_t channelInProgress = 1;
    constexpr int32_t channelTimeout = 3;
    constexpr auto pollInterval = std::chrono::milliseconds(10);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    HcommChannelHandle expectedChannel = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::shared_lock<std::shared_mutex> guard(mutex_);
            const auto it = remoteRanks_.find(rankId);
            if (!opened_ || cleanupFailed_ || it == remoteRanks_.end() || it->second.channel == 0 ||
                (expectedChannel != 0 && it->second.channel != expectedChannel)) {
                BM_LOG_ERROR("device_urma waiting channel removed or replaced, rank=" << rankId);
                return BM_NOT_CONNECTED;
            }
            expectedChannel = it->second.channel;
            int32_t status = channelInProgress;
            auto channel = expectedChannel;
            auto ret = DlHcommApi::HcommChannelGetStatus(&channel, 1, &status);
            if (ret != BM_OK) {
                BM_LOG_ERROR("device_urma channel status query failed, rank=" << rankId << " ret=" << ret);
                return BM_DL_FUNCTION_FAILED;
            }
            if (status == channelReady) {
                return BM_OK;
            }
            if (status != channelInProgress) {
                BM_LOG_ERROR("device_urma channel is not ready, rank=" << rankId << " status=" << status);
                return status == channelTimeout ? BM_TIMEOUT : BM_NOT_CONNECTED;
            }
        }
        const auto nextPoll = std::chrono::steady_clock::now() + pollInterval;
        std::this_thread::sleep_until(std::min(nextPoll, deadline));
    }
    BM_LOG_ERROR("device_urma channel ready deadline exceeded, rank=" << rankId);
    return BM_TIMEOUT;
}

std::vector<uint32_t> DeviceUrmaTransportManager::GetConnectedProtocols(uint32_t rankId) const
{
    std::shared_lock<std::shared_mutex> guard(mutex_);
    const auto it = remoteRanks_.find(rankId);
    if (!opened_ || cleanupFailed_ || IsRankFaulted(rankId) || it == remoteRanks_.end() || it->second.channel == 0) {
        return {};
    }
    constexpr int32_t channelReady = 0;
    constexpr int32_t channelInProgress = 1;
    int32_t status = channelInProgress;
    auto channel = it->second.channel;
    if (DlHcommApi::HcommChannelGetStatus(&channel, 1, &status) != BM_OK || status != channelReady) {
        return {};
    }
    return {HYBM_DOP_TYPE_DEVICE_URMA};
}

bool DeviceUrmaTransportManager::CanConnectPeer(const TransportPrivateData &privateData) const
{
    std::shared_lock<std::shared_mutex> guard(mutex_);
    if (!opened_ || cleanupFailed_ || localEndpointDesc_.empty()) {
        return false;
    }
    UrmaEndpointDesc peer{};
    if (ParsePrivateDataToEndpointDesc(privateData, localEndpointDesc_.front().localId, peer, true) != BM_OK ||
        peer.protocol != protocol_) {
        return false;
    }
    return localEndpoint_.size() == 1 || std::find(localIds_.begin(), localIds_.end(), peer.localId) != localIds_.end();
}

size_t DeviceUrmaTransportManager::CurrentThreadPendingCount()
{
    std::shared_lock<std::shared_mutex> guard(mutex_);
    const auto it = threadContexts_.find(instanceId_);
    auto ctx = it == threadContexts_.end() ? nullptr : it->second.lock();
    return ctx ? ctx->pendingTransfers.size() : 0;
}

bool DeviceUrmaTransportManager::CleanupComplete() const
{
    std::shared_lock<std::shared_mutex> guard(mutex_);
    return !opened_ && localEndpoint_.empty() && localRegistrations_.empty() && remoteRanks_.empty() &&
           deviceMarkerPtr_ == nullptr && notifyPoolSlots_ == nullptr;
}

Result DeviceUrmaTransportManager::OpenDevice(const TransportOptions &options)
{
    std::lock_guard<std::shared_mutex> guard(mutex_);
    if (cleanupFailed_) {
        BM_LOG_ERROR("device_urma cannot open while cleanup is incomplete");
        return BM_ERROR;
    }
    if (opened_) {
        return BM_OK;
    }
    if (options.rankCount == 0 || options.rankId >= options.rankCount) {
        BM_LOG_ERROR("device_urma OpenDevice: invalid rankCount or rankId");
        return BM_INVALID_PARAM;
    }
    if (VendorApi::Api()->GetSocName() != AscendSocType::ASCEND_950) {
        BM_LOG_ERROR("device_urma is only supported on Ascend950 soc, rank: " << options.rankId);
        return BM_NOT_SUPPORTED;
    }

    auto ret = InitLocalDeviceInfoLocked(options);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma InitLocalDeviceInfoLocked failed, rank=" << options.rankId << " ret: " << ret);
        return ret;
    }
    ret = OpenEndpointResourcesLocked(options);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma OpenEndpointResourcesLocked failed, rank=" << rankId_ << " protocol=" << protocol_
                                                                             << " ret=" << ret);
        return ret;
    }
    ret = passive_ ? BM_OK : InitNotifyPoolLocked();
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma InitNotifyPoolLocked failed, rank=" << rankId_ << " ret=" << ret);
        RollbackOpenDeviceLocked();
        return ret;
    }
    opened_ = true;
    BM_LOG_INFO("device_urma OpenDevice success, rank: " << rankId_ << " rankCount: " << rankCount_
                                                         << " devPhyId: " << phyDeviceId_);
    return BM_OK;
}

Result DeviceUrmaTransportManager::EnsureDeviceKernelLoadedLocked()
{
    if (deviceKernelLoaded_) {
        return BM_OK;
    }

    DeviceKernelNames names{};
    names.funcTransfer = HYBM_DEVICE_FUNC_TRANSFER;
    auto ret = LoadDeviceKernelAndGetHandles(names, deviceKernelHandle_, deviceFuncHandles_);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma load device kernel failed, rankId=" << rankId_ << " ret=" << ret);
        return ret;
    }
    if (deviceFuncHandles_.batchTransfer == nullptr) {
        BM_LOG_ERROR(
            "device_urma invalid device kernel function handle, transfer: " << deviceFuncHandles_.batchTransfer);
        return BM_DL_FUNCTION_FAILED;
    }
    deviceKernelLoaded_ = true;
    return BM_OK;
}

DeviceUrmaTransportManager::CompletionContext *DeviceUrmaTransportManager::LookupOrCreateContextLocked()
{
    auto &ctx = GetCompletionContext();
    if (ctx.initialized) {
        return &ctx;
    }

    auto ret = InitThreadContextLocked(ctx);
    if (ret != BM_OK) {
        return nullptr;
    }
    return &ctx;
}

Result DeviceUrmaTransportManager::InitThreadContextLocked(CompletionContext &ctx)
{
    void *stream = HybmStreamManager::GetThreadAclStream();
    if (stream == nullptr) {
        BM_LOG_ERROR("device_urma InitThreadContextLocked GetThreadAclStream failed");
        return BM_ERROR;
    }
    ctx.stream = stream;
    ctx.initialized = true;
    return BM_OK;
}

Result DeviceUrmaTransportManager::InitNotifyResource(NotifyResource &resource)
{
    void *notify = nullptr;
    auto ret = VendorApi::Api()->CreateNotify(&notify, ACL_NOTIFY_FLAG_DEVICE_ONLY);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma InitNotifyResource AclrtCreateNotify failed, ret: " << ret);
        return ret;
    }
    resource.notify = notify;

    uint32_t notifyId = 0;
    ret = VendorApi::Api()->GetNotifyId(notify, &notifyId);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma InitNotifyResource AclrtGetNotifyId failed, ret: " << ret);
        CleanupNotifyResource(resource);
        return ret;
    }
    resource.notifyId = notifyId;

    uint64_t devAddr = 0;
    uint32_t devLen = 0;
    rtDevResInfo resInfo{0U, RT_PROCESS_HCCP, RT_RES_TYPE_STARS_NOTIFY_RECORD, notifyId, 0U};
    rtDevResAddrInfo addrInfo{&devAddr, &devLen};
    ret = VendorApi::Api()->RtGetDevResAddress(&resInfo, &addrInfo);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma InitNotifyResource RtGetDevResAddress failed, notifyId: " << notifyId
                                                                                            << " ret: " << ret);
        CleanupNotifyResource(resource);
        return ret;
    }
    resource.notifyAddr = devAddr;
    resource.notifyLen = devLen;

    for (auto &localEndpoint : localEndpoint_) {
        const UrmaCommMem notifyMem{devAddr, devLen, UrmaMemoryType::DEVICE_HBM};
        HcommMemHandle notifyHandle = nullptr;
        auto hcommNotifyMem = ToHcommMem(notifyMem);
        ret = hcommApi_.RegisterMemory(localEndpoint, resource.notifyAddr, hcommNotifyMem, notifyHandle);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma InitNotifyResource HcommMemReg failed, notifyId: " << notifyId
                                                                                         << " ret: " << ret);
            CleanupNotifyResource(resource);
            return ret;
        }
        resource.notifyHcommHandle.push_back(notifyHandle);
        BM_LOG_INFO("device_urma InitNotifyResource success, notifyId: " << notifyId << " addr: " << VaToStr(devAddr)
                                                                         << " len: " << devLen
                                                                         << " endpoint:" << localEndpoint);
    }

    return BM_OK;
}

Result DeviceUrmaTransportManager::CleanupNotifyResource(NotifyResource &resource)
{
    for (size_t i = 0; i < resource.notifyHcommHandle.size(); i++) {
        if (resource.notifyHcommHandle[i] != nullptr) {
            auto ret = hcommApi_.UnregisterMemory(localEndpoint_[i], resource.notifyHcommHandle[i]);
            if (ret != BM_OK) {
                BM_LOG_WARN("device_urma CleanupNotifyResource HcommMemUnreg failed, notifyId: " << resource.notifyId
                                                                                                 << " ret: " << ret);
            }
            if (ret != BM_OK && standalone_) {
                return ret;
            }
            resource.notifyHcommHandle[i] = nullptr;
        }
    }
    resource.notifyHcommHandle.clear();
    if (resource.notify != nullptr) {
        auto ret = VendorApi::Api()->DestroyNotify(resource.notify);
        if (ret != BM_OK) {
            BM_LOG_WARN("device_urma CleanupNotifyResource AclrtDestroyNotify failed, notifyId: " << resource.notifyId
                                                                                                  << " ret: " << ret);
        }
        if (ret != BM_OK && standalone_) {
            return ret;
        }
        resource.notify = nullptr;
    }
    resource.notifyId = 0;
    resource.notifyAddr = 0;
    resource.notifyLen = 0;
    return BM_OK;
}

Result DeviceUrmaTransportManager::InitNotifyPoolLocked()
{
    notifyFreeHead_.store(PackNotifyFreeHead(HYBM_NOTIFY_POOL_INVALID_INDEX, 0U), std::memory_order_release);
    notifyPoolSize_.store(0U, std::memory_order_release);
    notifyPoolSlots_.reset(new (std::nothrow) NotifyResource *[HYBM_NOTIFY_POOL_MAX_SIZE] {});
    if (notifyPoolSlots_ == nullptr) {
        BM_LOG_ERROR(
            "device_urma InitNotifyPoolLocked allocate slot table failed, maxPoolSize: " << HYBM_NOTIFY_POOL_MAX_SIZE);
        return BM_MALLOC_FAILED;
    }
    constexpr uint32_t initialPoolSize = 1U;
    for (uint32_t index = 0; index < initialPoolSize; ++index) {
        auto *resource = new (std::nothrow) NotifyResource();
        if (resource == nullptr) {
            BM_LOG_ERROR("device_urma InitNotifyPoolLocked allocate resource failed, index: " << index);
            CleanupNotifyPoolLocked();
            return BM_MALLOC_FAILED;
        }
        resource->poolIndex = index;
        notifyPoolSlots_[index] = resource;
        notifyPoolSize_.store(index + 1U, std::memory_order_release);
        auto ret = InitNotifyResource(*resource);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma InitNotifyPoolLocked init resource failed, index: " << index << " ret: " << ret);
            CleanupNotifyPoolLocked();
            return ret;
        }
        const uint32_t next = index + 1U < initialPoolSize ? index + 1U : HYBM_NOTIFY_POOL_INVALID_INDEX;
        resource->nextFree.store(next, std::memory_order_relaxed);
    }
    notifyFreeHead_.store(PackNotifyFreeHead(0U, 0U), std::memory_order_release);
    return BM_OK;
}

Result DeviceUrmaTransportManager::GrowNotifyPool()
{
    std::lock_guard<std::mutex> guard(notifyPoolGrowMutex_);
    if (NotifyFreeHeadIndex(notifyFreeHead_.load(std::memory_order_acquire)) != HYBM_NOTIFY_POOL_INVALID_INDEX) {
        return BM_OK;
    }
    const uint32_t index = notifyPoolSize_.load(std::memory_order_acquire);
    if (index >= HYBM_NOTIFY_POOL_MAX_SIZE) {
        BM_LOG_ERROR("device_urma GrowNotifyPool reaches limit, maxPoolSize: " << HYBM_NOTIFY_POOL_MAX_SIZE);
        return BM_ERROR;
    }
    auto *resource = new (std::nothrow) NotifyResource();
    if (resource == nullptr) {
        BM_LOG_ERROR("device_urma GrowNotifyPool allocate resource failed, index: " << index);
        return BM_MALLOC_FAILED;
    }
    resource->poolIndex = index;
    notifyPoolSlots_[index] = resource;
    notifyPoolSize_.store(index + 1U, std::memory_order_release);
    auto ret = InitNotifyResource(*resource);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma GrowNotifyPool init resource failed, index: " << index << " ret: " << ret);
        return ret;
    }
    ReleaseNotifyResource(*resource);
    return BM_OK;
}

Result DeviceUrmaTransportManager::CleanupNotifyPoolLocked()
{
    notifyFreeHead_.store(PackNotifyFreeHead(HYBM_NOTIFY_POOL_INVALID_INDEX, 0U), std::memory_order_release);
    const uint32_t poolSize = notifyPoolSize_.load(std::memory_order_acquire);
    for (uint32_t index = 0; index < poolSize; ++index) {
        if (notifyPoolSlots_[index] == nullptr) {
            continue;
        }
        auto ret = CleanupNotifyResource(*notifyPoolSlots_[index]);
        if (ret != BM_OK) {
            return ret;
        }
        delete notifyPoolSlots_[index];
        notifyPoolSlots_[index] = nullptr;
    }
    notifyPoolSlots_.reset();
    notifyPoolSize_.store(0U, std::memory_order_release);
    return BM_OK;
}

Result DeviceUrmaTransportManager::AcquireNotifyResource(NotifyResource *&resource)
{
    TP_TRACE_BEGIN(TP_HYBM_URMA_ACQUIRE_NOTIFY_RESOURCE);
    for (;;) {
        uint64_t head = notifyFreeHead_.load(std::memory_order_acquire);
        while (NotifyFreeHeadIndex(head) != HYBM_NOTIFY_POOL_INVALID_INDEX) {
            const uint32_t index = NotifyFreeHeadIndex(head);
            auto *candidate = notifyPoolSlots_[index];
            const uint32_t next = candidate->nextFree.load(std::memory_order_relaxed);
            const uint64_t desired = PackNotifyFreeHead(next, NotifyFreeHeadVersion(head) + 1U);
            if (notifyFreeHead_.compare_exchange_weak(head, desired, std::memory_order_acq_rel,
                                                      std::memory_order_acquire)) {
                resource = candidate;
                TP_TRACE_END(TP_HYBM_URMA_ACQUIRE_NOTIFY_RESOURCE, BM_OK);
                return BM_OK;
            }
        }
        auto ret = GrowNotifyPool();
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma AcquireNotifyResource grow pool failed, poolSize: "
                         << notifyPoolSize_.load(std::memory_order_acquire) << " ret: " << ret);
            TP_TRACE_END(TP_HYBM_URMA_ACQUIRE_NOTIFY_RESOURCE, ret);
            return ret;
        }
    }
}

void DeviceUrmaTransportManager::ReleaseNotifyResource(NotifyResource &resource)
{
    const uint32_t index = resource.poolIndex;
    const uint32_t poolSize = notifyPoolSize_.load(std::memory_order_acquire);
    if (notifyPoolSlots_ == nullptr || index >= poolSize || notifyPoolSlots_[index] != &resource) {
        BM_LOG_ERROR("device_urma ReleaseNotifyResource invalid resource, index: " << index
                                                                                   << " poolSize: " << poolSize);
        return;
    }
    uint64_t head = notifyFreeHead_.load(std::memory_order_acquire);
    uint64_t desired = 0;
    do {
        resource.nextFree.store(NotifyFreeHeadIndex(head), std::memory_order_relaxed);
        desired = PackNotifyFreeHead(index, NotifyFreeHeadVersion(head) + 1U);
    } while (
        !notifyFreeHead_.compare_exchange_weak(head, desired, std::memory_order_acq_rel, std::memory_order_acquire));
}

Result DeviceUrmaTransportManager::CloseDeviceCleanupResourcesLocked()
{
    CleanupDeviceCopyResourcesLocked();
    if (gather_ != nullptr) {
        ReleaseGatherResources(*gather_);
        gather_.reset();
    }
    for (auto it = remoteRanks_.begin(); it != remoteRanks_.end();) {
        auto ret = CleanupPeerRankState(it->second, it->first);
        if (ret != BM_OK && standalone_) {
            return ret;
        }
        it = remoteRanks_.erase(it);
    }
    for (auto &context : completionContexts_) {
        auto ret = ReleaseDeviceTransferBuffers(context->launchBuffers);
        if (ret != BM_OK && standalone_) {
            return ret;
        }
    }
    completionContexts_.clear();
    auto ret = CleanupNotifyPoolLocked();
    if (ret != BM_OK && standalone_) {
        return ret;
    }
    ret = CleanupLocalRegistrationsLocked();
    if (ret != BM_OK && standalone_) {
        return ret;
    }
    for (size_t i = 0; i < deviceMarkerHcommHandle_.size(); ++i) {
        if (deviceMarkerHcommHandle_[i] == nullptr) {
            continue;
        }
        ret = hcommApi_.UnregisterMemory(localEndpoint_[i], deviceMarkerHcommHandle_[i]);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma flag unregister failed, endpoint=" << i << " ret=" << ret);
            if (standalone_) {
                return ret;
            }
        }
        deviceMarkerHcommHandle_[i] = nullptr;
    }
    deviceMarkerHcommHandle_.clear();
    for (auto &endpoint : localEndpoint_) {
        if (endpoint == nullptr) {
            continue;
        }
        ret = hcommApi_.DestroyEndpoint(endpoint);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma endpoint destroy failed, ret=" << ret);
            if (standalone_) {
                return ret;
            }
        }
        endpoint = nullptr;
    }
    localEndpoint_.clear();
    localEndpointDesc_.clear();
    localIds_.clear();
    if (deviceMarkerPtr_ != nullptr) {
        ret = VendorApi::Api()->Free(deviceMarkerPtr_);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma flag free failed, ret=" << ret);
            if (standalone_) {
                return ret;
            }
        }
        deviceMarkerPtr_ = nullptr;
    }
    deviceKernelLoaded_ = false;
    topoManager_.Uninitialize();
    return BM_OK;
}

Result DeviceUrmaTransportManager::ReleasePendingTransfersLocked(std::vector<PendingTransfer> &pendingTransfers)
{
    pendingTransfers.clear();
    return BM_OK;
}

void DeviceUrmaTransportManager::ExtractRankPending(std::vector<PendingTransfer> &src, uint32_t rankId,
                                                    std::vector<PendingTransfer> &dst)
{
    auto it = src.begin();
    while (it != src.end()) {
        if (it->rankId == rankId) {
            dst.push_back(std::move(*it));
            it = src.erase(it);
        } else {
            ++it;
        }
    }
}

Result DeviceUrmaTransportManager::CloseDevice()
{
    std::lock_guard<std::shared_mutex> guard(mutex_);
    if (cleanupFailed_) {
        return BM_ERROR;
    }
    if (standalone_) {
        std::lock_guard<std::mutex> pendingGuard(pendingMutex_);
        for (const auto &entry : pendingCounts_) {
            drainingRanks_.insert(entry.first);
            if (entry.second != 0) {
                BM_LOG_ERROR("device_urma close has pending transfers, rank=" << entry.first);
                return BM_ERROR;
            }
        }
    }
    auto ret = CloseDeviceCleanupResourcesLocked();
    cleanupFailed_ = ret != BM_OK;
    if (ret != BM_OK) {
        return ret;
    }
    {
        std::unique_lock<std::shared_mutex> faultLock(faultedRanksMutex_);
        faultedRanks_.clear();
    }
    opened_ = false;
    BM_LOG_INFO("device_urma CloseDevice success");
    return BM_OK;
}

Result DeviceUrmaTransportManager::DestroyRankChannelsAndThread(RemoteRankState &state, uint32_t peerRank)
{
    Result localResult = BM_OK;
    if (state.channel != 0) {
        auto hcommChan = state.channel;
        BM_LOG_INFO("device_urma calling HcommChannelDestroy, peerRank: " << peerRank << " channel: " << state.channel
                                                                          << " thread: " << state.thread);
        const auto ret = DlHcommApi::HcommChannelDestroy(&hcommChan, 1);
        if (ret != 0) {
            BM_LOG_ERROR("device_urma HcommChannelDestroy failed, peerRank: "
                         << peerRank << " channel: " << state.channel << " thread: " << state.thread
                         << " ret: " << ret);
            localResult = BM_DL_FUNCTION_FAILED;
        }
        if (localResult != BM_OK && standalone_) {
            return localResult;
        }
        state.channel = 0;
        state.channelDesc = {};
    }
    if (state.thread != 0) {
        auto hcommThread = state.thread;
        BM_LOG_INFO("device_urma HcommThreadFree, thread: " << state.thread);
        const auto ret = DlHcommApi::HcommThreadFree(&hcommThread, 1);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma HcommThreadFree failed, peerRank: " << peerRank << " thread: " << state.thread
                                                                          << " ret: " << ret);
            if (localResult == BM_OK) {
                localResult = ret;
            }
        }
        if (localResult != BM_OK && standalone_) {
            return localResult;
        }
        state.thread = 0;
    }
    return localResult;
}

Result DeviceUrmaTransportManager::UnimportPeerImportsAndFlag(RemoteRankState &state, uint32_t peerRank)
{
    if (localEndpoint_.empty() && (!state.imports.empty() || !state.remoteFlagDescBytes.empty())) {
        BM_LOG_ERROR("device_urma cannot unimport without an endpoint, peerRank=" << peerRank);
        return BM_ERROR;
    }
    Result localResult = BM_OK;
    auto importIt = state.imports.begin();
    while (importIt != state.imports.end()) {
        if (importIt->descBytes.empty()) {
            ++importIt;
            continue;
        }
        BM_LOG_INFO("device_urma HcommMemUnimport, peer: " << peerRank
                                                           << ", descBytes.size: " << importIt->descBytes.size());

        auto it = std::find(localIds_.begin(), localIds_.end(), state.remoteEndpointDesc.localId);
        auto index = 0;
        if (it != localIds_.end()) {
            index = std::distance(localIds_.begin(), it);
        }
        const auto ret = hcommApi_.UnimportMemory(localEndpoint_[index], importIt->descBytes.data(),
                                                  static_cast<uint32_t>(importIt->descBytes.size()));
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma UnimportPeerImportsAndFlag HcommMemUnimport failed, "
                         << "peerRank: " << peerRank << " descBytes.size: " << importIt->descBytes.size()
                         << " ret: " << ret);
            if (localResult == BM_OK) {
                localResult = ret;
            }
            // Keep import entry on failure — still owner-enumerable for retry
            ++importIt;
        } else {
            importIt->descBytes.clear();
            importIt = state.imports.erase(importIt);
        }
    }
    if (!state.remoteFlagDescBytes.empty()) {
        BM_LOG_INFO("device_urma HcommMemUnimport remoteFlagDescBytes, "
                    << "peerRank: " << peerRank << " remoteFlagDescBytes.size: " << state.remoteFlagDescBytes.size());
        auto it = std::find(localIds_.begin(), localIds_.end(), state.remoteEndpointDesc.localId);
        auto index = 0;
        if (it != localIds_.end()) {
            index = std::distance(localIds_.begin(), it);
        }
        const auto ret = DlHcommApi::HcommMemUnimport(localEndpoint_[index], state.remoteFlagDescBytes.data(),
                                                      static_cast<uint32_t>(state.remoteFlagDescBytes.size()));
        if (ret != 0) {
            BM_LOG_ERROR("device_urma UnimportPeerImportsAndFlag HcommMemUnimport for flag desc failed, "
                         << "peerRank: " << peerRank << " ret: " << ret);
            if (localResult == BM_OK) {
                localResult = BM_DL_FUNCTION_FAILED;
            }
        } else {
            state.remoteFlagDescBytes.clear();
            state.remoteFlagAddr = 0;
            state.remoteFlagSize = 0;
        }
    } else {
        state.remoteFlagAddr = 0;
        state.remoteFlagSize = 0;
    }
    return localResult;
}

Result DeviceUrmaTransportManager::CleanupPeerRankState(RemoteRankState &state, uint32_t peerRank)
{
    Result localResult = BM_OK;

    const auto retChan = DestroyRankChannelsAndThread(state, peerRank);
    if (retChan != BM_OK && localResult == BM_OK) {
        localResult = retChan;
    }
    if (retChan != BM_OK && standalone_) {
        return retChan;
    }
    const auto retImports = UnimportPeerImportsAndFlag(state, peerRank);
    if (retImports != BM_OK && localResult == BM_OK) {
        localResult = retImports;
    }
    return localResult;
}

Result DeviceUrmaTransportManager::CleanupLocalRegistrationsLocked()
{
    Result localResult = BM_OK;
    for (auto &item : localRegistrations_) {
        for (size_t i = 0; i < item.second.handle.size(); i++) {
            if (item.second.handle[i] != nullptr && i < localEndpoint_.size() && localEndpoint_[i] != nullptr) {
                auto ret = hcommApi_.UnregisterMemory(localEndpoint_[i], item.second.handle[i]);
                if (ret != BM_OK) {
                    BM_LOG_ERROR("device_urma CleanupLocalRegistrationsLocked HcommMemUnreg global handle failed, "
                                 << "addr: " << VaToStr(item.first) << " ret: " << ret << " index :" << i);
                    if (localResult == BM_OK)
                        localResult = ret;
                }
                if (ret != BM_OK && standalone_) {
                    return ret;
                }
                item.second.handle[i] = nullptr;
            }
        }
        item.second.handle.clear();
    }
    localRegistrations_.clear();
    return localResult;
}

Result DeviceUrmaTransportManager::FindLocalRegistrationLocked(uint64_t addr, uint64_t size,
                                                               LocalRegistration *registration) const
{
    auto pos = localRegistrations_.upper_bound(addr);
    if (pos == localRegistrations_.begin()) {
        return BM_INVALID_PARAM;
    }
    --pos;

    const bool containsRange = ContainsAddressRange(pos->second.mr.addr, pos->second.mr.size, addr, size);
    if (!containsRange) {
        return BM_INVALID_PARAM;
    }
    if (pos->second.unregistering) {
        BM_LOG_ERROR("device_urma registration awaits cleanup, addr=" << VaToStr(addr) << " size=" << size);
        return BM_ERROR;
    }
    if (registration != nullptr) {
        *registration = pos->second;
    }
    return BM_OK;
}

Result DeviceUrmaTransportManager::CorrectLocalRegAddressLocked(uint64_t addr, uint64_t size,
                                                                uint64_t &correctedAddr) const
{
    correctedAddr = addr;
    LocalRegistration registration{};
    auto ret = FindLocalRegistrationLocked(addr, size, &registration);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma CorrectLocalRegAddressLocked: local addr not registered, rankId: "
                     << rankId_ << " addr: " << VaToStr(addr) << " size: " << size << " ret: " << ret);
        return ret;
    }
    const bool isDram = (registration.mr.flags & (REG_MR_FLAG_DRAM | REG_MR_FLAG_ACL_DRAM)) != 0;
    if (!isDram || registration.deviceVa == 0) {
        return BM_OK;
    }
    const uint64_t offset = addr - registration.mr.addr;
    const uint64_t corrected = registration.deviceVa + offset;
    if (corrected < registration.deviceVa) {
        BM_LOG_ERROR("device_urma CorrectLocalRegAddressLocked: addr overflow, rankId: "
                     << rankId_ << " deviceVa: " << VaToStr(registration.deviceVa) << " offset: " << offset);
        return BM_INVALID_PARAM;
    }
    correctedAddr = corrected;
    return BM_OK;
}

Result DeviceUrmaTransportManager::FindRemoteRegistrationLocked(uint32_t rankId, uint64_t addr, uint64_t size,
                                                                const RemoteRegistration **registration) const
{
    const auto rankIt = remoteRanks_.find(rankId);
    if (rankIt == remoteRanks_.end()) {
        BM_LOG_ERROR("device_urma FindRemoteRegistrationLocked rank not found, rankId=" << rankId << " remoteRanksSize="
                                                                                        << remoteRanks_.size());
        return BM_NOT_CONNECTED;
    }
    for (const auto &remote : rankIt->second.imports) {
        const bool containsRange = ContainsAddressRange(remote.addr, remote.size, addr, size);
        if (containsRange) {
            if (registration != nullptr) {
                *registration = &remote;
            }
            return BM_OK;
        }
    }
    return BM_INVALID_PARAM;
}

Result DeviceUrmaTransportManager::RegisterMemoryRegion(const TransportMemoryRegion &mr)
{
    std::lock_guard<std::shared_mutex> guard(mutex_);
    return RegisterMemoryRegionLocked(mr, 0);
}

Result DeviceUrmaTransportManager::RegisterMappedHostMemory(const TransportMemoryRegion &mr, uint64_t deviceVa)
{
    std::lock_guard<std::shared_mutex> guard(mutex_);
    BM_VALIDATE_RETURN(deviceVa != 0 && (mr.flags & (REG_MR_FLAG_DRAM | REG_MR_FLAG_ACL_DRAM)) != 0,
                       "device_urma invalid mapped host registration", BM_INVALID_PARAM);
    return RegisterMemoryRegionLocked(mr, deviceVa);
}

Result DeviceUrmaTransportManager::RegisterMemoryRegionLocked(const TransportMemoryRegion &mr, uint64_t deviceVa)
{
    BM_VALIDATE_RETURN(opened_ && !cleanupFailed_, "device_urma transport is not ready or cleanup is incomplete",
                       BM_ERROR);
    BM_VALIDATE_RETURN(mr.addr != 0 && mr.size != 0, "device_urma RegisterMemoryRegion: mr.addr or mr.size is 0",
                       BM_INVALID_PARAM);
    if (!IsSupportedMemoryFlags(mr.flags)) {
        BM_LOG_ERROR("device_urma RegisterMemoryRegion: unsupported memory flags: " << mr.flags);
        return BM_INVALID_PARAM;
    }
    UrmaCommMem mem = ToUrmaMem(mr);
    if (!IsValidMem(mem)) {
        BM_LOG_ERROR("device_urma RegisterMemoryRegion: invalid memory");
        return BM_INVALID_PARAM;
    }

    // localEndpoint_ must be created by OpenDevice before any memory registration
    if (localEndpoint_.empty()) {
        BM_LOG_ERROR("device_urma localEndpoint_ is null, cannot register memory");
        return BM_NOT_INITIALIZED;
    }

    auto item = localRegistrations_.find(mr.addr);
    if (item != localRegistrations_.end()) {
        if (item->second.unregistering) {
            BM_LOG_ERROR("device_urma cannot reuse registration awaiting cleanup, addr=" << VaToStr(mr.addr));
            return BM_ERROR;
        }
        if (item->second.mr.size != mr.size) {
            BM_LOG_ERROR("device_urma register memory conflict, addr: " << std::hex << mr.addr);
            return BM_ERROR;
        }
        item->second.refCount++;
        return BM_OK;
    }

    LocalRegistration registration{};
    registration.mr = mr;
    registration.memTag = mr.addr;
    registration.refCount = 1;

    if ((mr.flags & (REG_MR_FLAG_DRAM | REG_MR_FLAG_ACL_DRAM)) != 0) {
        const uint64_t dva =
            deviceVa != 0 ? deviceVa : HybmVaManager::GetInstance().TransformVa(mr.addr, HVM_HVA, HVM_DVA);
        if (dva != 0 && dva != HVM_INVALID_VA) {
            registration.deviceVa = dva;
            mem.addr = dva;
        } else {
            BM_LOG_WARN("device_urma RegisterMemoryRegion: DRAM addr " << VaToStr(mr.addr)
                                                                       << " has no DVA mapping, using HVA");
        }
    }

    for (size_t i = 0; i < localEndpoint_.size(); i++) {
        HcommMemHandle hcommHandle = nullptr;
        auto hcommRegMem = ToHcommMem(mem);
        auto ret = hcommApi_.RegisterMemory(localEndpoint_[i], registration.memTag, hcommRegMem, hcommHandle);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma HcommMemReg failed, addr: " << VaToStr(mr.addr) << " size: " << mr.size
                                                                  << " ret: " << ret);
            bool retained = false;
            for (size_t registered = 0; registered < registration.handle.size(); registered++) {
                if (hcommApi_.UnregisterMemory(localEndpoint_[registered], registration.handle[registered]) == BM_OK) {
                    registration.handle[registered] = nullptr;
                } else {
                    retained = true;
                }
            }
            if (retained) {
                cleanupFailed_ = true;
                localRegistrations_.emplace(mr.addr, std::move(registration));
            }
            return ret;
        }
        registration.handle.push_back(hcommHandle);
        BM_LOG_INFO("device_urma registerMem success, addr: " << VaToStr(mem.addr) << " len: " << mem.size
                                                              << " endpoint:" << localEndpoint_[i] << " localId:"
                                                              << (i < localIds_.size() ? localIds_[i] : -1));
    }

    try {
        localRegistrations_.emplace(mr.addr, registration);
    } catch (...) {
        for (size_t i = 0; i < registration.handle.size(); i++) {
            (void)hcommApi_.UnregisterMemory(localEndpoint_[i], registration.handle[i]);
            BM_LOG_ERROR("device_urma failed to cache local registration, addr: "
                         << VaToStr(mr.addr) << " size: " << mr.size << " handle: " << registration.handle[i]);
        }
        return BM_MALLOC_FAILED;
    }
    return BM_OK;
}

Result DeviceUrmaTransportManager::UnregisterMemoryRegion(uint64_t addr)
{
    std::lock_guard<std::shared_mutex> guard(mutex_);
    BM_VALIDATE_RETURN(opened_, "device_urma transport manager is not opened", BM_ERROR);
    if (standalone_) {
        std::lock_guard<std::mutex> pendingGuard(pendingMutex_);
        for (const auto &pending : pendingCounts_) {
            if (pending.second != 0) {
                BM_LOG_ERROR("device_urma unregister while transfers pending, rank=" << pending.first);
                return BM_ERROR;
            }
        }
    }
    auto item = localRegistrations_.find(addr);
    if (item == localRegistrations_.end()) {
        BM_LOG_WARN("device_urma unregister skipped for unknown addr: " << std::hex << addr);
        return BM_OK;
    }
    if (item->second.refCount > 1) {
        item->second.refCount--;
        return BM_OK;
    }

    item->second.unregistering = standalone_;
    Result finalRet = BM_OK;
    for (size_t i = 0; i < item->second.handle.size(); i++) {
        if (item->second.handle[i] == nullptr) {
            continue;
        }
        auto retUnreg = hcommApi_.UnregisterMemory(localEndpoint_[i], item->second.handle[i]);
        if (retUnreg != BM_OK) {
            BM_LOG_ERROR("device_urma HcommMemUnreg failed for global handle, addr: " << std::hex << addr
                                                                                      << " ret: " << retUnreg);
            if (finalRet == BM_OK) {
                finalRet = retUnreg;
            }
        }
        if (retUnreg != BM_OK && standalone_) {
            return retUnreg;
        }
        item->second.handle[i] = nullptr;
    }
    item->second.handle.clear();
    localRegistrations_.erase(item);
    return finalRet;
}

bool DeviceUrmaTransportManager::QueryHasRegistered(uint64_t addr, uint64_t size)
{
    std::shared_lock<std::shared_mutex> guard(mutex_);
    return !cleanupFailed_ && FindLocalRegistrationLocked(addr, size, nullptr) == BM_OK;
}

Result DeviceUrmaTransportManager::QueryMemoryKey(uint64_t addr, TransportMemoryKey &key)
{
    std::lock_guard<std::shared_mutex> guard(mutex_);
    BM_VALIDATE_RETURN(opened_, "device_urma transport manager is not opened", BM_ERROR);
    LocalRegistration registration{};
    auto ret = FindLocalRegistrationLocked(addr, 1, &registration);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma QueryMemoryKey addr is not registered: " << std::hex << addr);
        return ret;
    }

    if (localEndpoint_.empty() || registration.handle.empty()) {
        BM_LOG_ERROR("device_urma QueryMemoryKey addr has no HCOMM handle: " << std::hex << addr);
        return BM_ERROR;
    }

    // Guard: deviceMarkerHcommHandle_ must be valid for flag export
    if (deviceMarkerHcommHandle_.empty()) {
        BM_LOG_ERROR("device_urma QueryMemoryKey deviceMarkerHcommHandle_ is null, cannot export flag");
        return BM_ERROR;
    }

    if (localEndpoint_.size() > 1) {
        key.ResizeWords(DEVICE_URMA_MAX_EXPORT_KEY_LENGTH + DEVICE_URMA_EXPORT_KEY_INFO);
    } else {
        key.ResizeWords(DEVICE_URMA_MAX_EXPORT_KEY_LENGTH);
    }
    constexpr uint32_t exportHeaderSize = sizeof(UrmaExportDesc);
    uint8_t *payload = reinterpret_cast<uint8_t *>(&key.keys[DEVICE_URMA_EXPORT_KEY_HEADER_SLOTS]);
    uint32_t totalPayloadLen = 0;

    // Traverse localEndpoint_
    for (size_t i = 0; i < localEndpoint_.size(); ++i) {
        // Export HCOMM memory descriptor
        const uint8_t *memDesc = nullptr;
        uint32_t memDescLen = 0;
        ret = hcommApi_.ExportMemory(localEndpoint_[i], registration.handle[i], memDesc, memDescLen);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma QueryMemoryKey HcommMemExport failed for endpoint["
                         << i << "], addr: " << std::hex << addr << " ret: " << ret);
            return ret;
        }

        // Export flag descriptor
        void *flagDescRaw = nullptr;
        uint32_t flagDescLenRaw = 0;
        if (i < deviceMarkerHcommHandle_.size()) {
            ret = DlHcommApi::HcommMemExport(localEndpoint_[i], deviceMarkerHcommHandle_[i], &flagDescRaw,
                                             &flagDescLenRaw);
            if (ret != BM_OK) {
                BM_LOG_ERROR("device_urma QueryMemoryKey flag HcommMemExport failed for endpoint["
                             << i << "], ret: " << ret);
                return BM_DL_FUNCTION_FAILED;
            }
            if (flagDescRaw == nullptr || flagDescLenRaw == 0) {
                BM_LOG_ERROR("device_urma QueryMemoryKey flag export returned null or zero length for endpoint["
                             << i << "]");
                return BM_ERROR;
            }
        }
        const uint8_t *flagDesc = static_cast<const uint8_t *>(flagDescRaw);
        const uint32_t flagDescLen = flagDescLenRaw;

        // Capacity check
        const uint64_t thisEntrySize = uint64_t{exportHeaderSize} + memDescLen + flagDescLen;
        if (thisEntrySize > key.ByteSize() - DEVICE_URMA_EXPORT_KEY_HEADER_SLOTS * sizeof(uint64_t) - totalPayloadLen) {
            BM_LOG_ERROR("device_urma QueryMemoryKey export payload exceeds key capacity after endpoint["
                         << i << "], totalPayloadLen: " << totalPayloadLen << " thisEntrySize: " << thisEntrySize
                         << " capacity: " << DEVICE_URMA_EXPORT_KEY_DATA_BYTES);
            return BM_ERROR;
        }

        // Build the UrmaExportDesc and Serialize
        UrmaExportDesc exportDesc{};
        exportDesc.headerSize = exportHeaderSize;
        exportDesc.remoteId = i < localEndpointDesc_.size() ? localEndpointDesc_[i].remoteId : -1;
        exportDesc.memoryType = ToUrmaMemoryType(registration.mr.flags);
        exportDesc.memTag = registration.memTag;
        exportDesc.addr = registration.deviceVa != 0 ? registration.deviceVa : registration.mr.addr;
        exportDesc.size = registration.mr.size;
        exportDesc.hcommDescLen = memDescLen;
        exportDesc.deviceMarkerDescLen = flagDescLen;

        uint8_t *entryPayload = payload + totalPayloadLen;
        std::memcpy(entryPayload, &exportDesc, exportHeaderSize);
        std::memcpy(entryPayload + exportHeaderSize, memDesc, memDescLen);
        if (flagDescLen > 0) {
            std::memcpy(entryPayload + exportHeaderSize + memDescLen, flagDesc, flagDescLen);
        }

        totalPayloadLen += thisEntrySize;
    }

    // Add key headers
    key.keys[0] = URMA_EXPORT_DESC_MAGIC;
    uint64_t gva = HybmVaManager::GetInstance().TransformVa(registration.mr.addr, HVM_HVA, HVM_GVA);
    key.keys[1] = (gva != 0 && gva != HVM_INVALID_VA) ? gva : registration.mr.addr;

    return BM_OK;
}

void DeviceUrmaTransportManager::UpdateMemoryKey(TransportMemoryKey &key, void *addr)
{
    if (addr != nullptr) {
        if (key.keys.size() <= DEVICE_URMA_EXPORT_KEY_HEADER_SLOTS) {
            BM_LOG_ERROR("device_urma UpdateMemoryKey key too small, words: " << key.keys.size());
            return;
        }
        key.keys[1] = reinterpret_cast<uint64_t>(addr);
    }
}

Result DeviceUrmaTransportManager::ImportRemoteMemKeysLocked(uint32_t peerRank, RemoteRankState &state,
                                                             const std::vector<TransportMemoryKey> &memKeys)
{
    if (memKeys.empty()) {
        return BM_OK;
    }
    if (localEndpoint_.empty()) {
        BM_LOG_ERROR("device_urma ImportRemoteMemKeysLocked localEndpoint_ is null, peer: " << peerRank);
        return BM_NOT_INITIALIZED;
    }

    // Collect newly imported registrations in a local vector;
    // commit to state.imports only after all keys succeed.
    std::vector<RemoteRegistration> newImports;
    bool flagImportedInThisCall = false;
    auto rollbackNewImports = [&]() {
        auto index = 0;
        if (flagImportedInThisCall && !state.remoteFlagDescBytes.empty()) {
            auto it = std::find(localIds_.begin(), localIds_.end(), state.remoteEndpointDesc.localId);
            if (it != localIds_.end()) {
                index = std::distance(localIds_.begin(), it);
            }
            const auto ret = DlHcommApi::HcommMemUnimport(localEndpoint_[index], state.remoteFlagDescBytes.data(),
                                                          static_cast<uint32_t>(state.remoteFlagDescBytes.size()));
            if (ret == BM_OK) {
                state.remoteFlagDescBytes.clear();
                state.remoteFlagAddr = 0;
                state.remoteFlagSize = 0;
            } else {
                BM_LOG_ERROR("device_urma rollback flag unimport failed, rank=" << peerRank << " ret=" << ret);
            }
            flagImportedInThisCall = false;
        }
        for (const auto &ni : newImports) {
            if (!ni.descBytes.empty()) {
                const auto ret = hcommApi_.UnimportMemory(localEndpoint_[index], ni.descBytes.data(),
                                                          static_cast<uint32_t>(ni.descBytes.size()));
                if (ret != BM_OK) {
                    BM_LOG_ERROR("device_urma rollback unimport failed, rank=" << peerRank << " ret=" << ret);
                    state.imports.push_back(ni);
                }
            }
        }
        newImports.clear();
    };

    for (const auto &key : memKeys) {
        if (IsEmptyMemoryKey(key)) {
            BM_LOG_DEBUG("device_urma ImportRemoteMemKeysLocked skip empty memory key, peer: " << peerRank);
            continue;
        }
        // --- 0. Validate payload capacity before touching header/payload words ---
        if (key.ByteSize() < DEVICE_URMA_EXPORT_KEY_HEADER_SLOTS * sizeof(uint64_t) + sizeof(UrmaExportDesc)) {
            BM_LOG_ERROR("device_urma ImportRemoteMemKeysLocked key too small, peer: " << peerRank
                                                                                       << " bytes: " << key.ByteSize());
            rollbackNewImports();
            return BM_INVALID_PARAM;
        }
        // --- 1. Validate top-level magic ---
        if (key.keys[0] != URMA_EXPORT_DESC_MAGIC) {
            BM_LOG_ERROR("device_urma ImportRemoteMemKeysLocked invalid key magic 0x"
                         << std::hex << key.keys[0] << ", peer: " << peerRank << ", expected: 0x"
                         << URMA_EXPORT_DESC_MAGIC);
            rollbackNewImports();
            return BM_INVALID_PARAM;
        }

        const uint64_t remoteAddr = key.keys[1];
        if (remoteAddr == 0) {
            BM_LOG_ERROR("device_urma ImportRemoteMemKeysLocked zero addr(" << remoteAddr
                                                                            << ") in key, peer: " << peerRank);
            rollbackNewImports();
            return BM_INVALID_PARAM;
        }

        // --- 2. Parse UrmaExportDesc header from payload after header slots ---
        auto i = std::find(localIds_.begin(), localIds_.end(), state.remoteEndpointDesc.localId);
        auto index = 0;
        if (i != localIds_.end()) {
            index = std::distance(localIds_.begin(), i);
        } else if (standalone_ && localEndpoint_.size() > 1) {
            BM_LOG_ERROR("device_urma no local endpoint for peer localId=" << state.remoteEndpointDesc.localId);
            rollbackNewImports();
            return BM_INVALID_PARAM;
        }
        const uint8_t *raw = reinterpret_cast<const uint8_t *>(&key.keys[DEVICE_URMA_EXPORT_KEY_HEADER_SLOTS]);
        size_t rawLength = key.ByteSize() - (DEVICE_URMA_EXPORT_KEY_HEADER_SLOTS * sizeof(uint64_t));
        UrmaExportDesc exportDesc;
        uint32_t exportDescIndex = 0;
        int32_t localId = -1;
        topoManager_.GetLocalId(localId);
        if (!CheckAndGetUrmaExportDescInfo(raw, rawLength, localId, exportDesc, exportDescIndex, standalone_)) {
            BM_LOG_ERROR(
                "device_urma ImportRemoteMemKeysLocked CheckAndGetUrmaExportDescInfo failed, peer: " << peerRank);
            rollbackNewImports();
            return BM_INVALID_PARAM;
        }
        const uint64_t remoteSize = exportDesc.size;
        const uint64_t memTag = exportDesc.memTag;

        // --- 3. Idempotency: skip if already imported (by memTag) ---
        auto it = std::find_if(state.imports.begin(), state.imports.end(),
                               [memTag](const auto &r) { return r.memTag == memTag; });
        if (it != state.imports.end()) {
            BM_LOG_DEBUG("device_urma ImportRemoteMemKeysLocked skip duplicate memTag: " << memTag
                                                                                         << ", peer: " << peerRank);
            continue;
        }

        // --- 4. Protocol compatibility check before import ---
        if (state.remoteEndpointDesc.protocol != localEndpointDesc_[index].protocol) {
            BM_LOG_ERROR("device_urma ImportRemoteMemKeysLocked protocol mismatch, peer: "
                         << peerRank << " remote protocol: " << state.remoteEndpointDesc.protocol
                         << " local protocol: " << localEndpointDesc_[index].protocol);
            rollbackNewImports();
            return BM_INVALID_PARAM;
        }

        // --- 5. HcommMemImport using global localEndpoint_ ---
        // raw points to UrmaExportDesc + hcommDesc; pass only the hcomm descriptor
        const uint8_t *hcommImportDesc = raw + exportDescIndex;
        const uint32_t hcommImportDescLen = exportDesc.hcommDescLen;
        HcommCommMem hcommView{};
        auto ret = hcommApi_.ImportMemory(localEndpoint_[index], hcommImportDesc, hcommImportDescLen, hcommView);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma ImportRemoteMemKeysLocked HcommMemImport failed, memTag: "
                         << memTag << " peer: " << peerRank << " ret: " << ret);
            rollbackNewImports();
            return ret;
        }

        // --- 6. Build RemoteRegistration (store only hcomm desc, not UrmaExportDesc header) ---
        RemoteRegistration remote{};
        remote.addr = remoteAddr;
        remote.size = remoteSize;
        remote.memTag = memTag;
        remote.descBytes.assign(hcommImportDesc, hcommImportDesc + hcommImportDescLen);
        remote.view = ToUrmaCommMem(hcommView);
        newImports.emplace_back(std::move(remote));

        // --- 7. Import flag desc from UrmaExportDesc (if present and not yet imported for this peer) ---
        if (exportDesc.deviceMarkerDescLen > 0 && !flagImportedInThisCall && state.remoteFlagAddr == 0) {
            const uint8_t *flagRaw = raw + exportDescIndex + exportDesc.hcommDescLen;
            HcommCommMem flagOutMem{};
            const auto flagRet =
                DlHcommApi::HcommMemImport(localEndpoint_[index], flagRaw, exportDesc.deviceMarkerDescLen, &flagOutMem);
            if (flagRet != 0) {
                BM_LOG_ERROR("device_urma ImportRemoteMemKeysLocked HcommMemImport for flag failed, peer: "
                             << peerRank << " ret: " << flagRet);
                rollbackNewImports();
                return BM_DL_FUNCTION_FAILED;
            }
            if (flagOutMem.type == COMM_MEM_TYPE_INVALID) {
                BM_LOG_ERROR(
                    "device_urma ImportRemoteMemKeysLocked flag import returned invalid type, peer: " << peerRank);
                rollbackNewImports();
                return BM_INVALID_PARAM;
            }
            state.remoteFlagAddr = reinterpret_cast<uint64_t>(flagOutMem.addr);
            state.remoteFlagSize = flagOutMem.size;
            state.remoteFlagDescBytes.assign(flagRaw, flagRaw + exportDesc.deviceMarkerDescLen);
            flagImportedInThisCall = true;
            BM_LOG_INFO("device_urma ImportRemoteMemKeysLocked imported flag, peer: "
                        << peerRank << " flagAddr: " << VaToStr(state.remoteFlagAddr)
                        << " flagSize: " << state.remoteFlagSize << " descLen: " << exportDesc.deviceMarkerDescLen);
        }

        BM_LOG_INFO("device_urma ImportRemoteMemKeysLocked imported mem, peer: "
                    << peerRank << " memTag: " << memTag << " addr: " << VaToStr(remoteAddr) << " size: " << remoteSize
                    << " view: " << VaToStr(hcommView.addr));
    }

    state.imports.insert(state.imports.end(), newImports.begin(), newImports.end());
    return BM_OK;
}

Result DeviceUrmaTransportManager::Prepare(const HybmTransPrepareOptions &options)
{
    return Prepare(options, 0);
}

Result DeviceUrmaTransportManager::Prepare(const HybmTransPrepareOptions &options, uint16_t channelPort)
{
    std::lock_guard<std::shared_mutex> guard(mutex_);
    BM_VALIDATE_RETURN(opened_ && !cleanupFailed_, "device_urma transport is not ready or cleanup is incomplete",
                       BM_ERROR);
    BM_VALIDATE_RETURN(!localEndpoint_.empty(),
                       "evice_urma Prepare failed: localEndpoint_ is null (OpenDevice may not have completed)",
                       BM_NOT_INITIALIZED);
    std::set<uint32_t> pendingCreatedPeerRanks;
    for (const auto &item : options.options) {
        const uint32_t peerRank = item.first;
        if (peerRank >= rankCount_) {
            BM_LOG_ERROR("device_urma Prepare invalid peerRank: " << peerRank << " rankCount: " << rankCount_);
            RollbackPendingPrepareResourcesLocked(pendingCreatedPeerRanks);
            return BM_INVALID_PARAM;
        }
        if (peerRank == rankId_) {
            BM_LOG_WARN("device_urma Prepare skipping self rank: " << peerRank);
            continue;
        }
        auto &state = remoteRanks_[peerRank];
        // peer 重新 Prepare 视为恢复，解除故障标记，否则重连后无法再通信
        UnmarkRankFaulted(peerRank);

        // 1. Parse peer UrmaEndpointDesc from privateData
        UrmaEndpointDesc peerDesc{};
        int32_t localId = -1;
        topoManager_.GetLocalId(localId);
        UrmaHostEndpointDesc host{};
        auto ret =
            ParsePrivateDataToEndpointDesc(item.second.privateData, localId, peerDesc, standalone_,
                                           !standalone_ && options_.scene == HYBM_SCENE_OFFLOAD ? &host : nullptr);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma Prepare failed to parse peer endpoint desc, peer: " << peerRank);
            RollbackPendingPrepareResourcesLocked(pendingCreatedPeerRanks);
            return ret;
        }

        // 2. Idempotency: if thread and channel already exist, compare with stored remoteEndpointDesc.
        //    If unchanged → skip resource creation; if changed → reject (no hot-replace).
        if (state.channel != 0 && state.thread != 0) {
            if (state.remoteHostId != host.hostId ||
                (host.hostId != UINT32_MAX && state.channelDesc.port != host.listenPort) ||
                std::memcmp(&state.remoteEndpointDesc, &peerDesc, sizeof(UrmaEndpointDesc)) != 0) {
                BM_LOG_ERROR("device_urma Prepare peer endpoint desc changed but hot-replace not supported, peer: "
                             << peerRank << " oldPort: " << state.channelDesc.port << " newPort: " << host.listenPort);
                RollbackPendingPrepareResourcesLocked(pendingCreatedPeerRanks);
                return BM_INVALID_PARAM;
            }
            BM_LOG_INFO("device_urma Prepare reusing existing channel/thread for peer: " << peerRank);
        } else {
            // 3. Convert peer UrmaEndpointDesc → HCOMM EndpointDesc for HcommChannelDesc.remoteEndpoint
            EndpointDesc hcommRemoteEndpoint = ToHcommEndpointDesc(peerDesc);
            if (host.hostId != UINT32_MAX) {
                hcommRemoteEndpoint.loc = {};
                hcommRemoteEndpoint.loc.locType = ENDPOINT_LOC_TYPE_HOST;
                hcommRemoteEndpoint.loc.host.id = host.hostId;
            }

            // 4. Build a single HcommChannelDesc for this peer
            HcommChannelDesc channelDesc{};
            HcommChannelDescInit(&channelDesc, 1); // not in DlHcommApi namespace, direct C function
            channelDesc.role = (rankId_ > peerRank) ? HCOMM_SOCKET_ROLE_CLIENT : HCOMM_SOCKET_ROLE_SERVER;
            if (standalone_) {
                channelDesc.role = passive_ ? HCOMM_SOCKET_ROLE_SERVER : HCOMM_SOCKET_ROLE_CLIENT;
                channelDesc.port = channelPort;
            } else if (host.hostId != UINT32_MAX) {
                channelDesc.port = static_cast<uint16_t>(host.listenPort);
            }
            channelDesc.remoteEndpoint = hcommRemoteEndpoint;
            channelDesc.notifyNum = HCOMM_NORMAL_NOTIFY_NUM;
            channelDesc.exchangeAllMems = true;     // 填true, 不用管memHandles了, remoteEndpoint要填对
            channelDesc.qos = GetHcommChannelQos(); // 0-7, 值越大优先级越高。
            BM_LOG_INFO("device_urma Prepare channelDesc qos: " << channelDesc.qos);

            // 5. Allocate one thread per peer (use temporary variable for safe rollback)
            HcommThreadHandle threadHandle = 0;
            ret = DlHcommApi::HcommThreadAlloc(COMM_ENGINE_AICPU_TS, 1, &HCOMM_NORMAL_NOTIFY_NUM, &threadHandle);
            if (ret != BM_OK) {
                BM_LOG_ERROR("device_urma Prepare HcommThreadAlloc failed, protocol="
                             << protocol_ << " peer: " << peerRank << " engine: " << COMM_ENGINE_AICPU_TS
                             << " ret: " << ret);
                RollbackPendingPrepareResourcesLocked(pendingCreatedPeerRanks);
                return ret;
            }
            if (threadHandle == 0) {
                BM_LOG_ERROR("device_urma Prepare HcommThreadAlloc returned invalid thread, peer: " << peerRank);
                RollbackPendingPrepareResourcesLocked(pendingCreatedPeerRanks);
                return BM_DL_FUNCTION_FAILED;
            }

            state.thread = threadHandle;
            pendingCreatedPeerRanks.insert(peerRank);
            HcommChannelHandle channelHandle = 0;
            BM_LOG_INFO("device_urma Prepare HcommChannelCreate peerRank: "
                        << peerRank << ", channelDesc.role: " << channelDesc.role << ", port: " << channelDesc.port);
            auto it = std::find(localIds_.begin(), localIds_.end(), peerDesc.localId);
            auto index = 0;
            if (it != localIds_.end()) {
                index = std::distance(localIds_.begin(), it);
            }
            if (standalone_ && localEndpoint_.size() > 1 && it == localIds_.end()) {
                BM_LOG_ERROR("device_urma no matching local endpoint for rank=" << peerRank);
                state.thread = threadHandle;
                pendingCreatedPeerRanks.insert(peerRank);
                RollbackPendingPrepareResourcesLocked(pendingCreatedPeerRanks);
                return BM_INVALID_PARAM;
            }
            state.channelName = UrmaChannelSessionName(localEndpointDesc_[index], peerDesc);
            channelDesc.channelName = state.channelName.c_str();
            BM_LOG_INFO("device_urma channel session: " << state.channelName);
            ret = DlHcommApi::HcommChannelCreate(localEndpoint_[index], COMM_ENGINE_AICPU, &channelDesc, 1,
                                                 &channelHandle);
            if (ret != 0) {
                BM_LOG_ERROR("device_urma Prepare HcommChannelCreate failed, protocol="
                             << protocol_ << " peer: " << peerRank << " peerDev=" << peerDesc.devPhyId
                             << " peerServer=" << peerDesc.serverIdx << " peerSuperPod=" << peerDesc.superPodIdx
                             << " localDev=" << phyDeviceId_ << " ret: " << ret);
                state.channel = channelHandle;
                RollbackPendingPrepareResourcesLocked(pendingCreatedPeerRanks);
                return BM_DL_FUNCTION_FAILED;
            }
            if (channelHandle == 0) {
                BM_LOG_ERROR("device_urma Prepare HcommChannelCreate returned invalid channel, peer: " << peerRank);
                state.channel = channelHandle;
                RollbackPendingPrepareResourcesLocked(pendingCreatedPeerRanks);
                return BM_DL_FUNCTION_FAILED;
            }

            // 7. Persist new resources to state
            state.remoteEndpointDesc = peerDesc;
            state.remoteHostId = host.hostId;
            state.hasEndpointDesc = true;
            state.thread = threadHandle;
            state.channelDesc = channelDesc;
            state.channel = channelHandle;
            pendingCreatedPeerRanks.insert(peerRank);

            BM_LOG_INFO("device_urma Prepare created channel/thread, peer: "
                        << peerRank << " peerDev=" << peerDesc.devPhyId << " peerServer=" << peerDesc.serverIdx
                        << " peerSuperPod=" << peerDesc.superPodIdx << " localDev=" << phyDeviceId_
                        << " thread: " << threadHandle << " channel: " << channelHandle);
        }
    }

    for (const auto &item : options.options) {
        const auto peerRank = item.first;
        if (peerRank == rankId_) {
            continue;
        }
        auto &state = remoteRanks_.at(peerRank);
        const bool resourcesCreatedInThisCall = pendingCreatedPeerRanks.count(peerRank) != 0U;

        // 8. Import remote memory keys (always, even if channel/thread were reused)
        auto ret = ImportRemoteMemKeysLocked(peerRank, state, options.options.at(peerRank).memKeys);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma Prepare ImportRemoteMemKeysLocked failed, protocol="
                         << protocol_ << " peer: " << peerRank << " ret: " << ret);
            RollbackPendingPrepareResourcesLocked(pendingCreatedPeerRanks);
            return ret;
        }

        BM_LOG_INFO("device_urma Prepare success, peer: " << peerRank << " thread: " << state.thread << " channel: "
                                                          << state.channel << " imports: " << state.imports.size());
        if (resourcesCreatedInThisCall) {
            pendingCreatedPeerRanks.erase(peerRank);
        }
    }
    return BM_OK;
}

Result DeviceUrmaTransportManager::ConnectRank(uint32_t rankId)
{
    std::lock_guard<std::shared_mutex> guard(mutex_);
    BM_VALIDATE_RETURN(opened_, "device_urma transport manager is not opened", BM_ERROR);
    BM_VALIDATE_RETURN(rankId < rankCount_,
                       "device_urma ConnectRank rank: " << rankId << " out of range, rankCount: " << rankCount_,
                       BM_INVALID_PARAM);

    std::vector<HcommChannelReadyPeer> channelPeers;
    channelPeers.reserve(remoteRanks_.size());
    for (const auto &item : remoteRanks_) {
        if (item.first != rankId_ && item.second.channel != 0) {
            channelPeers.push_back({item.second.channel, item.first});
        }
    }
    // Keep channel handles alive until the wrapper finishes polling.
    // Match native RDMA's wait budget; a timeout leaves channels/threads available for later checks.
    const auto channelReadyTimeout =
        HCOMM_CHANNEL_READY_TIMEOUT_BASE + HCOMM_CHANNEL_READY_TIMEOUT_PER_RANK * channelPeers.size();
    return HcommApiWrapper::WaitForChannelsReady(channelPeers, channelReadyTimeout, rankId_);
}

void DeviceUrmaTransportManager::RollbackPendingPrepareResourcesLocked(const std::set<uint32_t> &peerRanks)
{
    for (const auto peerRank : peerRanks) {
        auto stateIt = remoteRanks_.find(peerRank);
        if (stateIt == remoteRanks_.end()) {
            continue;
        }
        const auto ret = CleanupPeerRankState(stateIt->second, peerRank);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma Prepare rollback pending resources failed, localRank: "
                         << rankId_ << " peerRank: " << peerRank << " ret: " << ret);
        }
        if (ret == BM_OK) {
            remoteRanks_.erase(stateIt);
        }
    }
}

void DeviceUrmaTransportManager::MarkRanksFaulted(const std::vector<uint32_t> &ranks)
{
    std::unique_lock<std::shared_mutex> lock(faultedRanksMutex_);
    for (auto rankId : ranks) {
        if (faultedRanks_.insert(rankId).second) {
            BM_LOG_INFO("device_urma mark peer rank faulted, localRank: " << rankId_ << " peerRank: " << rankId);
        }
    }
}

void DeviceUrmaTransportManager::UnmarkRankFaulted(uint32_t rankId)
{
    std::unique_lock<std::shared_mutex> lock(faultedRanksMutex_);
    if (faultedRanks_.erase(rankId) != 0) {
        BM_LOG_INFO("device_urma unmark peer rank faulted, localRank: " << rankId_ << " peerRank: " << rankId);
    }
}

bool DeviceUrmaTransportManager::IsRankFaulted(uint32_t rankId) const
{
    std::shared_lock<std::shared_mutex> lock(faultedRanksMutex_);
    return faultedRanks_.count(rankId) != 0;
}

Result DeviceUrmaTransportManager::RemoveRankLocked(uint32_t rankId)
{
    auto rankIt = remoteRanks_.find(rankId);
    if (rankIt == remoteRanks_.end()) {
        BM_LOG_WARN("device_urma RemoveRankLocked rank not found, localRank: "
                    << rankId_ << " peerRank: " << rankId << " remoteRanksSize: " << remoteRanks_.size());
        std::lock_guard<std::mutex> pendingGuard(pendingMutex_);
        drainingRanks_.erase(rankId);
        pendingCounts_.erase(rankId);
        return BM_OK;
    }
    auto &state = rankIt->second;
    BM_LOG_INFO("device_urma RemoveRankLocked found entry, localRank: "
                << rankId_ << " peerRank: " << rankId << " channel: " << state.channel << " thread: " << state.thread);
    Result finalRet = DestroyRankChannelsAndThread(state, rankId);

    if (finalRet != BM_OK && standalone_) {
        return finalRet;
    }
    const auto retImports = UnimportPeerImportsAndFlag(state, rankId);
    if (retImports != BM_OK && finalRet == BM_OK) {
        finalRet = retImports;
    }
    if (finalRet == BM_OK || !standalone_) {
        remoteRanks_.erase(rankIt);
        std::lock_guard<std::mutex> pendingGuard(pendingMutex_);
        drainingRanks_.erase(rankId);
        pendingCounts_.erase(rankId);
    }
    return finalRet;
}

Result DeviceUrmaTransportManager::RemoveRanks(const std::vector<uint32_t> &removedRanks)
{
    BM_LOG_INFO("device_urma RemoveRanks called, localRank: " << rankId_ << " ranks: " << removedRanks.size()
                                                              << " opened: " << opened_);
    {
        std::shared_lock<std::shared_mutex> guard(mutex_);
        BM_VALIDATE_RETURN(opened_, "device_urma transport manager is not opened", BM_ERROR);
    }

    // 关键：先在不持 mutex_ 的前提下标记故障并中止所有 memfabric 线程 stream。
    // 若有数据线程正阻塞在共享锁保护的 notify/stream 等待中，此处 abort 可让其立即返回
    // ACL_ERROR_RT_STREAM_ABORT，避免被拖到 device task timeout(107020) 污染整卡 context。
    // 若先取独占锁再 abort，会被该 shared 持有者阻塞，永远到不了 abort。
    if (standalone_) {
        for (auto rank : removedRanks) {
            BeginRankDrain(rank);
            if (!IsRankDrained(rank)) {
                BM_LOG_ERROR("device_urma rank still has pending transfers, rank=" << rank);
                return BM_ERROR;
            }
        }
    } else {
        MarkRanksFaulted(removedRanks);
        HybmStreamManager::AbortAllThreadAclStreams();
    }

    std::lock_guard<std::shared_mutex> guard(mutex_);
    Result finalRet = BM_OK;
    for (auto rankId : removedRanks) {
        BM_LOG_INFO("device_urma RemoveRanks calling RemoveRankLocked, rankId: " << rankId);
        auto ret = RemoveRankLocked(rankId);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma RemoveRanks RemoveRankLocked failed, localRank: " << rankId_ << " peerRank: "
                                                                                        << rankId << " ret: " << ret);
            if (finalRet == BM_OK) {
                finalRet = ret;
            }
        }
    }
    if (finalRet != BM_OK) {
        BM_LOG_ERROR("device_urma RemoveRanks cleanup failed, localRank: "
                     << rankId_ << " removedRanks: " << removedRanks.size() << " ret: " << finalRet);
    }
    return finalRet;
}

Result DeviceUrmaTransportManager::UpdateRankOptions(const HybmTransPrepareOptions &options)
{
    bool needFallback = false;
    {
        std::lock_guard<std::shared_mutex> guard(mutex_);
        BM_VALIDATE_RETURN(opened_, "device_urma transport manager is not opened", BM_ERROR);
        if (localEndpoint_.empty()) {
            BM_LOG_ERROR("device_urma UpdateRankOptions failed: localEndpoint_ is null");
            return BM_NOT_INITIALIZED;
        }
        for (const auto &item : options.options) {
            const uint32_t peerRank = item.first;
            if (peerRank >= rankCount_) {
                BM_LOG_ERROR("device_urma UpdateRankOptions invalid peerRank: " << peerRank
                                                                                << " rankCount: " << rankCount_);
                return BM_INVALID_PARAM;
            }
            if (peerRank == rankId_) {
                BM_LOG_WARN("device_urma UpdateRankOptions skipping self rank: " << peerRank);
                continue;
            }
            auto stateIt = remoteRanks_.find(peerRank);
            if (stateIt == remoteRanks_.end()) {
                BM_LOG_INFO("device_urma UpdateRankOptions peer rank " << peerRank
                                                                       << " not prepared yet, need to Prepare");
                needFallback = true;
                break;
            }
            auto &state = stateIt->second;
            if (state.channel == 0 || state.thread == 0) {
                BM_LOG_WARN("device_urma UpdateRankOptions peer rank "
                            << peerRank << " has no channel/thread, fallback to Prepare");
                needFallback = true;
                break;
            }
        }
        if (!needFallback) {
            // Keep validation and import in one exclusive remote-rank lock cycle so a rank cannot exit between them.
            for (const auto &item : options.options) {
                const uint32_t peerRank = item.first;
                if (peerRank == rankId_) {
                    continue;
                }
                auto &state = remoteRanks_.at(peerRank);
                auto ret = ImportRemoteMemKeysLocked(peerRank, state, item.second.memKeys);
                if (ret != BM_OK) {
                    BM_LOG_ERROR("device_urma UpdateRankOptions ImportRemoteMemKeysLocked failed, peer: " << peerRank);
                    return ret;
                }
                BM_LOG_INFO("device_urma UpdateRankOptions success, peer: " << peerRank);
            }
            return BM_OK;
        }
    } // Lifecycle and remote-rank locks released before Prepare acquires them.

    BM_LOG_INFO("device_urma UpdateRankOptions falling back to Prepare for new dynamic ranks");
    return Prepare(options);
}

const std::string &DeviceUrmaTransportManager::GetNic() const
{
    static const std::string emptyNic;
    return emptyNic;
}

const TransportPrivateData DeviceUrmaTransportManager::GetPrivateData() const
{
    std::lock_guard<std::shared_mutex> guard(mutex_);
    TransportPrivateData data{};
    if (localEndpoint_.empty()) {
        BM_LOG_ERROR("device_urma GetPrivateData called before localEndpoint_ is ready, returning empty");
        return data; // empty data, peer's ParsePrivateDataToEndpointDesc will reject with magic mismatch
    }
    UrmaPrivateDataDesc header{};
    header.payloadLen = static_cast<uint16_t>(sizeof(UrmaEndpointDesc) * localEndpoint_.size());
    data.key.ResizeBytes(sizeof(UrmaPrivateDataDesc) + sizeof(UrmaEndpointDesc) * localEndpoint_.size());
    uint8_t *raw = data.key.ByteData();
    std::memcpy(raw, &header, sizeof(UrmaPrivateDataDesc));
    std::memcpy(raw + sizeof(UrmaPrivateDataDesc), localEndpointDesc_.data(),
                sizeof(UrmaEndpointDesc) * localEndpoint_.size());
    return data;
}

//单IO
Result DeviceUrmaTransportManager::StageAndLaunchTransfer(CompletionContext &ctx, RemoteRankState &state, bool isRead,
                                                          const std::vector<uint64_t> &localVec,
                                                          const std::vector<uint64_t> &remoteVec,
                                                          const std::vector<uint64_t> &sizeVec, uint32_t rankId)
{
    std::vector<HcommBatchTransferDesc> transferDescs;
    transferDescs.reserve(sizeVec.size());
    for (size_t i = 0; i < sizeVec.size(); ++i) {
        HcommBatchTransferDesc desc{};
        auto *local = reinterpret_cast<void *>(localVec[i]);
        auto *remote = reinterpret_cast<void *>(remoteVec[i]);
        desc.transType = isRead ? HCOMM_TRANSFER_TYPE_READ : HCOMM_TRANSFER_TYPE_WRITE;
        if (isRead) {
            desc.transferInfo.read = {sizeVec[i], local, remote};
        } else {
            desc.transferInfo.write = {sizeVec[i], remote, local};
        }
        transferDescs.push_back(desc);
    }
    const std::vector<uint32_t> rankIds{rankId};
    const std::vector<uint32_t> rankStartIdx{0U};
    const std::vector<uint32_t> rankListNum{static_cast<uint32_t>(transferDescs.size())};
    const std::vector<HcommThreadHandle> threads{state.thread};
    const std::vector<HcommChannelHandle> channels{state.channel};
    std::vector<HcommBatchTransferDesc> markerDescs;
    std::vector<NotifyResource *> notifyResources;
    auto ret = PrepareMultiRankMarkersLocked(rankIds, markerDescs, notifyResources);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma StageAndLaunchTransfer PrepareMultiRankMarkersLocked failed, rankId="
                     << rankId << " rankCount=" << rankIds.size() << " ret=" << ret);
        return ret;
    }
    ret = StageAndLaunchMultiTransfer(ctx, transferDescs, 0U, transferDescs.size(), rankIds, rankStartIdx, rankListNum,
                                      threads, channels, &markerDescs, &notifyResources);
    for (auto *resource : notifyResources) {
        if (resource != nullptr) {
            ReleaseNotifyResource(*resource);
        }
    }
    return ret;
}

Result DeviceUrmaTransportManager::RemoteIo(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size, bool write)
{
    if (size == 0) {
        return BM_OK;
    }
    if (IsRankFaulted(rankId)) {
        BM_LOG_WARN("device_urma RemoteIo skip faulted rank, localRank: " << rankId_ << " peerRank: " << rankId);
        return BM_NOT_CONNECTED;
    }
    std::shared_lock<std::shared_mutex> guard(mutex_);
    BM_VALIDATE_RETURN(opened_ && !cleanupFailed_, "device_urma transport is not ready or cleanup is incomplete",
                       BM_ERROR);
    BM_VALIDATE_RETURN(!passive_, "device_urma passive provider cannot initiate transfers, rank=" << rankId_,
                       BM_NOT_SUPPORTED);
    const RemoteRegistration *remote = nullptr;
    auto ret = FindRemoteRegistrationLocked(rankId, rAddr, size, &remote);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma remote address is not prepared, rank: " << rankId << " addr: " << std::hex << rAddr);
        return ret;
    }
    uint64_t correctedLAddr = lAddr;
    ret = CorrectLocalRegAddressLocked(lAddr, size, correctedLAddr);
    if (ret != BM_OK) {
        return ret;
    }
    auto &state = remoteRanks_[rankId];
    if (state.channel == 0 || state.thread == 0) {
        BM_LOG_ERROR("RemoteIo no channel/thread, rankId: " << rankId << " channel: " << state.channel
                                                            << " thread: " << state.thread << std::hex << " rAddr: 0x"
                                                            << rAddr << std::dec << " size: " << size);
        return BM_NOT_CONNECTED;
    }
    CompletionContext *ctx = LookupOrCreateContextLocked();
    if (ctx == nullptr) {
        BM_LOG_ERROR("device_urma RemoteIo LookupOrCreateContextLocked failed");
        return BM_ERROR;
    }
    const auto translatedRemoteAddr = remote->view.addr + (rAddr - remote->addr);
    const bool isRead = !write;

    TP_TRACE_BEGIN(TP_HYBM_URMA_LAUNCH_TRANSFER);
    ret = StageAndLaunchTransfer(*ctx, state, isRead, {correctedLAddr}, {translatedRemoteAddr}, {size}, rankId);
    TP_TRACE_END(TP_HYBM_URMA_LAUNCH_TRANSFER, ret);
    return ret;
}

Result DeviceUrmaTransportManager::ReadRemote(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size)
{
    auto ret = ReadRemoteAsync(rankId, lAddr, rAddr, size);
    if (ret != BM_OK) {
        return ret;
    }
    return Synchronize(rankId);
}

Result DeviceUrmaTransportManager::WriteRemote(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size)
{
    auto ret = WriteRemoteAsync(rankId, lAddr, rAddr, size);
    if (ret != BM_OK) {
        return ret;
    }
    return Synchronize(rankId);
}

Result DeviceUrmaTransportManager::ReadRemoteAsync(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size)
{
    TP_TRACE_BEGIN(TP_HYBM_URMA_REMOTE_IO_READ);
    auto ret = RemoteIo(rankId, lAddr, rAddr, size, false);
    TP_TRACE_END(TP_HYBM_URMA_REMOTE_IO_READ, ret);
    return ret;
}

Result DeviceUrmaTransportManager::WriteRemoteAsync(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size)
{
    TP_TRACE_BEGIN(TP_HYBM_URMA_REMOTE_IO_WRITE);
    auto ret = RemoteIo(rankId, lAddr, rAddr, size, true);
    TP_TRACE_END(TP_HYBM_URMA_REMOTE_IO_WRITE, ret);
    return ret;
}

Result DeviceUrmaTransportManager::ValidateMultiRankBatchLocked(const hybm_batch_copy_params &params,
                                                                hybm_data_copy_direction direction,
                                                                const RankGroupMap &groupMap) const
{
    const auto directionValue = static_cast<int32_t>(direction);
    const bool validDirection = directionValue >= static_cast<int32_t>(HYBM_LOCAL_HOST_TO_GLOBAL_HOST) &&
                                directionValue < static_cast<int32_t>(HYBM_DATA_COPY_DIRECTION_AUTO);
    if (!validDirection || params.batchSize == 0 || params.sources == nullptr || params.destinations == nullptr ||
        params.dataSizes == nullptr) {
        BM_LOG_ERROR("device_urma invalid raw multi-rank batch, batchSize: " << params.batchSize
                                                                             << " direction: " << direction);
        return BM_INVALID_PARAM;
    }
    for (const auto &[p2pInfo, indices] : groupMap) {
        const bool containsLocal = p2pInfo.first == rankId_ || p2pInfo.second == rankId_;
        if (!containsLocal) {
            BM_LOG_ERROR("device_urma multi-rank group excludes local rank, localRank: "
                         << rankId_ << " srcRank: " << p2pInfo.first << " destRank: " << p2pInfo.second);
            return BM_INVALID_PARAM;
        }
        for (uint32_t index : indices) {
            if (index >= params.batchSize) {
                BM_LOG_ERROR("device_urma multi-rank index out of range, index: "
                             << index << " batchSize: " << params.batchSize << " srcRank: " << p2pInfo.first
                             << " destRank: " << p2pInfo.second);
                return BM_INVALID_PARAM;
            }
            if (params.sources[index] == nullptr || params.destinations[index] == nullptr) {
                BM_LOG_ERROR("device_urma multi-rank address is null, index: " << index << " srcRank: " << p2pInfo.first
                                                                               << " destRank: " << p2pInfo.second);
                return BM_INVALID_PARAM;
            }
        }
    }
    return BM_OK;
}

Result DeviceUrmaTransportManager::ResolveLocalAddressLocked(uint64_t addr, uint64_t size, uint64_t &correctedAddr,
                                                             bool &registered) const
{
    correctedAddr = addr;
    registered = false;
    auto pos = localRegistrations_.upper_bound(addr);
    if (pos == localRegistrations_.begin()) {
        return BM_OK;
    }
    --pos;
    const auto &registration = pos->second;
    if (!ContainsAddressRange(registration.mr.addr, registration.mr.size, addr, size)) {
        return BM_OK;
    }
    if (registration.unregistering) {
        BM_LOG_ERROR("device_urma batch registration awaits cleanup, addr=" << VaToStr(addr) << " size=" << size);
        return BM_ERROR;
    }
    registered = true;
    const bool isDram = (registration.mr.flags & (REG_MR_FLAG_DRAM | REG_MR_FLAG_ACL_DRAM)) != 0;
    if (isDram && registration.deviceVa != 0) {
        const uint64_t offset = addr - registration.mr.addr;
        if (registration.deviceVa > std::numeric_limits<uint64_t>::max() - offset) {
            BM_LOG_ERROR("device_urma local DVA overflow, localRank: "
                         << rankId_ << " deviceVa: " << VaToStr(registration.deviceVa) << " offset: " << offset);
            return BM_INVALID_PARAM;
        }
        correctedAddr = registration.deviceVa + offset;
    }
    if (size > std::numeric_limits<uint64_t>::max() - correctedAddr) {
        BM_LOG_ERROR("device_urma local address range overflow, localRank: "
                     << rankId_ << " localAddr: " << VaToStr(correctedAddr) << " size: " << size);
        return BM_INVALID_PARAM;
    }
    return BM_OK;
}

Result DeviceUrmaTransportManager::ResolveRemoteAddressLocked(uint32_t remoteRank, uint64_t remoteAddr, uint64_t size,
                                                              uint64_t &correctedAddr) const
{
    const RemoteRegistration *remote = nullptr;
    auto ret = FindRemoteRegistrationLocked(remoteRank, remoteAddr, size, &remote);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma remote address is not imported, remoteRank: "
                     << remoteRank << " remoteAddr: " << VaToStr(remoteAddr) << " size: " << size << " ret: " << ret);
        return ret;
    }
    const uint64_t offset = remoteAddr - remote->addr;
    if (remote->view.addr > std::numeric_limits<uint64_t>::max() - offset) {
        BM_LOG_ERROR("device_urma imported view address overflow, remoteRank: "
                     << remoteRank << " viewAddr: " << VaToStr(remote->view.addr) << " offset: " << offset);
        return BM_INVALID_PARAM;
    }
    correctedAddr = remote->view.addr + offset;
    if (size > std::numeric_limits<uint64_t>::max() - correctedAddr) {
        BM_LOG_ERROR("device_urma imported view range overflow, remoteRank: "
                     << remoteRank << " peerAddr: " << VaToStr(correctedAddr) << " size: " << size);
        return BM_INVALID_PARAM;
    }
    return BM_OK;
}

HcommBatchTransferDesc DeviceUrmaTransportManager::BuildTransferDesc(uint64_t localAddr, uint64_t remoteAddr,
                                                                     uint64_t size, bool isRead)
{
    HcommBatchTransferDesc desc{};
    auto *local = reinterpret_cast<void *>(localAddr);
    auto *peer = reinterpret_cast<void *>(remoteAddr);
    desc.transType = isRead ? HCOMM_TRANSFER_TYPE_READ : HCOMM_TRANSFER_TYPE_WRITE;
    if (isRead) {
        desc.transferInfo.read = {size, local, peer};
    } else {
        desc.transferInfo.write = {size, peer, local};
    }
    return desc;
}

Result DeviceUrmaTransportManager::PrepareMultiRankMarkersLocked(const std::vector<uint32_t> &rankIds,
                                                                 std::vector<HcommBatchTransferDesc> &markerDescs,
                                                                 std::vector<NotifyResource *> &notifyResources)
{
    //给ranks准备notify descs
    notifyResources.assign(rankIds.size(), nullptr);
    markerDescs.clear();
    markerDescs.reserve(rankIds.size());
    for (uint32_t rankId : rankIds) {
        const auto &state = remoteRanks_.at(rankId);
        if (state.remoteFlagAddr == 0 || state.remoteFlagSize == 0) {
            BM_LOG_ERROR("device_urma multi-rank remote flag is invalid, rankId: "
                         << rankId << " remoteFlagAddr: " << VaToStr(state.remoteFlagAddr)
                         << " remoteFlagSize: " << state.remoteFlagSize);
            return BM_NOT_CONNECTED;
        }
    }
    //每个rank申请一个notify
    for (size_t i = 0; i < rankIds.size(); ++i) {
        auto ret = AcquireNotifyResource(notifyResources[i]);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma multi-rank acquire notify failed, rankId: " << rankIds[i] << " ret: " << ret);
            for (auto *resource : notifyResources) {
                if (resource != nullptr) {
                    ReleaseNotifyResource(*resource);
                }
            }
            return ret;
        }
        const auto &state = remoteRanks_.at(rankIds[i]);
        //构造notify descs
        markerDescs.push_back(BuildTransferDesc(notifyResources[i]->notifyAddr, state.remoteFlagAddr,
                                                notifyResources[i]->notifyLen, true));
    }
    return BM_OK;
}

Result DeviceUrmaTransportManager::ResolveMultiRankIoLocked(const hybm_batch_copy_params &params,
                                                            hybm_data_copy_direction direction,
                                                            const std::pair<uint32_t, uint32_t> &p2pInfo,
                                                            uint32_t index,
                                                            std::vector<HcommBatchTransferDesc> &descriptors,
                                                            RankGroupMap &unregisteredGroups) const
{
    const bool isWrite = p2pInfo.first == rankId_;
    const uint32_t remoteRank = isWrite ? p2pInfo.second : p2pInfo.first;
    const uint64_t size = params.dataSizes[index];
    if (size == 0) {
        return BM_OK;
    }
    const uint64_t originalLocal =
        reinterpret_cast<uint64_t>(isWrite ? params.sources[index] : params.destinations[index]);
    const auto memType = isWrite ? HybmDirectionSrcMemType[direction] : HybmDirectionDestMemType[direction];
    const uint32_t outputType = memType == HYBM_MEM_TYPE_HOST ? HVM_HVA : HVM_DVA;
    const auto mask = HybmVaManager::dirMask[direction];
    constexpr auto globalMask = HybmVaManager::BIT_GLOBAL_HOST | HybmVaManager::BIT_GLOBAL_DEVICE;
    const auto localMask = isWrite ? mask : (mask >> 4);
    const auto remoteMask = isWrite ? (mask >> 4) : mask;
    const uint64_t remoteAddr =
        reinterpret_cast<uint64_t>(isWrite ? params.destinations[index] : params.sources[index]);
    const uint64_t transformed = (localMask & globalMask)
                                     ? HybmVaManager::GetInstance().TransformVa(originalLocal, HVM_GVA, outputType)
                                     : originalLocal;
    BM_ASSERT_LOG_AND_RETURN(transformed != HVM_INVALID_VA,
                             "Missing local GVA=" << VaToStr(originalLocal) << " index=" << index
                                                  << " direction=" << direction,
                             BM_GVA_NOT_FOUND);
    BM_ASSERT_LOG_AND_RETURN(
        !(remoteMask & globalMask) ||
            HybmVaManager::GetInstance().TransformVa(remoteAddr, HVM_GVA, HVM_HVA) != HVM_INVALID_VA,
        "Missing remote GVA=" << VaToStr(remoteAddr) << " remoteRank=" << remoteRank << " index=" << index,
        BM_GVA_NOT_FOUND);
    const uint64_t localAddr = transformed == 0 ? originalLocal : transformed;
    uint64_t correctedLocal = localAddr;
    bool registered = false;
    //先处理本地，地址范围+dva
    auto ret = ResolveLocalAddressLocked(localAddr, size, correctedLocal, registered);
    if (ret != BM_OK) {
        return ret;
    }
    if (!registered) {
        unregisteredGroups[p2pInfo].push_back(index);
        return BM_OK;
    }
    //处理远端，地址范围+范围
    uint64_t correctedRemote = 0;
    ret = ResolveRemoteAddressLocked(remoteRank, remoteAddr, size, correctedRemote);
    if (ret != BM_OK) {
        return ret;
    }
    //根据read/write构造descs
    descriptors.push_back(BuildTransferDesc(correctedLocal, correctedRemote, size, !isWrite));
    return BM_OK;
}

Result DeviceUrmaTransportManager::ResolveMultiRankGroupLocked(
    const hybm_batch_copy_params &params, hybm_data_copy_direction direction,
    const std::pair<uint32_t, uint32_t> &p2pInfo, const std::vector<uint32_t> &indices,
    RankTransferDescriptors &descriptors, std::vector<uint32_t> &localIndices, RankGroupMap &unregisteredGroups) const
{
    TP_TRACE_BEGIN(TP_HYBM_URMA_RESOLVE_MULTI_RANK_GROUP);
    if (p2pInfo.first == rankId_ && p2pInfo.second == rankId_) {
        localIndices.insert(localIndices.end(), indices.begin(), indices.end());
        TP_TRACE_END(TP_HYBM_URMA_RESOLVE_MULTI_RANK_GROUP, BM_OK);
        return BM_OK;
    }
    const auto remoteRank = p2pInfo.first == rankId_ ? p2pInfo.second : p2pInfo.first;
    auto &rankDescs = descriptors[remoteRank];
    rankDescs.reserve(rankDescs.size() + indices.size());
    for (uint32_t index : indices) {
        auto ret = ResolveMultiRankIoLocked(params, direction, p2pInfo, index, rankDescs, unregisteredGroups);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma failed to resolve multi-rank IO, ret: " << ret << " index: " << index
                                                                              << " srcRank: " << p2pInfo.first
                                                                              << " destRank: " << p2pInfo.second);
            TP_TRACE_END(TP_HYBM_URMA_RESOLVE_MULTI_RANK_GROUP, ret);
            return ret;
        }
    }
    if (rankDescs.empty()) {
        descriptors.erase(remoteRank);
    }
    TP_TRACE_END(TP_HYBM_URMA_RESOLVE_MULTI_RANK_GROUP, BM_OK);
    return BM_OK;
}

Result DeviceUrmaTransportManager::FlattenMultiRankDescriptorsLocked(
    RankTransferDescriptors &descriptors, std::vector<HcommBatchTransferDesc> &transferDescs,
    std::vector<uint32_t> &rankIds, std::vector<uint32_t> &rankStartIdx, std::vector<uint32_t> &rankListNum,
    std::vector<HcommThreadHandle> &threads, std::vector<HcommChannelHandle> &channels) const
{
    std::vector<uint32_t> sortedRanks;
    sortedRanks.reserve(descriptors.size());
    size_t totalCount = 0;
    for (const auto &[rankId, rankDescs] : descriptors) {
        if (rankDescs.size() > transferDescs.max_size() - totalCount) {
            BM_LOG_ERROR("device_urma raw multi-rank batch capacity exceeded, rankId: " << rankId);
            return BM_INVALID_PARAM;
        }
        totalCount += rankDescs.size();
        sortedRanks.push_back(rankId);
    }
    if (totalCount > UINT32_MAX) {
        BM_LOG_ERROR("device_urma raw multi-rank batch exceeds index limit, totalCount: " << totalCount);
        return BM_INVALID_PARAM;
    }
    if (descriptors.size() > 1U) {
        transferDescs.reserve(totalCount);
    }
    std::sort(sortedRanks.begin(), sortedRanks.end());
    for (uint32_t rankId : sortedRanks) {
        const auto stateIt = remoteRanks_.find(rankId);
        if (stateIt == remoteRanks_.end() || stateIt->second.thread == 0 || stateIt->second.channel == 0) {
            BM_LOG_ERROR("device_urma raw multi-rank channel not ready, rankId: " << rankId);
            return BM_NOT_CONNECTED;
        }
        auto &rankDescs = descriptors.at(rankId);
        rankIds.push_back(rankId);
        rankStartIdx.push_back(static_cast<uint32_t>(transferDescs.size()));
        rankListNum.push_back(static_cast<uint32_t>(rankDescs.size()));
        threads.push_back(stateIt->second.thread);
        channels.push_back(stateIt->second.channel);
        if (descriptors.size() == 1U) {
            transferDescs = std::move(rankDescs);
        } else {
            transferDescs.insert(transferDescs.end(), rankDescs.begin(), rankDescs.end());
        }
    }
    return BM_OK;
}

Result DeviceUrmaTransportManager::ResolveAndFlattenMultiRankBatchLocked(
    const hybm_batch_copy_params &params, hybm_data_copy_direction direction, const RankGroupMap &groupMap,
    std::vector<uint32_t> &localIndices, RankGroupMap &unregisteredGroups,
    std::vector<HcommBatchTransferDesc> &transferDescs, std::vector<uint32_t> &rankIds,
    std::vector<uint32_t> &rankStartIdx, std::vector<uint32_t> &rankListNum, std::vector<HcommThreadHandle> &threads,
    std::vector<HcommChannelHandle> &channels) const
{
    RankTransferDescriptors descriptors;
    TP_TRACE_BEGIN(TP_HYBM_URMA_RESOLVE_BATCH_IO);
    for (const auto &[p2pInfo, indices] : groupMap) {
        auto ret = ResolveMultiRankGroupLocked(params, direction, p2pInfo, indices, descriptors, localIndices,
                                               unregisteredGroups);
        if (ret != BM_OK) {
            TP_TRACE_END(TP_HYBM_URMA_RESOLVE_BATCH_IO, ret);
            return ret;
        }
    }
    TP_TRACE_END(TP_HYBM_URMA_RESOLVE_BATCH_IO, BM_OK);
    TP_TRACE_BEGIN(TP_HYBM_URMA_FLATTEN_MULTI_RANK_DESCRIPTORS);
    auto ret = FlattenMultiRankDescriptorsLocked(descriptors, transferDescs, rankIds, rankStartIdx, rankListNum,
                                                 threads, channels);
    TP_TRACE_END(TP_HYBM_URMA_FLATTEN_MULTI_RANK_DESCRIPTORS, ret);
    if (ret != BM_OK || transferDescs.size() <= HCOMM_BATCH_TRANSFER_MAX_DESC_NUM) {
        return ret;
    }
    BM_LOG_ERROR("device_urma multi-rank slice exceeds kernel limit, batchSize: "
                 << transferDescs.size() << " rankNum: " << rankIds.size()
                 << " limit: " << HCOMM_BATCH_TRANSFER_MAX_DESC_NUM);
    return BM_INVALID_PARAM;
}

Result DeviceUrmaTransportManager::StageAndLaunchMultiTransfer(
    CompletionContext &ctx, const std::vector<HcommBatchTransferDesc> &transferDescs, size_t transferOffset,
    size_t transferCount, const std::vector<uint32_t> &rankIds, const std::vector<uint32_t> &rankStartIdx,
    const std::vector<uint32_t> &rankListNum, const std::vector<HcommThreadHandle> &threads,
    const std::vector<HcommChannelHandle> &channels, const std::vector<HcommBatchTransferDesc> *markerDescs,
    std::vector<NotifyResource *> *notifyResources)
{
    if (markerDescs == nullptr || notifyResources == nullptr || markerDescs->size() != rankIds.size() ||
        notifyResources->size() != rankIds.size()) {
        BM_LOG_ERROR("device_urma StageAndLaunchMultiTransfer invalid notify arguments, rankNum: "
                     << rankIds.size() << " markerCount: " << (markerDescs == nullptr ? 0U : markerDescs->size())
                     << " notifyCount: " << (notifyResources == nullptr ? 0U : notifyResources->size()));
        return BM_INVALID_PARAM;
    }
    for (size_t i = 0; i < notifyResources->size(); ++i) {
        if ((*notifyResources)[i] == nullptr) {
            BM_LOG_ERROR("device_urma StageAndLaunchMultiTransfer null notify resource, rankId: " << rankIds[i]
                                                                                                  << " index: " << i);
            return BM_INVALID_PARAM;
        }
    }
    if (rankIds.size() > ctx.pendingTransfers.max_size() - ctx.pendingTransfers.size()) {
        BM_LOG_ERROR("device_urma StageAndLaunchMultiTransfer pending capacity exceeded, pendingCount: "
                     << ctx.pendingTransfers.size() << " rankNum: " << rankIds.size());
        return BM_INVALID_PARAM;
    }
    try {
        ctx.pendingTransfers.reserve(ctx.pendingTransfers.size() + rankIds.size());
    } catch (const std::bad_alloc &) {
        BM_LOG_ERROR("device_urma StageAndLaunchMultiTransfer reserve pending failed, pendingCount: "
                     << ctx.pendingTransfers.size() << " rankNum: " << rankIds.size());
        return BM_MALLOC_FAILED;
    }
    //准备传输的descs，包括marker
    if (standalone_ && ctx.launchUncertain) {
        BM_LOG_ERROR("device_urma prior kernel completion is unknown, cannot reuse launch buffers");
        return BM_ERROR;
    }
    TP_TRACE_BEGIN(TP_HYBM_URMA_STAGE_PREPARE_BUFFERS);
    auto ret = PrepareKernelLaunchBuffers(transferDescs, transferOffset, transferCount, rankIds, rankStartIdx,
                                          rankListNum, threads, channels, ctx.launchBuffers, markerDescs, ctx.stream);
    TP_TRACE_END(TP_HYBM_URMA_STAGE_PREPARE_BUFFERS, ret);
    if (ret != BM_OK) {
        return ret;
    }
    RecordUrmaIoMetrics(transferDescs, transferOffset, transferCount);

    std::vector<std::unique_lock<std::mutex>> rankLocks;
    rankLocks.reserve(rankIds.size());
    TP_TRACE_BEGIN(TP_HYBM_URMA_LOCK_RANKS);
    for (uint32_t rankId : rankIds) {
        rankLocks.emplace_back(remoteRanks_.at(rankId).rankMutex);
    }
    TP_TRACE_END(TP_HYBM_URMA_LOCK_RANKS, BM_OK);
    //一系列的launch
    TP_TRACE_BEGIN(TP_HYBM_URMA_STAGE_LAUNCH_BATCH);
    if (standalone_) {
        std::lock_guard<std::mutex> pendingGuard(pendingMutex_);
        for (auto rank : rankIds) {
            if (drainingRanks_.count(rank) != 0) {
                BM_LOG_ERROR("device_urma submit to draining rank=" << rank);
                return BM_NOT_CONNECTED;
            }
        }
        for (size_t i = 0; i < rankIds.size(); ++i) {
            ++pendingCounts_[rankIds[i]];
            ctx.pendingTransfers.push_back(PendingTransfer{rankIds[i], true, (*notifyResources)[i]->poolIndex});
            (*notifyResources)[i] = nullptr;
        }
    }
    bool mayHaveSubmitted = false;
    ret = LaunchDeviceKernelBatch(ctx.launchBuffers, transferCount, rankIds.size(), mayHaveSubmitted);
    TP_TRACE_END(TP_HYBM_URMA_STAGE_LAUNCH_BATCH, ret);
    if (ret != BM_OK) {
        (void)ctx.launchBuffers.hostBuffer.get_deleter().Synchronize();
        if (standalone_) {
            if (mayHaveSubmitted) {
                ctx.launchUncertain = true;
            } else {
                std::lock_guard<std::mutex> pendingGuard(pendingMutex_);
                const auto firstPending = ctx.pendingTransfers.size() - rankIds.size();
                for (size_t i = 0; i < rankIds.size(); ++i) {
                    --pendingCounts_.at(rankIds[i]);
                    (*notifyResources)[i] = notifyPoolSlots_[ctx.pendingTransfers[firstPending + i].notifyPoolIndex];
                }
                ctx.pendingTransfers.resize(firstPending);
            }
        }
        BM_LOG_ERROR("device_urma StageAndLaunchMultiTransfer kernel failed, transferCount: "
                     << transferCount << " rankNum: " << rankIds.size() << " ret: " << ret);
        return ret;
    }
    if (standalone_) {
        return BM_OK;
    }
    for (size_t i = 0; i < rankIds.size(); ++i) {
        const uint32_t notifyPoolIndex = (*notifyResources)[i]->poolIndex;
        //交给pendingtransfer管理
        (*notifyResources)[i] = nullptr;
        //给pendingTransfers加上notify id
        ctx.pendingTransfers.push_back(PendingTransfer{rankIds[i], true, notifyPoolIndex});
    }
    return BM_OK;
}

Result DeviceUrmaTransportManager::LaunchMultiRankBatchLocked(const std::vector<HcommBatchTransferDesc> &transferDescs,
                                                              const std::vector<uint32_t> &rankIds,
                                                              const std::vector<uint32_t> &rankStartIdx,
                                                              const std::vector<uint32_t> &rankListNum,
                                                              const std::vector<HcommThreadHandle> &threads,
                                                              const std::vector<HcommChannelHandle> &channels,
                                                              std::set<uint32_t> &batchRanks)
{
    for (uint32_t rankId : rankIds) {
        if (IsRankFaulted(rankId)) {
            BM_LOG_WARN("device_urma LaunchMultiRankBatchLocked skip faulted rank, localRank: "
                        << rankId_ << " peerRank: " << rankId);
            return BM_NOT_CONNECTED;
        }
    }
    CompletionContext *ctx = LookupOrCreateContextLocked();
    if (ctx == nullptr) {
        BM_LOG_ERROR("device_urma raw multi-rank context creation failed, rankNum: " << rankIds.size());
        return BM_ERROR;
    }
    std::set<uint32_t> currentBatchRanks;
    try {
        currentBatchRanks.insert(rankIds.begin(), rankIds.end());
    } catch (const std::bad_alloc &) {
        BM_LOG_ERROR("device_urma multi-rank slice rank allocation failed, rankNum: " << rankIds.size());
        return BM_MALLOC_FAILED;
    }
    std::vector<NotifyResource *> notifyResources;
    std::vector<HcommBatchTransferDesc> markerDescs;
    TP_TRACE_BEGIN(TP_HYBM_URMA_LAUNCH_TRANSFER);
    TP_TRACE_BEGIN(TP_HYBM_URMA_PREPARE_MULTI_RANK_MARKERS);
    auto ret = PrepareMultiRankMarkersLocked(rankIds, markerDescs, notifyResources);
    TP_TRACE_END(TP_HYBM_URMA_PREPARE_MULTI_RANK_MARKERS, ret);
    if (ret != BM_OK) {
        TP_TRACE_END(TP_HYBM_URMA_LAUNCH_TRANSFER, ret);
        return ret;
    }
    try {
        ret = StageAndLaunchMultiTransfer(*ctx, transferDescs, 0U, transferDescs.size(), rankIds, rankStartIdx,
                                          rankListNum, threads, channels, &markerDescs, &notifyResources);
    } catch (const std::bad_alloc &) {
        BM_LOG_ERROR("device_urma multi-rank slice launch allocation failed, batchSize: "
                     << transferDescs.size() << " rankNum: " << rankIds.size());
        ret = BM_MALLOC_FAILED;
    }
    TP_TRACE_END(TP_HYBM_URMA_LAUNCH_TRANSFER, ret);
    for (auto *resource : notifyResources) {
        if (resource != nullptr) {
            ReleaseNotifyResource(*resource);
        }
    }
    if (ret == BM_OK) {
        batchRanks.swap(currentBatchRanks);
    }
    return ret;
}

Result DeviceUrmaTransportManager::TransferRemoteBatchAsync(
    const hybm_batch_copy_params &params, hybm_data_copy_direction direction, const RankGroupMap &groupMap,
    std::vector<uint32_t> &localIndices, RankGroupMap &unregisteredGroups, std::set<uint32_t> &batchRanks)
{
    localIndices.clear();
    unregisteredGroups.clear();
    batchRanks.clear();
    std::shared_lock<std::shared_mutex> guard(mutex_);
    BM_VALIDATE_RETURN(opened_ && !cleanupFailed_, "device_urma transport is not ready or cleanup is incomplete",
                       BM_ERROR);
    BM_VALIDATE_RETURN(!passive_, "device_urma passive provider cannot initiate batches, rank=" << rankId_,
                       BM_NOT_SUPPORTED);
    TP_TRACE_BEGIN(TP_HYBM_URMA_VALIDATE_MULTI_RANK_BATCH);
    auto ret = ValidateMultiRankBatchLocked(params, direction, groupMap);
    TP_TRACE_END(TP_HYBM_URMA_VALIDATE_MULTI_RANK_BATCH, ret);
    if (ret != BM_OK) {
        return ret;
    }
    std::vector<HcommBatchTransferDesc> transferDescs;
    std::vector<uint32_t> rankIds, rankStartIdx, rankListNum;
    std::vector<HcommThreadHandle> threads;
    std::vector<HcommChannelHandle> channels;
    ret = ResolveAndFlattenMultiRankBatchLocked(params, direction, groupMap, localIndices, unregisteredGroups,
                                                transferDescs, rankIds, rankStartIdx, rankListNum, threads, channels);
    if (ret != BM_OK || transferDescs.empty()) {
        return ret;
    }
    return LaunchMultiRankBatchLocked(transferDescs, rankIds, rankStartIdx, rankListNum, threads, channels, batchRanks);
}

Result DeviceUrmaTransportManager::WriteRemoteBatchAsync(uint32_t rankId, const CopyDescriptor &descriptor)
{
    BM_LOG_ERROR("device_urma uses multirank batchcopy now, WriteRemoteBatchAsync is not supported, rankId: "
                 << rankId << " batchSize: " << descriptor.counts.size());
    return BM_NOT_SUPPORTED;
}

Result DeviceUrmaTransportManager::ReadRemoteBatchAsync(uint32_t rankId, const CopyDescriptor &descriptor)
{
    BM_LOG_ERROR("device_urma uses multirank batchcopy now, ReadRemoteBatchAsync is not supported, rankId: "
                 << rankId << " batchSize: " << descriptor.counts.size());
    return BM_NOT_SUPPORTED;
}

aclrtFuncHandle DeviceUrmaTransportManager::GetDeviceKernelFunc() const
{
    return deviceFuncHandles_.batchTransfer;
}

Result DeviceUrmaTransportManager::PinnedHostBufferDeleter::Synchronize()
{
    if (pendingStream == nullptr) {
        return BM_OK;
    }
    const auto ret = VendorApi::Api()->SynchronizeStream(pendingStream);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma synchronize pending launch-buffer copy failed, ret: " << ret);
        return ret;
    }
    pendingStream = nullptr;
    return BM_OK;
}

void DeviceUrmaTransportManager::PinnedHostBufferDeleter::operator()(uint8_t *buffer)
{
    if (Synchronize() != BM_OK) {
        // Retain memory if the runtime cannot establish completion of its DMA reader.
        return;
    }
    const auto ret = VendorApi::Api()->FreeHost(buffer);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma AclrtFreeHost launch buffer failed, ret: " << ret);
    }
}

Result DeviceUrmaTransportManager::ReleaseDeviceTransferBuffers(DeviceTransferBuffers &buffers)
{
    auto pendingRet = buffers.hostBuffer.get_deleter().Synchronize();
    if (pendingRet != BM_OK) {
        return pendingRet;
    }
    if (buffers.base == nullptr) {
        buffers = DeviceTransferBuffers{};
        return BM_OK;
    }

    auto ret = VendorApi::Api()->Free(buffers.base);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma ReleaseDeviceTransferBuffers AclrtFree failed, base: "
                     << VaToStr(buffers.base) << " capacity: " << buffers.capacity << " ret: " << ret);
        return ret;
    }
    buffers = DeviceTransferBuffers{};
    return BM_OK;
}

Result DeviceUrmaTransportManager::EnsureKernelLaunchBufferCapacity(DeviceTransferBuffers &buffers,
                                                                    size_t requiredBytes)
{
    auto pendingRet = buffers.hostBuffer.get_deleter().Synchronize();
    if (pendingRet != BM_OK) {
        return pendingRet;
    }
    if (requiredBytes <= buffers.capacity) {
        return BM_OK;
    }
    const size_t maxCapacity = std::numeric_limits<size_t>::max();
    const size_t doubledCapacity = buffers.capacity <= maxCapacity / 2U ? buffers.capacity * 2U : requiredBytes;
    const size_t newCapacity = std::max({HYBM_KERNEL_LAUNCH_BUFFER_MIN_SIZE, requiredBytes, doubledCapacity});
    void *newHostBase = nullptr;
    auto ret = VendorApi::Api()->MallocHost(&newHostBase, newCapacity);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma AclrtMallocHost launch buffer failed, bytes: " << newCapacity << " ret: " << ret);
        return ret;
    }
    // Keep the old pair intact if either allocation or device-buffer release fails.
    std::unique_ptr<uint8_t, PinnedHostBufferDeleter> newHostBuffer(static_cast<uint8_t *>(newHostBase));
    void *newBase = nullptr;
    ret = VendorApi::Api()->Malloc(&newBase, newCapacity, 0);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma EnsureKernelLaunchBufferCapacity AclrtMalloc failed, requiredBytes: "
                     << requiredBytes << " oldCapacity: " << buffers.capacity << " newCapacity: " << newCapacity
                     << " ret: " << ret);
        return ret;
    }
    if (buffers.base != nullptr) {
        ret = VendorApi::Api()->Free(buffers.base);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma EnsureKernelLaunchBufferCapacity AclrtFree old buffer failed, base: "
                         << VaToStr(buffers.base) << " oldCapacity: " << buffers.capacity << " ret: " << ret);
            auto cleanupRet = VendorApi::Api()->Free(newBase);
            if (cleanupRet != BM_OK) {
                BM_LOG_ERROR("device_urma EnsureKernelLaunchBufferCapacity cleanup new buffer failed, base: "
                             << VaToStr(newBase) << " newCapacity: " << newCapacity << " ret: " << cleanupRet);
            }
            return ret;
        }
    }
    buffers.base = newBase;
    buffers.hostBuffer = std::move(newHostBuffer);
    buffers.capacity = newCapacity;
    return BM_OK;
}

Result DeviceUrmaTransportManager::PrepareKernelLaunchBuffers(
    const std::vector<HcommBatchTransferDesc> &transferDescs, size_t transferOffset, size_t transferCount,
    const std::vector<uint32_t> &rankIds, const std::vector<uint32_t> &rankStartIdx,
    const std::vector<uint32_t> &rankListNum, const std::vector<HcommThreadHandle> &threads,
    const std::vector<HcommChannelHandle> &channels, DeviceTransferBuffers &outBuffers,
    const std::vector<HcommBatchTransferDesc> *markerDescs, void *copyStream)
{
    const bool invalidTransferRange =
        transferOffset > transferDescs.size() || transferCount > transferDescs.size() - transferOffset;
    const size_t batchSize = transferCount;
    const size_t rankNum = rankIds.size();
    if (invalidTransferRange || batchSize == 0 || batchSize > HCOMM_BATCH_TRANSFER_MAX_DESC_NUM || rankNum == 0 ||
        rankNum > UINT32_MAX || rankStartIdx.size() != rankNum || rankListNum.size() != rankNum ||
        threads.size() != rankNum || channels.size() != rankNum ||
        (markerDescs != nullptr && markerDescs->size() != rankNum)) {
        BM_LOG_ERROR("device_urma PrepareKernelLaunchBuffers invalid array size, batchSize: "
                     << batchSize << " transferOffset: " << transferOffset
                     << " transferDescCount: " << transferDescs.size() << " rankNum: " << rankNum
                     << " startCount: " << rankStartIdx.size() << " listCount: " << rankListNum.size()
                     << " threadCount: " << threads.size() << " channelCount: " << channels.size()
                     << " markerCount: " << (markerDescs == nullptr ? 0U : markerDescs->size()));
        return BM_INVALID_PARAM;
    }
    for (size_t i = 0; i < rankNum; ++i) {
        const size_t start = rankStartIdx[i];
        const size_t count = rankListNum[i];
        if (start > batchSize || count > batchSize - start) {
            BM_LOG_ERROR("device_urma PrepareKernelLaunchBuffers invalid rank range, rankId: "
                         << rankIds[i] << " start: " << start << " count: " << count << " batchSize: " << batchSize);
            return BM_INVALID_PARAM;
        }
    }

    const size_t descBytes = batchSize * sizeof(HcommBatchTransferDesc);
    const size_t threadBytes = rankNum * sizeof(HcommThreadHandle);
    const size_t channelBytes = rankNum * sizeof(HcommChannelHandle);
    const size_t rankBytes = rankNum * sizeof(uint32_t);
    const size_t markerBytes = markerDescs == nullptr ? 0U : rankNum * sizeof(HcommBatchTransferDesc);
    const size_t totalBytes = descBytes + markerBytes + threadBytes + channelBytes + rankBytes * 3U;
    TP_TRACE_BEGIN(TP_HYBM_URMA_ENSURE_LAUNCH_BUFFER_CAPACITY);
    auto ret = EnsureKernelLaunchBufferCapacity(outBuffers, totalBytes);
    TP_TRACE_END(TP_HYBM_URMA_ENSURE_LAUNCH_BUFFER_CAPACITY, ret);
    if (ret != BM_OK) {
        return ret;
    }

    // Descriptors already contain final HCOMM addresses and transfer types.
    auto *hostBase = outBuffers.hostBuffer.get();
    auto *deviceBase = static_cast<uint8_t *>(outBuffers.base);
    outBuffers.transferDescs = deviceBase;
    std::memcpy(hostBase, transferDescs.data() + transferOffset, descBytes);
    outBuffers.markerDescs = nullptr;

    // Rank-level section: handles and ranges.
    size_t offset = descBytes;
    auto append = [&](void *&deviceView, const void *data, size_t bytes) {
        deviceView = deviceBase + offset;
        std::memcpy(hostBase + offset, data, bytes);
        offset += bytes;
    };
    if (markerDescs != nullptr) {
        append(outBuffers.markerDescs, markerDescs->data(), markerBytes);
    }
    append(outBuffers.threadList, threads.data(), threadBytes);
    append(outBuffers.channelList, channels.data(), channelBytes);
    append(outBuffers.rankIdList, rankIds.data(), rankBytes);
    append(outBuffers.rankStartIdxList, rankStartIdx.data(), rankBytes);
    append(outBuffers.rankListNumList, rankListNum.data(), rankBytes);

    TP_TRACE_BEGIN(TP_HYBM_URMA_COPY_LAUNCH_BUFFER_H2D);
    if (copyStream == nullptr) {
        ret = VendorApi::Api()->Memcpy(outBuffers.base, outBuffers.capacity, hostBase, totalBytes,
                                       ACL_MEMCPY_HOST_TO_DEVICE);
    } else {
        ret = VendorApi::Api()->MemcpyAsync(outBuffers.base, outBuffers.capacity, hostBase, totalBytes,
                                            ACL_MEMCPY_HOST_TO_DEVICE, copyStream);
        if (ret == BM_OK) {
            outBuffers.hostBuffer.get_deleter().pendingStream = copyStream;
        }
    }
    TP_TRACE_END(TP_HYBM_URMA_COPY_LAUNCH_BUFFER_H2D, ret);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma PrepareKernelLaunchBuffers "
                     << (copyStream == nullptr ? "AclrtMemcpy" : "AclrtMemcpyAsync")
                     << " failed, totalBytes: " << totalBytes << " capacity: " << outBuffers.capacity
                     << " batchSize: " << batchSize << " rankNum: " << rankNum << " ret: " << ret);
    }
    return ret;
}

Result DeviceUrmaTransportManager::LaunchDeviceKernelBatch(DeviceTransferBuffers &buffers, size_t batchSize,
                                                           size_t rankNum, bool &mayHaveSubmitted)
{
    mayHaveSubmitted = false;
    HybmBatchTransferParam args{};
    args.rank_num = static_cast<uint32_t>(rankNum);
    args.rank_id_list = static_cast<uint32_t *>(buffers.rankIdList);
    args.rank_start_idx_list = static_cast<uint32_t *>(buffers.rankStartIdxList);
    args.rank_list_num_list = static_cast<uint32_t *>(buffers.rankListNumList);
    args.thread_list = static_cast<HcommThreadHandle *>(buffers.threadList);
    args.channel_list = static_cast<HcommChannelHandle *>(buffers.channelList);
    args.total_list_num = static_cast<uint32_t>(batchSize);
    args.transfer_descs = static_cast<HcommBatchTransferDesc *>(buffers.transferDescs);
    args.marker_descs = static_cast<HcommBatchTransferDesc *>(buffers.markerDescs);
    aclrtArgsHandle argsHandle = nullptr;
    auto funcHandle = GetDeviceKernelFunc();
    auto ret = VendorApi::Api()->KernelArgsInit(funcHandle, &argsHandle);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma LaunchDeviceKernelBatch AclrtKernelArgsInit failed, ret: " << ret);
        return ret;
    }
    aclrtParamHandle paramHandle = nullptr;
    ret = VendorApi::Api()->KernelArgsAppend(argsHandle, &args, sizeof(args), &paramHandle);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma LaunchDeviceKernelBatch AclrtKernelArgsAppend failed, ret: " << ret);
        return ret;
    }
    ret = VendorApi::Api()->KernelArgsFinalize(argsHandle);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma LaunchDeviceKernelBatch AclrtKernelArgsFinalize failed, ret: " << ret);
        return ret;
    }
    void *stream = buffers.hostBuffer.get_deleter().pendingStream;
    if (stream == nullptr) {
        stream = HybmStreamManager::GetThreadAclStream();
    }
    if (stream == nullptr) {
        BM_LOG_ERROR("device_urma LaunchDeviceKernelBatch GetThreadAclStream failed");
        return BM_DL_FUNCTION_FAILED;
    }

    aclrtLaunchKernelAttr attr{};
    attr.id = aclrtLaunchKernelAttrId::ACL_RT_LAUNCH_KERNEL_ATTR_TIMEOUT;
    attr.value.timeout = HYBM_NOTIFY_DEFAULT_WAIT_TIME_S;
    aclrtLaunchKernelCfg cfg{};
    cfg.attrs = &attr;
    cfg.numAttrs = 1;

    TP_TRACE_BEGIN(TP_HYBM_URMA_KERNEL_LAUNCH);
    mayHaveSubmitted = true;
    ret = VendorApi::Api()->LaunchKernelWithConfig(funcHandle, HYBM_DEVICE_KERNEL_BLOCK_DIM, stream, &cfg, argsHandle,
                                                   nullptr);
    TP_TRACE_END(TP_HYBM_URMA_KERNEL_LAUNCH, ret);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma LaunchDeviceKernelBatch AclrtLaunchKernelWithConfig failed, kernel: "
                     << HYBM_DEVICE_FUNC_TRANSFER << " ret: " << ret);
        return ret;
    }

    TP_TRACE_BEGIN(TP_HYBM_URMA_KERNEL_LAUNCH_SYNC_STREAM);
    ret = VendorApi::Api()->SynchronizeStream(stream);
    TP_TRACE_END(TP_HYBM_URMA_KERNEL_LAUNCH_SYNC_STREAM, ret);
    if (ret != BM_OK) {
        BM_LOG_ERROR("device_urma launch kernel AclrtSynchronizeStream failed, ret: " << ret);
        return ret;
    }
    buffers.hostBuffer.get_deleter().pendingStream = nullptr;
    return BM_OK;
}

Result DeviceUrmaTransportManager::Synchronize(uint32_t rankId)
{
    return SynchronizeRanks({rankId});
}

Result DeviceUrmaTransportManager::SynchronizePreSubmittedNotifiesLocked(CompletionContext &ctx,
                                                                         const std::set<uint32_t> &rankIds)
{
    std::vector<PendingTransfer *> targets;
    for (auto &pending : ctx.pendingTransfers) {
        // 数据kernel已经下发并且有notify
        if (rankIds.count(pending.rankId) != 0 && pending.inFlight && pending.notifyPoolIndex != UINT32_MAX) {
            targets.push_back(&pending);
        }
    }
    Result waitRet = BM_OK;
    //记录是否有waitnotify排入stream
    bool waitQueued = false;
    for (auto *pending : targets) {
        const uint32_t index = pending->notifyPoolIndex;
        const uint32_t poolSize = notifyPoolSize_.load(std::memory_order_acquire);
        if (notifyPoolSlots_ == nullptr || index >= poolSize || notifyPoolSlots_[index] == nullptr) {
            BM_LOG_ERROR("device_urma invalid pending notify, rankId: " << pending->rankId << " index: " << index
                                                                        << " poolSize: " << poolSize);
            for (auto *target : targets) {
                target->notifyPoolIndex = UINT32_MAX;
            }
            return BM_ERROR;
        }
        // 取回notify
        auto *resource = notifyPoolSlots_[index];
        TP_TRACE_BEGIN(TP_HYBM_URMA_WAIT_RESET_NOTIFY);
        auto ret = VendorApi::Api()->WaitAndResetNotify(resource->notify, ctx.stream, HYBM_DEVICE_KERNEL_TIMEOUT_S);
        TP_TRACE_END(TP_HYBM_URMA_WAIT_RESET_NOTIFY, ret);
        if (ret != BM_OK) {
            BM_LOG_ERROR("device_urma batch notify wait enqueue failed, rankId: "
                         << pending->rankId << " notifyId: " << resource->notifyId << " ret: " << ret);
            waitRet = waitRet == BM_OK ? ret : waitRet;
        } else {
            //至少一个入队
            waitQueued = true;
        }
    }
    Result syncRet = BM_OK;
    if (waitQueued) {
        TP_TRACE_BEGIN(TP_HYBM_URMA_SYNC_STREAM);
        syncRet = VendorApi::Api()->SynchronizeStream(ctx.stream);
        TP_TRACE_END(TP_HYBM_URMA_SYNC_STREAM, syncRet);
    }
    // stream 因 peer 故障被中止：归一化为可降级错误，避免上层把 107023 当致命错误处理
    if (syncRet == ACL_ERROR_RT_STREAM_ABORT) {
        BM_LOG_WARN("device_urma stream aborted on peer fault, treat as recoverable, localRank: "
                    << rankId_ << " rankNum: " << rankIds.size());
        syncRet = BM_TIMEOUT;
    }
    if (waitRet == ACL_ERROR_RT_STREAM_ABORT) {
        waitRet = BM_TIMEOUT;
    }
    if (waitRet != BM_OK || syncRet != BM_OK) {
        //入队失败or同步失败
        for (auto *pending : targets) {
            // notify做隔离，到closedevice释放
            if (!standalone_) {
                pending->notifyPoolIndex = UINT32_MAX;
            }
        }
        BM_LOG_ERROR("device_urma batch notify synchronize failed, rankNum: " << rankIds.size() << " waitRet: "
                                                                              << waitRet << " syncRet: " << syncRet);
        return waitRet != BM_OK ? waitRet : syncRet;
    }
    for (auto *pending : targets) {
        //同步成功则pending解除记录+notify归还
        auto *resource = notifyPoolSlots_[pending->notifyPoolIndex];
        pending->notifyPoolIndex = UINT32_MAX;
        ReleaseNotifyResource(*resource);
        if (standalone_) {
            std::lock_guard<std::mutex> pendingGuard(pendingMutex_);
            --pendingCounts_.at(pending->rankId);
        }
    }
    for (uint32_t rankId : rankIds) {
        std::vector<PendingTransfer> completed;
        TP_TRACE_BEGIN(TP_HYBM_URMA_EXTRACT_RANK_PENDING);
        ExtractRankPending(ctx.pendingTransfers, rankId, completed);
        TP_TRACE_END(TP_HYBM_URMA_EXTRACT_RANK_PENDING, BM_OK);
        TP_TRACE_BEGIN(TP_HYBM_URMA_RELEASE_PENDING_TRANSFERS);
        auto releaseRet = ReleasePendingTransfersLocked(completed);
        TP_TRACE_END(TP_HYBM_URMA_RELEASE_PENDING_TRANSFERS, releaseRet);
    }
    if (ctx.pendingTransfers.empty()) {
        ctx.launchUncertain = false;
    }
    return BM_OK;
}

Result DeviceUrmaTransportManager::SynchronizeRanks(const std::set<uint32_t> &rankIds)
{
    // 故障 rank 直接快速失败；在取锁前判定，避免与正在退出的阻塞线程抢 shared_lock
    for (uint32_t rankId : rankIds) {
        if (IsRankFaulted(rankId)) {
            BM_LOG_WARN("device_urma SynchronizeRanks skip faulted rank, localRank: " << rankId_
                                                                                      << " peerRank: " << rankId);
            return BM_NOT_CONNECTED;
        }
    }
    std::shared_lock<std::shared_mutex> guard(mutex_);
    BM_VALIDATE_RETURN(opened_, "device_urma transport manager is not opened", BM_ERROR);
    for (uint32_t rankId : rankIds) {
        if (remoteRanks_.find(rankId) == remoteRanks_.end()) {
            BM_LOG_ERROR("device_urma SynchronizeRanks rank not found: " << rankId);
            return BM_NOT_CONNECTED;
        }
    }
    auto &ctx = GetCompletionContext();
    if (!ctx.initialized) {
        return BM_OK;
    }
    for (uint32_t rankId : rankIds) {
        for (const auto &pending : ctx.pendingTransfers) {
            if (pending.rankId != rankId) {
                continue;
            }
            if (!pending.inFlight || pending.notifyPoolIndex == UINT32_MAX) {
                BM_LOG_ERROR("device_urma SynchronizeRanks invalid pending, rankId: "
                             << rankId << " inFlight: " << pending.inFlight
                             << " notifyPoolIndex: " << pending.notifyPoolIndex);
                return BM_ERROR;
            }
        }
    }
    TP_TRACE_BEGIN(TP_HYBM_URMA_SYNC_RANK_PENDING);
    auto ret = SynchronizePreSubmittedNotifiesLocked(ctx, rankIds);
    TP_TRACE_END(TP_HYBM_URMA_SYNC_RANK_PENDING, ret);
    return ret;
}

Result DeviceUrmaTransportManager::PrepareDeviceCopy(uint32_t rankId, uint64_t poolBase, uint64_t poolSize)
{
    std::unique_lock<std::shared_mutex> guard(mutex_);
    if (!opened_) {
        BM_LOG_ERROR("URMA device copy transport is not opened, rankId: " << rankId);
        return BM_NOT_INITIALIZED;
    }
    if (deviceCopy_ != nullptr) {
        const auto &ctx = deviceCopy_->hostContext;
        if (ctx.rankId == rankId && ctx.poolBase == poolBase && ctx.poolSize == poolSize) {
            return BM_OK;
        }
        BM_LOG_ERROR("URMA device copy is already bound to a different pool, rankId: " << rankId);
        return BM_INVALID_PARAM;
    }
    const auto rank = remoteRanks_.find(rankId);
    if (rank == remoteRanks_.end() || rank->second.thread == 0 || rank->second.channel == 0 ||
        rank->second.remoteFlagAddr == 0) {
        BM_LOG_ERROR("URMA device copy peer is not ready, rankId: " << rankId);
        return BM_NOT_CONNECTED;
    }
    const RemoteRegistration *region = nullptr;
    auto ret = FindRemoteRegistrationLocked(rankId, poolBase, poolSize, &region);
    if (ret != BM_OK) {
        BM_LOG_ERROR("URMA device copy pool is outside imported memory, rankId: " << rankId << " base: " << poolBase
                                                                                  << " size: " << poolSize);
        return ret;
    }
    if (region->view.addr == 0) {
        BM_LOG_ERROR("URMA device copy imported address is null, rankId: " << rankId);
        return BM_INVALID_PARAM;
    }
    ret = EnsureDeviceKernelLoadedLocked();
    if (ret != BM_OK) {
        return ret;
    }
    auto resources = std::make_unique<UrmaDeviceCopyResources>();
    auto rollback =
        make_scope_guard(resources.get(), [this](UrmaDeviceCopyResources *res) { ReleaseDeviceCopyResources(*res); });
    ret = VendorApi::Api()->BinaryGetFunction(deviceKernelHandle_, "HybmUrmaDeviceCopy", &resources->function);
    if (ret != BM_OK || resources->function == nullptr) {
        BM_LOG_ERROR("HybmUrmaDeviceCopy unavailable, reinstall the AICPU package, ret: " << ret);
        return ret != BM_OK ? ret : BM_DL_FUNCTION_FAILED;
    }

    auto &ctx = resources->hostContext;
    ctx.capacity = HCOMM_BATCH_TRANSFER_MAX_DESC_NUM;
    ctx.maxRecords = HYBM_DEVICE_COPY_MAX_RECORDS;
    ctx.rankId = rankId;
    ctx.thread = rank->second.thread;
    ctx.channel = rank->second.channel;
    ctx.poolBase = poolBase;
    ctx.poolSize = poolSize;
    ctx.importedBase = region->view.addr + (poolBase - region->addr);

    constexpr size_t alignment = 64;
    constexpr size_t contextBytes = (sizeof(ctx) + alignment - 1) & ~(alignment - 1);
    const size_t bytes = contextBytes + ctx.capacity * sizeof(HcommBatchTransferDesc);
    ret = VendorApi::Api()->Malloc(&resources->deviceAllocation, bytes, 0);
    if (ret != BM_OK || resources->deviceAllocation == nullptr) {
        BM_LOG_ERROR("allocate URMA device copy storage failed, bytes: " << bytes << " ret: " << ret);
        return ret != BM_OK ? ret : BM_MALLOC_FAILED;
    }
    auto *storage = static_cast<uint8_t *>(resources->deviceAllocation);
    resources->deviceContext = reinterpret_cast<HybmUrmaDeviceCopyContext *>(storage);
    ctx.descriptors = reinterpret_cast<HcommBatchTransferDesc *>(storage + contextBytes);
    ret = AcquireNotifyResource(resources->notify);
    if (ret != BM_OK) {
        BM_LOG_ERROR("allocate URMA device copy notify failed, rankId: " << rankId << " ret: " << ret);
        return ret;
    }
    if (rank->second.remoteFlagSize < resources->notify->notifyLen) {
        BM_LOG_ERROR("URMA device copy peer flag is smaller than notify, rankId: " << rankId);
        return BM_INVALID_PARAM;
    }
    ctx.marker = BuildTransferDesc(resources->notify->notifyAddr, rank->second.remoteFlagAddr,
                                   resources->notify->notifyLen, true);
    ret = VendorApi::Api()->Memcpy(resources->deviceContext, sizeof(ctx), &ctx, sizeof(ctx), ACL_MEMCPY_HOST_TO_DEVICE);
    if (ret != BM_OK) {
        BM_LOG_ERROR("initialize URMA device copy context failed, rankId: " << rankId << " ret: " << ret);
        return ret;
    }
    rollback.release();
    deviceCopy_ = std::move(resources);
    return BM_OK;
}

Result DeviceUrmaTransportManager::DeviceCopy(const hybm_device_copy_params &params)
{
    std::unique_lock<std::shared_mutex> guard(mutex_);
    if (!opened_ || deviceCopy_ == nullptr || deviceCopy_->submissionFailed ||
        deviceCopy_->hostContext.rankId != params.rankId) {
        BM_LOG_ERROR("URMA device copy resources unavailable, rankId: " << params.rankId
                                                                        << " stream: " << params.stream);
        return BM_NOT_INITIALIZED;
    }
    auto &resources = *deviceCopy_;
    HybmUrmaDeviceCopyArgs args{resources.deviceContext, params.srcPtrs, params.dstPtrs, params.lenPtrs,
                                params.sizePtr};
    auto ret = LaunchAicpuKernel(resources.function, params.stream, &args, sizeof(args));
    if (ret == BM_OK) {
        ret =
            VendorApi::Api()->WaitAndResetNotify(resources.notify->notify, params.stream, HYBM_DEVICE_KERNEL_TIMEOUT_S);
    }
    if (ret != BM_OK) {
        resources.submissionFailed = true;
        BM_LOG_ERROR("URMA device copy launch/wait failed, rankId: " << params.rankId << " ret: " << ret);
    }
    return ret;
}

void DeviceUrmaTransportManager::ReleaseDeviceCopyResources(UrmaDeviceCopyResources &resources)
{
    if (resources.deviceAllocation != nullptr) {
        const auto ret = VendorApi::Api()->Free(resources.deviceAllocation);
        if (ret != BM_OK) {
            BM_LOG_ERROR("free URMA device copy storage failed, ret: " << ret);
        }
    }
    if (resources.notify != nullptr) {
        ReleaseNotifyResource(*resources.notify);
    }
    resources = {};
}

void DeviceUrmaTransportManager::CleanupDeviceCopyResourcesLocked()
{
    if (deviceCopy_ != nullptr) {
        ReleaseDeviceCopyResources(*deviceCopy_);
        deviceCopy_.reset();
    }
}

Result DeviceUrmaTransportManager::PrepareGatherPeer(const hybm_device_gather_peer &input, UrmaGatherPeer &peer,
                                                     NotifyResource *&notify)
{
    const auto rank = remoteRanks_.find(input.rankId);
    const RemoteRegistration *region = nullptr;
    auto ret = FindRemoteRegistrationLocked(input.rankId, input.poolBase, input.poolSize, &region);
    if (ret != BM_OK || rank == remoteRanks_.end() || rank->second.channel == 0 || rank->second.thread == 0 ||
        rank->second.remoteFlagAddr == 0 || IsRankFaulted(input.rankId)) {
        BM_LOG_ERROR("gather contributor is not ready, rank: " << input.rankId << " ret: " << ret);
        return BM_NOT_CONNECTED;
    }
    if (region->view.addr == 0) {
        BM_LOG_ERROR("gather imported address is null, rank: " << input.rankId);
        return BM_INVALID_PARAM;
    }
    ret = AcquireNotifyResource(notify);
    if (ret != BM_OK) {
        BM_LOG_ERROR("gather notify allocation failed, rank: " << input.rankId << " ret: " << ret);
        return ret;
    }
    if (rank->second.remoteFlagSize < notify->notifyLen) {
        BM_LOG_ERROR("gather completion flag too small, rank: " << input.rankId);
        ReleaseNotifyResource(*notify);
        notify = nullptr;
        return BM_INVALID_PARAM;
    }
    peer = {input.rankId, region->view.addr + (input.poolBase - region->addr), rank->second.thread,
            rank->second.channel,
            BuildTransferDesc(notify->notifyAddr, rank->second.remoteFlagAddr, notify->notifyLen, true)};
    return BM_OK;
}

Result DeviceUrmaTransportManager::AllocateGatherStorage(const hybm_device_gather_layout &layout,
                                                         const std::vector<UrmaGatherPeer> &peers,
                                                         UrmaGatherResources &resources)
{
    size_t bytes = 0;
    auto reserve = [&bytes](size_t size) {
        constexpr size_t alignment = 64;
        const auto offset = bytes;
        bytes += (size + alignment - 1) & ~(alignment - 1);
        return offset;
    };
    const auto contextOffset = reserve(sizeof(HybmUrmaGatherContext));
    const auto basesOffset = reserve(peers.size() * sizeof(uint64_t));
    const auto ranksOffset = reserve(peers.size() * sizeof(uint32_t));
    const auto threadsOffset = reserve(peers.size() * sizeof(HcommThreadHandle));
    const auto channelsOffset = reserve(peers.size() * sizeof(HcommChannelHandle));
    const auto markersOffset = reserve(peers.size() * sizeof(HcommBatchTransferDesc));
    const auto countsOffset = reserve(peers.size() * sizeof(uint32_t));
    const auto startsOffset = reserve(peers.size() * sizeof(uint32_t));
    const auto cursorsOffset = reserve(peers.size() * sizeof(uint32_t));
    const auto descriptorsOffset = reserve(HCOMM_BATCH_TRANSFER_MAX_DESC_NUM * sizeof(HcommBatchTransferDesc));
    auto ret = VendorApi::Api()->Malloc(&resources.deviceAllocation, bytes, 0);
    if (ret != BM_OK || resources.deviceAllocation == nullptr) {
        BM_LOG_ERROR("gather workspace allocation failed, bytes: " << bytes << " ret: " << ret);
        return ret == BM_OK ? BM_MALLOC_FAILED : ret;
    }
    auto *base = static_cast<uint8_t *>(resources.deviceAllocation);
    resources.deviceContext = reinterpret_cast<HybmUrmaGatherContext *>(base + contextOffset);
    HybmUrmaGatherContext ctx{};
    ctx.entryBytes = layout.entryBytes;
    ctx.rowsPerPeer = layout.rowsPerPeer;
    ctx.importedBases = reinterpret_cast<uint64_t *>(base + basesOffset);
    ctx.peerBytes = countsOffset - basesOffset;
    ctx.cursors = reinterpret_cast<uint32_t *>(base + cursorsOffset);
    ctx.batch = {layout.peerCount,
                 reinterpret_cast<uint32_t *>(base + ranksOffset),
                 reinterpret_cast<uint32_t *>(base + startsOffset),
                 reinterpret_cast<uint32_t *>(base + countsOffset),
                 reinterpret_cast<HcommThreadHandle *>(base + threadsOffset),
                 reinterpret_cast<HcommChannelHandle *>(base + channelsOffset),
                 0,
                 reinterpret_cast<HcommBatchTransferDesc *>(base + descriptorsOffset),
                 reinterpret_cast<HcommBatchTransferDesc *>(base + markersOffset),
                 0U,
                 0U};
    std::vector<uint8_t> metadata(descriptorsOffset, 0);
    std::memcpy(metadata.data() + contextOffset, &ctx, sizeof(ctx));
    for (size_t i = 0; i < peers.size(); ++i) {
        const auto &peer = peers[i];
        std::memcpy(metadata.data() + basesOffset + i * sizeof(peer.importedBase), &peer.importedBase,
                    sizeof(peer.importedBase));
        std::memcpy(metadata.data() + ranksOffset + i * sizeof(peer.rankId), &peer.rankId, sizeof(peer.rankId));
        std::memcpy(metadata.data() + threadsOffset + i * sizeof(peer.thread), &peer.thread, sizeof(peer.thread));
        std::memcpy(metadata.data() + channelsOffset + i * sizeof(peer.channel), &peer.channel, sizeof(peer.channel));
        std::memcpy(metadata.data() + markersOffset + i * sizeof(peer.marker), &peer.marker, sizeof(peer.marker));
    }
    ret = VendorApi::Api()->Memcpy(resources.deviceAllocation, bytes, metadata.data(), metadata.size(),
                                   ACL_MEMCPY_HOST_TO_DEVICE);
    if (ret != BM_OK) {
        BM_LOG_ERROR("gather context upload failed, peers: " << layout.peerCount << " ret: " << ret);
    }
    return ret;
}

Result DeviceUrmaTransportManager::PrepareDeviceGather(const hybm_device_gather_layout &layout)
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (protocol_ != UrmaProtocol::UBC_CTP || standalone_ || passive_) {
        BM_LOG_ERROR("gather requires direct UBC_CTP transport, protocol=" << protocol_ << " standalone=" << standalone_
                                                                           << " passive=" << passive_);
        return BM_NOT_SUPPORTED;
    }
    if (!opened_ || cleanupFailed_ || gather_ != nullptr) {
        BM_LOG_ERROR("gather transport closed or already prepared, rank: " << rankId_);
        return BM_ERROR;
    }
    auto ret = EnsureDeviceKernelLoadedLocked();
    if (ret != BM_OK) {
        return ret;
    }
    auto resources = std::make_unique<UrmaGatherResources>();
    auto rollback =
        make_scope_guard(resources.get(), [this](UrmaGatherResources *res) { ReleaseGatherResources(*res); });
    ret = VendorApi::Api()->BinaryGetFunction(deviceKernelHandle_, "HybmUrmaEntryGather", &resources->function);
    if (ret != BM_OK || resources->function == nullptr) {
        BM_LOG_ERROR("HybmUrmaEntryGather unavailable, install matching AICPU package, ret: " << ret);
        return ret == BM_OK ? BM_DL_FUNCTION_FAILED : ret;
    }
    std::vector<UrmaGatherPeer> peers;
    peers.reserve(layout.peerCount);
    resources->notifies.reserve(layout.peerCount);
    resources->ranks.reserve(layout.peerCount);
    for (uint32_t i = 0; i < layout.peerCount; ++i) {
        UrmaGatherPeer peer{};
        NotifyResource *notify = nullptr;
        ret = PrepareGatherPeer(layout.peers[i], peer, notify);
        if (ret != BM_OK) {
            return ret;
        }
        resources->notifies.push_back(notify);
        resources->ranks.push_back(peer.rankId);
        peers.push_back(peer);
    }
    ret = AllocateGatherStorage(layout, peers, *resources);
    if (ret != BM_OK) {
        return ret;
    }
    rollback.release();
    gather_ = std::move(resources);
    return BM_OK;
}

Result DeviceUrmaTransportManager::DeviceGather(const hybm_device_gather_params &params)
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!opened_ || cleanupFailed_ || gather_ == nullptr || gather_->submissionFailed) {
        BM_LOG_ERROR("entry gather resources unavailable, rank: " << rankId_);
        return BM_NOT_INITIALIZED;
    }
    LocalRegistration buffer{};
    const auto ret = FindLocalRegistrationLocked(params.destination, 1, &buffer);
    if (ret != BM_OK) {
        BM_LOG_ERROR("gather destination is not registered, destination=" << params.destination << " ret=" << ret);
        return ret;
    }
    if ((buffer.mr.flags & REG_MR_FLAG_HBM) == 0) {
        BM_LOG_ERROR("gather destination requires registered HBM, destination: " << params.destination);
        return BM_INVALID_PARAM;
    }
    const auto destinationBytes = buffer.mr.size - (params.destination - buffer.mr.addr);
    auto &resources = *gather_;
    for (const auto rank : resources.ranks) {
        if (IsRankFaulted(rank)) {
            BM_LOG_ERROR("gather contributor has failed, rank: " << rank);
            return BM_NOT_CONNECTED;
        }
    }
    HybmUrmaGatherArgs args{resources.deviceContext, params.ids, params.count, params.destination, destinationBytes};
    auto submitRet = SubmitGather(resources, params.stream, &args, sizeof(args));
    if (submitRet != BM_OK) {
        resources.submissionFailed = true;
        BM_LOG_ERROR("gather launch failed, destination: " << params.destination << " ret: " << submitRet);
    }
    return submitRet;
}

Result DeviceUrmaTransportManager::SubmitGather(UrmaGatherResources &resources, void *stream, void *args,
                                                size_t argsSize)
{
    auto ret = LaunchAicpuKernel(resources.function, stream, args, argsSize);
    if (ret != BM_OK) {
        return ret;
    }
    for (auto *notify : resources.notifies) {
        ret = VendorApi::Api()->WaitAndResetNotify(notify->notify, stream, HYBM_DEVICE_KERNEL_TIMEOUT_S);
        if (ret != BM_OK) {
            BM_LOG_ERROR("URMA completion wait enqueue failed, rank: " << rankId_ << " stream: " << stream
                                                                       << " ret: " << ret);
            return ret;
        }
    }
    return BM_OK;
}

void DeviceUrmaTransportManager::ReleaseGatherResources(UrmaGatherResources &resources)
{
    if (resources.deviceAllocation != nullptr) {
        const auto ret = VendorApi::Api()->Free(resources.deviceAllocation);
        if (ret != BM_OK) {
            BM_LOG_ERROR("free URMA gather storage failed, ret: " << ret);
        }
    }
    for (auto *notify : resources.notifies) {
        if (notify != nullptr) {
            ReleaseNotifyResource(*notify);
        }
    }
    resources = {};
}

} // namespace device
} // namespace transport
} // namespace mf
} // namespace ock
