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

#include <sys/mman.h>
#include <memory>
#include "hybm_space_allocator.h"
#include "hybm_ptracer.h"
#include "vendor/vendor_api.h"
#include "mf_env_define.h"
#include "mf_env_util.h"
#include "hybm_stream_manager.h"
#include "hybm_va_manager.h"
#include "hcom_service_c_define.h"
#include "standalone_host_rdma_transport_manager.h"
#include "hybm_data_op_host_rdma.h"

using namespace ock::mf;

namespace {
#if defined(NO_XPU)
constexpr uint64_t RDMA_SWAP_SPACE_SIZE = 1024 * 4ULL;
#else
constexpr uint64_t RDMA_SWAP_SPACE_SIZE = 1024;
#endif
} // namespace

HostDataOpRDMA::HostDataOpRDMA(uint32_t rankId, transport::TransManagerPtr transportManager) noexcept
    : rankId_(rankId), transportManager_(std::move(transportManager)),
      standaloneTransport_(dynamic_cast<transport::host::StandaloneHostRdmaTransportManager *>(transportManager_.get()))
{}

Result HostDataOpRDMA::Initialize() noexcept
{
    if (inited_) {
        return BM_OK;
    }
    rdmaSwapSpaceSize_ =
        MfEnvUtil::GetOptionalUintOrDefault(env::MF_HYBM_RDMA_SWAP_SPACE_SIZE, RDMA_SWAP_SPACE_SIZE) * MB;
    if (rdmaSwapSpaceSize_ == 0) {
        inited_ = true;
        return BM_OK;
    }
    rdmaSwapBaseAddr_ =
        mmap(nullptr, rdmaSwapSpaceSize_, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_HUGETLB, -1, 0);
    if (rdmaSwapBaseAddr_ == MAP_FAILED) {
        BM_LOG_WARN("Unable to alloc with huge page, size:" << rdmaSwapSpaceSize_ << " error:" << errno << ", "
                                                            << SafeStrError(errno)
                                                            << ". fallback to mmap with regular pagesize");
        rdmaSwapBaseAddr_ =
            mmap(nullptr, rdmaSwapSpaceSize_, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    }
    if (rdmaSwapBaseAddr_ == MAP_FAILED) {
        BM_LOG_ERROR("Failed to alloc with size:" << rdmaSwapSpaceSize_ << " error:" << errno << ", "
                                                  << SafeStrError(errno));
        rdmaSwapSpaceSize_ = 0;
        return BM_ERROR;
    }
    BM_LOG_INFO("Allocated memory for swap buffer, size: " << rdmaSwapSpaceSize_);
    transport::TransportMemoryRegion input;
    input.addr = reinterpret_cast<uint64_t>(rdmaSwapBaseAddr_);
    input.size = rdmaSwapSpaceSize_;
    input.flags = transport::REG_MR_FLAG_DRAM;
    if (transportManager_ != nullptr) {
        auto ret = transportManager_->RegisterMemoryRegion(input);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Failed to register rdma swap memory, size: " << rdmaSwapSpaceSize_);
            (void)munmap(rdmaSwapBaseAddr_, rdmaSwapSpaceSize_);
            rdmaSwapBaseAddr_ = nullptr;
            rdmaSwapSpaceSize_ = 0;
            return BM_MALLOC_FAILED;
        }
    }
    rdmaSwapMemoryAllocator_ = std::make_shared<RbtreeRangePool>((uint8_t *)rdmaSwapBaseAddr_, rdmaSwapSpaceSize_);
    inited_ = true;
    return BM_OK;
}

void HostDataOpRDMA::UnInitialize() noexcept
{
    if (!inited_) {
        return;
    }
    if (transportManager_ != nullptr && rdmaSwapBaseAddr_ != nullptr) {
        transportManager_->UnregisterMemoryRegion(reinterpret_cast<uint64_t>(rdmaSwapBaseAddr_));
    }
    if (rdmaSwapBaseAddr_ != nullptr) {
        munmap(rdmaSwapBaseAddr_, rdmaSwapSpaceSize_);
        rdmaSwapBaseAddr_ = nullptr;
    }
    rdmaSwapSpaceSize_ = 0;
    inited_ = false;
}

HostDataOpRDMA::~HostDataOpRDMA()
{
    UnInitialize();
}

void HostDataOpRDMA::TransformVa(void *&src, void *&dst, hybm_data_copy_direction direction) noexcept
{
    const auto mask = HybmVaManager::dirMask[direction];
    constexpr auto globalMask = HybmVaManager::BIT_GLOBAL_HOST | HybmVaManager::BIT_GLOBAL_DEVICE;
    if (mask & globalMask) {
        auto out = HybmVaManager::GetInstance().TransformVa(reinterpret_cast<uint64_t>(src), HVM_GVA, HVM_HVA);
        src = (out != 0) ? reinterpret_cast<void *>(out) : src;
    }
    if ((mask >> 4) & globalMask) {
        auto out = HybmVaManager::GetInstance().TransformVa(reinterpret_cast<uint64_t>(dst), HVM_GVA, HVM_HVA);
        dst = (out != 0) ? reinterpret_cast<void *>(out) : dst;
    }
}

void *HostDataOpRDMA::GetLocalMrAddr(hybm_copy_params &params, hybm_data_copy_direction direction) noexcept
{
    auto realDirection = direction;
    if (UNLIKELY(direction == HYBM_DATA_COPY_DIRECTION_AUTO)) {
        auto &vaMgr = ock::mf::HybmVaManager::GetInstance();
        realDirection =
            vaMgr.InferCopyDirection(reinterpret_cast<uint64_t>(params.src), reinterpret_cast<uint64_t>(params.dest));
    }

    // tbm: 后续使用静态断言或抽函数保证下面的判断不失效
    if (realDirection <= HYBM_LOCAL_DEVICE_TO_GLOBAL_DEVICE) {
        return params.src;
    } else {
        return params.dest;
    }
}

Result HostDataOpRDMA::DataCopy(hybm_copy_params &params, hybm_data_copy_direction direction,
                                const ExtOptions &options) noexcept
{
    BM_ASSERT_LOG_AND_RETURN(inited_, "inited_ = " << inited_, BM_NOT_INITIALIZED);
    auto ioLock = standaloneTransport_ ? standaloneTransport_->LockForCopy() : std::shared_lock<std::shared_mutex>{};
    Result ret;
    auto transformRet = TryTransformVa(params.src, params.dest, direction);
    if (transformRet != BM_OK) {
        return transformRet;
    }
    switch (direction) {
        case HYBM_LOCAL_HOST_TO_GLOBAL_HOST:
            ret = CopyHost2Gva(params.src, params.dest, params.dataSize, options);
            break;
        case HYBM_LOCAL_DEVICE_TO_GLOBAL_HOST:
            ret = CopyDevice2Gva(params.src, params.dest, params.dataSize, options);
            break;
        case HYBM_GLOBAL_HOST_TO_GLOBAL_HOST:
            ret = CopyGva2Gva(params.src, params.dest, params.dataSize, options);
            break;
        case HYBM_GLOBAL_HOST_TO_LOCAL_HOST:
            ret = CopyGva2Host(params.src, params.dest, params.dataSize, options);
            break;
        case HYBM_GLOBAL_HOST_TO_LOCAL_DEVICE:
            ret = CopyGva2Device(params.src, params.dest, params.dataSize, options);
            break;
        default:
            BM_LOG_ERROR("data copy invalid direction: " << direction);
            ret = BM_INVALID_PARAM;
    }
    return ret;
}

