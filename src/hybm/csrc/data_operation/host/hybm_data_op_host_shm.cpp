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

#include "hybm_data_op_host_shm.h"

#include "hybm_ptracer.h"
#include "hybm_stream_manager.h"
#include "vendor/vendor_api.h"

namespace ock {
namespace mf {

HostDataOpHostShm::HostDataOpHostShm(uint32_t rankId) noexcept : rankId_(rankId) {}

HostDataOpHostShm::~HostDataOpHostShm()
{
    UnInitialize();
}

Result HostDataOpHostShm::Initialize() noexcept
{
    if (inited_) {
        return BM_OK;
    }
    inited_ = true;
    return BM_OK;
}

void HostDataOpHostShm::UnInitialize() noexcept
{
    inited_ = false;
}

bool HostDataOpHostShm::IsSupportedDirection(hybm_data_copy_direction direction) const noexcept
{
    switch (direction) {
        case HYBM_LOCAL_HOST_TO_GLOBAL_HOST:
        case HYBM_LOCAL_DEVICE_TO_GLOBAL_HOST:
        case HYBM_GLOBAL_HOST_TO_LOCAL_HOST:
        case HYBM_GLOBAL_HOST_TO_LOCAL_DEVICE:
        case HYBM_GLOBAL_HOST_TO_GLOBAL_HOST:
            return true;
        default:
            return false;
    }
}

Result HostDataOpHostShm::CopyHostToHost(void *destVA, const void *srcVA, uint64_t length) noexcept
{
    return VendorApi::Api()->Memcpy(destVA, length, srcVA, length, ACL_MEMCPY_HOST_TO_HOST);
}

Result HostDataOpHostShm::CopyDeviceToHost(void *destVA, const void *srcVA, uint64_t length) noexcept
{
    return VendorApi::Api()->Memcpy(destVA, length, srcVA, length, ACL_MEMCPY_DEVICE_TO_HOST);
}

Result HostDataOpHostShm::CopyHostToDevice(void *destVA, const void *srcVA, uint64_t length) noexcept
{
    return VendorApi::Api()->Memcpy(destVA, length, srcVA, length, ACL_MEMCPY_HOST_TO_DEVICE);
}

Result HostDataOpHostShm::DataCopy(hybm_copy_params &params, hybm_data_copy_direction direction,
                                   const ExtOptions &options) noexcept
{
    BM_ASSERT_LOG_AND_RETURN(inited_, "inited_ = " << inited_, BM_NOT_INITIALIZED);
    (void)options;
    if (!IsSupportedDirection(direction)) {
        BM_LOG_ERROR("data copy invalid direction for host shm: " << direction);
        return BM_INVALID_PARAM;
    }
    auto transformRet = TryTransformVa(params.src, params.dest, direction);
    if (transformRet != BM_OK) {
        return transformRet;
    }

    Result ret;
    switch (direction) {
        case HYBM_LOCAL_HOST_TO_GLOBAL_HOST:
        case HYBM_GLOBAL_HOST_TO_LOCAL_HOST:
        case HYBM_GLOBAL_HOST_TO_GLOBAL_HOST:
            ret = CopyHostToHost(params.dest, params.src, params.dataSize);
            break;
        case HYBM_LOCAL_DEVICE_TO_GLOBAL_HOST:
            ret = CopyDeviceToHost(params.dest, params.src, params.dataSize);
            break;
        case HYBM_GLOBAL_HOST_TO_LOCAL_DEVICE:
            ret = CopyHostToDevice(params.dest, params.src, params.dataSize);
            break;
        default:
            BM_LOG_ERROR("data copy invalid direction for host shm: " << direction);
            ret = BM_INVALID_PARAM;
    }
    return ret;
}

Result HostDataOpHostShm::DataCopyAsync(hybm_copy_params &params, hybm_data_copy_direction direction,
                                        const ExtOptions &options) noexcept
{
    BM_ASSERT_LOG_AND_RETURN(inited_, "inited_ = " << inited_, BM_NOT_INITIALIZED);
    (void)params;
    (void)direction;
    (void)options;
    BM_LOG_ERROR("host shm does not support async copy");
    return BM_ERROR;
}

Result HostDataOpHostShm::BatchCopyHostToHost(void **destAddrs, void **srcAddrs, const uint64_t *counts,
                                              uint32_t batchSize) noexcept
{
    for (uint32_t i = 0; i < batchSize; ++i) {
        auto ret = CopyHostToHost(destAddrs[i], srcAddrs[i], counts[i]);
        if (ret != BM_OK) {
            BM_LOG_ERROR("CopyHostToHost failed, ret: " << ret << " i: " << i << std::hex << " src: " << srcAddrs[i]
                                                        << " dst: " << destAddrs[i] << std::dec
                                                        << " size: " << counts[i] << " rankId: " << rankId_);
            return ret;
        }
    }
    return BM_OK;
}

Result HostDataOpHostShm::BatchDataCopyLocalBatch(void **destAddrs, void **srcAddrs, const uint64_t *counts,
                                                  uint32_t batchSize, int32_t direction) noexcept
{
    std::vector<aclrtMemcpyBatchAttr> attrs(batchSize);
    std::vector<size_t> attrsIds(batchSize);
    std::vector<size_t> sizes(batchSize);
    size_t idx = 0;
    auto deviceLoc = aclrtMemLocation{static_cast<uint32_t>(HybmGetInitDeviceId()),
                                      aclrtMemLocationType::ACL_MEM_LOCATION_TYPE_DEVICE};
    auto hostLoc = aclrtMemLocation{0, aclrtMemLocationType::ACL_MEM_LOCATION_TYPE_HOST};
    for (size_t i = 0; i < batchSize; i++) {
        if (direction == ACL_MEMCPY_HOST_TO_DEVICE) {
            attrs[i] = aclrtMemcpyBatchAttr{deviceLoc, hostLoc, {}};
        } else {
            attrs[i] = aclrtMemcpyBatchAttr{hostLoc, deviceLoc, {}};
        }
        attrsIds[i] = idx++;
        sizes[i] = counts[i];
    }
    size_t fail_idx = 0;
    return VendorApi::Api()->MemcpyBatch(destAddrs, sizes.data(), srcAddrs, sizes.data(), sizes.size(), attrs.data(),
                                         attrsIds.data(), attrs.size(), &fail_idx);
}

Result HostDataOpHostShm::BatchCopyDeviceToHost(void **destAddrs, void **srcAddrs, const uint64_t *counts,
                                                uint32_t batchSize, const ExtOptions &options) noexcept
{
    if (options.registeredHostShm) {
        return BatchCopyRegisteredAsync(destAddrs, srcAddrs, counts, batchSize, ACL_MEMCPY_DEVICE_TO_HOST, options);
    }
    if (BatchDataCopyLocalBatch(destAddrs, srcAddrs, counts, batchSize, ACL_MEMCPY_DEVICE_TO_HOST) == BM_OK) {
        return BM_OK;
    }
    for (uint32_t i = 0; i < batchSize; ++i) {
        auto ret = CopyDeviceToHost(destAddrs[i], srcAddrs[i], counts[i]);
        if (ret != BM_OK) {
            BM_LOG_ERROR("CopyDeviceToHost failed, ret: " << ret << " i: " << i << std::hex << " src: " << srcAddrs[i]
                                                          << " dst: " << destAddrs[i] << std::dec
                                                          << " size: " << counts[i]);
            return ret;
        }
    }
    return BM_OK;
}

Result HostDataOpHostShm::BatchCopyHostToDevice(void **destAddrs, void **srcAddrs, const uint64_t *counts,
                                                uint32_t batchSize, const ExtOptions &options) noexcept
{
    if (options.registeredHostShm) {
        return BatchCopyRegisteredAsync(destAddrs, srcAddrs, counts, batchSize, ACL_MEMCPY_HOST_TO_DEVICE, options);
    }
    if (BatchDataCopyLocalBatch(destAddrs, srcAddrs, counts, batchSize, ACL_MEMCPY_HOST_TO_DEVICE) == BM_OK) {
        return BM_OK;
    }
    for (uint32_t i = 0; i < batchSize; ++i) {
        auto ret = CopyHostToDevice(destAddrs[i], srcAddrs[i], counts[i]);
        if (ret != BM_OK) {
            BM_LOG_ERROR("CopyHostToDevice failed, ret: " << ret << " i: " << i << std::hex << " src: " << srcAddrs[i]
                                                          << " dst: " << destAddrs[i] << std::dec
                                                          << " size: " << counts[i]);
            return ret;
        }
    }
    return BM_OK;
}

Result HostDataOpHostShm::BatchCopyRegisteredAsync(void **destAddrs, void **srcAddrs, const uint64_t *counts,
                                                   uint32_t batchSize, int32_t direction,
                                                   const ExtOptions &options) noexcept
{
    auto *stream = options.stream;
    if (stream == nullptr) {
        stream = HybmStreamManager::GetThreadAclStream();
    }
    Result submitRet = BM_OK;
    for (uint32_t i = 0; i < batchSize; ++i) {
        const auto size = counts[i];
        submitRet = VendorApi::Api()->MemcpyAsync(destAddrs[i], size, srcAddrs[i], size, direction, stream);
        if (submitRet != BM_OK) {
            BM_LOG_ERROR("SHM MemcpyAsync failed, ret:" << submitRet << " i:" << i << " direction:" << direction
                                                        << " stream:" << stream << " src:" << srcAddrs[i]
                                                        << " dst:" << destAddrs[i] << " size:" << size);
            break;
        }
    }
    const auto syncRet = VendorApi::Api()->SynchronizeStream(stream);
    if (syncRet != BM_OK) {
        BM_LOG_ERROR("SHM synchronize failed, ret:" << syncRet << " stream:" << stream << " direction:" << direction);
    }
    return submitRet != BM_OK ? submitRet : syncRet;
}

Result HostDataOpHostShm::BatchDataCopy(hybm_batch_copy_params &params, hybm_data_copy_direction direction,
                                        const ExtOptions &options) noexcept
{
    BM_ASSERT_LOG_AND_RETURN(inited_, "inited_ = " << inited_, BM_NOT_INITIALIZED);
    if (!IsSupportedDirection(direction)) {
        BM_LOG_ERROR("batch data copy invalid direction for host shm: " << direction);
        return BM_INVALID_PARAM;
    }
    TP_TRACE_BEGIN(TP_HYBM_HOST_SHM_BATCH);
    TP_TRACE_BEGIN(TP_HYBM_HOST_SHM_TRANSFORM);
    Result transformRet = BM_OK;
    for (uint32_t i = 0; i < params.batchSize; i++) {
        transformRet = TryTransformVa(params.sources[i], params.destinations[i], direction);
        if (transformRet != BM_OK) {
            break;
        }
    }
    TP_TRACE_END(TP_HYBM_HOST_SHM_TRANSFORM, transformRet == BM_OK ? 0 : 1);
    if (transformRet != BM_OK) {
        TP_TRACE_END(TP_HYBM_HOST_SHM_BATCH, 1);
        return transformRet;
    }
    Result ret;
    TP_TRACE_BEGIN(TP_HYBM_HOST_SHM_COPY);
    switch (direction) {
        case HYBM_LOCAL_HOST_TO_GLOBAL_HOST:
        case HYBM_GLOBAL_HOST_TO_LOCAL_HOST:
        case HYBM_GLOBAL_HOST_TO_GLOBAL_HOST:
            ret = BatchCopyHostToHost(params.destinations, params.sources, params.dataSizes, params.batchSize);
            break;
        case HYBM_LOCAL_DEVICE_TO_GLOBAL_HOST:
            ret =
                BatchCopyDeviceToHost(params.destinations, params.sources, params.dataSizes, params.batchSize, options);
            break;
        case HYBM_GLOBAL_HOST_TO_LOCAL_DEVICE:
            ret =
                BatchCopyHostToDevice(params.destinations, params.sources, params.dataSizes, params.batchSize, options);
            break;
        default:
            BM_LOG_ERROR("batch data copy invalid direction for host shm: " << direction);
            ret = BM_INVALID_PARAM;
    }
    TP_TRACE_END(TP_HYBM_HOST_SHM_COPY, ret == BM_OK ? 0 : 1);
    TP_TRACE_END(TP_HYBM_HOST_SHM_BATCH, ret == BM_OK ? 0 : 1);
    return ret;
}

Result HostDataOpHostShm::Wait(int32_t waitId) noexcept
{
    BM_ASSERT_LOG_AND_RETURN(inited_, "inited_ = " << inited_, BM_NOT_INITIALIZED);
    (void)waitId;
    return BM_OK;
}

} // namespace mf
} // namespace ock
