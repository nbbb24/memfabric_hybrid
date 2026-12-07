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
#include "hybm_data_op_device_rdma.h"

#include <sys/mman.h>
#include <algorithm>
#include <cerrno>
#include <utility>
#include <vector>
#include "vendor/vendor_api.h"
#include "vendor/ascend/dl_hal_api.h"
#include "hybm_def.h"
#include "hybm_define.h"
#include "hybm_logger.h"
#include "hybm_types.h"
#include "hybm_ptracer.h"
#include "hybm_gva.h"
#include "hybm_stream_manager.h"
#include "hybm_va_manager.h"
#include "mf_env_define.h"
#include "mf_env_util.h"

namespace {
constexpr uint64_t RDMA_SWAP_SPACE_SIZE = 0;
constexpr uint64_t SWAP_SLOT_BYTES = 8ULL * ock::mf::MB;
constexpr uint64_t SWAP_ALIGNMENT = 4096ULL;
constexpr uint64_t HOST_SWAP_PAGE_BYTES = 2ULL * ock::mf::MB;
constexpr uint64_t MAX_URMA_SWAP_ITEM_BYTES = 128ULL * ock::mf::KB;
} // namespace

namespace ock {
namespace mf {
// clang-format off
static hybm_mem_type HybmDirectionSrcMemType[HYBM_DATA_COPY_DIRECTION_BUTT] = {
    HYBM_MEM_TYPE_HOST,
    HYBM_MEM_TYPE_HOST,
    HYBM_MEM_TYPE_DEVICE,
    HYBM_MEM_TYPE_DEVICE,
    HYBM_MEM_TYPE_HOST,
    HYBM_MEM_TYPE_HOST,
    HYBM_MEM_TYPE_HOST,
    HYBM_MEM_TYPE_HOST,
    HYBM_MEM_TYPE_DEVICE,
    HYBM_MEM_TYPE_DEVICE,
    HYBM_MEM_TYPE_DEVICE,
    HYBM_MEM_TYPE_DEVICE,
    HYBM_MEM_TYPE_BUTT
};
static hybm_mem_type HybmDirectionDestMemType[HYBM_DATA_COPY_DIRECTION_BUTT] = {
    HYBM_MEM_TYPE_HOST,
    HYBM_MEM_TYPE_DEVICE,
    HYBM_MEM_TYPE_HOST,
    HYBM_MEM_TYPE_DEVICE,
    HYBM_MEM_TYPE_HOST,
    HYBM_MEM_TYPE_DEVICE,
    HYBM_MEM_TYPE_HOST,
    HYBM_MEM_TYPE_DEVICE,
    HYBM_MEM_TYPE_HOST,
    HYBM_MEM_TYPE_DEVICE,
    HYBM_MEM_TYPE_HOST,
    HYBM_MEM_TYPE_DEVICE,
    HYBM_MEM_TYPE_BUTT
};
// clang-format on

DataOpDeviceRDMA::DataOpDeviceRDMA(uint32_t rankId, std::shared_ptr<transport::TransportManager> tm) noexcept
    : rankId_{rankId}, transportManager_{std::move(tm)}
{}

Result DataOpDeviceRDMA::Initialize() noexcept
{
    if (inited_) {
        return BM_OK;
    }
    localCopy_ = std::make_unique<HybmLocalCopyWrapper>();
    isA5_ = VendorApi::Api()->GetSocName() == AscendSocType::ASCEND_950;
    useHcomm_ = isA5_ ? true : MfEnvUtil::GetOptionalUintOrDefault(env::MF_HYBM_RDMA_USE_HCOMM, 0u) != 0u;
    rdmaSwapSpaceSize_ =
        MfEnvUtil::GetOptionalUintOrDefault(env::MF_HYBM_RDMA_SWAP_SPACE_SIZE, RDMA_SWAP_SPACE_SIZE) * MB;
    if (useHcomm_ && rdmaSwapSpaceSize_ == 0) {
        BM_LOG_ERROR("invalid MF_HYBM_RDMA_SWAP_SPACE_SIZE, rankId: " << rankId_ << " sizeMiB: " << rdmaSwapSpaceSize_
                                                                      << " useHcomm: " << useHcomm_
                                                                      << " isA5: " << isA5_);
        return BM_INVALID_PARAM;
    }
    auto ret = isA5_ ? PrepareA5SwapMemory() : PrepareSwapMemory();
    if (ret != BM_OK) {
        UnInitialize();
        return ret;
    }
    (void)InitLocalCopyWrapper();
    inited_ = true;
    return BM_OK;
}

Result DataOpDeviceRDMA::InitLocalCopyWrapper() noexcept
{
    if (rdmaSwapBaseAddr_ == nullptr) {
        return BM_OK;
    }
    hybm_lcopy_config_t config{};
    config.deviceId = HybmGetInitedLogicDeviceId();
    config.link = isA5_ ? HYBM_COPY_BY_URMA : HYBM_COPY_DEFAULT;
    config.hostAddr = rdmaSwapBaseAddr_;
    config.hostSize = rdmaSwapSpaceSize_;
    const auto ret = localCopy_->Init(config);
    if (ret != BM_OK) {
        BM_LOG_WARN("local copy engine init failed, rankId: " << rankId_ << " link: " << config.link
                                                              << " ret: " << ret);
    }
    BM_LOG_INFO("local copy initialized, rankId: " << rankId_);
    return BM_OK;
}

void DataOpDeviceRDMA::UnInitialize() noexcept
{
    inited_ = false;
    localCopy_.reset();
    FreeSwapMemory();
    FreeHbmSwapMemory();
}

void DataOpDeviceRDMA::TransformVa(void *&src, void *&dst, hybm_data_copy_direction direction) noexcept
{
    const auto mask = HybmVaManager::dirMask[direction];
    constexpr auto globalMask = HybmVaManager::BIT_GLOBAL_HOST | HybmVaManager::BIT_GLOBAL_DEVICE;
    uint32_t srcType = HybmDirectionSrcMemType[direction] == HYBM_MEM_TYPE_HOST ? HVM_HVA : HVM_DVA;
    if (mask & globalMask) {
        auto out = HybmVaManager::GetInstance().TransformVa(reinterpret_cast<uint64_t>(src), HVM_GVA, srcType);
        src = (out != 0) ? reinterpret_cast<void *>(out) : src;
    }
    uint32_t dstType = HybmDirectionDestMemType[direction] == HYBM_MEM_TYPE_HOST ? HVM_HVA : HVM_DVA;
    if ((mask >> 4) & globalMask) {
        auto out = HybmVaManager::GetInstance().TransformVa(reinterpret_cast<uint64_t>(dst), HVM_GVA, dstType);
        dst = (out != 0) ? reinterpret_cast<void *>(out) : dst;
    }
}

Result DataOpDeviceRDMA::RegisterSwapMemory(void *address, uint64_t size, uint32_t flags)
{
    if (transportManager_ == nullptr) {
        return BM_OK;
    }
    transport::TransportMemoryRegion region;
    region.addr = reinterpret_cast<uint64_t>(address);
    region.size = size;
    region.flags = flags;
    const auto ret = transportManager_->RegisterMemoryRegion(region);
    if (ret != BM_OK) {
        BM_LOG_ERROR("swap registration failed, rankId: " << rankId_ << " addr: " << address << " size: " << size
                                                          << " flags: " << flags << " ret: " << ret);
        return BM_MALLOC_FAILED;
    }
    BM_LOG_INFO("RDMA swap ready, rankId: " << rankId_ << " addr: " << address << " size: " << size
                                            << " flags: " << flags);
    return BM_OK;
}

Result DataOpDeviceRDMA::PrepareSwapMemory()
{
    if (rdmaSwapSpaceSize_ == 0) {
        return BM_OK;
    }
    auto ret = AllocSwapMemory();
    if (ret != BM_OK) {
        return ret;
    }
    const auto flags = isA5_ ? transport::REG_MR_FLAG_DRAM : transport::REG_MR_FLAG_ACL_DRAM;
    ret = RegisterSwapMemory(rdmaSwapBaseAddr_, rdmaSwapSpaceSize_, flags);
    if (ret != BM_OK) {
        return ret;
    }
    rdmaSwapMemoryAllocator_ =
        std::make_shared<RbtreeRangePool>(static_cast<uint8_t *>(rdmaSwapBaseAddr_), rdmaSwapSpaceSize_);
    return BM_OK;
}

Result DataOpDeviceRDMA::PrepareHbmSwapMemory()
{
    if (rdmaSwapSpaceSize_ == 0) {
        return BM_OK;
    }
    constexpr uint32_t policy = ACL_MEM_MALLOC_HUGE_FIRST | ACL_MEM_TYPE_HIGH_BAND_WIDTH;
    auto ret = VendorApi::Api()->Malloc(&hbmSwapBaseAddr_, rdmaSwapSpaceSize_, policy);
    if (ret != BM_OK || hbmSwapBaseAddr_ == nullptr) {
        BM_LOG_ERROR("HBM swap allocation failed, rankId: " << rankId_ << " size: " << rdmaSwapSpaceSize_
                                                            << " ret: " << ret);
        return ret != BM_OK ? ret : BM_MALLOC_FAILED;
    }
    ret = RegisterSwapMemory(hbmSwapBaseAddr_, rdmaSwapSpaceSize_, transport::REG_MR_FLAG_HBM);
    if (ret != BM_OK) {
        return ret;
    }
    hbmSwapMemoryAllocator_ =
        std::make_unique<RbtreeRangePool>(static_cast<uint8_t *>(hbmSwapBaseAddr_), rdmaSwapSpaceSize_);
    return BM_OK;
}

Result DataOpDeviceRDMA::PrepareA5SwapMemory()
{
    if (rdmaSwapSpaceSize_ == 0) {
        return BM_OK;
    }
    auto ret = PrepareSwapMemory();
    if (ret != BM_OK) {
        return ret;
    }
    ret = PrepareHbmSwapMemory();
    if (ret != BM_OK) {
        return ret;
    }
    return BM_OK;
}

void DataOpDeviceRDMA::FreeHbmSwapMemory()
{
    if (hbmSwapBaseAddr_ == nullptr) {
        return;
    }
    if (transportManager_ != nullptr && hbmSwapMemoryAllocator_ != nullptr) {
        const auto ret = transportManager_->UnregisterMemoryRegion(reinterpret_cast<uint64_t>(hbmSwapBaseAddr_));
        if (ret != BM_OK) {
            BM_LOG_ERROR("HBM swap unregister failed, rankId: " << rankId_ << " addr: " << hbmSwapBaseAddr_
                                                                << " size: " << rdmaSwapSpaceSize_ << " ret: " << ret);
            return;
        }
    }
    hbmSwapMemoryAllocator_.reset();
    const auto ret = VendorApi::Api()->Free(hbmSwapBaseAddr_);
    if (ret != BM_OK) {
        BM_LOG_ERROR("HBM swap free failed, rankId: " << rankId_ << " addr: " << hbmSwapBaseAddr_
                                                      << " size: " << rdmaSwapSpaceSize_ << " ret: " << ret);
        return;
    }
    hbmSwapBaseAddr_ = nullptr;
}

Result DataOpDeviceRDMA::AllocSwapMemory()
{
    void *ptr = nullptr;
    const auto mapSize = (rdmaSwapSpaceSize_ + HOST_SWAP_PAGE_BYTES - 1U) & ~(HOST_SWAP_PAGE_BYTES - 1U);
    if (isA5_) {
        ptr = mmap(nullptr, mapSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB, -1, 0);
        const bool useTransparentHugePages = ptr == MAP_FAILED;
        if (useTransparentHugePages) {
            BM_LOG_WARN("hugetlb mapping unavailable, fall back to transparent huge page, rankId: "
                        << rankId_ << " size: " << mapSize << " errno: " << errno);
            ptr = mmap(nullptr, mapSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        }
        if (ptr == MAP_FAILED) {
            BM_LOG_ERROR("mmap host swap failed, rankId: " << rankId_ << " size: " << mapSize << " errno: " << errno);
            return BM_MALLOC_FAILED;
        }
    } else {
        uint64_t allocFlag = MEM_HOST | MEM_TYPE_DDR | MEM_PAGE_HUGE;
        int ret = DlHalApi::HalMemAlloc(&ptr, rdmaSwapSpaceSize_, allocFlag);
        if (ret != 0) {
            BM_LOG_ERROR("Failed to HalMemAlloc rdma swap memory, rankId: "
                         << rankId_ << " size: " << rdmaSwapSpaceSize_ << " flag: " << std::hex << allocFlag << std::dec
                         << " ret:" << ret);
            return BM_MALLOC_FAILED;
        }
    }

    const auto freeHostSwap = [&]() {
        const auto freeRet = isA5_ ? munmap(ptr, mapSize) : DlHalApi::HalMemFree(ptr);
        if (freeRet != BM_OK) {
            const auto error = isA5_ ? errno : freeRet;
            BM_LOG_ERROR((isA5_ ? "swap rollback munmap failed" : "swap rollback HalMemFree failed")
                         << ", rankId: " << rankId_ << " addr: " << ptr
                         << " size: " << (isA5_ ? mapSize : rdmaSwapSpaceSize_) << " error: " << error);
        }
    };
    const auto deviceId = HybmGetInitedLogicDeviceId();
    void *output = nullptr;
    auto ret = DlHalApi::HalHostRegister(ptr, rdmaSwapSpaceSize_, HOST_MEM_MAP_DEV, deviceId, &output);
    if (ret != 0) {
        BM_LOG_ERROR("swap HalHostRegister failed, rankId: " << rankId_ << " addr: " << ptr
                                                             << " size: " << rdmaSwapSpaceSize_
                                                             << " deviceId: " << deviceId << " ret: " << ret);
        freeHostSwap();
        return ret;
    }
    ret =
        HybmVaManager::GetInstance().AddVaInfo({0, reinterpret_cast<uint64_t>(output), reinterpret_cast<uint64_t>(ptr),
                                                rdmaSwapSpaceSize_, HYBM_MEM_TYPE_HOST});
    if (ret != 0) {
        BM_LOG_ERROR("add va info failed, rankId: " << rankId_ << " va: " << ptr << " size: " << rdmaSwapSpaceSize_
                                                    << " ret: " << ret);
        const auto unregisterRet = DlHalApi::HalHostUnregisterEx(ptr, deviceId, HOST_MEM_MAP_DEV);
        if (unregisterRet != BM_OK) {
            BM_LOG_ERROR("swap rollback HalHostUnregisterEx failed, rankId: "
                         << rankId_ << " addr: " << ptr << " size: " << rdmaSwapSpaceSize_ << " deviceId: " << deviceId
                         << " ret: " << unregisterRet);
        }
        freeHostSwap();
        return ret;
    }
    rdmaSwapBaseAddr_ = ptr;
    return BM_OK;
}

void DataOpDeviceRDMA::FreeSwapMemory()
{
    if (rdmaSwapBaseAddr_ == nullptr) {
        return;
    }
    if (transportManager_ != nullptr && rdmaSwapMemoryAllocator_ != nullptr) {
        const auto ret = transportManager_->UnregisterMemoryRegion(reinterpret_cast<uint64_t>(rdmaSwapBaseAddr_));
        if (ret != BM_OK) {
            BM_LOG_ERROR("Failed to unregister swap memory, rankId: " << rankId_ << " addr: " << rdmaSwapBaseAddr_
                                                                      << " size: " << rdmaSwapSpaceSize_
                                                                      << " ret: " << ret);
            return;
        }
    }
    auto ret = DlHalApi::HalHostUnregisterEx(rdmaSwapBaseAddr_, HybmGetInitedLogicDeviceId(), HOST_MEM_MAP_DEV);
    if (ret != BM_OK) {
        BM_LOG_ERROR("swap HalHostUnregisterEx failed, rankId: " << rankId_ << " addr: " << rdmaSwapBaseAddr_
                                                                 << " size: " << rdmaSwapSpaceSize_ << " ret: " << ret);
    }
    const auto mapSize = (rdmaSwapSpaceSize_ + HOST_SWAP_PAGE_BYTES - 1U) & ~(HOST_SWAP_PAGE_BYTES - 1U);
    ret = isA5_ ? munmap(rdmaSwapBaseAddr_, mapSize) : DlHalApi::HalMemFree(rdmaSwapBaseAddr_);
    if (ret != BM_OK) {
        BM_LOG_ERROR((isA5_ ? "unmap host swap failed" : "swap HalMemFree failed")
                     << ", rankId: " << rankId_ << " addr: " << rdmaSwapBaseAddr_
                     << " size: " << (isA5_ ? mapSize : rdmaSwapSpaceSize_) << " ret: " << (isA5_ ? errno : ret));
    }
    HybmVaManager::GetInstance().RemoveOneVaInfo(reinterpret_cast<uint64_t>(rdmaSwapBaseAddr_), HVM_HVA);
    rdmaSwapBaseAddr_ = nullptr;
    rdmaSwapMemoryAllocator_.reset();
}

DataOpDeviceRDMA::~DataOpDeviceRDMA()
{
    UnInitialize();
}

Result DataOpDeviceRDMA::DataCopy(hybm_copy_params &params, hybm_data_copy_direction direction,
                                  const ock::mf::ExtOptions &options) noexcept
{
    Result ret;
    auto transformRet = TryTransformVa(params.src, params.dest, direction);
    if (transformRet != BM_OK) {
        return transformRet;
    }
    switch (direction) {
        case HYBM_LOCAL_HOST_TO_GLOBAL_HOST: {
            TP_TRACE_BEGIN(TP_HYBM_RDMA_LH_TO_GH);
            ret = CopyLH2GH(params.src, params.dest, params.dataSize, options);
            TP_TRACE_END(TP_HYBM_RDMA_LH_TO_GH, ret);
            break;
        }
        case HYBM_LOCAL_HOST_TO_GLOBAL_DEVICE: {
            TP_TRACE_BEGIN(TP_HYBM_RDMA_LH_TO_GD);
            ret = CopyLH2GD(params.src, params.dest, params.dataSize, options);
            TP_TRACE_END(TP_HYBM_RDMA_LH_TO_GD, ret);
            break;
        }
        case HYBM_LOCAL_DEVICE_TO_GLOBAL_HOST: {
            TP_TRACE_BEGIN(TP_HYBM_RDMA_LD_TO_GH);
            ret = CopyLD2GH(params.src, params.dest, params.dataSize, options);
            TP_TRACE_END(TP_HYBM_RDMA_LD_TO_GH, ret);
            break;
        }
        case HYBM_LOCAL_DEVICE_TO_GLOBAL_DEVICE: {
            TP_TRACE_BEGIN(TP_HYBM_RDMA_LD_TO_GD);
            ret = CopyLD2GD(params.src, params.dest, params.dataSize, options);
            TP_TRACE_END(TP_HYBM_RDMA_LD_TO_GD, ret);
            break;
        }
        case HYBM_GLOBAL_DEVICE_TO_GLOBAL_DEVICE: {
            TP_TRACE_BEGIN(TP_HYBM_RDMA_GD_TO_GD);
            ret = CopyGD2GD(params.src, params.dest, params.dataSize, options);
            TP_TRACE_END(TP_HYBM_RDMA_GD_TO_GD, ret);
            break;
        }
        case HYBM_GLOBAL_DEVICE_TO_GLOBAL_HOST: {
            TP_TRACE_BEGIN(TP_HYBM_RDMA_GD_TO_GH);
            ret = CopyGD2GH(params.src, params.dest, params.dataSize, options);
            TP_TRACE_END(TP_HYBM_RDMA_GD_TO_GH, ret);
            break;
        }
        case HYBM_GLOBAL_HOST_TO_GLOBAL_DEVICE: {
            TP_TRACE_BEGIN(TP_HYBM_RDMA_GH_TO_GD);
            ret = CopyGH2GD(params.src, params.dest, params.dataSize, options);
            TP_TRACE_END(TP_HYBM_RDMA_GH_TO_GD, ret);
            break;
        }
        case HYBM_GLOBAL_HOST_TO_GLOBAL_HOST: {
            TP_TRACE_BEGIN(TP_HYBM_RDMA_GH_TO_GH);
            ret = CopyGH2GH(params.src, params.dest, params.dataSize, options);
            TP_TRACE_END(TP_HYBM_RDMA_GH_TO_GH, ret);
            break;
        }
        case HYBM_GLOBAL_HOST_TO_LOCAL_HOST: {
            TP_TRACE_BEGIN(TP_HYBM_RDMA_GH_TO_LH);
            ret = CopyGH2LH(params.src, params.dest, params.dataSize, options);
            TP_TRACE_END(TP_HYBM_RDMA_GH_TO_LH, ret);
            break;
        }
        case HYBM_GLOBAL_DEVICE_TO_LOCAL_HOST: {
            TP_TRACE_BEGIN(TP_HYBM_RDMA_GD_TO_LH);
            ret = CopyGD2LH(params.src, params.dest, params.dataSize, options);
            TP_TRACE_END(TP_HYBM_RDMA_GD_TO_LH, ret);
            break;
        }
        case HYBM_GLOBAL_HOST_TO_LOCAL_DEVICE: {
            TP_TRACE_BEGIN(TP_HYBM_RDMA_GH_TO_LD);
            ret = CopyGH2LD(params.src, params.dest, params.dataSize, options);
            TP_TRACE_END(TP_HYBM_RDMA_GH_TO_LD, ret);
            break;
        }
        case HYBM_GLOBAL_DEVICE_TO_LOCAL_DEVICE: {
            TP_TRACE_BEGIN(TP_HYBM_RDMA_GD_TO_LD);
            ret = CopyGD2LD(params.src, params.dest, params.dataSize, options);
            TP_TRACE_END(TP_HYBM_RDMA_GD_TO_LD, ret);
            break;
        }
        default:
            BM_LOG_ERROR("data copy invalid direction: " << direction);
            ret = BM_INVALID_PARAM;
    }
    return ret;
}

Result DataOpDeviceRDMA::CopyLH2LH(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    auto ret = localCopy_->Copy(destVA, srcVA, length, HYBM_COPY_HOST_TO_HOST);
    if (ret != BM_OK) {
        BM_LOG_ERROR("AclrtMemcpy failed, ret: " << ret << " Src=" << VaToInfo(srcVA) << " dest=" << VaToInfo(destVA)
                                                 << " length=" << length);
        return BM_DL_FUNCTION_FAILED;
    }
    return BM_OK;
}
Result DataOpDeviceRDMA::CopyLD2LD(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    auto ret = localCopy_->Copy(destVA, srcVA, length, HYBM_COPY_DEVICE_TO_DEVICE);
    if (ret != BM_OK) {
        BM_LOG_ERROR("AclrtMemcpy failed, ret: " << ret << " Src=" << VaToInfo(srcVA) << " dest=" << VaToInfo(destVA)
                                                 << " length=" << length);
        return BM_DL_FUNCTION_FAILED;
    }
    return BM_OK;
}

Result DataOpDeviceRDMA::CopyLH2LD(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    auto ret = localCopy_->Copy(destVA, srcVA, length, HYBM_COPY_HOST_TO_DEVICE);
    if (ret != BM_OK) {
        BM_LOG_ERROR("AclrtMemcpy failed, ret: " << ret << " Src=" << VaToInfo(srcVA) << " dest=" << VaToInfo(destVA)
                                                 << " length=" << length);
        return BM_DL_FUNCTION_FAILED;
    }
    return BM_OK;
}

Result DataOpDeviceRDMA::CopyLD2LH(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    auto ret = localCopy_->Copy(destVA, srcVA, length, HYBM_COPY_DEVICE_TO_HOST);
    if (ret != BM_OK) {
        BM_LOG_ERROR("AclrtMemcpy failed, ret: " << ret << " Src=" << VaToInfo(srcVA) << " dest=" << VaToInfo(destVA)
                                                 << " length=" << length);
        return BM_DL_FUNCTION_FAILED;
    }
    return BM_OK;
}

Result DataOpDeviceRDMA::CopyLH2GH(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    Result ret;
    if (options.destRankId == rankId_) {
        ret = CopyLH2LH(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    } else {
        ret = SafePut(srcVA, destVA, length, options, true);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    }
    return ret;
}

Result DataOpDeviceRDMA::CopyLH2GD(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    Result ret;
    if (options.destRankId == rankId_) {
        ret = CopyLH2LD(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    } else {
        // dest 在对端：本地 host→本地 device（swap）→ RDMA 写到对端
        ret = SafePut(srcVA, destVA, length, options, true);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    }
    return ret;
}

Result DataOpDeviceRDMA::CopyLD2GH(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    Result ret;
    if (options.destRankId == rankId_) {
        ret = CopyLD2LH(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    } else {
        ret = SafePut(srcVA, destVA, length, options, false);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    }
    return ret;
}

Result DataOpDeviceRDMA::CopyLD2GD(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    Result ret;
    if (options.destRankId == rankId_) {
        ret = CopyLD2LD(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    } else {
        ret = SafePut(srcVA, destVA, length, options, false);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    }
    return ret;
}

Result DataOpDeviceRDMA::CopyRDMA(const void *srcVA, void *destVA, uint64_t length,
                                  const ock::mf::ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    auto src = reinterpret_cast<uint64_t>(srcVA);
    auto dest = reinterpret_cast<uint64_t>(destVA);
    Result ret;
    if (options.srcRankId == rankId_) {
        ret = transportManager_->WriteRemote(options.destRankId, src, dest, length);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to write src to dest", ret);
    } else if (options.destRankId == rankId_) {
        ret = transportManager_->ReadRemote(options.srcRankId, dest, src, length);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to read src to dest", ret);
    } else {
        BM_LOG_ERROR("Invalid param, local rank:" << rankId_ << ", srcId: " << options.srcRankId
                                                  << ", dstId: " << options.destRankId);
        return BM_INVALID_PARAM;
    }
    return ret;
}

Result DataOpDeviceRDMA::CopyGH2GH(const void *srcVA, void *destVA, uint64_t length,
                                   const ock::mf::ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    Result ret;
    if (options.srcRankId == rankId_ && options.destRankId == rankId_) {
        ret = CopyLH2LH(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    } else if (options.srcRankId == rankId_) {
        ret = SafePut(srcVA, destVA, length, options, true);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy global host source", ret);
    } else if (options.destRankId == rankId_) {
        ret = SafeGet(srcVA, destVA, length, options, true);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK,
                                 "Failed to copy global host destination, srcRank: "
                                     << options.srcRankId << " dstRank: " << options.destRankId
                                     << " length: " << length,
                                 ret);
    } else {
        BM_LOG_ERROR("global host copy has no local endpoint, srcRank:" << options.srcRankId
                                                                        << " dstRank:" << options.destRankId);
        return BM_INVALID_PARAM;
    }
    return ret;
}

Result DataOpDeviceRDMA::CopyGD2GH(const void *srcVA, void *destVA, uint64_t length,
                                   const ock::mf::ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    Result ret;
    if (options.srcRankId == rankId_ && options.destRankId == rankId_) {
        ret = CopyLD2LH(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    } else {
        ret = CopyRDMA(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to rdma src to dest", ret);
    }
    return ret;
}
Result DataOpDeviceRDMA::CopyGH2GD(const void *srcVA, void *destVA, uint64_t length,
                                   const ock::mf::ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    Result ret;
    if (options.srcRankId == rankId_ && options.destRankId == rankId_) {
        ret = CopyLH2LD(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    } else {
        ret = CopyRDMA(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to rdma src to dest", ret);
    }
    return ret;
}

Result DataOpDeviceRDMA::CopyGD2GD(const void *srcVA, void *destVA, uint64_t length,
                                   const ock::mf::ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    Result ret;
    if (options.srcRankId == rankId_ && options.destRankId == rankId_) {
        ret = CopyLD2LD(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    } else {
        ret = CopyRDMA(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to rdma src to dest", ret);
    }
    return ret;
}

Result DataOpDeviceRDMA::CopyGH2LH(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    Result ret;
    if (options.srcRankId == rankId_) {
        ret = CopyLH2LH(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    } else {
        ret = SafeGet(srcVA, destVA, length, options, true);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    }
    return ret;
}

Result DataOpDeviceRDMA::CopyGD2LH(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    Result ret;
    if (options.srcRankId == rankId_) {
        ret = CopyLD2LH(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    } else {
        ret = SafeGet(srcVA, destVA, length, options, true);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    }
    return ret;
}

Result DataOpDeviceRDMA::CopyGH2LD(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    Result ret;
    if (options.srcRankId == rankId_) {
        ret = CopyLH2LD(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    } else {
        ret = SafeGet(srcVA, destVA, length, options, false);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    }
    return ret;
}

Result DataOpDeviceRDMA::CopyGD2LD(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options) noexcept
{
    BM_LOG_DEBUG("SrcVA=" << VaToInfo(srcVA) << ", destVA=" << VaToInfo(destVA) << ", length=" << length);
    Result ret;
    if (options.srcRankId == rankId_) {
        ret = CopyLD2LD(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    } else {
        ret = SafeGet(srcVA, destVA, length, options, false);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to dest", ret);
    }
    return ret;
}

Result DataOpDeviceRDMA::DataCopyAsync(hybm_copy_params &params, hybm_data_copy_direction direction,
                                       const ExtOptions &options) noexcept
{
    BM_LOG_ERROR("DataOpDeviceRDMA::DataCopyAsync Not Supported!");
    return BM_ERROR;
}

Result DataOpDeviceRDMA::Wait(int32_t waitId) noexcept
{
    // Since DataOpDeviceRDMA::DataCopyAsync is not supported, Wait should do nothing for now.
    return BM_OK;
}

Result DataOpDeviceRDMA::BatchMergedWrite(hybm_batch_copy_params &swapParams, hybm_data_copy_direction direction,
                                          void **remote, const ExtOptions &options) noexcept
{
    int32_t ret;
    // Batch copy local data to swap memory
    if (HybmDirectionSrcMemType[direction] == HYBM_MEM_TYPE_HOST) {
        ret = BatchDataCopyLocalSync(swapParams, ACL_MEMCPY_HOST_TO_HOST, options);
    } else {
        ret = BatchDataCopyLocalBatch(swapParams, ACL_MEMCPY_DEVICE_TO_HOST, options);
    }
    if (ret != BM_OK) {
        BM_LOG_ERROR("Failed to copy local data to swap memory: " << ret);
        return ret;
    }

    // Batch RDMA write from swap to remote, merge contiguous remote addresses
    Result errorCode = BM_OK;
    size_t segStart = 0;
    while (segStart < swapParams.batchSize) {
        size_t segEnd = segStart + 1;
        while (segEnd < swapParams.batchSize &&
               reinterpret_cast<uintptr_t>(remote[segEnd]) ==
                   reinterpret_cast<uintptr_t>(remote[segEnd - 1]) + swapParams.dataSizes[segEnd - 1]) {
            ++segEnd;
        }
        uint64_t mergedSize = 0;
        for (size_t k = segStart; k < segEnd; ++k) {
            mergedSize += swapParams.dataSizes[k];
        }
        ret = transportManager_->WriteRemoteAsync(options.destRankId,
                                                  reinterpret_cast<uint64_t>(swapParams.destinations[segStart]),
                                                  reinterpret_cast<uint64_t>(remote[segStart]), mergedSize);
        if (ret != BM_OK) {
            errorCode = ret;
            BM_LOG_ERROR("Failed to write swap to remote ret: " << ret << " localRankId:" << rankId_
                                                                << " remoteRankId:" << options.destRankId);
            break;
        }
        segStart = segEnd;
    }
    ret = transportManager_->Synchronize(options.destRankId);
    if (ret != 0) {
        BM_LOG_ERROR("Failed to sync write remote, ret: " << ret << " localRankId: " << rankId_
                                                          << " remoteRankId: " << options.destRankId);
        return ret;
    }
    return errorCode;
}

Result DataOpDeviceRDMA::BatchMergedRead(hybm_batch_copy_params &swapParams, hybm_data_copy_direction direction,
                                         void **remote, const ExtOptions &options) noexcept
{
    Result errorCode = BM_OK;
    int32_t ret;
    size_t segStart = 0;
    while (segStart < swapParams.batchSize) {
        size_t segEnd = segStart + 1;
        while (segEnd < swapParams.batchSize &&
               reinterpret_cast<uintptr_t>(remote[segEnd]) ==
                   reinterpret_cast<uintptr_t>(remote[segEnd - 1]) + swapParams.dataSizes[segEnd - 1]) {
            ++segEnd;
        }
        uint64_t mergedSize = 0;
        for (size_t k = segStart; k < segEnd; ++k) {
            mergedSize += swapParams.dataSizes[k];
        }
        ret = transportManager_->ReadRemoteAsync(options.srcRankId,
                                                 reinterpret_cast<uint64_t>(swapParams.sources[segStart]),
                                                 reinterpret_cast<uint64_t>(remote[segStart]), mergedSize);
        if (ret != BM_OK) {
            errorCode = ret;
            BM_LOG_ERROR("Failed to read remote to swap ret: " << ret << " localRankId:" << rankId_
                                                               << " remoteRankId:" << options.srcRankId);
            break;
        }
        segStart = segEnd;
    }
    ret = transportManager_->Synchronize(options.srcRankId);
    if (ret != 0) {
        BM_LOG_ERROR("Failed to sync read remote, ret: " << ret << " localRankId: " << rankId_
                                                         << " remoteRankId: " << options.srcRankId);
        return ret;
    }
    if (errorCode != BM_OK) {
        return errorCode;
    }

    if (HybmDirectionDestMemType[direction] == HYBM_MEM_TYPE_HOST) {
        ret = BatchDataCopyLocalSync(swapParams, ACL_MEMCPY_HOST_TO_HOST, options);
    } else {
        ret = BatchDataCopyLocalBatch(swapParams, ACL_MEMCPY_HOST_TO_DEVICE, options);
    }
    return ret;
}

Result DataOpDeviceRDMA::BatchDataCopyDefault(hybm_batch_copy_params &params, hybm_data_copy_direction direction,
                                              const ExtOptions &options) noexcept
{
    if (rdmaSwapMemoryAllocator_ == nullptr) {
        BM_LOG_ERROR("rdmaSwapMemoryAllocator_ is not initialized, cannot perform default batch copy, swap space size: "
                     << rdmaSwapSpaceSize_);
        return BM_ERROR;
    }
    Result ret = BM_OK;
    TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_DEFAULT);

    bool isWrite = (direction <= HYBM_LOCAL_DEVICE_TO_GLOBAL_DEVICE);
    size_t batchSize = params.batchSize;

    uint64_t batchOffset = 0;
    while (batchOffset < batchSize) {
        uint64_t currentBatchDataSize = 0;
        size_t batchEnd = batchOffset;
        while (batchEnd < batchSize && currentBatchDataSize + params.dataSizes[batchEnd] <= rdmaSwapSpaceSize_) {
            currentBatchDataSize += params.dataSizes[batchEnd];
            ++batchEnd;
        }

        if (currentBatchDataSize == 0) {
            BM_LOG_ERROR("Single count exceeds RDMA_SWAP_SPACE_SIZE: " << params.dataSizes[batchOffset] << " > "
                                                                       << rdmaSwapSpaceSize_);
            ret = BM_INVALID_PARAM;
            break;
        }

        // 按当前 batch 实际大小申请 swap，而不是一次性申请整个 swap 池：
        // 整池申请在并发传输时会被第一个请求占满，其余请求 Allocate 失败（error -3）。
        // AllocatedElement 是 RAII，出本次循环作用域自动 Release。
        auto tmpRdmaMemory = rdmaSwapMemoryAllocator_->Allocate(currentBatchDataSize);
        void *tmpHost = tmpRdmaMemory.Address();
        if (tmpHost == nullptr) {
            BM_LOG_ERROR("Failed to malloc swap length: " << currentBatchDataSize);
            TP_TRACE_END(TP_HYBM_RDMA_BATCH_DEFAULT, BM_MALLOC_FAILED);
            return BM_MALLOC_FAILED;
        }

        size_t currentBatchSize = batchEnd - batchOffset;
        std::vector<void *> tmpSwapAddrs(currentBatchSize);
        std::vector<void *> tmpLocalAddrs(currentBatchSize);
        std::vector<uint64_t> tmpCounts(currentBatchSize);
        uint64_t offset = 0;
        for (size_t i = batchOffset; i < batchEnd; ++i) {
            tmpSwapAddrs[i - batchOffset] = static_cast<uint8_t *>(tmpHost) + offset;
            tmpLocalAddrs[i - batchOffset] = (isWrite ? params.sources[i] : params.destinations[i]);
            tmpCounts[i - batchOffset] = params.dataSizes[i];
            offset += params.dataSizes[i];
        }

        if (isWrite) {
            hybm_batch_copy_params swapParams = {tmpLocalAddrs.data(), tmpSwapAddrs.data(), tmpCounts.data(),
                                                 static_cast<uint32_t>(currentBatchSize)};
            TP_TRACE_BEGIN(TP_HYBM_RDMA_MERGE_WRITE);
            ret = BatchMergedWrite(swapParams, direction, &params.destinations[batchOffset], options);
            TP_TRACE_END(TP_HYBM_RDMA_MERGE_WRITE, ret);
        } else {
            hybm_batch_copy_params swapParams = {tmpSwapAddrs.data(), tmpLocalAddrs.data(), tmpCounts.data(),
                                                 static_cast<uint32_t>(currentBatchSize)};
            TP_TRACE_BEGIN(TP_HYBM_RDMA_MERGE_READ);
            ret = BatchMergedRead(swapParams, direction, &params.sources[batchOffset], options);
            TP_TRACE_END(TP_HYBM_RDMA_MERGE_READ, ret);
        }
        if (ret != BM_OK) {
            break;
        }
        batchOffset = batchEnd;
    }

    TP_TRACE_END(TP_HYBM_RDMA_BATCH_DEFAULT, ret);
    BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "[BatchDataCopy] Failed to copy src to dest", ret);
    return BM_OK;
}

Result DataOpDeviceRDMA::BatchCopyLH2GD(hybm_batch_copy_params &params, const ExtOptions &options) noexcept
{
    return BatchCopyWrite(params, options, HYBM_LOCAL_HOST_TO_GLOBAL_DEVICE);
}

Result DataOpDeviceRDMA::BatchCopyGD2LH(hybm_batch_copy_params &params, const ExtOptions &options) noexcept
{
    return BatchCopyRead(params, options, HYBM_GLOBAL_DEVICE_TO_LOCAL_HOST);
}

Result DataOpDeviceRDMA::BatchDataCopyLocal(hybm_batch_copy_params &params, int32_t direction,
                                            const ock::mf::ExtOptions &options) noexcept
{
    switch (direction) {
        case HYBM_LOCAL_HOST_TO_GLOBAL_HOST:
        case HYBM_GLOBAL_HOST_TO_GLOBAL_HOST:
        case HYBM_GLOBAL_HOST_TO_LOCAL_HOST:
            return BatchDataCopyLocalSync(params, ACL_MEMCPY_HOST_TO_HOST, options);
        case HYBM_LOCAL_DEVICE_TO_GLOBAL_DEVICE:
        case HYBM_GLOBAL_DEVICE_TO_GLOBAL_DEVICE:
        case HYBM_GLOBAL_DEVICE_TO_LOCAL_DEVICE:
            return BatchDataCopyLocalAsync(params, ACL_MEMCPY_DEVICE_TO_DEVICE, options);
        case HYBM_LOCAL_HOST_TO_GLOBAL_DEVICE:
        case HYBM_GLOBAL_HOST_TO_GLOBAL_DEVICE:
            return BatchDataCopyLocalAsync(params, ACL_MEMCPY_HOST_TO_DEVICE, options);
        case HYBM_GLOBAL_DEVICE_TO_GLOBAL_HOST:
        case HYBM_GLOBAL_DEVICE_TO_LOCAL_HOST:
            return BatchDataCopyLocalAsync(params, ACL_MEMCPY_DEVICE_TO_HOST, options);
        case HYBM_GLOBAL_HOST_TO_LOCAL_DEVICE:
            return BatchDataCopyLocalBatch(params, ACL_MEMCPY_HOST_TO_DEVICE, options);
        case HYBM_LOCAL_DEVICE_TO_GLOBAL_HOST:
            return BatchDataCopyLocalBatch(params, ACL_MEMCPY_DEVICE_TO_HOST, options);
        default:
            BM_LOG_ERROR("Failed to BatchDataCopyLocal not support direct:" << direction);
            return -1;
    }
}

Result DataOpDeviceRDMA::BatchDataCopyLocalSync(hybm_batch_copy_params &params, int32_t direction,
                                                const ExtOptions &options) noexcept
{
    for (size_t i = 0; i < params.batchSize; ++i) {
        auto destAddr = params.destinations[i];
        auto srcAddr = params.sources[i];
        auto count = params.dataSizes[i];
        auto ret = localCopy_->Copy(destAddr, srcAddr, count, direction);
        if (ret != 0) {
            BM_LOG_ERROR("localCopy Copy failed, ret: " << ret << " direct: " << direction << std::hex
                                                        << " src: " << srcAddr << " dst: " << destAddr << std::dec
                                                        << " size: " << count);
            return BM_DL_FUNCTION_FAILED;
        }
    }
    return BM_OK;
}

Result DataOpDeviceRDMA::BatchDataCopyLocalAsync(hybm_batch_copy_params &params, int32_t direction,
                                                 const ExtOptions &options) noexcept
{
    if (params.batchSize == 0U) {
        return BM_OK;
    }
    auto *stream = options.stream != nullptr ? options.stream : HybmStreamManager::GetThreadAclStream();
    if (stream == nullptr) {
        BM_LOG_ERROR("stream unavailable, rankId: " << rankId_ << " direction: " << direction
                                                    << " batchSize: " << params.batchSize);
        return BM_DL_FUNCTION_FAILED;
    }
    std::vector<const void *> sources(params.sources, params.sources + params.batchSize);
    const auto submitRet = localCopy_->BatchCopyAsync(params.destinations, sources.data(), params.dataSizes,
                                                      params.batchSize, direction, stream);
    const auto syncRet = HybmLocalCopyWrapper::Synchronize(stream);
    return submitRet != BM_OK ? submitRet : syncRet;
}

Result DataOpDeviceRDMA::BatchDataCopyLocalBatch(hybm_batch_copy_params &params, int32_t direction,
                                                 const ExtOptions &options) noexcept
{
    if (params.batchSize == 0U) {
        return BM_OK;
    }
    auto *stream = options.stream != nullptr ? options.stream : HybmStreamManager::GetThreadAclStream();
    if (stream == nullptr) {
        BM_LOG_ERROR("stream unavailable, rankId: " << rankId_ << " direction: " << direction
                                                    << " batchSize: " << params.batchSize);
        return BM_DL_FUNCTION_FAILED;
    }
    std::vector<const void *> sources(params.sources, params.sources + params.batchSize);
    return localCopy_->BatchCopy(params.destinations, sources.data(), params.dataSizes, params.batchSize, direction,
                                 stream);
}

namespace {
// 把一条 (local, global, size) 追加到按 rank 聚合的描述符表。
void AppendCopyDescriptor(std::unordered_map<uint32_t, CopyDescriptor> &target, uint32_t rank, void *local,
                          void *global, uint64_t count)
{
    auto iter = target.find(rank);
    if (iter == target.end()) {
        CopyDescriptor desc{};
        desc.localAddrs.push_back(local);
        desc.globalAddrs.push_back(global);
        desc.counts.push_back(count);
        target.emplace(rank, std::move(desc));
        return;
    }
    iter->second.localAddrs.push_back(local);
    iter->second.globalAddrs.push_back(global);
    iter->second.counts.push_back(count);
}

// 已注册区间缓存：命中缓存区间直接判定已注册，跨出区间才查一次注册表。
// 只做加速，不依赖地址连续或同批同 MR；不支持区间查询的传输层退回逐条查询。
class RegisteredRangeCache {
public:
    RegisteredRangeCache(transport::TransportManager *manager, bool enabled) noexcept
        : manager_(manager), enabled_(enabled),
          rangeQuery_(enabled && manager_ != nullptr && manager_->SupportsRegisteredRange())
    {}

    bool IsRegistered(uint64_t addr, uint64_t size) noexcept
    {
        if (!enabled_) {
            return false;
        }
        if (!rangeQuery_) {
            return manager_->QueryHasRegistered(addr, size);
        }
        if (haveRange_ && addr >= begin_ && addr <= end_ && size <= end_ - addr) {
            return true;
        }
        uint64_t begin = 0U;
        uint64_t end = 0U;
        if (!manager_->QueryRegisteredRange(addr, size, begin, end)) {
            return false;
        }
        begin_ = begin;
        end_ = end;
        haveRange_ = true;
        return true;
    }

private:
    transport::TransportManager *manager_{nullptr};
    bool enabled_{false};
    bool rangeQuery_{false};
    uint64_t begin_{0U};
    uint64_t end_{0U};
    bool haveRange_{false};
};
} // namespace

void DataOpDeviceRDMA::ClassifyDataAddr(void **globalAddrs, void **localAddrs, const uint64_t *counts,
                                        uint32_t batchSize, std::unordered_map<uint32_t, CopyDescriptor> &registered,
                                        std::unordered_map<uint32_t, CopyDescriptor> &localed,
                                        std::unordered_map<uint32_t, CopyDescriptor> &notRegistered,
                                        uint32_t globalRankId) noexcept
{
    // 逐条 QueryHasRegistered 每次都要加锁查注册表。支持返回 MR 区间的传输层可缓存命中区间：
    // 地址仍在区间内就直接判定已注册，跨出区间才重新查询，不依赖地址连续或同批同 MR。
    RegisteredRangeCache rangeCache(transportManager_.get(), !useHcomm_);
    for (size_t i = 0; i < batchSize; ++i) {
        void *local = localAddrs[i];
        void *global = globalAddrs[i];
        if (globalRankId == rankId_) {
            AppendCopyDescriptor(localed, globalRankId, local, global, counts[i]);
            continue;
        }
        if (rangeCache.IsRegistered(reinterpret_cast<uint64_t>(local), counts[i])) {
            AppendCopyDescriptor(registered, globalRankId, local, global, counts[i]);
        } else {
            AppendCopyDescriptor(notRegistered, globalRankId, local, global, counts[i]);
        }
    }
}

Result DataOpDeviceRDMA::BatchCopyWrite(hybm_batch_copy_params &params, const ExtOptions &options,
                                        hybm_data_copy_direction direction) noexcept
{
    auto ret = 0;
    ExtOptions tmpOptions = options;
    std::unordered_map<uint32_t, CopyDescriptor> localed{};
    std::unordered_map<uint32_t, CopyDescriptor> registered{};
    std::unordered_map<uint32_t, CopyDescriptor> notRegistered{};
    uint64_t totalBytes = 0;
    for (uint32_t i = 0; i < params.batchSize; ++i) {
        totalBytes += params.dataSizes[i];
    }
    // 记录本批字节数；×1000 与 memcache 侧 TP_MMC_LOCAL_BATCH_GET_SIZE 口径一致，dump 的 us 列即 KB。
    TP_TRACE_RECORD(TP_HYBM_RDMA_BATCH_BYTES, totalBytes * 1000ULL, 0);
    TP_TRACE_BEGIN(TP_HYBM_RDMA_CLASSIFY);
    ClassifyDataAddr(params.destinations, params.sources, params.dataSizes, params.batchSize, registered, localed,
                     notRegistered, options.destRankId);
    TP_TRACE_END(TP_HYBM_RDMA_CLASSIFY, 0);

    // 先写异步
    std::set<uint32_t> asyncSubmittedRanks{};
    TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_REG_COPY);
    for (auto &it : registered) {
        // 整批一次提交（只 fence 一次）。逐笔 WriteRemoteAsync 会把「提交 + 等一个网络往返」的
        // 固定开销叠加成 N 倍；批量后 N 笔只付一个往返（it.second 就是按 rank 分好的 CopyDescriptor）。
        ret = transportManager_->WriteRemoteBatchAsync(it.first, it.second);
        if (ret != BM_OK) {
            for (uint32_t r : asyncSubmittedRanks) {
                transportManager_->Synchronize(r);
            }
            BM_LOG_ERROR("Failed to batch write, ret: " << ret << " localRankId: " << rankId_ << " remoteRankId: "
                                                        << it.first << " batchSize: " << it.second.counts.size());
            return ret;
        }
        asyncSubmittedRanks.insert(it.first);
    }
    // 再写本地
    for (auto &it : localed) {
        hybm_batch_copy_params localParams = {it.second.localAddrs.data(), it.second.globalAddrs.data(),
                                              it.second.counts.data(), static_cast<uint32_t>(it.second.counts.size())};
        tmpOptions.destRankId = it.first;
        TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_LOCAL);
        ret = BatchDataCopyLocal(localParams, direction, tmpOptions);
        TP_TRACE_END(TP_HYBM_RDMA_BATCH_LOCAL, ret);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "write local failed:", ret);
    }
    // 再写未注册
    for (auto &it : notRegistered) {
        hybm_batch_copy_params notParams = {it.second.localAddrs.data(), it.second.globalAddrs.data(),
                                            it.second.counts.data(), static_cast<uint32_t>(it.second.counts.size())};
        tmpOptions.destRankId = it.first;
        ret = BatchDataCopyDefault(notParams, direction, tmpOptions);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "write default failed:", ret);
    }
    // 再等异步
    for (auto &it : registered) {
        TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_WAIT_W);
        ret = transportManager_->Synchronize(it.first);
        TP_TRACE_END(TP_HYBM_RDMA_BATCH_WAIT_W, ret);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to Synchronize", ret);
    }
    TP_TRACE_END(TP_HYBM_RDMA_BATCH_REG_COPY, ret);
    return BM_OK;
}

Result DataOpDeviceRDMA::BatchCopyRead(hybm_batch_copy_params &params, const ExtOptions &options,
                                       hybm_data_copy_direction direction) noexcept
{
    auto ret = 0;
    ExtOptions tmpOptions = options;
    std::unordered_map<uint32_t, CopyDescriptor> localed{};
    std::unordered_map<uint32_t, CopyDescriptor> registered{};
    std::unordered_map<uint32_t, CopyDescriptor> notRegistered{};
    uint64_t totalBytes = 0;
    for (uint32_t i = 0; i < params.batchSize; ++i) {
        totalBytes += params.dataSizes[i];
    }
    // 记录本批字节数；×1000 与 memcache 侧 TP_MMC_LOCAL_BATCH_GET_SIZE 口径一致，dump 的 us 列即 KB。
    TP_TRACE_RECORD(TP_HYBM_RDMA_BATCH_BYTES, totalBytes * 1000ULL, 0);
    TP_TRACE_BEGIN(TP_HYBM_RDMA_CLASSIFY);
    ClassifyDataAddr(params.sources, params.destinations, params.dataSizes, params.batchSize, registered, localed,
                     notRegistered, options.srcRankId);
    TP_TRACE_END(TP_HYBM_RDMA_CLASSIFY, 0);

    // 先写异步
    std::set<uint32_t> asyncSubmittedRanks{};
    for (auto &it : registered) {
        // 同 BatchCopyWrite：整批一次提交（只 fence 一次），不再逐笔 ReadRemoteAsync。
        ret = transportManager_->ReadRemoteBatchAsync(it.first, it.second);
        if (ret != BM_OK) {
            for (uint32_t r : asyncSubmittedRanks) {
                transportManager_->Synchronize(r);
            }
            BM_LOG_ERROR("Failed to batch read, ret: " << ret << " localRankId: " << rankId_ << " remoteRankId: "
                                                       << it.first << " batchSize: " << it.second.counts.size());
            return ret;
        }
        asyncSubmittedRanks.insert(it.first);
    }
    // 再写本地
    for (auto &it : localed) {
        hybm_batch_copy_params localParams = {it.second.globalAddrs.data(), it.second.localAddrs.data(),
                                              it.second.counts.data(), static_cast<uint32_t>(it.second.counts.size())};
        tmpOptions.destRankId = it.first;
        TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_LOCAL);
        ret = BatchDataCopyLocal(localParams, direction, tmpOptions);
        TP_TRACE_END(TP_HYBM_RDMA_BATCH_LOCAL, ret);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "read local failed:", ret);
    }
    // 再写未注册
    for (auto &it : notRegistered) {
        hybm_batch_copy_params notParams = {it.second.globalAddrs.data(), it.second.localAddrs.data(),
                                            it.second.counts.data(), static_cast<uint32_t>(it.second.counts.size())};
        tmpOptions.srcRankId = it.first;
        ret = BatchDataCopyDefault(notParams, direction, tmpOptions);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "write default failed:", ret);
    }
    // 再等异步
    for (auto &it : registered) {
        TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_WAIT_R);
        ret = transportManager_->Synchronize(it.first);
        TP_TRACE_END(TP_HYBM_RDMA_BATCH_WAIT_R, ret);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to Synchronize", ret);
    }
    return BM_OK;
}

DataOpDeviceRDMA::SwapBatch DataOpDeviceRDMA::PrepareSwapBatch(const hybm_batch_copy_params &params, bool isWrite,
                                                               uint8_t *base, uint64_t capacity, uint32_t &cursor)
{
    SwapBatch batch;
    batch.begin = cursor;
    uint64_t offset = 0;
    while (cursor < params.batchSize && cursor - batch.begin < HYBM_LCOPY_MAX_BATCH &&
           params.dataSizes[cursor] <= capacity - offset) {
        const auto size = params.dataSizes[cursor];
        auto *swap = base + offset;
        batch.sources.push_back(isWrite ? params.sources[cursor] : swap);
        batch.destinations.push_back(isWrite ? swap : params.destinations[cursor]);
        auto *remote = isWrite ? params.destinations[cursor] : params.sources[cursor];
        if (!batch.remote.counts.empty() &&
            reinterpret_cast<uintptr_t>(batch.remote.globalAddrs.back()) + batch.remote.counts.back() ==
                reinterpret_cast<uintptr_t>(remote)) {
            batch.remote.counts.back() += size;
        } else {
            batch.remote.localAddrs.push_back(swap);
            batch.remote.globalAddrs.push_back(remote);
            batch.remote.counts.push_back(size);
        }
        offset += size;
        ++cursor;
    }
    batch.end = cursor;
    return batch;
}

Result DataOpDeviceRDMA::TransferSwapBatch(const SwapBatch &batch, bool isWrite, uint32_t remoteRank)
{
    TP_TRACE_BEGIN(TP_HYBM_SWAP_REMOTE_TRANSFER);
    auto ret = isWrite ? transportManager_->WriteRemoteBatchAsync(remoteRank, batch.remote)
                       : transportManager_->ReadRemoteBatchAsync(remoteRank, batch.remote);
    if (ret != BM_OK) {
        BM_LOG_ERROR("swap remote submit failed, rankId: "
                     << rankId_ << " remoteRankId: " << remoteRank << " isWrite: " << isWrite
                     << " begin: " << batch.begin << " end: " << batch.end << " count: " << batch.remote.counts.size()
                     << " ret: " << ret);
    }
    const auto syncResult = transportManager_->Synchronize(remoteRank);
    if (syncResult != BM_OK) {
        BM_LOG_ERROR("swap remote synchronize failed, rankId: " << rankId_ << " remoteRankId: " << remoteRank
                                                                << " isWrite: " << isWrite << " begin: " << batch.begin
                                                                << " end: " << batch.end << " submitRet: " << ret
                                                                << " ret: " << syncResult);
    }
    ret = ret != BM_OK ? ret : syncResult;
    TP_TRACE_END(TP_HYBM_SWAP_REMOTE_TRANSFER, ret);
    return ret;
}

Result DataOpDeviceRDMA::RunDirectSwapBatch(const hybm_batch_copy_params &params, bool isWrite, uint32_t remoteRank,
                                            AllocatedElement &memory, uint32_t &cursor, void *stream)
{
    TP_TRACE_BEGIN(TP_HYBM_SWAP_PREPARE);
    auto batch = PrepareSwapBatch(params, isWrite, memory.Address(), memory.Size(), cursor);
    TP_TRACE_END(TP_HYBM_SWAP_PREPARE, BM_OK);
    const auto count = batch.end - batch.begin;
    if (!isWrite) {
        const auto ret = TransferSwapBatch(batch, false, remoteRank);
        if (ret != BM_OK) {
            return ret;
        }
    }
    auto ret = localCopy_->BatchCopy(batch.destinations.data(), batch.sources.data(), params.dataSizes + batch.begin,
                                     count, isWrite ? HYBM_COPY_DEVICE_TO_HOST : HYBM_COPY_HOST_TO_DEVICE, stream);
    if (ret != BM_OK) {
        BM_LOG_ERROR("direct swap local copy failed, rankId: "
                     << rankId_ << " remoteRankId: " << remoteRank << " isWrite: " << isWrite << " count: " << count
                     << " begin: " << batch.begin << " end: " << batch.end << " stream: " << stream << " ret: " << ret);
        return ret;
    }
    return isWrite ? TransferSwapBatch(batch, true, remoteRank) : BM_OK;
}

Result DataOpDeviceRDMA::RunDirectSingleShot(const hybm_batch_copy_params &params, bool isWrite, uint32_t remoteRank,
                                             uint64_t totalBytes, void *stream, bool &handled)
{
    handled = false;
    if (totalBytes == 0 || totalBytes > rdmaSwapSpaceSize_ || params.batchSize > HYBM_LCOPY_MAX_BATCH) {
        return BM_OK;
    }
    TP_TRACE_BEGIN(TP_HYBM_SWAP_ALLOC);
    auto memory = rdmaSwapMemoryAllocator_->Allocate(totalBytes);
    TP_TRACE_END(TP_HYBM_SWAP_ALLOC, memory.Address() != nullptr ? BM_OK : BM_MALLOC_FAILED);
    if (memory.Address() == nullptr) {
        BM_LOG_WARN("direct swap single-shot allocation failed, fall back to chunks, localRank: "
                    << rankId_ << " remoteRankId: " << remoteRank << " total: " << totalBytes);
        return BM_OK;
    }
    handled = true;
    uint32_t cursor = 0U;
    TP_TRACE_BEGIN(TP_HYBM_SWAP_COPY);
    auto ret = RunDirectSwapBatch(params, isWrite, remoteRank, memory, cursor, stream);
    TP_TRACE_END(TP_HYBM_SWAP_COPY, ret);
    if (ret == BM_OK && cursor != params.batchSize) {
        BM_LOG_ERROR("direct swap single-shot cursor mismatch, localRank: " << rankId_ << " cursor: " << cursor
                                                                            << " batchSize: " << params.batchSize);
        ret = BM_INVALID_PARAM;
    }
    return ret;
}

Result DataOpDeviceRDMA::ResolveDirectChunkSize(const hybm_batch_copy_params &params, uint64_t &chunkSize)
{
    const auto slotCapacity = rdmaSwapSpaceSize_ & ~(SWAP_ALIGNMENT - 1);
    if (slotCapacity == 0) {
        BM_LOG_ERROR("direct swap slot capacity is zero, localRank: " << rankId_
                                                                      << " swapSize: " << rdmaSwapSpaceSize_);
        return BM_INVALID_PARAM;
    }
    chunkSize = std::min(SWAP_SLOT_BYTES, slotCapacity);
    for (uint32_t index = 0; index < params.batchSize; ++index) {
        if (params.dataSizes[index] > slotCapacity) {
            BM_LOG_ERROR("direct swap item exceeds slot capacity, localRank: " << rankId_ << " index: " << index
                                                                               << " size: " << params.dataSizes[index]
                                                                               << " slotCapacity: " << slotCapacity);
            return BM_INVALID_PARAM;
        }
        chunkSize = std::max(chunkSize, (params.dataSizes[index] + SWAP_ALIGNMENT - 1) & ~(SWAP_ALIGNMENT - 1));
    }
    return BM_OK;
}

Result DataOpDeviceRDMA::BatchCopyViaSwapDirect(hybm_batch_copy_params &params, hybm_data_copy_direction direction,
                                                const ExtOptions &options) noexcept
{
    if (params.batchSize == 0U) {
        return BM_OK;
    }
    const bool isWrite = direction == HYBM_LOCAL_DEVICE_TO_GLOBAL_HOST;
    const auto remoteRank = isWrite ? options.destRankId : options.srcRankId;
    if (transportManager_ == nullptr || rdmaSwapMemoryAllocator_ == nullptr || localCopy_ == nullptr) {
        BM_LOG_ERROR("direct swap resources unavailable, rankId: "
                     << rankId_ << " remoteRankId: " << remoteRank << " direction: " << direction
                     << " batchSize: " << params.batchSize << " swapSize: " << rdmaSwapSpaceSize_ << " hasTransport: "
                     << (transportManager_ != nullptr) << " hasAllocator: " << (rdmaSwapMemoryAllocator_ != nullptr)
                     << " hasLocalCopy: " << (localCopy_ != nullptr));
        return BM_ERROR;
    }
    auto *stream = options.stream != nullptr ? options.stream : HybmStreamManager::GetThreadAclStream();
    if (stream == nullptr) {
        BM_LOG_ERROR("direct swap stream unavailable, rankId: " << rankId_ << " remoteRankId: " << remoteRank
                                                                << " batchSize: " << params.batchSize);
        return BM_DL_FUNCTION_FAILED;
    }
    uint64_t totalBytes = 0;
    for (uint32_t index = 0; index < params.batchSize; ++index) {
        totalBytes += params.dataSizes[index];
    }
    bool handled = false;
    auto ret = RunDirectSingleShot(params, isWrite, remoteRank, totalBytes, stream, handled);
    if (handled) {
        return ret;
    }
    uint64_t chunkSize = 0;
    ret = ResolveDirectChunkSize(params, chunkSize);
    if (ret != BM_OK) {
        return ret;
    }
    TP_TRACE_BEGIN(TP_HYBM_SWAP_ALLOC);
    auto memory = rdmaSwapMemoryAllocator_->Allocate(chunkSize);
    TP_TRACE_END(TP_HYBM_SWAP_ALLOC, memory.Address() != nullptr ? BM_OK : BM_MALLOC_FAILED);
    if (memory.Address() == nullptr) {
        BM_LOG_ERROR("direct swap allocation failed, rankId: " << rankId_ << " remoteRankId: " << remoteRank
                                                               << " chunkSize: " << chunkSize
                                                               << " swapSize: " << rdmaSwapSpaceSize_);
        return BM_MALLOC_FAILED;
    }
    uint32_t cursor = 0U;
    TP_TRACE_BEGIN(TP_HYBM_SWAP_COPY);
    while (cursor < params.batchSize) {
        ret = RunDirectSwapBatch(params, isWrite, remoteRank, memory, cursor, stream);
        if (ret != BM_OK) {
            break;
        }
    }
    TP_TRACE_END(TP_HYBM_SWAP_COPY, ret);
    return ret;
}

Result DataOpDeviceRDMA::BatchCopyViaA5Swap(hybm_batch_copy_params &params, const ExtOptions &options, bool isWrite,
                                            bool remoteIsHost)
{
    if (params.batchSize == 0U) {
        return BM_OK;
    }
    const auto maxItem = *std::max_element(params.dataSizes, params.dataSizes + params.batchSize);
    const auto slotCapacity = (rdmaSwapSpaceSize_ / 2U) & ~(SWAP_ALIGNMENT - 1U);
    const bool preferUrma =
        remoteIsHost && params.batchSize >= HYBM_LCOPY_MIN_BATCH && maxItem <= MAX_URMA_SWAP_ITEM_BYTES;
    if (preferUrma || maxItem > slotCapacity) {
        const auto stagingDirection = isWrite ? HYBM_LOCAL_DEVICE_TO_GLOBAL_HOST : HYBM_GLOBAL_HOST_TO_LOCAL_DEVICE;
        return BatchCopyViaSwapDirect(params, stagingDirection, options);
    }
    const auto remoteRank = isWrite ? options.destRankId : options.srcRankId;
    if (hbmSwapMemoryAllocator_ == nullptr) {
        BM_LOG_ERROR("HBM swap pool unavailable, rankId: " << rankId_ << " remoteRankId: " << remoteRank << " isWrite: "
                                                           << isWrite << " remoteIsHost: " << remoteIsHost);
        return BM_NOT_INITIALIZED;
    }
    auto *stream = options.stream != nullptr ? options.stream : HybmStreamManager::GetThreadAclStream();
    if (stream == nullptr) {
        BM_LOG_ERROR("HBM swap stream unavailable, rankId: " << rankId_ << " remoteRankId: " << remoteRank
                                                             << " isWrite: " << isWrite
                                                             << " remoteIsHost: " << remoteIsHost);
        return BM_DL_FUNCTION_FAILED;
    }
    return BatchCopyViaHbmPipeline(params, isWrite, remoteRank, stream, maxItem);
}

Result DataOpDeviceRDMA::BatchCopyViaHbmPipeline(const hybm_batch_copy_params &params, bool isWrite,
                                                 uint32_t remoteRank, void *stream, uint64_t maxItem)
{
    const auto halfPool = (rdmaSwapSpaceSize_ / 2U) & ~(SWAP_ALIGNMENT - 1U);
    const auto alignedItem = (maxItem + SWAP_ALIGNMENT - 1U) & ~(SWAP_ALIGNMENT - 1U);
    const auto slotBytes = std::max(alignedItem, std::min(SWAP_SLOT_BYTES, halfPool));
    TP_TRACE_BEGIN(TP_HYBM_SWAP_ALLOC);
    auto memory = hbmSwapMemoryAllocator_->Allocate(slotBytes * 2U);
    TP_TRACE_END(TP_HYBM_SWAP_ALLOC, memory.Address() != nullptr ? BM_OK : BM_MALLOC_FAILED);
    if (memory.Address() == nullptr) {
        BM_LOG_ERROR("HBM swap pipeline allocation failed, rankId: " << rankId_ << " remoteRankId: " << remoteRank
                                                                     << " slotBytes: " << slotBytes
                                                                     << " poolBytes: " << rdmaSwapSpaceSize_);
        return BM_MALLOC_FAILED;
    }
    bool localPending = false;
    const auto submitLocal = [&](SwapBatch &batch) {
        localPending = true;
        TP_TRACE_BEGIN(TP_HYBM_SWAP_STAGE_SUBMIT);
        const auto ret =
            localCopy_->BatchCopyAsync(batch.destinations.data(), batch.sources.data(), params.dataSizes + batch.begin,
                                       batch.end - batch.begin, HYBM_COPY_DEVICE_TO_DEVICE, stream);
        TP_TRACE_END(TP_HYBM_SWAP_STAGE_SUBMIT, ret);
        if (ret != BM_OK) {
            BM_LOG_ERROR("HBM swap local submit failed, rankId: " << rankId_ << " remoteRankId: " << remoteRank
                                                                  << " isWrite: " << isWrite
                                                                  << " begin: " << batch.begin << " end: " << batch.end
                                                                  << " stream: " << stream << " ret: " << ret);
        }
        return ret;
    };
    const auto finishLocal = [&](Result ret) {
        if (!localPending) {
            return ret;
        }
        localPending = false;
        TP_TRACE_BEGIN(TP_HYBM_SWAP_STAGE_WAIT);
        const auto waitRet = localCopy_->Synchronize(stream);
        TP_TRACE_END(TP_HYBM_SWAP_STAGE_WAIT, waitRet);
        if (waitRet != BM_OK) {
            BM_LOG_ERROR("HBM swap local synchronize failed, rankId: "
                         << rankId_ << " remoteRankId: " << remoteRank << " isWrite: " << isWrite
                         << " batchSize: " << params.batchSize << " stream: " << stream << " ret: " << waitRet);
        }
        return ret == BM_OK ? waitRet : ret;
    };

    TP_TRACE_BEGIN(TP_HYBM_SWAP_PIPELINE);
    SwapBatch previous;
    uint32_t cursor = 0U;
    auto *slot = memory.Address();
    Result ret = BM_OK;
    while (cursor < params.batchSize && ret == BM_OK) {
        TP_TRACE_BEGIN(TP_HYBM_SWAP_PREPARE);
        auto batch = PrepareSwapBatch(params, isWrite, slot, slotBytes, cursor);
        TP_TRACE_END(TP_HYBM_SWAP_PREPARE, BM_OK);
        ret = isWrite ? submitLocal(batch) : TransferSwapBatch(batch, false, remoteRank);
        if (ret == BM_OK && isWrite && previous.end != 0U) {
            ret = TransferSwapBatch(previous, true, remoteRank);
        }
        ret = finishLocal(ret);
        if (ret != BM_OK) {
            break;
        }
        if (isWrite) {
            previous = std::move(batch);
        } else {
            ret = submitLocal(batch);
        }
        slot = slot == memory.Address() ? memory.Address() + slotBytes : memory.Address();
    }
    ret = finishLocal(ret);
    if (ret == BM_OK && isWrite) {
        ret = TransferSwapBatch(previous, true, remoteRank);
    }
    TP_TRACE_END(TP_HYBM_SWAP_PIPELINE, ret);
    return ret;
}

Result DataOpDeviceRDMA::BatchCopyLD2GD(hybm_batch_copy_params &params, const ExtOptions &options) noexcept
{
    if (isA5_ && options.destRankId != rankId_) {
        return BatchCopyViaA5Swap(params, options, true, false);
    }
    return BatchCopyWrite(params, options, HYBM_LOCAL_DEVICE_TO_GLOBAL_DEVICE);
}

Result DataOpDeviceRDMA::BatchCopyLD2GH(hybm_batch_copy_params &params, const ExtOptions &options) noexcept
{
    if (isA5_ && options.destRankId != rankId_) {
        return BatchCopyViaA5Swap(params, options, true, true);
    }
    return BatchCopyWrite(params, options, HYBM_LOCAL_DEVICE_TO_GLOBAL_HOST);
}

Result DataOpDeviceRDMA::BatchCopyGH2LD(hybm_batch_copy_params &params, const ExtOptions &options) noexcept
{
    if (isA5_ && options.srcRankId != rankId_) {
        return BatchCopyViaA5Swap(params, options, false, true);
    }
    return BatchCopyRead(params, options, HYBM_GLOBAL_HOST_TO_LOCAL_DEVICE);
}

Result DataOpDeviceRDMA::BatchCopyGD2LD(hybm_batch_copy_params &params, const ExtOptions &options) noexcept
{
    if (isA5_ && options.srcRankId != rankId_) {
        return BatchCopyViaA5Swap(params, options, false, false);
    }
    return BatchCopyRead(params, options, HYBM_GLOBAL_DEVICE_TO_LOCAL_DEVICE);
}

Result DataOpDeviceRDMA::BatchCopyLH2GH(hybm_batch_copy_params &params, const ExtOptions &options) noexcept
{
    return BatchCopyWrite(params, options, HYBM_LOCAL_HOST_TO_GLOBAL_HOST);
}

Result DataOpDeviceRDMA::BatchCopyG2G(hybm_batch_copy_params &params, const ExtOptions &options,
                                      hybm_data_copy_direction direction) noexcept
{
    const auto batchSize = params.batchSize;
    if (batchSize == 0) {
        return BM_OK;
    }

    const auto srcRankId = options.srcRankId;
    const auto dstRankId = options.destRankId;

    // 全本地：逐个走本地拷贝
    if (srcRankId == rankId_ && dstRankId == rankId_) {
        for (uint32_t i = 0; i < batchSize; i++) {
            hybm_copy_params pm = {params.sources[i], params.destinations[i], params.dataSizes[i]};
            auto ret = DataCopy(pm, direction, options);
            BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "copy default failed:", ret);
        }
        return BM_OK;
    }

    // 远端收发：整批一次提交、一次 fence。
    // 逐笔提交会把「提交 + 等一个网络往返」的固定开销叠加成 N 倍（实测 16K 每笔约 25us，
    // 其中 fence 约占 16us），批量后 N 笔只付一个往返。
    const bool isRead = (dstRankId == rankId_);
    if (isRead == (srcRankId == rankId_)) { // 写要求本端是源、读要求本端是目的，二者互斥
        BM_LOG_ERROR("invalid param, local rank:" << rankId_ << ", srcId: " << srcRankId << ", dstId: " << dstRankId);
        return BM_ERROR;
    }
    const uint32_t remoteRank = isRead ? srcRankId : dstRankId;

    // 写：local=sources,      global=destinations
    // 读：local=destinations, global=sources
    CopyDescriptor descriptor{};
    descriptor.localAddrs.reserve(batchSize);
    descriptor.globalAddrs.reserve(batchSize);
    descriptor.counts.reserve(batchSize);
    for (uint32_t i = 0; i < batchSize; i++) {
        descriptor.localAddrs.emplace_back(isRead ? params.destinations[i] : params.sources[i]);
        descriptor.globalAddrs.emplace_back(isRead ? params.sources[i] : params.destinations[i]);
        descriptor.counts.emplace_back(params.dataSizes[i]);
    }

    auto ret = isRead ? transportManager_->ReadRemoteBatchAsync(remoteRank, descriptor)
                      : transportManager_->WriteRemoteBatchAsync(remoteRank, descriptor);
    if (ret != BM_OK) {
        BM_LOG_ERROR("Failed to batch " << (isRead ? "read" : "write") << ", ret: " << ret << " localRankId: "
                                        << rankId_ << " remoteRankId: " << remoteRank << " batchSize: " << batchSize);
        return ret;
    }
    TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_WAIT_W);
    ret = transportManager_->Synchronize(remoteRank);
    TP_TRACE_END(TP_HYBM_RDMA_BATCH_WAIT_W, ret);
    BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to Synchronize", ret);
    return ret;
}

Result DataOpDeviceRDMA::SafePut(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options,
                                 bool srcIsHost)
{
    Result ret = 0;
    uintptr_t srcBase = reinterpret_cast<uintptr_t>(srcVA);
    uintptr_t destBase = reinterpret_cast<uintptr_t>(destVA);
    uint64_t remainingLength = length;
    uint64_t offset = 0;
    if (!useHcomm_ && transportManager_->QueryHasRegistered(srcBase, length)) {
        ret = CopyRDMA(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy rdma", ret);
        return ret;
    }
    if (rdmaSwapSpaceSize_ == 0) {
        BM_LOG_ERROR("HYBM_RDMA_SWAP_SPACE_SIZE is 0, unable to copy unregistered addresses, srcVa: " << srcBase);
        return BM_ERROR;
    }
    while (remainingLength > 0) {
        uint64_t currentChunkSize = std::min(remainingLength, rdmaSwapSpaceSize_);
        auto tmpRdmaMemory = rdmaSwapMemoryAllocator_->Allocate(currentChunkSize);
        auto tmpHost = tmpRdmaMemory.Address();
        BM_ASSERT_LOG_AND_RETURN(tmpHost != nullptr, "Failed to malloc temp buffer", BM_MALLOC_FAILED);
        const void *currentSrc = reinterpret_cast<const void *>(srcBase + offset);
        void *currentDest = reinterpret_cast<void *>(destBase + offset);
        if (srcIsHost) {
            ret = CopyLH2LH(currentSrc, tmpHost, currentChunkSize, options);
        } else {
            ret = CopyLD2LH(currentSrc, tmpHost, currentChunkSize, options);
        }
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy src to tmp", ret);
        ret = CopyRDMA(tmpHost, currentDest, currentChunkSize, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy tmp to dest", ret);
        offset += currentChunkSize;
        remainingLength -= currentChunkSize;
    }
    return 0;
}

Result DataOpDeviceRDMA::SafeGet(const void *srcVA, void *destVA, uint64_t length, const ExtOptions &options,
                                 bool destIsHost)
{
    Result ret = 0;
    uintptr_t srcBase = reinterpret_cast<uintptr_t>(srcVA);
    uintptr_t destBase = reinterpret_cast<uintptr_t>(destVA);
    uint64_t remainingLength = length;
    uint64_t offset = 0;
    if (!useHcomm_ && transportManager_->QueryHasRegistered(destBase, length)) {
        ret = CopyRDMA(srcVA, destVA, length, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "Failed to copy rdma", ret);
        return ret;
    }
    if (rdmaSwapSpaceSize_ == 0) {
        BM_LOG_ERROR("HYBM_RDMA_SWAP_SPACE_SIZE is 0, unable to copy unregistered addresses, srcVa: " << srcBase);
        return BM_ERROR;
    }
    while (remainingLength > 0) {
        uint64_t currentChunkSize = std::min(remainingLength, rdmaSwapSpaceSize_);
        auto tmpRdmaMemory = rdmaSwapMemoryAllocator_->Allocate(currentChunkSize);
        auto tmpHost = tmpRdmaMemory.Address();
        BM_ASSERT_LOG_AND_RETURN(tmpHost != nullptr, "[SafeGet] Failed to malloc temp buffer", BM_MALLOC_FAILED);
        const void *currentSrc = reinterpret_cast<const void *>(srcBase + offset);
        void *currentDest = reinterpret_cast<void *>(destBase + offset);
        ret = CopyRDMA(currentSrc, tmpHost, currentChunkSize, options);
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "[SafeGet] Failed to copy src to tmp", ret);
        if (destIsHost) {
            ret = CopyLH2LH(tmpHost, currentDest, currentChunkSize, options);
        } else {
            ret = CopyLH2LD(tmpHost, currentDest, currentChunkSize, options);
        }
        BM_ASSERT_LOG_AND_RETURN(ret == BM_OK, "[SafeGet] Failed to copy tmp to dest", ret);
        offset += currentChunkSize;
        remainingLength -= currentChunkSize;
    }
    return 0;
}

Result DataOpDeviceRDMA::BatchCopyGH2GH(hybm_batch_copy_params &params, const ExtOptions &options) noexcept
{
    return BatchCopyG2G(params, options, HYBM_GLOBAL_HOST_TO_GLOBAL_HOST);
}

Result DataOpDeviceRDMA::BatchCopyGH2GD(hybm_batch_copy_params &params, const ExtOptions &options) noexcept
{
    return BatchCopyG2G(params, options, HYBM_GLOBAL_HOST_TO_GLOBAL_DEVICE);
}

Result DataOpDeviceRDMA::BatchCopyGH2LH(hybm_batch_copy_params &params, const ExtOptions &options) noexcept
{
    return BatchCopyRead(params, options, HYBM_GLOBAL_HOST_TO_LOCAL_HOST);
}

Result DataOpDeviceRDMA::BatchCopyGD2GH(hybm_batch_copy_params &params, const ExtOptions &options) noexcept
{
    return BatchCopyG2G(params, options, HYBM_GLOBAL_DEVICE_TO_GLOBAL_HOST);
}

Result DataOpDeviceRDMA::BatchCopyGD2GD(hybm_batch_copy_params &params, const ExtOptions &options) noexcept
{
    return BatchCopyG2G(params, options, HYBM_GLOBAL_DEVICE_TO_GLOBAL_DEVICE);
}

Result DataOpDeviceRDMA::BatchDataCopy(hybm_batch_copy_params &params, hybm_data_copy_direction direction,
                                       const ExtOptions &options) noexcept
{
    if (options.srcRankId == rankId_ && options.destRankId == rankId_ &&
        (direction == HYBM_GLOBAL_HOST_TO_GLOBAL_HOST || direction == HYBM_GLOBAL_HOST_TO_GLOBAL_DEVICE ||
         direction == HYBM_GLOBAL_DEVICE_TO_GLOBAL_HOST || direction == HYBM_GLOBAL_DEVICE_TO_GLOBAL_DEVICE)) {
        return BatchCopyG2G(params, options, direction);
    }
    auto ret = 0;
    for (uint32_t i = 0; i < params.batchSize; i++) {
        auto transformRet = TryTransformVa(params.sources[i], params.destinations[i], direction);
        if (transformRet != BM_OK) {
            return transformRet;
        }
    }
    switch (direction) {
        case HYBM_LOCAL_HOST_TO_GLOBAL_HOST: { // 0
            TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_LH_TO_GH);
            ret = BatchCopyLH2GH(params, options);
            TP_TRACE_END(TP_HYBM_RDMA_BATCH_LH_TO_GH, ret);
            break;
        }
        case HYBM_GLOBAL_HOST_TO_GLOBAL_HOST: { // 4
            TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_GH_TO_GH);
            ret = BatchCopyGH2GH(params, options);
            TP_TRACE_END(TP_HYBM_RDMA_BATCH_GH_TO_GH, ret);
            break;
        }
        case HYBM_GLOBAL_HOST_TO_GLOBAL_DEVICE: { // 5
            TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_GH_TO_GD);
            ret = BatchCopyGH2GD(params, options);
            TP_TRACE_END(TP_HYBM_RDMA_BATCH_GH_TO_GD, ret);
            break;
        }
        case HYBM_GLOBAL_HOST_TO_LOCAL_HOST: { // 6
            TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_GH_TO_LH);
            ret = BatchCopyGH2LH(params, options);
            TP_TRACE_END(TP_HYBM_RDMA_BATCH_GH_TO_LH, ret);
            break;
        }
        case HYBM_GLOBAL_DEVICE_TO_GLOBAL_HOST: { // 8
            TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_GD_TO_GH);
            ret = BatchCopyGD2GH(params, options);
            TP_TRACE_END(TP_HYBM_RDMA_BATCH_GD_TO_GH, ret);
            break;
        }
        case HYBM_GLOBAL_DEVICE_TO_GLOBAL_DEVICE: { // 9
            TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_GD_TO_GD);
            ret = BatchCopyGD2GD(params, options);
            TP_TRACE_END(TP_HYBM_RDMA_BATCH_GD_TO_GD, ret);
            break;
        }
        case HYBM_LOCAL_HOST_TO_GLOBAL_DEVICE: { // 1
            TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_LH_TO_GD);
            ret = BatchCopyLH2GD(params, options);
            TP_TRACE_END(TP_HYBM_RDMA_BATCH_LH_TO_GD, ret);
            break;
        }
        case HYBM_GLOBAL_DEVICE_TO_LOCAL_HOST: { // 10
            TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_GD_TO_LH);
            ret = BatchCopyGD2LH(params, options);
            TP_TRACE_END(TP_HYBM_RDMA_BATCH_GD_TO_LH, ret);
            break;
        }
        case HYBM_LOCAL_DEVICE_TO_GLOBAL_HOST: { // 2
            TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_LD_TO_GH);
            ret = BatchCopyLD2GH(params, options);
            TP_TRACE_END(TP_HYBM_RDMA_BATCH_LD_TO_GH, ret);
            break;
        }
        case HYBM_GLOBAL_HOST_TO_LOCAL_DEVICE: { // 7
            TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_GH_TO_LD);
            ret = BatchCopyGH2LD(params, options);
            TP_TRACE_END(TP_HYBM_RDMA_BATCH_GH_TO_LD, ret);
            break;
        }
        case HYBM_LOCAL_DEVICE_TO_GLOBAL_DEVICE: { // 3
            TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_LD_TO_GD);
            ret = BatchCopyLD2GD(params, options);
            TP_TRACE_END(TP_HYBM_RDMA_BATCH_LD_TO_GD, ret);
            break;
        }
        case HYBM_GLOBAL_DEVICE_TO_LOCAL_DEVICE: { // 11
            TP_TRACE_BEGIN(TP_HYBM_RDMA_BATCH_GD_TO_LD);
            ret = BatchCopyGD2LD(params, options);
            TP_TRACE_END(TP_HYBM_RDMA_BATCH_GD_TO_LD, ret);
            break;
        }
        default: {
            ret = BM_ERROR;
            BM_LOG_ERROR("unexcepted direction:" << direction);
            break;
        }
    }
    return ret;
}
} // namespace mf
} // namespace ock
