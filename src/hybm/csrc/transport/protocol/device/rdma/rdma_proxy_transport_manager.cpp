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

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "hybm_logger.h"
#include "hybm_def.h"
#include "hybm_types.h"
#include "hybm_va_manager.h"
#include "hybm_define.h"
#include "hybm_gva.h"
#include "hybm_stream_manager.h"
#include "hybm_ptracer.h"
#include "mf_env_define.h"
#include "mf_env_util.h"
#include "mf_scope_guard.h"
#include "provider_control_io.h"
#include "rdma_provider_device.h"
#include "rdma_provider_link.h"
#include "rdma_proxy_transport_manager.h"
#include "vendor/vendor_api.h"
#include "vendor/ascend/dl_hccp_api.h"

namespace ock {
namespace mf {
namespace transport {
namespace device {

std::atomic<uint64_t> RdmaProxyTransportManager::aicpuGeneration_{0};
thread_local HybmAclNotifyPtr RdmaProxyTransportManager::aicpuNotify_ = nullptr;
thread_local RdmaProxyTransportManager *RdmaProxyTransportManager::aicpuNotifyOwner_ = nullptr;
thread_local uint64_t RdmaProxyTransportManager::aicpuNotifyGeneration_ = 0;
thread_local uint64_t RdmaProxyTransportManager::aicpuBufferGeneration_ = 0;
thread_local RdmaProxyTransportManager::AicpuPending RdmaProxyTransportManager::aicpuPending_ = {};
thread_local RdmaProxyTransportManager::DoorbellStream RdmaProxyTransportManager::aicpuDoorbell_ = {};

namespace {

// 仅用于 doorbell 提交的 ACL 流（与 device RDMA AICPU 路径使用的流属性一致）。
constexpr uint32_t ACL_STREAM_DEVICE_USE_ONLY = 0x00000020U;
// doorbell 寄存器地址换算（与 DeviceRDMA AICPU 路径一致）
constexpr uint32_t DB_DIE_ID_MASK = 0x00FF0000U;
constexpr uint32_t DB_DIE_ID_SHIFT = 16U;
constexpr unsigned long RT_ASCEND910B1_ROCEE_BASE_ADDR = 0x2000000000UL;
constexpr unsigned long RT_ASCEND910B1_ROCEE_VF_DB_CFG0_REG = 0x230UL;
// AI QP 发送 CQ 深度未取到时的兜底值（与 rdma_provider_device 的 AI_SEND_CQ_DEPTH 一致）。
constexpr uint32_t AICPU_DEFAULT_SEND_CQ_DEPTH = 8192U;

// 线程内复用的 device 侧缓冲（段表 / 结果回读），避免每批 Malloc/Free。
class AicpuDeviceBuffer {
public:
    ~AicpuDeviceBuffer()
    {
        Release();
    }

    bool Ensure(size_t bytes)
    {
        if (bytes <= cap_) {
            return true;
        }
        Release();
        if (VendorApi::Api()->Malloc(&dev_, bytes, 0U) != BM_OK) {
            dev_ = nullptr;
            return false;
        }
        cap_ = bytes;
        return true;
    }

    void *Device() const
    {
        return dev_;
    }

    void Reset()
    {
        Release();
    }

private:
    void Release()
    {
        if (dev_ != nullptr) {
            VendorApi::Api()->Free(dev_);
            dev_ = nullptr;
        }
        cap_ = 0U;
    }

