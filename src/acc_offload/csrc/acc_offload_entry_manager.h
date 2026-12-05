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
#ifndef MEMFABRIC_HYBRID_ACC_OFFLOAD_ENTRY_MANAGER_H
#define MEMFABRIC_HYBRID_ACC_OFFLOAD_ENTRY_MANAGER_H

#include <atomic>
#include <mutex>
#include <memory>
#include <string>
#include <vector>
#include "acc_offload.h"
#include "acc_offload_entry.h"

namespace ock {
namespace offload {

class AccOffloadEntryManager {
public:
    static AccOffloadEntryManager &Instance();
    static int32_t AllocateEntityId(uint16_t &entityId);

    AccOffloadEntryManager() = default;
    ~AccOffloadEntryManager();

    AccOffloadEntryManager(const AccOffloadEntryManager &) = delete;
    AccOffloadEntryManager &operator=(const AccOffloadEntryManager &) = delete;

    int32_t Initialize(const offload_config_t &config);

    int32_t JoinGroup(const offload_config_t &config, bool contribute, uint32_t timeoutSeconds, uint32_t &rank,
                      std::vector<uint32_t> &owners);

    int32_t Synchronize(const std::string &tag, const std::string &error);

    void UnInitialize();

    void *MallocHost(size_t size);

    void FreeHost(void *ptr);

    int32_t GetDva(uint64_t hostPtr, uint64_t *dvaPtr);

    int32_t GetMappedPool(uint64_t *base, uint64_t *rankStride);

    int32_t SparseCopy(uint64_t *srcPtrs, uint64_t *dstPtrs, uint32_t *lenPtrs, uint32_t *sizePtr, uint8_t devIdx);

    int32_t GroupPackCopy(uint64_t *srcPtrs, uint64_t *dstPtrs, uint32_t *lenPtrs, uint32_t *numLocalExpertPtr,
                          int64_t *groupList, int64_t *packedGroupList, uint8_t devIdx);

    int32_t KvExchangeCopy(uint64_t *metaPtr, uint8_t devIdx);

    int32_t RegisterEntryTable(uint32_t entryBytes, uint32_t rowsPerSlot);

    int32_t RegisterMemory(const void *address, uint64_t size);

    int32_t EntryGather(uint64_t dstPtr, uint64_t idsPtr, uint64_t countPtr, uint8_t devIdx);

    uint64_t HostMalloc(uint64_t size, uint64_t flags);

    int32_t HostRegister(uint64_t hostPtr);

    int32_t HostGetDevicePtr(uint64_t hostPtr, uint64_t *dvaPtr);

    int32_t HostFree(uint64_t hostPtr, uint64_t flags);

    inline bool IsInitialized() const
    {
        return inited_;
    }

    inline offload_scene_t GetScene() const
    {
        return scene_;
    }

private:
    int32_t CreateEntry(offload_scene_t scene, offload_executor_t executor);

private:
    static std::atomic<uint16_t> nextEntityId_;
    mutable std::mutex mutex_;
    uint16_t entityId_ = UINT16_MAX;
    uint16_t deviceId_ = UINT16_MAX;
    bool inited_ = false;
    offload_scene_t scene_ = OFFLOAD_SCENE_LOCAL;
    offload_executor_t executor_ = OFFLOAD_EXECUTOR_MTE;
    std::unique_ptr<AccOffloadEntry> entry_;
};

} // namespace offload
} // namespace ock

#endif // MEMFABRIC_HYBRID_ACC_OFFLOAD_ENTRY_MANAGER_H