Result HostDataOpRDMA::DataCopyAsync(hybm_copy_params &params, hybm_data_copy_direction direction,
                                     const ExtOptions &options) noexcept
{
    BM_ASSERT_LOG_AND_RETURN(inited_, "inited_ = " << inited_, BM_NOT_INITIALIZED);
    BM_LOG_ERROR("not supported data copy async!");
    return BM_ERROR;
}

Result HostDataOpRDMA::Wait(int32_t waitId) noexcept
{
    BM_ASSERT_LOG_AND_RETURN(inited_, "inited_ = " << inited_, BM_NOT_INITIALIZED);
    return BM_OK;
}

Result HostDataOpRDMA::CopyHost2Gva(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options)
{
    if (options.destRankId == rankId_) {
        return VendorApi::Api()->Memcpy(destVA, length, srcVA, length, ACL_MEMCPY_HOST_TO_HOST);
    }

    if (transportManager_ != nullptr) {
        return SafePut(srcVA, destVA, length, options, true);
    } else {
        BM_LOG_ERROR("no transport to other ranks.");
        return BM_ERROR;
    }
}

Result HostDataOpRDMA::CopyGva2Host(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options)
{
    if (options.srcRankId == rankId_) {
        return VendorApi::Api()->Memcpy(destVA, length, srcVA, length, ACL_MEMCPY_HOST_TO_HOST);
    }

    if (transportManager_ != nullptr) {
        return SafeGet(srcVA, destVA, length, options, true);
    } else {
        BM_LOG_ERROR("no transport to other ranks.");
        return BM_ERROR;
    }
}

Result HostDataOpRDMA::CopyDevice2Gva(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options)
{
    if (options.destRankId == rankId_) {
        return VendorApi::Api()->Memcpy(destVA, length, srcVA, length, ACL_MEMCPY_DEVICE_TO_HOST);
    }

    if (transportManager_ != nullptr) {
        return SafePut(srcVA, destVA, length, options, false);
    } else {
        BM_LOG_ERROR("no transport to other ranks.");
        return BM_ERROR;
    }
}

Result HostDataOpRDMA::CopyGva2Device(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options)
{
    if (options.srcRankId == rankId_) {
        return VendorApi::Api()->Memcpy(destVA, length, srcVA, length, ACL_MEMCPY_HOST_TO_DEVICE);
    }

    if (transportManager_ != nullptr) {
        return SafeGet(srcVA, destVA, length, options, false);
    } else {
        BM_LOG_ERROR("no transport to other ranks.");
        return BM_ERROR;
    }
}

Result HostDataOpRDMA::CopyGva2Gva(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options)
{
    if (options.srcRankId == rankId_) {
        return CopyHost2Gva(srcVA, destVA, length, options);
    }

    if (options.destRankId == rankId_) {
        return CopyGva2Host(srcVA, destVA, length, options);
    }

    if (srcVA == nullptr || destVA == nullptr) {
        BM_LOG_ERROR("Invalid parameter: srcVA or destVA is null");
        return BM_INVALID_PARAM;
    }

    BM_LOG_ERROR("Not support remote gva to remote gva");
    return BM_INVALID_PARAM;
}

Result ock::mf::HostDataOpRDMA::SafePut(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options,
                                        bool isLocalHost)
{
    Result ret = 0;
    uintptr_t srcBase = reinterpret_cast<uintptr_t>(srcVA);
    uintptr_t destBase = reinterpret_cast<uintptr_t>(destVA);
    uint64_t remainingLength = length;
    uint64_t offset = 0;
    if (transportManager_->QueryHasRegistered(srcBase, length)) {
        TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_READ_REMOTE)
        ret = transportManager_->WriteRemote(options.destRankId, srcBase, destBase, length);
        TP_TRACE_END(TP_HYBM_HOST_RDMA_READ_REMOTE, ret)
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy rdma", ret);
        return ret;
    }
    if (rdmaSwapSpaceSize_ == 0) {
        BM_LOG_ERROR("Swap space is disabled and memory not registered, srcVa: " << srcBase << " destVa: " << destBase
                                                                                 << " length: " << length);
        return BM_ERROR;
    }
    while (remainingLength > 0) {
        uint64_t currentChunkSize = std::min(remainingLength, rdmaSwapSpaceSize_);
        auto tmpRdmaMemory = rdmaSwapMemoryAllocator_->Allocate(currentChunkSize);
        auto tmpHost = tmpRdmaMemory.Address();
        if (tmpHost == nullptr) {
            BM_LOG_ERROR("Failed to malloc host srcVa: " << reinterpret_cast<uintptr_t>(srcVA)
                                                         << " destVa: " << reinterpret_cast<uintptr_t>(destVA)
                                                         << " length: " << currentChunkSize);
            return BM_MALLOC_FAILED;
        }
        const void *currentSrc = reinterpret_cast<const void *>(srcBase + offset);
        void *currentDest = reinterpret_cast<void *>(destBase + offset);
        if (isLocalHost) {
            ret = VendorApi::Api()->Memcpy(tmpHost, currentChunkSize, currentSrc, currentChunkSize,
                                           ACL_MEMCPY_HOST_TO_HOST);
        } else {
            ret = VendorApi::Api()->Memcpy(tmpHost, currentChunkSize, currentSrc, currentChunkSize,
                                           ACL_MEMCPY_DEVICE_TO_HOST);
        }
        if (ret != BM_OK) {
            BM_LOG_ERROR("VendorApi::Api()->Memcpy(D2H) failed, ret: "
                         << ret << " localRankId: " << rankId_ << " destRankId: " << options.destRankId << std::hex
                         << " src: " << currentSrc << " dst: " << tmpHost << std::dec << " size: " << currentChunkSize);
            return ret;
        }
        ret = transportManager_->WriteRemote(options.destRankId, (uint64_t)tmpHost, (uint64_t)currentDest,
                                             currentChunkSize);
        if (ret != BM_OK) {
            BM_LOG_ERROR("WriteRemote failed, ret: " << ret << " localRankId: " << rankId_
                                                     << " destRankId: " << options.destRankId << std::hex
                                                     << " lAddr: " << tmpHost << " rAddr: " << currentDest << std::dec
                                                     << " size: " << currentChunkSize);
            return ret;
        }
        offset += currentChunkSize;
        remainingLength -= currentChunkSize;
    }
    return ret;
}