    void *dev_{nullptr};
    size_t cap_{0U};
};

int CreateProxyDoorbellStream(void *&stream, uint32_t &sqId, uint32_t &streamId)
{
    auto ret = VendorApi::Api()->CreateStreamWithConfig(&stream, 0, ACL_STREAM_DEVICE_USE_ONLY);
    if (ret != BM_OK) {
        BM_LOG_ERROR("proxy aicpu: create doorbell acl stream failed, ret=" << ret);
        return ret;
    }
    ret = VendorApi::Api()->RtStreamGetSqid(stream, &sqId);
    if (ret != BM_OK) {
        BM_LOG_ERROR("proxy aicpu: get doorbell sqid failed, ret=" << ret);
        VendorApi::Api()->DestroyStream(stream);
        stream = nullptr;
        return ret;
    }
    int32_t id = 0;
    ret = VendorApi::Api()->StreamGetId(stream, &id);
    if (ret != BM_OK) {
        BM_LOG_ERROR("proxy aicpu: get doorbell stream id failed, sqId=" << sqId << " ret=" << ret);
        VendorApi::Api()->DestroyStream(stream);
        stream = nullptr;
        return ret;
    }
    streamId = static_cast<uint32_t>(id);
    return BM_OK;
}

} // namespace

RdmaProxyTransportManager::~RdmaProxyTransportManager()
{
    if (CloseDevice() != BM_OK) {
        for (auto &item : links_) {
            if (item.second.fd >= 0) {
                close(item.second.fd);
            }
        }
    }
}

Result RdmaProxyTransportManager::OpenDevice(const TransportOptions &options)
{
    std::lock_guard<std::mutex> operationLock(operationMutex_);
    if (device_.context != nullptr) {
        BM_LOG_ERROR("proxy transport device is already open, deviceId=" << deviceId_);
        return BM_ERROR;
    }
    rankId_ = options.rankId;
    deviceId_ = options.deviceId;
    if (!device_.Open(deviceId_, options.rankCount)) {
        return BM_ERROR;
    }
    nic_.clear();
    useAicpu_ = MfEnvUtil::GetOptionalUintOrDefault(env::MF_HYBM_RDMA_USE_AICPU, 1U) != 0U;
    if (useAicpu_ && !InitAicpu()) {
        BM_LOG_WARN("proxy AICPU init failed, fallback to host submit, deviceId=" << deviceId_);
        CloseAicpu();
        useAicpu_ = false;
        TP_TRACE_RECORD(TP_HYBM_PROXY_AICPU_FALLBACK, 0, 0);
    }
    return BM_OK;
}

Result RdmaProxyTransportManager::CloseDevice()
{
    std::lock_guard<std::mutex> operationLock(operationMutex_);
    std::unique_lock<std::shared_mutex> gate(ioGate_);
    std::lock_guard<std::mutex> lock(mutex_);
    if (closeFailed_) {
        return BM_ERROR;
    }
    preparedProviders_.clear();
    for (auto it = links_.begin(); it != links_.end();) {
        auto &item = *it;
        if (!device_.TryDestroyQp(item.second.qpHandle)) {
            closeFailed_ = true;
            device_.cleanupBlocked_ = true;
            // closeFailed_ 置位后不再重入 CloseDevice，AICPU 资源必须在这里释放，否则泄漏到进程退出。
            CloseAicpu();
            return BM_ERROR;
        }
        if (item.second.fd >= 0) {
            close(item.second.fd);
        }
        it = links_.erase(it);
    }
    Result result = BM_OK;
    for (auto it = registers_.begin(); it != registers_.end();) {
        if (ReleaseRegister(*it) == BM_OK) {
            it = registers_.erase(it);
        } else {
            result = BM_ERROR;
            ++it;
        }
    }
    if (result != BM_OK) {
        closeFailed_ = true;
        // 同上：MR 释放失败后不会重入，AICPU 资源在此释放。
        CloseAicpu();
        return result;
    }
    CloseAicpu();
    device_.Close();
    closeFailed_ = device_.context != nullptr;
    return closeFailed_ ? BM_ERROR : BM_OK;
}

Result RdmaProxyTransportManager::RegisterMemoryRegion(const TransportMemoryRegion &mr)
{
    std::lock_guard<std::mutex> operationLock(operationMutex_);
    const bool isHbm = (mr.flags & REG_MR_FLAG_HBM) != 0U;
    const bool isDram = (mr.flags & (REG_MR_FLAG_DRAM | REG_MR_FLAG_ACL_DRAM)) != 0U;
    const auto mappedAddr =
        isDram ? HybmVaManager::GetInstance().TransformVa(mr.addr, HVM_HVA, HVM_DVA) : HVM_INVALID_VA;
    const bool hasRegisteredMapping = mappedAddr != 0U && mappedAddr != HVM_INVALID_VA;
    // The segment or ACL owns an existing host/device mapping; this transport owns only the MR.
    const bool borrowedMapping = (mr.flags & REG_MR_FLAG_ACL_DRAM) != 0U || hasRegisteredMapping;
    uint64_t deviceAddr = mr.addr;
    if (borrowedMapping) {
        deviceAddr = mappedAddr;
        if (deviceAddr == 0U || deviceAddr == HVM_INVALID_VA) {
            BM_LOG_ERROR("ACL DRAM has no registered device mapping, addr:" << mr.addr << " size:" << mr.size);
            return BM_INVALID_PARAM;
        }
    }
    HccpMrInfo info{};
    void *mrHandle = nullptr;
    const bool ownsHostMapping = !isHbm && !borrowedMapping;
    if (!device_.RegisterMr(reinterpret_cast<void *>(deviceAddr), mr.size, !ownsHostMapping, info, mrHandle)) {
        return BM_ERROR;
    }
    RegisterEntry entry{};
    entry.hostAddr = mr.addr;
    entry.size = mr.size;
    entry.dva = reinterpret_cast<uint64_t>(info.addr);
    entry.lkey = info.lkey;
    entry.rkey = info.rkey;
    entry.mrHandle = mrHandle;
    entry.ownsHostMapping = ownsHostMapping;
    std::lock_guard<std::mutex> lock(mutex_);
    registers_.push_back(entry);
    return BM_OK;
}

Result RdmaProxyTransportManager::ReleaseRegister(RegisterEntry &entry)
{
    entry.active = false;
    return ReleaseRegisteredMr(device_, entry.mrHandle, reinterpret_cast<void *>(entry.hostAddr),
                               !entry.ownsHostMapping)
               ? BM_OK
               : BM_ERROR;
}

Result RdmaProxyTransportManager::UnregisterMemoryRegion(uint64_t addr)
{
    std::lock_guard<std::mutex> operationLock(operationMutex_);
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = registers_.begin(); it != registers_.end(); ++it) {
        if (it->hostAddr == addr) {
            if (ReleaseRegister(*it) != BM_OK) {
                return BM_ERROR;
            }
            registers_.erase(it);
            break;
        }
    }
    return BM_OK;
}

bool RdmaProxyTransportManager::QueryHasRegistered(uint64_t addr, uint64_t size)
{
    RegisterEntry entry{};
    return FindRegister(addr, entry) && size <= entry.size && addr - entry.hostAddr <= entry.size - size;
}

bool RdmaProxyTransportManager::QueryRegisteredRange(uint64_t addr, uint64_t size, uint64_t &mrBegin, uint64_t &mrEnd)
{
    RegisterEntry entry{};
    if (!FindRegister(addr, entry) || size > entry.size || addr - entry.hostAddr > entry.size - size) {
        return false;
    }
    mrBegin = entry.hostAddr;
    mrEnd = entry.hostAddr + entry.size;
    return true;
}

Result RdmaProxyTransportManager::QueryMemoryKey(uint64_t addr, TransportMemoryKey &key)
{
    RegisterEntry entry{};
    if (!FindRegister(addr, entry)) {
        BM_LOG_ERROR("provider registered memory key not found, deviceId=" << deviceId_ << " addr=" << addr);
        return BM_ERROR;
    }
    key.keys = {entry.lkey, entry.rkey};
    return BM_OK;
}

void RdmaProxyTransportManager::UpdateMemoryKey(TransportMemoryKey &key, void *addr)
{
    (void)key;
    (void)addr;
}

std::vector<uint32_t> RdmaProxyTransportManager::GetConnectedProtocols(uint32_t rankId) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = links_.find(rankId);
    if (preparedProviders_.count(rankId) == 0 || it == links_.end() || it->second.totalSize == 0 ||
        it->second.qpHandle == nullptr) {
        return {};
    }
    if (!RdmaProviderLinkReady(device_, it->second.qpHandle, it->second.fd)) {
        return {};
    }
    return {HYBM_DOP_TYPE_DEVICE_RDMA};
}

Result RdmaProxyTransportManager::Prepare(const HybmTransPrepareOptions &options)
{
    std::lock_guard<std::mutex> operationLock(operationMutex_);
    std::lock_guard<std::mutex> lock(mutex_);
    if (device_.context == nullptr) {
        BM_LOG_ERROR("proxy transport prepare requires an open device, deviceId=" << deviceId_);
        return BM_NOT_INITIALIZED;
    }
    for (const auto &item : options.options) {
        if (!item.second.isProvider) {
            continue;
        }
        auto info = item.second;
        if (info.providerControlUrl.empty()) {
            info.providerControlUrl = info.nic;
        }
        std::string ip;
        uint16_t port = 0;
        if (!provider_control::ParseUrl(info.providerControlUrl, ip, port)) {
            BM_LOG_ERROR("RDMA proxy invalid provider URL, providerRank=" << item.first
                                                                          << " url=" << info.providerControlUrl);
            return BM_INVALID_PARAM;
        }
        auto link = links_.find(item.first);
        if (link != links_.end() && (link->second.controlUrl != info.providerControlUrl ||
                                     link->second.requestedGvaBase != info.providerGvaBase)) {
            link->second.totalSize = 0;
        }
        preparedProviders_[item.first] = std::move(info);
    }
    return BM_OK;
}

Result RdmaProxyTransportManager::ConnectRank(uint32_t rankId)
{
    TP_TRACE_BEGIN(TP_HYBM_PROXY_CONNECT);
    std::lock_guard<std::mutex> operationLock(operationMutex_);
    TransportRankPrepareInfo info;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto peer = preparedProviders_.find(rankId);
        if (peer == preparedProviders_.end()) {
            BM_LOG_ERROR("RDMA proxy rank is not prepared, providerRank=" << rankId);
            TP_TRACE_END(TP_HYBM_PROXY_CONNECT, 1);
            return BM_NOT_INITIALIZED;
        }
        info = peer->second;
    }
    const auto ret = ConnectProvider(rankId, info);
    if (ret != BM_OK) {
        TP_TRACE_END(TP_HYBM_PROXY_CONNECT, 1);
        return ret;
    }
    if (GetConnectedProtocols(rankId).empty()) {
        BM_LOG_ERROR("RDMA proxy link is not ready, providerRank=" << rankId);
        TP_TRACE_END(TP_HYBM_PROXY_CONNECT, 1);
        return BM_NOT_INITIALIZED;
    }
    TP_TRACE_END(TP_HYBM_PROXY_CONNECT, 0);
    return BM_OK;
}

Result RdmaProxyTransportManager::ConnectProvider(uint32_t rankId, const TransportRankPrepareInfo &info)
{
    std::unique_lock<std::shared_mutex> gate(ioGate_);
    const auto &url = info.providerControlUrl;
    std::unique_lock<std::mutex> linkLock(mutex_);
    auto existing = links_.find(rankId);
    if (existing != links_.end()) {
        auto &link = existing->second;
        const bool hasMatchingRegion =
            link.totalSize != 0 && link.controlUrl == url && link.requestedGvaBase == info.providerGvaBase;
        if (hasMatchingRegion && RdmaProviderLinkReady(device_, link.qpHandle, link.fd)) {
            return BM_OK;
        }
        if (!device_.TryDestroyQp(link.qpHandle)) {
            return BM_ERROR;
        }
        close(link.fd);
        links_.erase(existing);
    }
    linkLock.unlock();
    const auto deadline = std::chrono::steady_clock::now() + HANDSHAKE_TIMEOUT;
    std::string ip;
    uint16_t port = 0;
    if (!provider_control::ParseUrl(url, ip, port)) {
        BM_LOG_ERROR("RDMA proxy invalid provider URL, providerRank=" << rankId << " url=" << url);
        return BM_INVALID_PARAM;
    }
    int fd = provider_control::ConnectToHost(ip, port, deadline);
    if (fd < 0) {
        BM_LOG_ERROR("RDMA proxy connection failed, stage=TCP connect providerRank=" << rankId << " url=" << url
                                                                                     << " ret=" << BM_ERROR);
        return BM_ERROR;
    }
    auto socketGuard = make_scope_guard(fd, [](int value) { close(value); });
    RdmaProviderLinkHello hello{};
    hello.magic = RDMA_PROVIDER_LINK_MAGIC;
    hello.version = RDMA_PROVIDER_LINK_VERSION;
    hello.proxyRank = rankId_;
    hello.proxyPhyId = device_.phyId;
    hello.proxyDeviceId = deviceId_;
    hello.reserved = device_.UsesNotifyCompletion() ? RDMA_PROVIDER_LINK_NOTIFY_COMPLETION : 0;
    if (!SendStruct(fd, hello, deadline)) {
        BM_LOG_ERROR("RDMA proxy HELLO send failed, providerRank=" << rankId << " errno=" << errno);
        return BM_ERROR;
    }
    RdmaProviderLinkHelloAck ack{};
    if (!RecvStruct(fd, ack, deadline) || ack.magic != RDMA_PROVIDER_LINK_MAGIC ||
        ack.version != RDMA_PROVIDER_LINK_VERSION || ack.status != 0 || ack.providerRank != rankId) {
        BM_LOG_ERROR("RDMA proxy connection failed, stage=handshake providerRank=" << rankId << " url=" << url
                                                                                   << " ret=" << BM_ERROR);
        return BM_ERROR;
    }
    void *qpHandle = nullptr;
    TypicalQp localQp{};
    HccpAiQpInfo aiInfo{};
    const bool qpOk = useAicpu_ ? device_.CreateAiQp(qpHandle, localQp, aiInfo) : device_.CreateQp(qpHandle, localQp);
    if (!qpOk) {
        return BM_ERROR;
    }
    auto qpGuard = make_scope_guard(qpHandle, [this](void *value) { device_.DestroyQp(value); });
    if (useAicpu_ &&
        (aiInfo.aiQpAddr == 0 || aiInfo.data_plane_info.sq.db_reg == 0 || aiInfo.data_plane_info.sq.depth == 0)) {
        BM_LOG_ERROR("RDMA proxy AI QP info invalid, providerRank=" << rankId << " aiQpAddr=" << aiInfo.aiQpAddr
                                                                    << " dbReg=" << aiInfo.data_plane_info.sq.db_reg
                                                                    << " depth=" << aiInfo.data_plane_info.sq.depth);
        return BM_ERROR;
    }
    auto localInfo = ToLinkQp(localQp, RDMA_PROVIDER_LINK_MAGIC);
    if (!SendStruct(fd, localInfo, deadline)) {
        BM_LOG_ERROR("RDMA proxy QP send failed, providerRank=" << rankId << " errno=" << errno);
        return BM_ERROR;
    }
    RdmaProviderLinkQpInfo remoteInfo{};
    if (!RecvStruct(fd, remoteInfo, deadline) || remoteInfo.magic != RDMA_PROVIDER_LINK_MAGIC) {
        BM_LOG_ERROR("RDMA proxy QP reply invalid or incomplete, providerRank=" << rankId << " errno=" << errno);
        return BM_ERROR;
    }
    TypicalQp remoteQp{};
    FromLinkQp(remoteInfo, remoteQp);
    if (!device_.ModifyQp(qpHandle, localQp, remoteQp)) {
        return BM_ERROR;
    }
    RdmaProviderLinkMrInfo mr{};
    if (!RecvStruct(fd, mr, deadline) || mr.magic != RDMA_PROVIDER_LINK_MAGIC || mr.status != 0) {
        BM_LOG_ERROR("RDMA proxy MR reply invalid or incomplete, providerRank=" << rankId << " peerStatus=" << mr.status
                                                                                << " errno=" << errno);
        return BM_ERROR;
    }
    if (device_.UsesNotifyCompletion() && (mr.notifySourceAddr == 0 || mr.notifySourceRkey == 0)) {
        BM_LOG_ERROR("RDMA proxy MR reply has no completion notification source, providerRank=" << rankId);
        return BM_INVALID_PARAM;
    }
    const uint64_t localGvaBase = info.providerGvaBase != 0 ? info.providerGvaBase : mr.providerGvaBase;
    const auto lastBase = std::numeric_limits<uint64_t>::max() - mr.totalSize;
    const bool matchesAck = mr.totalSize != 0 && mr.totalSize == ack.totalSize &&
                            mr.providerGvaBase == ack.providerGvaBase && mr.selectedPhyId == ack.selectedPhyId;
    const bool validAddressRanges =
        matchesAck && mr.npuAddrBase <= lastBase && mr.providerGvaBase <= lastBase && localGvaBase <= lastBase;
    if (!validAddressRanges) {
        BM_LOG_ERROR("RDMA proxy MR range invalid or inconsistent with HELLO, providerRank=" << rankId);
        return BM_INVALID_PARAM;
    }
    RdmaProviderLinkDone done{};
    done.magic = RDMA_PROVIDER_LINK_MAGIC;
    done.status = 0;
    if (!SendStruct(fd, done, deadline)) {
        BM_LOG_ERROR("RDMA proxy completion acknowledgement failed, providerRank=" << rankId << " errno=" << errno);
        return BM_ERROR;
    }

    DirectLink link{};
    link.fd = fd;
    link.qpHandle = qpHandle;
    link.npuAddrBase = mr.npuAddrBase;
    // Incoming addresses use the proxy segment's GVA space, not the provider process's space.
    link.providerGvaBase = localGvaBase;
    link.controlUrl = url;
    link.requestedGvaBase = info.providerGvaBase;
    link.totalSize = mr.totalSize;
    link.rkey = mr.rkey;
    link.notifySourceAddr = mr.notifySourceAddr;
    link.notifySourceRkey = mr.notifySourceRkey;
    link.aiQpAddr = aiInfo.aiQpAddr;
    link.doorbellAddr = aiInfo.data_plane_info.sq.db_reg;
    link.dbIndex = aiInfo.dbIndex;
    link.sqDepth = aiInfo.data_plane_info.sq.depth;
    link.sendCqDepth = device_.GetAiSendCqDepth();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        links_[rankId] = link;
    }
    qpGuard.release();
    socketGuard.release();
    BM_LOG_INFO("RDMA proxy link established, providerRank=" << rankId << " proxyRank=" << hello.proxyRank
                                                             << " selectedPhy=" << mr.selectedPhyId
                                                             << " npuAddr=" << mr.npuAddrBase << " rkey=" << mr.rkey);
    return BM_OK;
}

