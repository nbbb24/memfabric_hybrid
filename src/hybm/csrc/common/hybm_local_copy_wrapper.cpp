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
#include "hybm_local_copy_wrapper.h"

#include "hybm_local_copy_urma_engine.h"

#include <algorithm>
#include <atomic>
#include <new>
#include <numeric>
#include <vector>

#include "hybm_common_include.h"
#include "hybm_logger.h"
#include "hybm_ptracer.h"
#include "vendor/vendor_api.h"

namespace ock {
namespace mf {

HybmLocalCopyWrapper &HybmLocalCopyWrapper::Instance()
{
    static HybmLocalCopyWrapper instance;
    return instance;
}

HybmLocalCopyWrapper::~HybmLocalCopyWrapper() {}

Result HybmLocalCopyWrapper::Init(const hybm_lcopy_config_t &config)
{
    std::lock_guard<std::mutex> lock(mutex_);
    engine_.reset();
    config_ = config;
    inited_ = true;
    if (config.link == HYBM_COPY_BY_URMA && VendorApi::Api()->GetSocName() == AscendSocType::ASCEND_950) {
        auto ret = InitEngine(config);
        if (ret != BM_OK) {
            BM_LOG_WARN("urma link init failed, local copy degrades to acl, deviceId: " << config.deviceId
                                                                                        << " ret: " << ret);
        }
    }
    return BM_OK;
}

Result HybmLocalCopyWrapper::InitEngine(const hybm_lcopy_config_t &config)
{
    engine_.reset(new (std::nothrow) HybmLocalCopyUrmaEngine(config));
    if (engine_ == nullptr) {
        BM_LOG_WARN("allocate local copy urma engine failed, deviceId: " << config.deviceId);
        return BM_MALLOC_FAILED;
    }
    auto ret = engine_->Init();
    if (ret != BM_OK) {
        engine_.reset();
        return ret;
    }
    return BM_OK;
}

Result HybmLocalCopyWrapper::Copy(void *dst, const void *src, uint64_t size, uint32_t direction)
{
    const auto ret = VendorApi::Api()->Memcpy(dst, size, src, size, direction);
    if (ret != BM_OK) {
        BM_LOG_ERROR("acl copy failed, deviceId: " << config_.deviceId << " ret: " << ret << " src: " << src << " dst: "
                                                   << dst << " size: " << size << " direction: " << direction);
    }
    return ret;
}

Result HybmLocalCopyWrapper::CopyAsync(void *dst, const void *src, uint64_t size, uint32_t direction, void *stream)
{
    if (stream == nullptr) {
        BM_LOG_ERROR("local async copy requires a stream, deviceId: " << config_.deviceId << " src: " << src
                                                                      << " dst: " << dst << " size: " << size
                                                                      << " direction: " << direction);
        return BM_INVALID_PARAM;
    }
    auto ret = VendorApi::Api()->MemcpyAsync(dst, size, src, size, direction, stream);
    if (ret != BM_OK) {
        BM_LOG_ERROR("acl copy async failed, deviceId: " << config_.deviceId << " src: " << src << " dst: " << dst
                                                         << " size: " << size << " direction: " << direction
                                                         << " stream: " << stream << " ret: " << ret);
    }
    return ret;
}

bool HybmLocalCopyWrapper::CanUseLocalCopyEngine(uint32_t direction, void **dsts, const void **srcs,
                                                 const uint64_t *sizes, uint32_t count) const
{
    return engine_ != nullptr && engine_->CanUseLocalCopyEngine(direction, dsts, srcs, sizes, count);
}

Result HybmLocalCopyWrapper::BatchCopyByVendor(void **dsts, const void **srcs, const uint64_t *sizes, uint32_t count,
                                               uint32_t direction, void *stream) const
{
    constexpr uint32_t reducedBatchCap = 2048U;
    static std::atomic<uint32_t> batchCap{4096U};
    uint32_t begin = 0U;
    TP_TRACE_BEGIN(TP_HYBM_LCOPY_ACL);
    if ((direction == HYBM_COPY_HOST_TO_DEVICE || direction == HYBM_COPY_DEVICE_TO_HOST) &&
        VendorApi::Api()->GetSocName() != AscendSocType::ASCEND_950) {
        const aclrtMemLocation deviceLoc{static_cast<uint32_t>(HybmGetInitDeviceId()),
                                         aclrtMemLocationType::ACL_MEM_LOCATION_TYPE_DEVICE};
        const aclrtMemLocation hostLoc{0U, aclrtMemLocationType::ACL_MEM_LOCATION_TYPE_HOST};
        const auto attr = direction == HYBM_COPY_HOST_TO_DEVICE ? aclrtMemcpyBatchAttr{deviceLoc, hostLoc, {}}
                                                                : aclrtMemcpyBatchAttr{hostLoc, deviceLoc, {}};
        while (begin < count) {
            auto cap = batchCap.load();
            if (cap == 0U) {
                break;
            }
            const auto chunk = std::min(cap, count - begin);
            std::vector<aclrtMemcpyBatchAttr> attrs(chunk, attr);
            std::vector<size_t> attrIndexes(chunk);
            std::iota(attrIndexes.begin(), attrIndexes.end(), size_t{0});
            std::vector<size_t> chunkSizes(sizes + begin, sizes + begin + chunk);
            std::vector<void *> chunkSrcs(chunk);
            std::transform(srcs + begin, srcs + begin + chunk, chunkSrcs.begin(),
                           [](const void *src) { return const_cast<void *>(src); });
            size_t failIndex = 0U;
            const auto ret =
                VendorApi::Api()->MemcpyBatch(dsts + begin, chunkSizes.data(), chunkSrcs.data(), chunkSizes.data(),
                                              chunk, attrs.data(), attrIndexes.data(), chunk, &failIndex);
            if (ret == BM_OK) {
                begin += chunk;
                continue;
            }
            (void)batchCap.compare_exchange_strong(cap, cap > reducedBatchCap ? reducedBatchCap : 0U);
            BM_LOG_WARN("vendor batch copy failed, deviceId: " << config_.deviceId << " direction: " << direction
                                                               << " begin: " << begin << " count: " << chunk
                                                               << " failIndex: " << failIndex << " ret: " << ret);
        }
    }
    Result ret = BM_OK;
    if (begin < count) {
        const auto submitRet =
            BatchCopyAsyncByVendor(dsts + begin, srcs + begin, sizes + begin, count - begin, direction, stream);
        const auto syncRet = Synchronize(stream);
        ret = submitRet != BM_OK ? submitRet : syncRet;
    }
    TP_TRACE_END(TP_HYBM_LCOPY_ACL, ret);
    return ret;
}

Result HybmLocalCopyWrapper::BatchCopyAsyncByVendor(void **dsts, const void **srcs, const uint64_t *sizes,
                                                    const uint32_t count, const uint32_t direction, void *stream) const
{
    for (uint32_t index = 0U; index < count; ++index) {
        const auto ret =
            VendorApi::Api()->MemcpyAsync(dsts[index], sizes[index], srcs[index], sizes[index], direction, stream);
        if (ret != BM_OK) {
            BM_LOG_ERROR("acl batch copy async failed, deviceId: "
                         << config_.deviceId << " index: " << index << " count: " << count << " src: " << srcs[index]
                         << " dst: " << dsts[index] << " size: " << sizes[index] << " direction: " << direction
                         << " stream: " << stream << " ret: " << ret);
            return ret;
        }
    }
    return BM_OK;
}

Result HybmLocalCopyWrapper::BatchCopy(void **dsts, const void **srcs, const uint64_t *sizes, uint32_t count,
                                       uint32_t direction, void *stream)
{
    if (count == 0U) {
        return BM_OK;
    }
    if (stream == nullptr || dsts == nullptr || srcs == nullptr || sizes == nullptr) {
        BM_LOG_ERROR("invalid batch copy arrays or stream, dsts: "
                     << dsts << " srcs: " << srcs << " sizes: " << sizes << " count: " << count
                     << " deviceId: " << config_.deviceId << " direction: " << direction << " stream: " << stream);
        return BM_INVALID_PARAM;
    }
    Result ret = BM_OK;
    if (!CanUseLocalCopyEngine(direction, dsts, srcs, sizes, count)) {
        ret = BatchCopyByVendor(dsts, srcs, sizes, count, direction, stream);
    } else {
        TP_TRACE_BEGIN(TP_HYBM_LCOPY_ENGINE);
        ret = engine_->BatchCopy(dsts, srcs, sizes, count, stream);
        TP_TRACE_END(TP_HYBM_LCOPY_ENGINE, ret);
        if (ret != BM_OK) {
            BM_LOG_ERROR("local copy engine batch submission failed, deviceId: "
                         << config_.deviceId << " count: " << count << " direction: " << direction
                         << " stream: " << stream << " ret: " << ret);
        }
        TP_TRACE_BEGIN(TP_HYBM_LCOPY_ENGINE_SYNC);
        // 通过引擎同步并清理待完成状态，避免后续批次再次等待可能已销毁的旧流。
        const auto syncRet = engine_->Synchronize(stream);
        if (syncRet != BM_OK) {
            BM_LOG_ERROR("local copy engine batch synchronize failed, deviceId: "
                         << config_.deviceId << " count: " << count << " direction: " << direction
                         << " stream: " << stream << " ret: " << syncRet);
        }
        TP_TRACE_END(TP_HYBM_LCOPY_ENGINE_SYNC, syncRet);
        ret = ret != BM_OK ? ret : syncRet;
    }
    return ret;
}

Result HybmLocalCopyWrapper::BatchCopyAsync(void **dsts, const void **srcs, const uint64_t *sizes, uint32_t count,
                                            uint32_t direction, void *stream) const
{
    if (count == 0U) {
        return BM_OK;
    }
    if (stream == nullptr || dsts == nullptr || srcs == nullptr || sizes == nullptr) {
        BM_LOG_ERROR("invalid async batch copy arrays or stream, deviceId: "
                     << config_.deviceId << " dsts: " << dsts << " srcs: " << srcs << " sizes: " << sizes
                     << " count: " << count << " direction: " << direction << " stream: " << stream);
        return BM_INVALID_PARAM;
    }
    Result ret = BM_OK;
    if (CanUseLocalCopyEngine(direction, dsts, srcs, sizes, count)) {
        TP_TRACE_BEGIN(TP_HYBM_LCOPY_ENGINE);
        ret = engine_->BatchCopy(dsts, srcs, sizes, count, stream);
        TP_TRACE_END(TP_HYBM_LCOPY_ENGINE, ret);
        if (ret != BM_OK) {
            BM_LOG_ERROR("local copy engine async batch submission failed, deviceId: "
                         << config_.deviceId << " count: " << count << " direction: " << direction
                         << " stream: " << stream << " ret: " << ret);
        }
    } else {
        TP_TRACE_BEGIN(TP_HYBM_LCOPY_ACL_SYNC);
        ret = BatchCopyAsyncByVendor(dsts, srcs, sizes, count, direction, stream);
        TP_TRACE_END(TP_HYBM_LCOPY_ACL_SYNC, ret);
    }
    return ret;
}

Result HybmLocalCopyWrapper::Synchronize(void *stream)
{
    if (stream == nullptr) {
        BM_LOG_ERROR("cannot synchronize local copy: stream is null");
        return BM_INVALID_PARAM;
    }
    auto ret = VendorApi::Api()->SynchronizeStream(stream);
    if (ret != BM_OK) {
        BM_LOG_ERROR("local copy SynchronizeStream failed, stream: " << stream << " ret: " << ret);
    }
    return ret;
}
} // namespace mf
} // namespace ock