Result ock::mf::HostDataOpRDMA::SafeGet(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options,
                                        bool isLocalHost)
{
    Result ret = 0;
    uintptr_t srcBase = reinterpret_cast<uintptr_t>(srcVA);
    uintptr_t destBase = reinterpret_cast<uintptr_t>(destVA);
    uint64_t remainingLength = length;
    uint64_t offset = 0;
    if (transportManager_->QueryHasRegistered(destBase, length)) {
        TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_READ_REMOTE)
        ret = transportManager_->ReadRemote(options.srcRankId, destBase, srcBase, length);
        TP_TRACE_END(TP_HYBM_HOST_RDMA_READ_REMOTE, ret)
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy rdma", ret);
        return ret;
    }
    if (rdmaSwapSpaceSize_ == 0) {
        BM_LOG_ERROR("Swap space is disabled and memory not registered, srcVa: " << srcBase << " destVa: " << destBase
                                                                                 << " length: " << length);
        return BM_ERROR;
    }
    while (remainingLength > 0) {
        uint64_t currentChunkSize = std::min(remainingLength, rdmaSwapSpaceSize_);
        auto tmpRdmaMemory = rdmaSwapMemoryAllocator_->Allocate(currentChunkSize);
        auto tmpHost = tmpRdmaMemory.Address();
        if (tmpHost == nullptr) {
            BM_LOG_ERROR("Failed to malloc host srcVa: " << reinterpret_cast<uintptr_t>(srcVA)
                                                         << " destVa: " << reinterpret_cast<uintptr_t>(destVA)
                                                         << " length: " << currentChunkSize);
            return BM_MALLOC_FAILED;
        }
        const void *currentSrc = reinterpret_cast<const void *>(srcBase + offset);
        void *currentDest = reinterpret_cast<void *>(destBase + offset);
        TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_READ_REMOTE);
        ret =
            transportManager_->ReadRemote(options.srcRankId, (uint64_t)tmpHost, (uint64_t)currentSrc, currentChunkSize);
        TP_TRACE_END(TP_HYBM_HOST_RDMA_READ_REMOTE, ret);
        if (ret != BM_OK) {
            BM_LOG_ERROR("ReadRemote failed, ret: " << ret << " localRankId: " << rankId_
                                                    << " srcRankId: " << options.srcRankId << std::hex
                                                    << " lAddr: " << tmpHost << " rAddr: " << currentSrc << std::dec
                                                    << " size: " << currentChunkSize);
            return ret;
        }
        if (isLocalHost) {
            ret = VendorApi::Api()->Memcpy(currentDest, currentChunkSize, tmpHost, currentChunkSize,
                                           ACL_MEMCPY_HOST_TO_HOST);
        } else {
            ret = VendorApi::Api()->Memcpy(currentDest, currentChunkSize, tmpHost, currentChunkSize,
                                           ACL_MEMCPY_HOST_TO_DEVICE);
        }
        if (ret != BM_OK) {
            BM_LOG_ERROR("VendorApi::Api()->Memcpy(H2D) failed, ret: "
                         << ret << " localRankId: " << rankId_ << " srcRankId: " << options.srcRankId << std::hex
                         << " src: " << tmpHost << " dst: " << currentDest << std::dec
                         << " size: " << currentChunkSize);
            return ret;
        }
        offset += currentChunkSize;
        remainingLength -= currentChunkSize;
    }
    return ret;
}

Result HostDataOpRDMA::BatchDataCopy(hybm_batch_copy_params &params, hybm_data_copy_direction direction,
                                     const ExtOptions &options) noexcept
{
    BM_ASSERT_LOG_AND_RETURN(inited_, "inited_ = " << inited_, BM_NOT_INITIALIZED);
    auto ioLock = standaloneTransport_ ? standaloneTransport_->LockForCopy() : std::shared_lock<std::shared_mutex>{};
    for (uint32_t i = 0; i < params.batchSize; i++) {
        auto transformRet = TryTransformVa(params.sources[i], params.destinations[i], direction);
        if (transformRet != BM_OK) {
            return transformRet;
        }
    }
    auto ret = CopyTransformedBatch(params, direction, options);
    if (ret != BM_OK && standaloneTransport_ != nullptr) {
        // A later MR lookup can fail after earlier requests have been posted on this thread.
        transportManager_->Synchronize(rankId_);
    }
    return ret;
}

Result HostDataOpRDMA::CopyTransformedBatch(const hybm_batch_copy_params &params, hybm_data_copy_direction direction,
                                            const ExtOptions &options) noexcept
{
    Result ret;
    switch (direction) {
        case HYBM_LOCAL_DEVICE_TO_GLOBAL_HOST:
        case HYBM_LOCAL_DEVICE_TO_GLOBAL_DEVICE: {
            TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_LD_TO_GH);
            if (direction == HYBM_LOCAL_DEVICE_TO_GLOBAL_HOST) {
                ret = BatchCopyLD2GH(params.destinations, params.sources, params.dataSizes, params.batchSize, options);
            } else {
                ret = BatchCopyLD2GD(params.destinations, params.sources, params.dataSizes, params.batchSize, options);
            }
            TP_TRACE_END(TP_HYBM_HOST_RDMA_LD_TO_GH, ret);
            return ret;
        }
        case HYBM_GLOBAL_HOST_TO_LOCAL_DEVICE:
        case HYBM_GLOBAL_DEVICE_TO_LOCAL_DEVICE: {
            TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_BATCH_GH_TO_LD);
            if (direction == HYBM_GLOBAL_HOST_TO_LOCAL_DEVICE) {
                ret = BatchCopyGH2LD(params.destinations, params.sources, params.dataSizes, params.batchSize, options);
            } else {
                ret = BatchCopyGD2LD(params.destinations, params.sources, params.dataSizes, params.batchSize, options);
            }
            TP_TRACE_END(TP_HYBM_HOST_RDMA_BATCH_GH_TO_LD, ret);
            return ret;
        }
        case HYBM_LOCAL_HOST_TO_GLOBAL_HOST: {
            TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_LH_TO_GH);
            ret = BatchCopyLH2GH(params.destinations, params.sources, params.dataSizes, params.batchSize, options);
            TP_TRACE_END(TP_HYBM_HOST_RDMA_LH_TO_GH, ret);
            return ret;
        }
        case HYBM_GLOBAL_HOST_TO_LOCAL_HOST: {
            TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_BATCH_GH_TO_LH);
            ret = BatchCopyGH2LH(params.destinations, params.sources, params.dataSizes, params.batchSize, options);
            TP_TRACE_END(TP_HYBM_HOST_RDMA_BATCH_GH_TO_LH, ret);
            return ret;
        }
        case HYBM_GLOBAL_HOST_TO_GLOBAL_HOST: {
            TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_BATCH_GH_TO_GH);
            ret = BatchCopyGH2GH(params.destinations, params.sources, params.dataSizes, params.batchSize, options);
            TP_TRACE_END(TP_HYBM_HOST_RDMA_BATCH_GH_TO_GH, ret);
            return ret;
        }
        default:
            BM_LOG_ERROR("data copy invalid direction: " << direction);
            return BM_INVALID_PARAM;
    }
}

Result HostDataOpRDMA::BatchCopyLD2LH(void **hostAddrs, void **deviceAddrs, const uint64_t *counts, uint32_t batchSize,
                                      const ExtOptions &options) noexcept
{
    TP_TRACE_BEGIN(TP_HYBM_ACL_BATCH_LD_TO_LH);
    void *st = options.stream;
    Result ret = BM_OK;
    if (st == nullptr) {
        st = HybmStreamManager::GetThreadAclStream();
    }

    for (size_t i = 0; i < batchSize; ++i) {
        auto destAddr = hostAddrs[i];
        auto srcAddr = deviceAddrs[i];
        auto count = counts[i];
        ret = VendorApi::Api()->MemcpyAsync(destAddr, count, srcAddr, count, ACL_MEMCPY_DEVICE_TO_HOST, st);
        if (ret != 0) {
            BM_LOG_ERROR("MemcpyAsync(D2H) failed, ret: "
                         << ret << " i: " << i << " stream: " << reinterpret_cast<uintptr_t>(st) << std::hex
                         << " src: " << srcAddr << " dst: " << destAddr << std::dec << " size: " << count);
            return BM_DL_FUNCTION_FAILED;
        }
    }

    ret = VendorApi::Api()->SynchronizeStream(st);
    if (ret != 0) {
        BM_LOG_ERROR("aclrtSynchronizeStream failed: " << ret << " stream:" << reinterpret_cast<uintptr_t>(st));
    }
    TP_TRACE_END(TP_HYBM_ACL_BATCH_LD_TO_LH, ret);
    return ret;
}