Result RdmaProxyTransportManager::RemoveRanks(const std::vector<uint32_t> &removedRanks)
{
    std::lock_guard<std::mutex> operationLock(operationMutex_);
    std::unique_lock<std::shared_mutex> gate(ioGate_);
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto rank : removedRanks) {
        preparedProviders_.erase(rank);
        auto it = links_.find(rank);
        if (it != links_.end()) {
            it->second.totalSize = 0;
            if (!device_.TryDestroyQp(it->second.qpHandle)) {
                return BM_ERROR;
            }
            if (it->second.fd >= 0) {
                close(it->second.fd);
            }
            links_.erase(it);
        }
    }
    return BM_OK;
}

Result RdmaProxyTransportManager::UpdateRankOptions(const HybmTransPrepareOptions &options)
{
    return Prepare(options);
}

const std::string &RdmaProxyTransportManager::GetNic() const
{
    return nic_;
}

const TransportPrivateData RdmaProxyTransportManager::GetPrivateData() const
{
    return TransportPrivateData{};
}

bool RdmaProxyTransportManager::FindRegister(uint64_t addr, RegisterEntry &entry)
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &item : registers_) {
        if (item.active && addr >= item.hostAddr && addr - item.hostAddr < item.size) {
            entry = item;
            return true;
        }
    }
    return false;
}

