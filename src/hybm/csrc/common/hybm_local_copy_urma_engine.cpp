/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * MemFabric_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include "hybm_local_copy_urma_engine.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>
#include <thread>

#include "device_urma_transport_manager.h"
#include "host_urma_transport_manager.h"
#include "hybm_define.h"
#include "hybm_device_copy.h"
#include "hybm_logger.h"
#include "hybm_transport_common.h"
#include "hybm_ptracer.h"
#include "hybm_transport_manager.h"
#include "hybm_va_manager.h"
#include "hybm_urma_common.h"
#include "vendor/ascend/dl_hcomm_api.h"
#include "vendor/vendor_api.h"

namespace ock {
namespace mf {

namespace {
constexpr uint64_t LOCAL_COPY_MAX_STAGING_BYTES =
    HYBM_LCOPY_MAX_BATCH * (2 * sizeof(uint64_t) + sizeof(uint32_t)) + sizeof(uint32_t);

Result ActivateThreadContext(void *aclContext)
{
    auto ret = VendorApi::Api()->SetCurrentContext(aclContext);
    if (ret != BM_OK) {
        BM_LOG_WARN("local copy SetCurrentContext failed, context: " << aclContext << " ret: " << ret);
        return ret;
    }
    ret = DlHcommApi::RefreshCurrentDevice();
    if (ret != BM_OK) {
        BM_LOG_WARN("local copy refresh HCCL current device failed, context: " << aclContext << " ret: " << ret);
    }
    return ret;
}

Result ConnectLocalCopyPeer(transport::TransportManager &transport, const transport::HybmTransPrepareOptions &options,
                            uint32_t peerRank, void *aclContext)
{
    auto ret = ActivateThreadContext(aclContext);
    if (ret != BM_OK) {
        return ret;
    }
    ret = transport.Prepare(options);
    if (ret != BM_OK) {
        BM_LOG_WARN("local copy transport Prepare failed, peerRank: " << peerRank << " context: " << aclContext
                                                                      << " ret: " << ret);
        return ret;
    }
    ret = transport.ConnectRank(peerRank);
    if (ret != BM_OK) {
        BM_LOG_WARN("local copy transport ConnectRank failed, peerRank: " << peerRank << " context: " << aclContext
                                                                          << " ret: " << ret);
    }
    return ret;
}
} // namespace

HybmLocalCopyUrmaEngine::HybmLocalCopyUrmaEngine(const hybm_lcopy_config_t &config) : config_{config} {}

HybmLocalCopyUrmaEngine::~HybmLocalCopyUrmaEngine()
{
    if (linkBuilt_) {
        Teardown();
    }
}

Result HybmLocalCopyUrmaEngine::Init()
{
    if (config_.link != HYBM_COPY_BY_URMA) {
        BM_LOG_WARN("invalid local copy config, deviceId: " << config_.deviceId << " flags: " << config_.flags
                                                            << " link: " << config_.link);
        return BM_INVALID_PARAM;
    }
    if (config_.hostAddr == nullptr || config_.hostSize == 0) {
        BM_LOG_WARN("invalid host region, deviceId: " << config_.deviceId << " addr: " << config_.hostAddr
                                                      << " size: " << config_.hostSize);
        return BM_INVALID_PARAM;
    }
    auto ret = BuildLink();
    if (ret != BM_OK) {
        BM_LOG_WARN("build urma link failed, deviceId: " << config_.deviceId << " ret: " << ret);
        Teardown();
        return ret;
    }
    BM_LOG_INFO("local copy engine initialized, deviceId: " << config_.deviceId << " base: 0x" << std::hex << hostBase_
                                                            << " size: 0x" << hostSize_);
    return BM_OK;
}

bool HybmLocalCopyUrmaEngine::CanUseLocalCopyEngine(uint32_t direction, void **dsts, const void **srcs,
                                                    const uint64_t *sizes, uint32_t count) const
{
    if ((direction != HYBM_COPY_HOST_TO_DEVICE && direction != HYBM_COPY_DEVICE_TO_HOST) ||
        count < HYBM_LCOPY_MIN_BATCH || count > HYBM_LCOPY_MAX_BATCH) {
        return false;
    }
    const auto *firstHostAddr = direction == HYBM_COPY_HOST_TO_DEVICE ? srcs[0] : dsts[0];
    const auto hostOffset = ToExportAddress(reinterpret_cast<uint64_t>(firstHostAddr)) - exportBase_;
    if (hostOffset >= hostSize_ || sizes[0] > hostSize_ - hostOffset) {
        return false;
    }
    return true;
}

Result HybmLocalCopyUrmaEngine::OpenTransports()
{
    hostTransport_ = std::make_shared<transport::host::HostUrmaTransportManager>();
    if (hostTransport_ == nullptr) {
        BM_LOG_WARN("create host transport failed, deviceId: " << config_.deviceId);
        return BM_ERROR;
    }
    transport::TransportOptions hostOptions{};
    hostOptions.rankId = 0;
    hostOptions.rankCount = 2;
    hostOptions.deviceId = config_.deviceId;
    hostOptions.protocol = HYBM_DOP_TYPE_HOST_URMA;
    hostOptions.initialType = HYBM_TYPE_HOST_INITIATE;
    hostOptions.scene = HYBM_SCENE_OFFLOAD;
    auto ret = hostTransport_->OpenDevice(hostOptions);
    if (ret != BM_OK) {
        BM_LOG_WARN("open host transport failed, deviceId: " << config_.deviceId << " ret: " << ret);
        return ret;
    }

    deviceTransport_ = std::make_shared<transport::device::DeviceUrmaTransportManager>();
    if (deviceTransport_ == nullptr) {
        BM_LOG_WARN("create device transport failed, deviceId: " << config_.deviceId);
        return BM_ERROR;
    }
    transport::TransportOptions deviceOptions{};
    deviceOptions.rankId = 1;
    deviceOptions.rankCount = 2;
    deviceOptions.deviceId = config_.deviceId;
    deviceOptions.protocol = HYBM_DOP_TYPE_DEVICE_URMA;
    deviceOptions.initialType = HYBM_TYPE_HOST_INITIATE;
    deviceOptions.scene = HYBM_SCENE_OFFLOAD;
    ret = deviceTransport_->OpenDevice(deviceOptions);
    if (ret != BM_OK) {
        BM_LOG_WARN("open device transport failed, deviceId: " << config_.deviceId << " ret: " << ret);
        return ret;
    }

    return BM_OK;
}

Result HybmLocalCopyUrmaEngine::RegisterHostMemory(transport::TransportMemoryKey &hostKey)
{
    hostBase_ = reinterpret_cast<uint64_t>(config_.hostAddr);
    hostSize_ = config_.hostSize;
    exportBase_ = hostBase_;
    deviceBase_ = 0;
    AllocatedGvaInfo regionInfo{};
    auto &vaManager = HybmVaManager::GetInstance();
    if (vaManager.FindAllocatedVaInfo(hostBase_, hostSize_, HVM_HVA, regionInfo) &&
        regionInfo.base.memType == HYBM_MEM_TYPE_HOST && regionInfo.base.va[HVM_DVA] != 0) {
        deviceBase_ = regionInfo.base.va[HVM_DVA] + (hostBase_ - regionInfo.base.va[HVM_HVA]);
    }
    if (!vaManager.FindAllocatedVaInfo(hostBase_, hostSize_, HVM_GVA, regionInfo)) {
        // The local link uses HVA as its pool identity without changing the owner's HVA/DVA mappings.
        const auto ret = vaManager.AddVaInfo({hostBase_, 0, 0, hostSize_, HYBM_MEM_TYPE_HOST}, true);
        if (ret != BM_OK) {
            BM_LOG_WARN("register local copy pool identity failed, deviceId: "
                        << config_.deviceId << " base: " << hostBase_ << " size: " << hostSize_ << " ret: " << ret);
            return ret;
        }
        exportVaRegistered_ = true;
    }
    const transport::TransportMemoryRegion region{hostBase_, hostSize_, transport::REG_MR_ACCESS_FLAG_BOTH_READ_WRITE,
                                                  transport::REG_MR_FLAG_DRAM};
    auto ret = hostTransport_->RegisterMemoryRegion(region);
    if (ret != BM_OK) {
        BM_LOG_WARN("register host region failed, base: 0x" << std::hex << hostBase_ << " size: 0x" << hostSize_
                                                            << " ret: " << ret);
        return ret;
    }
    ret = hostTransport_->QueryMemoryKey(hostBase_, hostKey);
    if (ret != BM_OK) {
        BM_LOG_WARN("query host region key failed, base: 0x" << std::hex << hostBase_ << " gva: 0x" << exportBase_
                                                             << " ret: " << ret);
        return ret;
    }

    return BM_OK;
}

Result HybmLocalCopyUrmaEngine::ConnectTransports(const transport::TransportMemoryKey &hostKey)
{
    const auto hostPrivateData = hostTransport_->GetPrivateData();
    transport::TransportPrivateData devicePrivateData = deviceTransport_->GetPrivateData();
    transport::HybmTransPrepareOptions devicePrepare;
    transport::TransportRankPrepareInfo deviceInfo{};
    deviceInfo.privateData = hostPrivateData;
    deviceInfo.memKeys = {hostKey};
    devicePrepare.options[0] = deviceInfo;
    transport::HybmTransPrepareOptions hostPrepare;
    transport::TransportRankPrepareInfo hostInfo{};
    hostInfo.privateData = devicePrivateData;
    hostPrepare.options[1] = hostInfo;

    void *aclContext = nullptr;
    auto ret = VendorApi::Api()->GetCurrentContext(&aclContext);
    if (ret != BM_OK || aclContext == nullptr) {
        BM_LOG_WARN("local copy GetCurrentContext failed, deviceId: " << config_.deviceId << " context: " << aclContext
                                                                      << " ret: " << ret);
        return ret != BM_OK ? ret : BM_ERROR;
    }
    Result hostRet = BM_OK;
    Result deviceRet = BM_OK;
    std::thread hostThread([this, aclContext, &hostPrepare, &hostRet]() {
        hostRet = ConnectLocalCopyPeer(*hostTransport_, hostPrepare, 1U, aclContext);
    });
    std::thread deviceThread([this, aclContext, &devicePrepare, &deviceRet]() {
        deviceRet = ConnectLocalCopyPeer(*deviceTransport_, devicePrepare, 0U, aclContext);
    });
    hostThread.join();
    deviceThread.join();
    if (hostRet != BM_OK || deviceRet != BM_OK) {
        BM_LOG_WARN("local copy prepare/connect failed, deviceId: " << config_.deviceId << " hostRet: " << hostRet
                                                                    << " deviceRet: " << deviceRet);
        return hostRet != BM_OK ? hostRet : deviceRet;
    }

    return BM_OK;
}

Result HybmLocalCopyUrmaEngine::BuildLink()
{
    auto ret = OpenTransports();
    if (ret != BM_OK) {
        return ret;
    }
    transport::TransportMemoryKey hostKey{};
    ret = RegisterHostMemory(hostKey);
    if (ret != BM_OK) {
        return ret;
    }
    ret = ConnectTransports(hostKey);
    if (ret != BM_OK) {
        return ret;
    }
    ret = deviceTransport_->PrepareDeviceCopy(0, exportBase_, hostSize_);
    if (ret != BM_OK) {
        BM_LOG_WARN("prepare device copy failed, base: 0x" << std::hex << hostBase_ << " size: 0x" << hostSize_
                                                           << " ret: " << ret);
        return ret;
    }
    ret = AllocStaging();
    if (ret != BM_OK) {
        return ret;
    }
    linkBuilt_ = true;
    BM_LOG_INFO("local copy link built, base: 0x" << std::hex << hostBase_ << " size: 0x" << hostSize_);
    return BM_OK;
}

Result HybmLocalCopyUrmaEngine::AllocStaging()
{
    auto ret = VendorApi::Api()->Malloc(reinterpret_cast<void **>(&devStaging_), LOCAL_COPY_MAX_STAGING_BYTES, 0);
    if (ret != BM_OK || devStaging_ == nullptr) {
        BM_LOG_WARN("allocate staging buffer failed, deviceId: " << config_.deviceId << " bytes: "
                                                                 << LOCAL_COPY_MAX_STAGING_BYTES << " ret: " << ret);
        FreeStaging();
        return ret != BM_OK ? ret : BM_MALLOC_FAILED;
    }
    try {
        hostStaging_.resize(LOCAL_COPY_MAX_STAGING_BYTES);
    } catch (const std::bad_alloc &) {
        BM_LOG_WARN("allocate host staging buffer failed, deviceId: " << config_.deviceId
                                                                      << " bytes: " << LOCAL_COPY_MAX_STAGING_BYTES);
        FreeStaging();
        return BM_MALLOC_FAILED;
    }
    return BM_OK;
}

void HybmLocalCopyUrmaEngine::FreeStaging() noexcept
{
    if (devStaging_ != nullptr) {
        const auto ret = VendorApi::Api()->Free(devStaging_);
        if (ret != BM_OK) {
            BM_LOG_ERROR("free staging buffer failed, deviceId: "
                         << config_.deviceId << " addr: " << static_cast<void *>(devStaging_) << " ret: " << ret);
        }
        devStaging_ = nullptr;
    }
    hostStaging_.clear();
    hostStaging_.shrink_to_fit();
}

void HybmLocalCopyUrmaEngine::Teardown() noexcept
{
    (void)WaitPendingCopy();
    linkBuilt_ = false;
    FreeStaging();
    if (deviceTransport_ != nullptr) {
        const auto ret = deviceTransport_->CloseDevice();
        if (ret != BM_OK) {
            BM_LOG_ERROR("close device transport failed, deviceId: " << config_.deviceId << " ret: " << ret);
        }
        deviceTransport_ = nullptr;
    }
    if (hostTransport_ != nullptr) {
        const auto ret = hostTransport_->CloseDevice();
        if (ret != BM_OK) {
            BM_LOG_ERROR("close host transport failed, deviceId: " << config_.deviceId << " ret: " << ret);
        }
        hostTransport_ = nullptr;
    }
    if (exportVaRegistered_) {
        HybmVaManager::GetInstance().RemoveOneVaInfo(exportBase_, 0ULL, 0ULL);
        exportVaRegistered_ = false;
    }
    hostBase_ = 0;
    hostSize_ = 0;
    exportBase_ = 0;
    deviceBase_ = 0;
}

uint64_t HybmLocalCopyUrmaEngine::ToExportAddress(uint64_t addr) const noexcept
{
    if (addr >= hostBase_ && addr - hostBase_ < hostSize_) {
        return exportBase_ + (addr - hostBase_);
    }
    if (deviceBase_ != 0 && addr >= deviceBase_ && addr - deviceBase_ < hostSize_) {
        return exportBase_ + (addr - deviceBase_);
    }
    return addr;
}

Result HybmLocalCopyUrmaEngine::WaitPendingCopy()
{
    if (!pending_) {
        return BM_OK;
    }
    const auto ret = VendorApi::Api()->SynchronizeStream(pendingStream_);
    if (ret != BM_OK) {
        BM_LOG_ERROR("local copy metadata still in use, deviceId: " << config_.deviceId << " stream: " << pendingStream_
                                                                    << " ret: " << ret);
        return ret;
    }
    pending_ = false;
    pendingStream_ = nullptr;
    return BM_OK;
}

Result HybmLocalCopyUrmaEngine::Synchronize(void *stream)
{
    std::lock_guard<std::mutex> lock(mutex_);
    // 仅等待并清理当前流的待完成批次，其他流的批次保留状态，避免无关等待。
    if (pending_ && pendingStream_ == stream) {
        return WaitPendingCopy();
    }
    const auto streamRet = VendorApi::Api()->SynchronizeStream(stream);
    if (streamRet != BM_OK) {
        BM_LOG_ERROR("local copy sync failed, deviceId: " << config_.deviceId << " stream: " << stream
                                                          << " ret: " << streamRet);
    }
    return streamRet;
}

Result HybmLocalCopyUrmaEngine::BatchCopy(void **dsts, const void **srcs, const uint64_t *sizes, uint32_t count,
                                          void *stream)
{
    if (count == 0U) {
        return BM_OK;
    }
    if (count > HYBM_LCOPY_MAX_BATCH || dsts == nullptr || srcs == nullptr || sizes == nullptr) {
        BM_LOG_ERROR("invalid local copy batch count or arrays, deviceId: "
                     << config_.deviceId << " dsts: " << dsts << " srcs: " << srcs << " sizes: " << sizes
                     << " count: " << count << " stream: " << stream);
        return BM_INVALID_PARAM;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto ret = WaitPendingCopy();
    if (ret != BM_OK) {
        return ret;
    }
    ret = StageBatch(dsts, srcs, sizes, count, stream);
    if (ret != BM_OK) {
        return ret;
    }
    return SubmitBatch(count, stream);
}

Result HybmLocalCopyUrmaEngine::StageBatch(void **dsts, const void **srcs, const uint64_t *sizes, uint32_t count,
                                           void *stream)
{
    const auto srcBytes = static_cast<uint64_t>(count) * sizeof(uint64_t);
    const auto dstBytes = srcBytes;
    const auto lenBytes = static_cast<uint64_t>(count) * sizeof(uint32_t);
    auto *srcStage = reinterpret_cast<uint64_t *>(hostStaging_.data());
    auto *dstStage = reinterpret_cast<uint64_t *>(hostStaging_.data() + srcBytes);
    auto *lenStage = reinterpret_cast<uint32_t *>(hostStaging_.data() + srcBytes + dstBytes);
    auto *countStage = reinterpret_cast<uint32_t *>(hostStaging_.data() + srcBytes + dstBytes + lenBytes);
    for (uint32_t i = 0U; i < count; ++i) {
        if (sizes[i] > std::numeric_limits<uint32_t>::max()) {
            BM_LOG_ERROR("local copy record exceeds 32-bit length, deviceId: "
                         << config_.deviceId << " index: " << i << " count: " << count << " size: " << sizes[i]
                         << " stream: " << stream);
            return BM_INVALID_PARAM;
        }
        srcStage[i] = ToExportAddress(reinterpret_cast<uint64_t>(srcs[i]));
        dstStage[i] = ToExportAddress(reinterpret_cast<uint64_t>(dsts[i]));
        lenStage[i] = static_cast<uint32_t>(sizes[i]);
    }
    *countStage = count;
    TP_TRACE_BEGIN(TP_HYBM_LCOPY_ENGINE_STAGE);
    const auto totalBytes = srcBytes + dstBytes + lenBytes + sizeof(uint32_t);
    pending_ = true;
    pendingStream_ = stream;
    auto ret = VendorApi::Api()->MemcpyAsync(devStaging_, totalBytes, hostStaging_.data(), totalBytes,
                                             ACL_MEMCPY_HOST_TO_DEVICE, stream);
    TP_TRACE_END(TP_HYBM_LCOPY_ENGINE_STAGE, ret);
    if (ret != BM_OK) {
        BM_LOG_ERROR("stage batch metadata MemcpyAsync failed, deviceId: "
                     << config_.deviceId << " bytes: " << totalBytes << " count: " << count << " stream: " << stream
                     << " ret: " << ret);
        return ret;
    }
    return BM_OK;
}

Result HybmLocalCopyUrmaEngine::SubmitBatch(uint32_t count, void *stream)
{
    const auto srcBytes = static_cast<uint64_t>(count) * sizeof(uint64_t);
    const auto dstBytes = srcBytes;
    const auto lenBytes = static_cast<uint64_t>(count) * sizeof(uint32_t);
    auto *devSrc = reinterpret_cast<uint64_t *>(devStaging_);
    auto *devDst = reinterpret_cast<uint64_t *>(devStaging_ + srcBytes);
    auto *devLen = reinterpret_cast<uint32_t *>(devStaging_ + srcBytes + dstBytes);
    auto *devCount = reinterpret_cast<uint32_t *>(devStaging_ + srcBytes + dstBytes + lenBytes);
    const hybm_device_copy_params params{devSrc, devDst, devLen, devCount, 0U, stream, {}};
    TP_TRACE_BEGIN(TP_HYBM_LCOPY_ENGINE_SUBMIT);
    auto ret = deviceTransport_->DeviceCopy(params);
    TP_TRACE_END(TP_HYBM_LCOPY_ENGINE_SUBMIT, ret);
    if (ret != BM_OK) {
        BM_LOG_ERROR("urma DeviceCopy failed, deviceId: " << config_.deviceId << " count: " << count
                                                          << " stream: " << stream << " ret: " << ret);
        (void)WaitPendingCopy();
        return ret;
    }
    return ret;
}
} // namespace mf
} // namespace ock