Result HostDataOpRDMA::BatchCopyLH2LD(void **deviceAddrs, void **hostAddrs, const uint64_t *counts, uint32_t batchSize,
                                      const ExtOptions &options) noexcept
{
    TP_TRACE_BEGIN(TP_HYBM_ACL_BATCH_LH_TO_LD);
    void *st = options.stream;
    Result ret = BM_OK;
    if (st == nullptr) {
        st = HybmStreamManager::GetThreadAclStream();
    }

    for (size_t i = 0; i < batchSize; ++i) {
        auto destAddr = deviceAddrs[i];
        auto srcAddr = hostAddrs[i];
        auto count = counts[i];
        ret = VendorApi::Api()->MemcpyAsync(destAddr, count, srcAddr, count, ACL_MEMCPY_HOST_TO_DEVICE, st);
        if (ret != 0) {
            BM_LOG_ERROR("copy memory on local host to local device failed: " << ret << " stream:"
                                                                              << reinterpret_cast<uintptr_t>(st));
            return BM_DL_FUNCTION_FAILED;
        }
    }

    ret = VendorApi::Api()->SynchronizeStream(st);
    if (ret != 0) {
        BM_LOG_ERROR("aclrtSynchronizeStream failed: " << ret << " stream:" << reinterpret_cast<uintptr_t>(st));
    }
    TP_TRACE_END(TP_HYBM_ACL_BATCH_LH_TO_LD, ret);
    return ret;
}

void HostDataOpRDMA::ClassifyDataAddr(void **globalAddrs, void **localAddrs, const uint64_t *counts, uint32_t batchSize,
                                      std::unordered_map<uint32_t, CopyDescriptor> &registered,
                                      std::unordered_map<uint32_t, CopyDescriptor> &localed,
                                      std::unordered_map<uint32_t, CopyDescriptor> &notRegistered,
                                      const uint32_t globalRankId) noexcept
{
    for (size_t i = 0; i < batchSize; ++i) {
        std::unordered_map<uint32_t, CopyDescriptor> *target = nullptr;
        if (globalRankId == rankId_) {
            target = &localed;
        } else if (transportManager_ != nullptr &&
                   transportManager_->QueryHasRegistered(reinterpret_cast<uint64_t>(localAddrs[i]), counts[i])) {
            // 本地端已注册为 MR（设备侧即 HBM 经 peermem 注册），网卡可直接访问，无需 ACL 暂存中转。
            target = &registered;
        } else {
            target = &notRegistered;
        }
        auto iter = target->find(globalRankId);
        if (iter == target->end()) {
            CopyDescriptor desc{};
            desc.localAddrs.push_back(localAddrs[i]);
            desc.globalAddrs.push_back(globalAddrs[i]);
            desc.counts.push_back(counts[i]);
            target->emplace(std::make_pair(globalRankId, desc));
        } else {
            iter->second.localAddrs.push_back(localAddrs[i]);
            iter->second.globalAddrs.push_back(globalAddrs[i]);
            iter->second.counts.push_back(counts[i]);
        }
    }
}

Result HostDataOpRDMA::BatchWriteLD2RH(uint32_t rmtRankId, CopyDescriptor &rmtCopyDescriptor,
                                       const ExtOptions &options) noexcept
{
    if (rdmaSwapSpaceSize_ == 0) {
        BM_LOG_ERROR("Swap space is disabled, cannot batch write to remote host");
        return BM_ERROR;
    }
    Result ret = BM_OK;
    ExtOptions tmpOptions = options;
    tmpOptions.destRankId = rmtRankId;
    size_t batchSize = rmtCopyDescriptor.counts.size();
    std::unique_ptr<uint64_t[]> ptr(new (std::nothrow) uint64_t[batchSize * 3]);
    BM_ASSERT_LOG_AND_RETURN(ptr != nullptr, "ptr is nullptr", BM_MALLOC_FAILED);
    uint64_t batchOffset = 0;
    while (batchOffset < batchSize) {
        uint64_t currentBatchDataSize = 0;
        size_t batchEnd = batchOffset;
        while (batchEnd < batchSize &&
               currentBatchDataSize + rmtCopyDescriptor.counts[batchEnd] <= rdmaSwapSpaceSize_) {
            currentBatchDataSize += rmtCopyDescriptor.counts[batchEnd];
            ++batchEnd;
        }

        // 如果连一个都放不下，说明单个 count 太大
        if (currentBatchDataSize == 0) {
            BM_LOG_ERROR("Single count exceeds HBM_SWAP_SPACE_SIZE: " << rmtCopyDescriptor.counts[batchOffset] << " > "
                                                                      << rdmaSwapSpaceSize_);
            ret = BM_INVALID_PARAM;
            break;
        }
        auto tmpRdmaMemory = rdmaSwapMemoryAllocator_->Allocate(currentBatchDataSize);
        void *tmpHost = tmpRdmaMemory.Address();
        if (tmpHost == nullptr) {
            BM_LOG_ERROR("Failed to malloc swap length: " << currentBatchDataSize);
            ret = BM_MALLOC_FAILED;
            break;
        }

        size_t currentBatchSize = batchEnd - batchOffset;
        void **tmpRdmaAddrs = reinterpret_cast<void **>(ptr.get());
        void **tmplocalAddrs = reinterpret_cast<void **>(ptr.get() + currentBatchSize);
        uint64_t *tmpCounts = (ptr.get() + currentBatchSize + currentBatchSize);
        uint64_t offset = 0;
        for (size_t i = batchOffset; i < batchEnd; ++i) {
            tmpRdmaAddrs[i - batchOffset] = reinterpret_cast<void *>(static_cast<uint8_t *>(tmpHost) + offset);
            tmplocalAddrs[i - batchOffset] = rmtCopyDescriptor.localAddrs[i];
            tmpCounts[i - batchOffset] = rmtCopyDescriptor.counts[i];
            offset += rmtCopyDescriptor.counts[i];
        }

        ret = BatchCopyLD2LH((void **)tmpRdmaAddrs, (void **)tmplocalAddrs, tmpCounts, currentBatchSize, tmpOptions);
        if (ret != 0) {
            BM_LOG_ERROR("Failed to copy local device to swap memory: " << ret);
            return ret;
        }

        ret = InnerBatchWriteLH2RH(rmtCopyDescriptor, tmpOptions, batchOffset, batchEnd, tmpRdmaAddrs);
        if (ret != BM_OK) {
            return ret;
        }
        batchOffset = batchEnd;
    }
    return ret;
}

Result HostDataOpRDMA::BatchReadRH2LDWithoutSwap(CopyDescriptor &descriptor, size_t offset, const ExtOptions &options,
                                                 Result swapRet) noexcept
{
    if (standaloneTransport_ == nullptr) {
        BM_LOG_ERROR("Host RDMA read swap unavailable, peer=" << options.srcRankId << " offset=" << offset
                                                              << " swap size=" << rdmaSwapSpaceSize_
                                                              << " ret=" << swapRet);
        return swapRet;
    }
    for (size_t i = offset; i < descriptor.counts.size(); ++i) {
        if (!transportManager_->QueryHasRegistered(reinterpret_cast<uint64_t>(descriptor.localAddrs[i]),
                                                   descriptor.counts[i])) {
            BM_LOG_ERROR("Host RDMA read swap unavailable and HBM not registered, peer="
                         << options.srcRankId << " index=" << i << " ret=" << swapRet);
            return swapRet;
        }
    }
    BM_LOG_DEBUG("Host RDMA read using registered HBM, peer=" << options.srcRankId << " offset=" << offset
                                                              << " swap error=" << swapRet);
    return InnerBatchReadRH2LH(descriptor, options, offset, descriptor.counts.size(),
                               descriptor.localAddrs.data() + offset);
}