Result RdmaProxyTransportManager::WriteRemote(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size)
{
    return RemoteIO(rankId, lAddr, rAddr, size, true, true);
}

Result RdmaProxyTransportManager::ReadRemote(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size)
{
    return RemoteIO(rankId, lAddr, rAddr, size, false, true);
}

std::shared_ptr<std::mutex> RdmaProxyTransportManager::LinkMutexFor(uint32_t rankId)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto &slot = linkMutexes_[rankId];
    if (slot == nullptr) {
        slot = std::make_shared<std::mutex>();
    }
    return slot;
}

void RdmaProxyTransportManager::InvalidateLinkLocked(uint32_t rankId)
{
    auto it = links_.find(rankId);
    if (it == links_.end()) {
        return;
    }
    TP_TRACE_RECORD(TP_HYBM_PROXY_LINK_INVALIDATE, 0, 0);
    // 走失败即弃用该链路：后续请求会重新握手，避免在半死连接上继续提交。
    if (!device_.TryDestroyQp(it->second.qpHandle)) {
        it->second.totalSize = 0;
        return;
    }
    if (it->second.fd >= 0) {
        close(it->second.fd);
    }
    links_.erase(it);
}

bool RdmaProxyTransportManager::InitAicpu()
{
    const auto userId = static_cast<int32_t>(device_.userId);
    if (VendorApi::Api()->SetDevice(userId) != BM_OK || device_.rdmaHandle == nullptr) {
        BM_LOG_ERROR("proxy aicpu: device not ready, deviceId=" << deviceId_);
        return false;
    }
    if (VendorApi::LoadLibrary() != BM_OK) {
        BM_LOG_ERROR("proxy aicpu: load rt api failed, deviceId=" << deviceId_);
        return false;
    }
    DeviceKernelNames names{};
    names.funcPostSend = "HybmRdmaAicpuPostSend";
    if (LoadDeviceKernelAndGetHandles(names, aicpuBin_, aicpuPostSend_) != BM_OK) {
        BM_LOG_ERROR("proxy aicpu: load rdma aicpu kernel failed, deviceId=" << deviceId_);
        return false;
    }
    deviceChipInfo_ = std::make_shared<DeviceChipInfo>(device_.userId);
    const auto chipRet = deviceChipInfo_->Init();
    if (chipRet != BM_OK) {
        BM_LOG_ERROR("proxy aicpu: device chip info init failed, deviceId=" << deviceId_ << " ret=" << chipRet);
        deviceChipInfo_ = nullptr;
        return false;
    }

    uint64_t notifyVa = 0;
    uint64_t notifySize = 0;
    if (DlHccpApi::RaGetNotifyBaseAddr(device_.rdmaHandle, &notifyVa, &notifySize) != 0) {
        BM_LOG_ERROR("proxy aicpu: RaGetNotifyBaseAddr failed, deviceId=" << deviceId_);
        return false;
    }
    if (notifyVa == 0 || notifySize < sizeof(uint32_t)) {
        BM_LOG_ERROR("proxy aicpu: invalid notify block, deviceId=" << deviceId_ << " addr=0x" << std::hex << notifyVa
                                                                    << std::dec << " size=" << notifySize);
        return false;
    }
    HccpMrInfo notifyMr{};
    if (DlHccpApi::RaGetNotifyMrInfo(device_.rdmaHandle, &notifyMr) != 0) {
        BM_LOG_ERROR("proxy aicpu: RaGetNotifyMrInfo failed, deviceId=" << deviceId_);
        return false;
    }
    notifyBlockAddr_ = notifyVa;
    notifyLkey_ = notifyMr.lkey;
    BM_LOG_INFO("proxy aicpu enabled, deviceId=" << deviceId_ << " notifyBlock=0x" << std::hex << notifyVa << std::dec
                                                 << " notifyLkey=" << notifyLkey_);
    aicpuGeneration_.fetch_add(1, std::memory_order_release);
    return true;
}

