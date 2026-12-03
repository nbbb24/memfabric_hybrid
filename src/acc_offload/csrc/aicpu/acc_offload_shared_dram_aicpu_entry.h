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
#ifndef MEMFABRIC_ACC_OFFLOAD_SHARED_DRAM_AICPU_ENTRY_H
#define MEMFABRIC_ACC_OFFLOAD_SHARED_DRAM_AICPU_ENTRY_H

#include <array>
#include "hybm_device_copy.h"
#include "acc_offload_shared_dram_entry.h"

namespace ock::offload {

struct PoolBacking {
    uint64_t size{0};
    uint64_t device{0};
    uint64_t inode{0};
    uint64_t pidNamespace{0};
    std::array<char, 36> bootId{};
    int32_t physicalDevice{-1};
    int32_t pid{0};
    int32_t fd{-1};
};

class AccOffloadSharedDramAicpuEntry final : public AccOffloadSharedDramEntry {
public:
    explicit AccOffloadSharedDramAicpuEntry(uint16_t entityId) : AccOffloadSharedDramEntry(entityId) {}
    ~AccOffloadSharedDramAicpuEntry() override
    {
        UnInitialize();
    }

    int32_t RegisterEntryTable(uint32_t entryBytes, uint32_t rowsPerSlot) override;
    int32_t GetDva(uint64_t hostPtr, uint64_t *dvaPtr) override;
    int32_t RegisterMemory(const void *address, uint64_t size) override;
    int32_t SparseCopy(uint64_t *srcPtrs, uint64_t *dstPtrs, uint32_t *lenPtrs, uint32_t *sizePtr,
                       uint8_t devIdx) override;
    int32_t EntryGather(uint64_t dstPtr, uint64_t idsPtr, uint64_t countPtr, uint8_t devIdx) override;

protected:
    int32_t InitializePool(const offload_config_t &config) override;
    void ReleaseBackendResources() override;

private:
    // rdma
    int32_t InitializePoolRdma(const offload_config_t &config);
    int32_t EntryGatherRdma(uint64_t dstPtr, uint64_t idsPtr, uint64_t countPtr, uint8_t devIdx);
    int32_t PrepareSharedCopyRdma();
    int32_t RegisterPeerPoolRdma();
    int32_t MapPeerPoolRdma(int fd, uint32_t rank, uint64_t size);
    int32_t GetPoolBacking(PoolBacking &backing) const;
    int32_t SelectLocalPeers(const std::vector<PoolBacking> &pools);

    // urma
    int32_t InitializePoolUrma(const offload_config_t &config);
    int32_t RegisterEntryTableUrma(uint32_t entryBytes, uint32_t rowsPerSlot);
    int32_t EntryGatherUrma(uint64_t dstPtr, uint64_t idsPtr, uint64_t countPtr, uint8_t devIdx);
    int32_t GatherExchangeInfo(const hybm_exchange_info &info, std::vector<uint8_t> &bytes,
                               std::vector<hybm_exchange_info> &views);
    int32_t GatherContributions();
    int32_t ConnectUrmaGroup();
    int32_t BootstrapUrmaGroup(hybm_mem_slice_t hostSlice);

private:
    uint32_t socType_{0};
    int backingFd_{-1};
    uint32_t previousPeerRank_{UINT32_MAX};
    uint32_t nextPeerRank_{UINT32_MAX};
    uint64_t peerPoolSize_{0};
    hybm_entity_t hostEntity_{nullptr};
    std::vector<hybm_device_gather_peer> contributors_;
};

} // namespace ock::offload
#endif