Result HostDataOpRDMA::BatchReadRH2LD(uint32_t rmtRankId, CopyDescriptor &rmtCopyDescriptor,
                                      const ExtOptions &options) noexcept
{
    ExtOptions tmpOptions = options;
    tmpOptions.srcRankId = rmtRankId;
    if (rdmaSwapSpaceSize_ == 0) {
        return BatchReadRH2LDWithoutSwap(rmtCopyDescriptor, 0, tmpOptions, BM_ERROR);
    }
    Result ret = BM_OK;
    size_t batchSize = rmtCopyDescriptor.counts.size();
    std::unique_ptr<uint64_t[]> ptr(new (std::nothrow) uint64_t[batchSize * 3]);
    BM_ASSERT_LOG_AND_RETURN(ptr != nullptr, "ptr is nullptr", BM_MALLOC_FAILED);
    uint64_t batchOffset = 0;
    while (batchOffset < batchSize) {
        uint64_t currentBatchDataSize = 0;
        size_t batchEnd = batchOffset;
        while (batchEnd < batchSize &&
               currentBatchDataSize + rmtCopyDescriptor.counts[batchEnd] <= rdmaSwapSpaceSize_) {
            currentBatchDataSize += rmtCopyDescriptor.counts[batchEnd];
            ++batchEnd;
        }
        if (currentBatchDataSize == 0) {
            return BatchReadRH2LDWithoutSwap(rmtCopyDescriptor, batchOffset, tmpOptions, BM_INVALID_PARAM);
        }
        auto tmpRdmaMemory = rdmaSwapMemoryAllocator_->Allocate(currentBatchDataSize);
        void *tmpHost = tmpRdmaMemory.Address();
        if (tmpHost == nullptr) {
            return BatchReadRH2LDWithoutSwap(rmtCopyDescriptor, batchOffset, tmpOptions, BM_MALLOC_FAILED);
        }
        size_t currentBatchSize = batchEnd - batchOffset;
        void **tmpRdmaAddrs = reinterpret_cast<void **>(ptr.get());
        void **tmplocalAddrs = reinterpret_cast<void **>(ptr.get() + currentBatchSize);
        uint64_t *tmpCounts = (ptr.get() + currentBatchSize + currentBatchSize);
        uint64_t offset = 0;
        for (size_t i = batchOffset; i < batchEnd; ++i) {
            tmpRdmaAddrs[i - batchOffset] = reinterpret_cast<void *>(static_cast<uint8_t *>(tmpHost) + offset);
            tmplocalAddrs[i - batchOffset] = rmtCopyDescriptor.localAddrs[i];
            tmpCounts[i - batchOffset] = rmtCopyDescriptor.counts[i];
            offset += rmtCopyDescriptor.counts[i];
        }
        ret = InnerBatchReadRH2LH(rmtCopyDescriptor, tmpOptions, batchOffset, batchEnd, tmpRdmaAddrs);
        if (ret != BM_OK) {
            return ret;
        }
        ret = BatchCopyLH2LD((void **)tmplocalAddrs, (void **)tmpRdmaAddrs, tmpCounts, currentBatchSize, tmpOptions);
        if (ret != 0) {
            BM_LOG_ERROR("Failed to copy swap memory to local device, ret: " << ret);
            break;
        }
        batchOffset = batchEnd;
    }
    return ret;
}

Result HostDataOpRDMA::BatchWriteRemote(uint32_t rmtRankId, CopyDescriptor &rmtCopyDescriptor,
                                        const ExtOptions &options) noexcept
{
    (void)options; // 调用方已完成注册分类，命中本函数的地址必然可直接访问，无需再判定
    Result ret = BM_OK;
    TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_DIRECT_SUBMIT);
    for (size_t i = 0; i < rmtCopyDescriptor.counts.size(); ++i) {
        ret = transportManager_->WriteRemoteAsync(
            rmtRankId, reinterpret_cast<uint64_t>(rmtCopyDescriptor.localAddrs[i]),
            reinterpret_cast<uint64_t>(rmtCopyDescriptor.globalAddrs[i]), rmtCopyDescriptor.counts[i]);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Direct one-sided write failed, ret: "
                         << ret << " rank: " << rankId_ << " remoteRank: " << rmtRankId << " localAddr: 0x" << std::hex
                         << rmtCopyDescriptor.localAddrs[i] << " globalAddr: 0x" << rmtCopyDescriptor.globalAddrs[i]
                         << std::dec << " size: " << rmtCopyDescriptor.counts[i]);
            return ret;
        }
    }
    TP_TRACE_END(TP_HYBM_HOST_RDMA_DIRECT_SUBMIT, ret);
    TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_DIRECT_WAIT);
    ret = transportManager_->Synchronize(rmtRankId);
    TP_TRACE_END(TP_HYBM_HOST_RDMA_DIRECT_WAIT, ret);
    return ret;
}

Result HostDataOpRDMA::BatchReadRemote(uint32_t rmtRankId, CopyDescriptor &rmtCopyDescriptor,
                                       const ExtOptions &options) noexcept
{
    (void)options; // 调用方已完成注册分类，命中本函数的地址必然可直接访问，无需再判定
    Result ret = BM_OK;
    TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_DIRECT_SUBMIT);
    for (size_t i = 0; i < rmtCopyDescriptor.counts.size(); ++i) {
        ret = transportManager_->ReadRemoteAsync(rmtRankId, reinterpret_cast<uint64_t>(rmtCopyDescriptor.localAddrs[i]),
                                                 reinterpret_cast<uint64_t>(rmtCopyDescriptor.globalAddrs[i]),
                                                 rmtCopyDescriptor.counts[i]);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Direct one-sided read failed, ret: "
                         << ret << " rank: " << rankId_ << " remoteRank: " << rmtRankId << " localAddr: 0x" << std::hex
                         << rmtCopyDescriptor.localAddrs[i] << " globalAddr: 0x" << rmtCopyDescriptor.globalAddrs[i]
                         << std::dec << " size: " << rmtCopyDescriptor.counts[i]);
            return ret;
        }
    }
    TP_TRACE_END(TP_HYBM_HOST_RDMA_DIRECT_SUBMIT, ret);
    TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_DIRECT_WAIT);
    ret = transportManager_->Synchronize(rmtRankId);
    TP_TRACE_END(TP_HYBM_HOST_RDMA_DIRECT_WAIT, ret);
    return ret;
}

Result HostDataOpRDMA::BatchCopyLD2GD(void **destinations, void **sources, const uint64_t *counts, uint32_t batchSize,
                                      const ExtOptions &options) noexcept
{
    Result ret = BM_OK;
    ExtOptions tmpOptions = options;
    std::unordered_map<uint32_t, CopyDescriptor> registered{};
    std::unordered_map<uint32_t, CopyDescriptor> localed{};
    std::unordered_map<uint32_t, CopyDescriptor> notRegistered{};
    ClassifyDataAddr(destinations, sources, counts, batchSize, registered, localed, notRegistered, options.destRankId);

    for (auto &it : localed) {
        tmpOptions.destRankId = it.first;
        ret = BatchCopyLD2LD(it.second.globalAddrs.data(), it.second.localAddrs.data(), it.second.counts.data(),
                             it.second.counts.size(), tmpOptions);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Failed to copy local device to local device ret: " << ret);
            return ret;
        }
    }
    for (auto &it : registered) {
        ret = BatchWriteRemote(it.first, it.second, options);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Failed to write local device to remote device ret: " << ret);
            return ret;
        }
    }
    for (auto &it : notRegistered) {
        ret = BatchWriteLD2RH(it.first, it.second, options);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Failed to write local device to remote host ret: " << ret);
            return ret;
        }
    }
    return ret;
}