RdmaProxyTransportManager::DoorbellStream::~DoorbellStream()
{
    Reset();
}

void RdmaProxyTransportManager::DoorbellStream::Reset()
{
    if (stream == nullptr) {
        return;
    }
    const auto ret = VendorApi::Api()->DestroyStream(stream);
    if (ret != BM_OK) {
        BM_LOG_ERROR("proxy aicpu: destroy doorbell stream failed, sqId=" << sqId << " streamId=" << streamId
                                                                          << " ret=" << ret);
    }
    stream = nullptr;
}

void RdmaProxyTransportManager::CloseAicpu()
{
    if (aicpuNotifyOwner_ == this) {
        aicpuNotify_.reset();
        aicpuNotifyOwner_ = nullptr;
        aicpuPending_ = AicpuPending{};
        aicpuDoorbell_.Reset();
    }
    notifyBlockAddr_ = 0;
    notifyLkey_ = 0;
    deviceChipInfo_ = nullptr;
    aicpuBin_ = nullptr;
    aicpuPostSend_ = DeviceFuncHandles{};
    // 其它线程的 notify/device buffer 无法在此清理，靠代际递增让它们在下次使用时重建。
    aicpuGeneration_.fetch_add(1, std::memory_order_release);
}

int RdmaProxyTransportManager::EnsureAicpuNotify()
{
    const auto generation = aicpuGeneration_.load(std::memory_order_acquire);
    if (aicpuNotify_ != nullptr && aicpuNotify_->Inited() && aicpuNotifyOwner_ == this &&
        aicpuNotifyGeneration_ == generation) {
        return BM_OK;
    }
    auto stream = HybmStreamManager::GetThreadAclStream();
    if (stream == nullptr) {
        BM_LOG_ERROR("proxy aicpu: get thread acl stream failed, deviceId=" << deviceId_);
        return BM_ERROR;
    }
    auto candidate = std::make_shared<HybmAclNotify>(stream);
    const auto ret = candidate->Init(notifyBlockAddr_);
    if (ret != BM_OK) {
        BM_LOG_ERROR("proxy aicpu: notify init failed, blockBase=0x" << std::hex << notifyBlockAddr_ << std::dec
                                                                     << " ret=" << ret);
        return ret;
    }
    aicpuNotify_ = std::move(candidate);
    aicpuNotifyOwner_ = this;
    aicpuNotifyGeneration_ = generation;
    return BM_OK;
}

int RdmaProxyTransportManager::ReadAndCheckAicpuOut(uint32_t rankId)
{
    aicpu::RdmaAicpuOut out{};
    const auto ret = VendorApi::Api()->Memcpy(&out, sizeof(out), reinterpret_cast<void *>(aicpuPending_.outAddr),
                                              sizeof(out), ACL_MEMCPY_DEVICE_TO_HOST);
    if (ret != BM_OK) {
        BM_LOG_ERROR("proxy aicpu: read back out buffer failed, devOut=" << aicpuPending_.outAddr << " ret=" << ret);
        return ret;
    }
    if (out.doorbellRet != BM_OK || out.posted != aicpuPending_.expectedPosted) {
        BM_LOG_ERROR("proxy aicpu: device doorbell failed, rankId="
                     << rankId << " sqId=" << aicpuPending_.sqId << " streamId=" << aicpuPending_.sqStreamId
                     << " devId=" << aicpuPending_.devId << " localDevId=" << out.localDevId << " sqBase=0x" << std::hex
                     << out.sqBaseAddr << std::dec << " sqDepth=" << out.sqDepth << " sqTail=" << out.sqTail
                     << " doorbellRet=" << out.doorbellRet << " posted=" << out.posted
                     << " expected=" << aicpuPending_.expectedPosted);
        return BM_ERROR;
    }
    return BM_OK;
}

int RdmaProxyTransportManager::SubmitAicpuBatch(uint32_t rankId, const DirectLink &link,
                                                const std::vector<uint64_t> &localDvas,
                                                const std::vector<uint32_t> &lkeys,
                                                const std::vector<uint64_t> &remoteAddrs,
                                                const std::vector<uint64_t> &sizes, bool write)
{
    const uint32_t count = static_cast<uint32_t>(localDvas.size());
    if (count == 0U) {
        return BM_OK;
    }
    if (link.aiQpAddr == 0U || link.doorbellAddr == 0U || link.sqDepth == 0U) {
        BM_LOG_ERROR("proxy aicpu: AI QP not ready, rankId=" << rankId);
        return BM_ERROR;
    }
    if (link.notifySourceAddr == 0U || link.notifySourceRkey == 0U) {
        BM_LOG_ERROR("proxy aicpu: provider notify source missing, rankId=" << rankId);
        return BM_ERROR;
    }
    const uint32_t chunk = link.sqDepth > UN40 ? link.sqDepth - UN40 : aicpuMaxSendNum_;
    // 每批 CQE = ceil(capacity/512) 个数据 + 批末 signal + notify；按 CQ 深度预留 2 条余量。
    const uint32_t cqDepth = link.sendCqDepth != 0U ? link.sendCqDepth : AICPU_DEFAULT_SEND_CQ_DEPTH;
    const uint32_t cqeBudget = cqDepth > 2U ? cqDepth - 2U : 1U;
    const uint32_t maxByCqe = cqeBudget * HYBM_RDMA_AICPU_SIGNAL_INTERVAL;
    const uint32_t capacity = std::max(1U, std::min({chunk, link.sqDepth - 1U, maxByCqe}));
    if (capacity < chunk) {
        BM_LOG_WARN("proxy aicpu: capacity limited by CQ depth, rankId="
                    << rankId << " sqDepth=" << link.sqDepth << " sendCqDepth=" << cqDepth << " capacity=" << capacity);
    }
    if (capacity == 0U) {
        BM_LOG_ERROR("proxy aicpu: no SQ capacity, rankId=" << rankId << " depth=" << link.sqDepth);
        return BM_ERROR;
    }
    if (count > capacity) {
        BM_LOG_WARN("proxy aicpu: batch exceeds SQ depth, chunking, rankId=" << rankId << " count=" << count
                                                                             << " capacity=" << capacity);
    }
    if (aicpuDoorbell_.stream == nullptr) {
        const auto ret = CreateProxyDoorbellStream(aicpuDoorbell_.stream, aicpuDoorbell_.sqId, aicpuDoorbell_.streamId);
        if (ret != BM_OK) {
            return ret;
        }
    }
    auto stream = HybmStreamManager::GetThreadAclStream();
    if (stream == nullptr) {
        BM_LOG_ERROR("proxy aicpu: get thread acl stream failed, rankId=" << rankId);
        return BM_ERROR;
    }
    if (EnsureAicpuNotify() != BM_OK) {
        return BM_ERROR;
    }

    for (uint32_t offset = 0; offset < count; offset += capacity) {
        // kernel 异步执行，一个 QP 只允许一批在飞：提交前先等上一批完成
        if (aicpuPending_.pending) {
            const auto waitRet = aicpuNotify_->Wait();
            if (waitRet != BM_OK) {
                BM_LOG_ERROR("proxy aicpu: wait pending batch failed, rankId=" << rankId << " ret=" << waitRet);
                (void)ReadAndCheckAicpuOut(rankId);
                return waitRet;
            }
            aicpuPending_.pending = false;
        }
        const uint32_t chunk = std::min(capacity, count - offset);
        std::vector<aicpu::RdmaSegment> segments(chunk);
        for (uint32_t i = 0; i < chunk; ++i) {
            const auto idx = offset + i;
            segments[i].localAddr = localDvas[idx];
            segments[i].remoteAddr = remoteAddrs[idx];
            segments[i].len = sizes[idx];
            segments[i].localLkey = lkeys[idx];
            segments[i].remoteRkey = link.rkey;
        }
        auto ret = [&]() {
            thread_local AicpuDeviceBuffer segmentBuffer;
            thread_local AicpuDeviceBuffer outBuffer;
            const auto generation = aicpuGeneration_.load(std::memory_order_acquire);
            if (aicpuBufferGeneration_ != generation) {
                segmentBuffer.Reset();
                outBuffer.Reset();
                aicpuBufferGeneration_ = generation;
            }
            const size_t bytes = segments.size() * sizeof(aicpu::RdmaSegment);
            if (!segmentBuffer.Ensure(bytes)) {
                BM_LOG_ERROR("proxy aicpu: alloc segment buffer failed, bytes=" << bytes);
                return BM_MALLOC_FAILED;
            }
            const auto stageRet = VendorApi::Api()->Memcpy(segmentBuffer.Device(), bytes, segments.data(), bytes,
                                                           ACL_MEMCPY_HOST_TO_DEVICE);
            if (stageRet != BM_OK) {
                BM_LOG_ERROR("proxy aicpu: copy segments failed, rankId=" << rankId << " ret=" << stageRet
                                                                          << " offset=" << offset << " chunk=" << chunk
                                                                          << " bytes=" << bytes);
                return BM_ERROR;
            }
            if (!outBuffer.Ensure(sizeof(aicpu::RdmaAicpuOut))) {
                BM_LOG_ERROR("proxy aicpu: alloc out buffer failed, rankId=" << rankId);
                return BM_MALLOC_FAILED;
            }
            aicpu::RdmaAicpuParam param{};
            uint64_t doorbellAddr = link.doorbellAddr;
            if (deviceChipInfo_ != nullptr) {
                const uint32_t dieId = (link.dbIndex & DB_DIE_ID_MASK) >> DB_DIE_ID_SHIFT;
                doorbellAddr = RT_ASCEND910B1_ROCEE_BASE_ADDR + RT_ASCEND910B1_ROCEE_VF_DB_CFG0_REG +
                               deviceChipInfo_->GetChipOffset() * deviceChipInfo_->GetChipId() +
                               deviceChipInfo_->GetDieOffset() * dieId + deviceChipInfo_->GetChipAddr();
                static std::atomic<bool> doorbellLogged{false};
                if (!doorbellLogged.exchange(true)) {
                    BM_LOG_INFO("proxy aicpu: doorbell addr=0x" << std::hex << doorbellAddr << " (hccp dbReg=0x"
                                                                << link.doorbellAddr << ", dbIndex=" << std::dec
                                                                << link.dbIndex << ")");
                }
            }
            param.outAddr = reinterpret_cast<uint64_t>(outBuffer.Device());
            param.abiVersion = aicpu::HYBM_RDMA_AICPU_ABI_VERSION;
            param.qpHandle = link.aiQpAddr;
            param.opcode = write ? aicpu::HYBM_RDMA_OP_WRITE : aicpu::HYBM_RDMA_OP_READ;
            param.descAddr = reinterpret_cast<uint64_t>(segmentBuffer.Device());
            param.descCount = chunk;
            param.wrId = wrIdx_.fetch_add(static_cast<uint64_t>(chunk) + 1U);
            param.notifyLen = sizeof(uint32_t);
            param.notifyLocalLkey = notifyLkey_;
            param.notifyRemoteRkey = link.notifySourceRkey;
            param.notifyLocalAddr = aicpuNotify_->GetRegAddr();
            param.notifyRemoteAddr = link.notifySourceAddr;
            param.doorbellAddr = doorbellAddr;
            param.sqId = aicpuDoorbell_.sqId;
            param.tsId = 0U;
            param.devId = static_cast<uint32_t>(HybmGetInitedLogicDeviceId());
            param.sqStreamId = aicpuDoorbell_.streamId;

            TP_TRACE_BEGIN(TP_HYBM_DEV_RDMA_AICPU_LAUNCH);
            const auto launchRet = LaunchAicpuKernel(aicpuPostSend_.rdmaPostSend, stream, &param, sizeof(param));
            TP_TRACE_END(TP_HYBM_DEV_RDMA_AICPU_LAUNCH, launchRet);
            if (launchRet != BM_OK) {
                BM_LOG_ERROR("proxy aicpu: launch failed, rankId=" << rankId << " count=" << chunk
                                                                   << " ret=" << launchRet);
                return launchRet;
            }
            aicpuPending_.outAddr = param.outAddr;
            aicpuPending_.expectedPosted = chunk + 1U;
            aicpuPending_.sqId = param.sqId;
            aicpuPending_.sqStreamId = param.sqStreamId;
            aicpuPending_.devId = param.devId;
            aicpuPending_.rankId = rankId;
            aicpuPending_.pending = true;
            return static_cast<int>(BM_OK);
        }();
        if (ret != BM_OK) {
            return ret;
        }
    }
    // 与融合模式一致：kernel 异步执行，等本批完成再放锁，避免并发操作同一 QP。
    return Synchronize(rankId);
}