Result HostDataOpRDMA::BatchCopyGD2LD(void **destinations, void **sources, const uint64_t *counts, uint32_t batchSize,
                                      const ExtOptions &options) noexcept
{
    Result ret = BM_OK;
    ExtOptions tmpOptions = options;
    std::unordered_map<uint32_t, CopyDescriptor> registered{};
    std::unordered_map<uint32_t, CopyDescriptor> localed{};
    std::unordered_map<uint32_t, CopyDescriptor> notRegistered{};
    ClassifyDataAddr(sources, destinations, counts, batchSize, registered, localed, notRegistered, options.srcRankId);

    for (auto &it : localed) {
        tmpOptions.srcRankId = it.first;
        ret = BatchCopyLD2LD(it.second.localAddrs.data(), it.second.globalAddrs.data(), it.second.counts.data(),
                             it.second.counts.size(), tmpOptions);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Failed to copy local device to local device ret: " << ret);
            return ret;
        }
    }
    for (auto &it : registered) {
        ret = BatchReadRemote(it.first, it.second, options);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Failed to read remote device to local device ret: " << ret);
            return ret;
        }
    }
    for (auto &it : notRegistered) {
        ret = BatchReadRH2LD(it.first, it.second, options);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Failed to read remote host to local device ret: " << ret);
            return ret;
        }
    }
    return ret;
}

Result HostDataOpRDMA::BatchCopyLD2LD(void **destAddrs, void **srcAddrs, const uint64_t *counts, uint32_t batchSize,
                                      const ExtOptions &options) noexcept
{
    void *st = options.stream;
    if (st == nullptr) {
        st = HybmStreamManager::GetThreadAclStream();
    }
    Result ret = BM_OK;
    for (size_t i = 0; i < batchSize; ++i) {
        ret = VendorApi::Api()->MemcpyAsync(destAddrs[i], counts[i], srcAddrs[i], counts[i],
                                            ACL_MEMCPY_DEVICE_TO_DEVICE, st);
        if (ret != 0) {
            BM_LOG_ERROR("MemcpyAsync(D2D) failed, ret: "
                         << ret << " i: " << i << " stream: " << reinterpret_cast<uintptr_t>(st) << std::hex
                         << " src: " << srcAddrs[i] << " dst: " << destAddrs[i] << std::dec << " size: " << counts[i]);
            return BM_DL_FUNCTION_FAILED;
        }
    }
    ret = VendorApi::Api()->SynchronizeStream(st);
    if (ret != 0) {
        BM_LOG_ERROR("aclrtSynchronizeStream failed: " << ret << " stream:" << reinterpret_cast<uintptr_t>(st));
    }
    return ret;
}

Result HostDataOpRDMA::BatchCopyLD2GH(void **destinations, void **sources, const uint64_t *counts, uint32_t batchSize,
                                      const ExtOptions &options) noexcept
{
    Result ret = BM_OK;
    ExtOptions tmpOptions = options;
    std::unordered_map<uint32_t, CopyDescriptor> registered{};
    std::unordered_map<uint32_t, CopyDescriptor> localed{};
    std::unordered_map<uint32_t, CopyDescriptor> notRegistered{};
    ClassifyDataAddr(destinations, sources, counts, batchSize, registered, localed, notRegistered, options.destRankId);

    for (auto &it : localed) {
        tmpOptions.destRankId = it.first;
        ret = BatchCopyLD2LH(it.second.globalAddrs.data(), it.second.localAddrs.data(), it.second.counts.data(),
                             it.second.counts.size(), tmpOptions);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Failed to write local device to local host ret: " << ret);
            return ret;
        }
    }

    for (auto &it : registered) {
        // 本地设备内存已注册为 MR，网卡可直接读 HBM 写远端，跳过 ACL 暂存。
        ret = BatchWriteRemote(it.first, it.second, options);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Failed to write registered local device to remote host ret: " << ret);
            return ret;
        }
    }

    for (auto &it : notRegistered) {
        ret = BatchWriteLD2RH(it.first, it.second, options);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Failed to write local device to remote host ret: " << ret);
            return ret;
        }
    }
    return ret;
}

Result HostDataOpRDMA::BatchCopyGH2LD(void **destinations, void **sources, const uint64_t *counts, uint32_t batchSize,
                                      const ExtOptions &options) noexcept
{
    Result ret = BM_OK;
    ExtOptions tmpOptions = options;
    std::unordered_map<uint32_t, CopyDescriptor> registered{};
    std::unordered_map<uint32_t, CopyDescriptor> localed{};
    std::unordered_map<uint32_t, CopyDescriptor> swapReads{};
    if (standaloneTransport_ != nullptr && options.srcRankId != rankId_ && batchSize != 0) {
        // Keep the remote batch in order. Check HBM registration only if swap is unavailable.
        auto &batch = swapReads[options.srcRankId];
        batch.localAddrs.assign(destinations, destinations + batchSize);
        batch.globalAddrs.assign(sources, sources + batchSize);
        batch.counts.assign(counts, counts + batchSize);
    } else {
        ClassifyDataAddr(sources, destinations, counts, batchSize, registered, localed, swapReads, options.srcRankId);
    }

    for (auto &it : localed) {
        tmpOptions.srcRankId = it.first;
        ret = BatchCopyLH2LD(it.second.localAddrs.data(), it.second.globalAddrs.data(), it.second.counts.data(),
                             it.second.counts.size(), tmpOptions);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Failed to copy local host to local device ret: " << ret);
            return ret;
        }
    }

    for (auto &it : registered) {
        // 本地设备内存已注册为 MR，网卡可直接写 HBM，跳过 swap 中转与 ACL 暂存。
        ret = BatchReadRemote(it.first, it.second, options);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Failed to read remote host to registered local device, ret: "
                         << ret << " localRankId: " << rankId_ << " remoteRankId: " << it.first);
            return ret;
        }
    }

    for (auto &it : swapReads) {
        ret = BatchReadRH2LD(it.first, it.second, options);
        if (ret != BM_OK) {
            BM_LOG_ERROR("Failed to read remote host to local device, ret: " << ret << " localRankId: " << rankId_
                                                                             << " remoteRankId: " << it.first);
            return ret;
        }
    }
    return ret;
}

Result HostDataOpRDMA::BatchCopyLH2LH(void **destAddrs, void **srcAddrs, const uint64_t *counts,
                                      uint32_t batchSize) noexcept
{
    Result ret = BM_OK;
    for (uint32_t i = 0; i < batchSize; ++i) {
        ret = VendorApi::Api()->Memcpy(destAddrs[i], counts[i], srcAddrs[i], counts[i], ACL_MEMCPY_HOST_TO_HOST);
        if (ret != 0) {
            BM_LOG_ERROR("Memcpy(H2H) failed, ret: " << ret << " i: " << i << std::hex << " src: " << srcAddrs[i]
                                                     << " dst: " << destAddrs[i] << std::dec << " size: " << counts[i]);
            return ret;
        }
    }
    return 0;
}