// 解析并提交一笔（或多笔）WR；host 路径下 wait=false 时只提交，由 Synchronize() 统一等待。
Result RdmaProxyTransportManager::RemoteIO(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size, bool write,
                                           bool wait)
{
    std::shared_lock<std::shared_mutex> gate(ioGate_);
    auto linkLock = LinkMutexFor(rankId);
    std::lock_guard<std::mutex> linkGuard(*linkLock);

    void *qpHandle = nullptr;
    uint64_t remoteDva = 0;
    uint32_t rkey = 0;
    uint64_t notifySourceAddr = 0;
    uint32_t notifySourceRkey = 0;
    uint64_t localDva = 0;
    uint32_t lkey = 0;
    DirectLink linkCopy{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = links_.find(rankId);
        if (it == links_.end()) {
            BM_LOG_ERROR("no direct provider link for rank=" << rankId);
            return BM_ERROR;
        }
        const auto &link = it->second;
        linkCopy = link;
        auto reg = std::find_if(registers_.begin(), registers_.end(), [lAddr, size](const RegisterEntry &entry) {
            return entry.active && ContainsAddressRange(entry.hostAddr, entry.size, lAddr, size);
        });
        if (link.totalSize == 0 || reg == registers_.end() ||
            !ContainsAddressRange(link.providerGvaBase, link.totalSize, rAddr, size) ||
            size > std::numeric_limits<uint32_t>::max()) {
            BM_LOG_ERROR("provider transfer outside registered range, rank=" << rankId << " size=" << size);
            return BM_INVALID_PARAM;
        }
        const auto remoteOffset = rAddr - link.providerGvaBase;
        const auto localOffset = lAddr - reg->hostAddr;
        if (localOffset > std::numeric_limits<uint64_t>::max() - reg->dva) {
            BM_LOG_ERROR("provider device address overflow, rank=" << rankId);
            return BM_INVALID_PARAM;
        }
        qpHandle = link.qpHandle;
        remoteDva = link.npuAddrBase + remoteOffset;
        rkey = link.rkey;
        notifySourceAddr = link.notifySourceAddr;
        notifySourceRkey = link.notifySourceRkey;
        localDva = reg->dva + localOffset;
        lkey = reg->lkey;
    }
    if (useAicpu_) {
        const std::vector<uint64_t> localDvas{localDva};
        const std::vector<uint32_t> lkeys{lkey};
        const std::vector<uint64_t> remoteAddrs{remoteDva};
        const std::vector<uint64_t> lens{size};
        const auto submitRet = SubmitAicpuBatch(rankId, linkCopy, localDvas, lkeys, remoteAddrs, lens, write);
        if (submitRet != BM_OK) {
            BM_LOG_ERROR("provider aicpu single io failed, rank=" << rankId << " size=" << size
                                                                  << " ret=" << submitRet);
            std::lock_guard<std::mutex> lock(mutex_);
            InvalidateLinkLocked(rankId);
            return BM_ERROR;
        }
        return BM_OK;
    }
    if (!device_.SubmitTransfer(qpHandle, localDva, lkey, remoteDva, rkey, size, write)) {
        std::lock_guard<std::mutex> lock(mutex_);
        InvalidateLinkLocked(rankId);
        return BM_ERROR;
    }
    if (!wait) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = links_.find(rankId);
        if (it != links_.end()) {
            it->second.pendingWait = true;
        }
        return BM_OK;
    }
    if (!device_.WaitTransfer(qpHandle, notifySourceAddr, notifySourceRkey)) {
        std::lock_guard<std::mutex> lock(mutex_);
        InvalidateLinkLocked(rankId);
        return BM_ERROR;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = links_.find(rankId);
    if (it != links_.end()) {
        it->second.pendingWait = false;
    }
    return BM_OK;
}

Result RdmaProxyTransportManager::ReadRemoteAsync(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size)
{
    return RemoteIO(rankId, lAddr, rAddr, size, false, false);
}

Result RdmaProxyTransportManager::WriteRemoteAsync(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size)
{
    return RemoteIO(rankId, lAddr, rAddr, size, true, false);
}

Result RdmaProxyTransportManager::Synchronize(uint32_t rankId)
{
    if (useAicpu_) {
        if (!aicpuPending_.pending) {
            return BM_OK;
        }
        if (aicpuPending_.rankId != rankId) {
            BM_LOG_ERROR("proxy aicpu: pending batch belongs to another rank, pending=" << aicpuPending_.rankId
                                                                                        << " rank=" << rankId);
            return BM_ERROR;
        }
        if (aicpuNotify_ == nullptr || !aicpuNotify_->Inited()) {
            BM_LOG_ERROR("proxy aicpu: notify not ready while a batch is pending, rankId=" << rankId);
            return BM_ERROR;
        }
        TP_TRACE_BEGIN(TP_HYBM_PROXY_AICPU_WAIT);
        const auto ret = aicpuNotify_->Wait();
        TP_TRACE_END(TP_HYBM_PROXY_AICPU_WAIT, ret == BM_OK ? 0 : 1);
        if (ret != BM_OK) {
            BM_LOG_ERROR("proxy aicpu: wait notify failed, rankId=" << rankId << " notifyId="
                                                                    << aicpuNotify_->GetNotifyId() << " ret=" << ret);
            (void)ReadAndCheckAicpuOut(rankId);
            return ret;
        }
        aicpuPending_.pending = false;
        return BM_OK;
    }
    std::shared_lock<std::shared_mutex> gate(ioGate_);
    auto linkLock = LinkMutexFor(rankId);
    std::lock_guard<std::mutex> linkGuard(*linkLock);

    void *qpHandle = nullptr;
    uint64_t notifySourceAddr = 0;
    uint32_t notifySourceRkey = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = links_.find(rankId);
        if (it == links_.end()) {
            BM_LOG_ERROR("no direct provider link for rank=" << rankId);
            return BM_ERROR;
        }
        if (!it->second.pendingWait) {
            return BM_OK;
        }
        qpHandle = it->second.qpHandle;
        notifySourceAddr = it->second.notifySourceAddr;
        notifySourceRkey = it->second.notifySourceRkey;
    }
    if (!device_.WaitTransfer(qpHandle, notifySourceAddr, notifySourceRkey)) {
        std::lock_guard<std::mutex> lock(mutex_);
        InvalidateLinkLocked(rankId);
        return BM_ERROR;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = links_.find(rankId);
    if (it != links_.end()) {
        it->second.pendingWait = false;
    }
    return BM_OK;
}

Result RdmaProxyTransportManager::WriteRemoteBatchAsync(uint32_t rankId, const CopyDescriptor &descriptor)
{
    return RemoteBatchIO(rankId, descriptor, true);
}

Result RdmaProxyTransportManager::ReadRemoteBatchAsync(uint32_t rankId, const CopyDescriptor &descriptor)
{
    return RemoteBatchIO(rankId, descriptor, false);
}