Result HostDataOpRDMA::InnerBatchReadRH2LH(const CopyDescriptor &rmtCopyDescriptor, const ExtOptions &options,
                                           uint64_t batchOffset, size_t batchEnd, void *tmpRdmaAddrs[]) const
{
    Result ret;
    TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_READ_REMOTE_ASYNC);
    Result errorCode = BM_OK;
    for (size_t i = batchOffset; i < batchEnd; ++i) {
        auto globalAddr = rmtCopyDescriptor.globalAddrs[i];
        auto tmpAddr = tmpRdmaAddrs[i - batchOffset];
        auto count = rmtCopyDescriptor.counts[i];
        TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_READ_REMOTE_ASYNC_SUBMIT);
        ret = transportManager_->ReadRemoteAsync(options.srcRankId, (uint64_t)tmpAddr, (uint64_t)globalAddr, count);
        TP_TRACE_END(TP_HYBM_HOST_RDMA_READ_REMOTE_ASYNC_SUBMIT, ret);
        if (ret != BM_OK) {
            errorCode = ret;
            BM_LOG_ERROR("Failed to Call ReadRemoteAsync ret: " << ret << " localRankId:" << rankId_
                                                                << " remoteRankId:" << options.srcRankId);
            break;
        }
    }
    TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_READ_REMOTE_ASYNC_WAIT);
    ret = transportManager_->Synchronize(options.srcRankId);
    TP_TRACE_END(TP_HYBM_HOST_RDMA_READ_REMOTE_ASYNC_WAIT, ret);
    TP_TRACE_END(TP_HYBM_HOST_RDMA_READ_REMOTE_ASYNC, ret);
    if (ret != 0) {
        BM_LOG_ERROR("Failed to sync read remote ret: " << ret);
        return ret;
    }
    if (errorCode != BM_OK) {
        return errorCode;
    }
    return ret;
}

Result HostDataOpRDMA::BatchReadRH2LH(CopyDescriptor &rmtCopyDescriptor, const ExtOptions &options) noexcept
{
    if (rdmaSwapSpaceSize_ == 0) {
        BM_LOG_ERROR("Swap space is disabled, cannot batch read from remote host");
        return BM_ERROR;
    }
    Result ret = BM_OK;
    size_t batchSize = rmtCopyDescriptor.counts.size();
    uint64_t batchOffset = 0;
    while (batchOffset < batchSize) {
        uint64_t currentBatchDataSize = 0;
        size_t batchEnd = batchOffset;
        while (batchEnd < batchSize &&
               currentBatchDataSize + rmtCopyDescriptor.counts[batchEnd] <= rdmaSwapSpaceSize_) {
            currentBatchDataSize += rmtCopyDescriptor.counts[batchEnd];
            ++batchEnd;
        }
        if (currentBatchDataSize == 0) {
            BM_LOG_ERROR("Single count exceeds HBM_SWAP_SPACE_SIZE: " << rmtCopyDescriptor.counts[batchOffset] << " > "
                                                                      << rdmaSwapSpaceSize_);
            return BM_INVALID_PARAM;
        }
        auto tmpRdmaMemory = rdmaSwapMemoryAllocator_->Allocate(currentBatchDataSize);
        void *tmpHost = tmpRdmaMemory.Address();
        if (tmpHost == nullptr) {
            BM_LOG_ERROR("Failed to malloc swap length: " << currentBatchDataSize);
            return BM_MALLOC_FAILED;
        }
        size_t currentBatchSize = batchEnd - batchOffset;
        std::vector<void *> tmpRdmaAddrs(currentBatchSize);
        std::vector<void *> tmplocalAddrs(currentBatchSize);
        std::vector<uint64_t> tmpCounts(currentBatchSize);
        uint64_t offset = 0;
        for (size_t i = batchOffset; i < batchEnd; ++i) {
            tmpRdmaAddrs[i - batchOffset] = static_cast<uint8_t *>(tmpHost) + offset;
            tmplocalAddrs[i - batchOffset] = rmtCopyDescriptor.localAddrs[i];
            tmpCounts[i - batchOffset] = rmtCopyDescriptor.counts[i];
            offset += rmtCopyDescriptor.counts[i];
        }
        ret = InnerBatchReadRH2LH(rmtCopyDescriptor, options, batchOffset, batchEnd, tmpRdmaAddrs.data());
        if (ret != BM_OK) {
            return ret;
        }
        TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_BATCH_LOCAL_COPY);
        ret = BatchCopyLH2LH(tmplocalAddrs.data(), tmpRdmaAddrs.data(), tmpCounts.data(), currentBatchSize);
        if (ret != 0) {
            BM_LOG_ERROR("Failed to copy local device to swap memory: " << ret);
            return ret;
        }
        TP_TRACE_END(TP_HYBM_HOST_RDMA_BATCH_LOCAL_COPY, ret);
        batchOffset = batchEnd;
    }
    return ret;
}

Result HostDataOpRDMA::InnerBatchWriteLH2RH(const CopyDescriptor &rmtCopyDescriptor, const ExtOptions &options,
                                            uint64_t batchOffset, size_t batchEnd, void *tmpRdmaAddrs[]) const
{
    Result ret;

    Result errorCode = BM_OK;
    for (size_t i = batchOffset; i < batchEnd; ++i) {
        auto globalAddr = rmtCopyDescriptor.globalAddrs[i];
        auto tmpAddr = tmpRdmaAddrs[i - batchOffset];
        auto count = rmtCopyDescriptor.counts[i];
        TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_WRITE_REMOTE_ASYNC_SUBMIT);
        ret = transportManager_->WriteRemoteAsync(options.destRankId, (uint64_t)tmpAddr, (uint64_t)globalAddr, count);
        TP_TRACE_END(TP_HYBM_HOST_RDMA_WRITE_REMOTE_ASYNC_SUBMIT, ret);
        if (ret != BM_OK) {
            errorCode = ret;
            BM_LOG_ERROR("Failed to call WriteRemoteAsync ret: " << ret << " localRankId:" << rankId_
                                                                 << " remoteRankId:" << options.destRankId);
            break;
        }
    }
    ret = transportManager_->Synchronize(options.destRankId);
    if (ret != 0) {
        BM_LOG_ERROR("Failed to sync write remote, ret: " << ret << " localRankId: " << rankId_
                                                          << " remoteRankId: " << options.destRankId);
        return ret;
    }
    if (errorCode != BM_OK) {
        return errorCode;
    }
    return ret;
}

Result HostDataOpRDMA::BatchWriteLH2RH(CopyDescriptor &rmtCopyDescriptor, const ExtOptions &options) noexcept
{
    if (rdmaSwapSpaceSize_ == 0) {
        BM_LOG_ERROR("Swap space is disabled, cannot batch write to remote host");
        return BM_ERROR;
    }
    Result ret = BM_OK;
    size_t batchSize = rmtCopyDescriptor.counts.size();
    uint64_t batchOffset = 0;
    while (batchOffset < batchSize) {
        uint64_t currentBatchDataSize = 0;
        size_t batchEnd = batchOffset;
        while (batchEnd < batchSize &&
               currentBatchDataSize + rmtCopyDescriptor.counts[batchEnd] <= rdmaSwapSpaceSize_) {
            currentBatchDataSize += rmtCopyDescriptor.counts[batchEnd];
            ++batchEnd;
        }
        if (currentBatchDataSize == 0) {
            BM_LOG_ERROR("Single count exceeds HBM_SWAP_SPACE_SIZE: " << rmtCopyDescriptor.counts[batchOffset] << " > "
                                                                      << rdmaSwapSpaceSize_);
            return BM_INVALID_PARAM;
        }
        auto tmpRdmaMemory = rdmaSwapMemoryAllocator_->Allocate(currentBatchDataSize);
        void *tmpHost = tmpRdmaMemory.Address();
        if (tmpHost == nullptr) {
            BM_LOG_ERROR("Failed to malloc swap length: " << currentBatchDataSize);
            return BM_MALLOC_FAILED;
        }
        size_t currentBatchSize = batchEnd - batchOffset;
        std::vector<void *> tmpRdmaAddrs(currentBatchSize);
        std::vector<void *> tmplocalAddrs(currentBatchSize);
        std::vector<uint64_t> tmpCounts(currentBatchSize);
        uint64_t offset = 0;
        for (size_t i = batchOffset; i < batchEnd; ++i) {
            tmpRdmaAddrs[i - batchOffset] = static_cast<uint8_t *>(tmpHost) + offset;
            tmplocalAddrs[i - batchOffset] = rmtCopyDescriptor.localAddrs[i];
            tmpCounts[i - batchOffset] = rmtCopyDescriptor.counts[i];
            offset += rmtCopyDescriptor.counts[i];
        }
        TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_BATCH_LOCAL_COPY);
        ret = BatchCopyLH2LH(tmpRdmaAddrs.data(), tmplocalAddrs.data(), tmpCounts.data(), currentBatchSize);
        if (ret != 0) {
            BM_LOG_ERROR("Failed to copy local device to swap memory: " << ret);
            return ret;
        }
        TP_TRACE_END(TP_HYBM_HOST_RDMA_BATCH_LOCAL_COPY, ret);

        ret = InnerBatchWriteLH2RH(rmtCopyDescriptor, options, batchOffset, batchEnd, tmpRdmaAddrs.data());
        if (ret != BM_OK) {
            return ret;
        }
        batchOffset = batchEnd;
    }
    return ret;
}

Result HostDataOpRDMA::BatchCopyLH2GH(void **gvaAddrs, void **hostAddrs, const uint64_t *counts, uint32_t batchSize,
                                      const ExtOptions &options) noexcept
{
    Result ret = BM_OK;
    if (options.destRankId == rankId_) {
        for (auto i = 0U; i < batchSize; i++) {
            auto ret =
                VendorApi::Api()->Memcpy(gvaAddrs[i], counts[i], hostAddrs[i], counts[i], ACL_MEMCPY_HOST_TO_HOST);
            if (ret != 0) {
                BM_LOG_ERROR("copy local host to GVA failed: " << ret);
                return ret;
            }
        }
    } else {
        bool registered = true;
        for (uint32_t i = 0U; i < batchSize; i++) {
            if (!transportManager_->QueryHasRegistered(reinterpret_cast<uint64_t>(hostAddrs[i]), counts[i])) {
                registered = false;
                break;
            }
        }
        if (registered) {
            ret = BatchCopyGH2GH(gvaAddrs, hostAddrs, counts, batchSize, options);
        } else {
            std::vector<void *> localAddrs;
            std::vector<void *> globalAddrs;
            std::vector<uint64_t> countArr;
            localAddrs.reserve(batchSize);
            globalAddrs.reserve(batchSize);
            countArr.reserve(batchSize);
            for (uint32_t i = 0; i < batchSize; ++i) {
                localAddrs.push_back(hostAddrs[i]);
                globalAddrs.push_back(gvaAddrs[i]);
                countArr.push_back(counts[i]);
            }
            CopyDescriptor desc{localAddrs, globalAddrs, countArr};
            ret = BatchWriteLH2RH(desc, options);
        }
    }
    if (ret != 0) {
        BM_LOG_ERROR("Failed to BatchCopyGH2LH ret: " << ret);
        return ret;
    }
    return BM_OK;
}

Result HostDataOpRDMA::BatchCopyGH2LH(void **hostAddrs, void **gvaAddrs, const uint64_t *counts, uint32_t batchSize,
                                      const ExtOptions &options) noexcept
{
    Result ret = BM_OK;
    if (options.srcRankId == rankId_) {
        TP_TRACE_BEGIN(TP_HYBM_HOST_RDMA_BATCH_LH_TO_LH);
        ret = BatchCopyLH2LH(hostAddrs, gvaAddrs, counts, batchSize);
        TP_TRACE_END(TP_HYBM_HOST_RDMA_BATCH_LH_TO_LH, ret);
    } else {
        bool registered = true;
        for (uint32_t i = 0U; i < batchSize; i++) {
            if (!transportManager_->QueryHasRegistered(reinterpret_cast<uint64_t>(hostAddrs[i]), counts[i])) {
                registered = false;
                break;
            }
        }
        if (registered) {
            ret = BatchCopyGH2GH(hostAddrs, gvaAddrs, counts, batchSize, options);
        } else {
            CopyDescriptor desc{};
            desc.localAddrs.reserve(batchSize);
            desc.globalAddrs.reserve(batchSize);
            desc.counts.reserve(batchSize);
            for (uint32_t i = 0; i < batchSize; ++i) {
                desc.localAddrs.push_back(hostAddrs[i]);
                desc.globalAddrs.push_back(gvaAddrs[i]);
                desc.counts.push_back(counts[i]);
            }
            ret = BatchReadRH2LH(desc, options);
        }
    }
    if (ret != 0) {
        BM_LOG_ERROR("Failed to BatchCopyGH2LH ret: " << ret);
        return ret;
    }
    return BM_OK;
}

Result HostDataOpRDMA::BatchCopyGH2GH(void **destAddrs, void **srcAddrs, const uint64_t *counts, uint32_t batchSize,
                                      const ExtOptions &options) noexcept
{
    Result ret = BM_OK;
    bool isPut = options.srcRankId == rankId_;
    Result errorCode = BM_OK;

    CopyDescriptor smallIoDes;
    CopyDescriptor bigIoDes;
    for (auto i = 0U; i < batchSize; i++) {
        if (counts[i] <= SMALL_IO_LIMIT_SIZE) {
            smallIoDes.localAddrs.emplace_back(srcAddrs[i]);
            smallIoDes.globalAddrs.emplace_back(destAddrs[i]);
            smallIoDes.counts.emplace_back(counts[i]);
        } else {
            bigIoDes.localAddrs.emplace_back(srcAddrs[i]);
            bigIoDes.globalAddrs.emplace_back(destAddrs[i]);
            bigIoDes.counts.emplace_back(counts[i]);
        }
    }

    if (!smallIoDes.counts.empty()) {
        if (isPut) {
            ret = transportManager_->WriteRemoteBatchAsync(options.destRankId, smallIoDes);
        } else {
            ret = transportManager_->ReadRemoteBatchAsync(options.srcRankId, smallIoDes);
        }
    }
    if (ret == 0) {
        for (auto i = 0U; i < bigIoDes.counts.size(); i++) {
            if (isPut) {
                ret = transportManager_->WriteRemoteAsync(
                    options.destRankId, reinterpret_cast<uint64_t>(bigIoDes.localAddrs[i]),
                    reinterpret_cast<uint64_t>(bigIoDes.globalAddrs[i]), bigIoDes.counts[i]);
            } else {
                ret = transportManager_->ReadRemoteAsync(
                    options.srcRankId, reinterpret_cast<uint64_t>(bigIoDes.globalAddrs[i]),
                    reinterpret_cast<uint64_t>(bigIoDes.localAddrs[i]), bigIoDes.counts[i]);
            }
            if (ret != 0) {
                errorCode = ret;
                BM_LOG_ERROR("Failed to submit host rdma task, ret: " << ret << " srcRank:" << options.srcRankId
                                                                      << " destRank:" << options.destRankId
                                                                      << " length:" << counts[i]);
                break;
            }
        }
    } else {
        BM_LOG_ERROR("Failed to submit host rdma task, ret: " << ret << " srcRank:" << options.srcRankId
                                                              << " destRank:" << options.destRankId);
        errorCode = ret;
    }

    ret = transportManager_->Synchronize(isPut ? options.destRankId : options.srcRankId);
    if (ret != 0) {
        BM_LOG_ERROR("Failed to sync host rdma tasks, ret: " << ret);
        return ret;
    }
    if (errorCode != BM_OK) {
        return errorCode;
    }
    return ret;
}