// 整批只做一次提交 + 一次完成等待（超过单个 QP 的提交上限时按批切分），
// 与融合侧 device RDMA 的"一批一次 fence"对齐。
Result RdmaProxyTransportManager::RemoteBatchIO(uint32_t rankId, const CopyDescriptor &descriptor, bool write)
{
    const size_t count = descriptor.localAddrs.size();
    if (count != descriptor.globalAddrs.size() || count != descriptor.counts.size()) {
        BM_LOG_ERROR("provider batch arrays have different lengths, rank=" << rankId);
        return BM_INVALID_PARAM;
    }
    constexpr size_t kMaxWrPerSubmit = 1024;
    std::vector<uint64_t> localDvas(count, 0);
    std::vector<uint64_t> remoteAddrs(count, 0);
    std::vector<uint32_t> lkeys(count, 0);
    void *qpHandle = nullptr;
    uint32_t rkey = 0;
    uint64_t notifySourceAddr = 0;
    uint32_t notifySourceRkey = 0;
    DirectLink linkCopy{};

    TP_TRACE_BEGIN(TP_HYBM_PROXY_IO_GATE);
    std::shared_lock<std::shared_mutex> gate(ioGate_);
    auto linkLock = LinkMutexFor(rankId);
    std::lock_guard<std::mutex> linkGuard(*linkLock);
    TP_TRACE_END(TP_HYBM_PROXY_IO_GATE, 0);
    {
        TP_TRACE_BEGIN(TP_HYBM_PROXY_IO_RESOLVE);
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = links_.find(rankId);
        if (it == links_.end() || it->second.totalSize == 0) {
            TP_TRACE_END(TP_HYBM_PROXY_IO_RESOLVE, 1);
            BM_LOG_ERROR("no usable direct provider link for rank=" << rankId);
            return BM_ERROR;
        }
        const auto &link = it->second;
        linkCopy = link;
        qpHandle = link.qpHandle;
        rkey = link.rkey;
        notifySourceAddr = link.notifySourceAddr;
        notifySourceRkey = link.notifySourceRkey;
        // 缓存上一个命中的注册项，未命中（含跨 MR）回退全量查找。
        const RegisterEntry *cachedReg = nullptr;
        for (size_t i = 0; i < count; ++i) {
            const auto lAddr = reinterpret_cast<uint64_t>(descriptor.localAddrs[i]);
            const auto rAddr = reinterpret_cast<uint64_t>(descriptor.globalAddrs[i]);
            const auto size = descriptor.counts[i];
            if (cachedReg == nullptr || !ContainsAddressRange(cachedReg->hostAddr, cachedReg->size, lAddr, size)) {
                auto reg =
                    std::find_if(registers_.begin(), registers_.end(), [lAddr, size](const RegisterEntry &entry) {
                        return entry.active && ContainsAddressRange(entry.hostAddr, entry.size, lAddr, size);
                    });
                if (reg == registers_.end()) {
                    TP_TRACE_END(TP_HYBM_PROXY_IO_RESOLVE, 1);
                    BM_LOG_ERROR("provider batch entry outside registered range, rank=" << rankId << " index=" << i
                                                                                        << " size=" << size);
                    return BM_INVALID_PARAM;
                }
                cachedReg = &(*reg);
            }
            if (!ContainsAddressRange(link.providerGvaBase, link.totalSize, rAddr, size) ||
                size > std::numeric_limits<uint32_t>::max()) {
                TP_TRACE_END(TP_HYBM_PROXY_IO_RESOLVE, 1);
                BM_LOG_ERROR("provider batch entry outside provider GVA window or size exceeds u32, rank="
                             << rankId << " index=" << i << " size=" << size << " remoteAddr=0x" << std::hex << rAddr
                             << std::dec << " providerBase=0x" << std::hex << link.providerGvaBase << std::dec
                             << " providerSize=" << link.totalSize);
                return BM_INVALID_PARAM;
            }
            localDvas[i] = cachedReg->dva + (lAddr - cachedReg->hostAddr);
            lkeys[i] = cachedReg->lkey;
            remoteAddrs[i] = link.npuAddrBase + (rAddr - link.providerGvaBase);
        }
        TP_TRACE_END(TP_HYBM_PROXY_IO_RESOLVE, 0);
    }

    if (useAicpu_) {
        TP_TRACE_BEGIN(TP_HYBM_PROXY_AICPU_SUBMIT);
        const auto aicpuRet =
            SubmitAicpuBatch(rankId, linkCopy, localDvas, lkeys, remoteAddrs, descriptor.counts, write);
        TP_TRACE_END(TP_HYBM_PROXY_AICPU_SUBMIT, aicpuRet == BM_OK ? 0 : 1);
        if (aicpuRet != BM_OK) {
            BM_LOG_ERROR("provider aicpu batch submit failed, rank=" << rankId << " count=" << count
                                                                     << " ret=" << aicpuRet);
            std::lock_guard<std::mutex> lock(mutex_);
            InvalidateLinkLocked(rankId);
            return BM_ERROR;
        }
        return BM_OK;
    }

    for (size_t begin = 0; begin < count; begin += kMaxWrPerSubmit) {
        const size_t end = std::min(begin + kMaxWrPerSubmit, count);
        TP_TRACE_BEGIN(TP_HYBM_PROXY_IO_SUBMIT);
        for (size_t i = begin; i < end; ++i) {
            if (!device_.SubmitTransfer(qpHandle, localDvas[i], lkeys[i], remoteAddrs[i], rkey, descriptor.counts[i],
                                        write)) {
                TP_TRACE_END(TP_HYBM_PROXY_IO_SUBMIT, 1);
                BM_LOG_ERROR("provider batch submit failed, rank=" << rankId << " index=" << i);
                std::lock_guard<std::mutex> lock(mutex_);
                InvalidateLinkLocked(rankId);
                return BM_ERROR;
            }
        }
        TP_TRACE_END(TP_HYBM_PROXY_IO_SUBMIT, 0);
        TP_TRACE_BEGIN(TP_HYBM_PROXY_IO_WAIT);
        if (!device_.WaitTransfer(qpHandle, notifySourceAddr, notifySourceRkey)) {
            TP_TRACE_END(TP_HYBM_PROXY_IO_WAIT, 1);
            BM_LOG_ERROR("provider batch wait failed, rank=" << rankId << " range=[" << begin << "," << end << ")");
            std::lock_guard<std::mutex> lock(mutex_);
            InvalidateLinkLocked(rankId);
            return BM_ERROR;
        }
        TP_TRACE_END(TP_HYBM_PROXY_IO_WAIT, 0);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = links_.find(rankId);
    if (it != links_.end()) {
        it->second.pendingWait = false;
    }
    return BM_OK;
}

} // namespace device
} // namespace transport
} // namespace mf
} // namespace ock
