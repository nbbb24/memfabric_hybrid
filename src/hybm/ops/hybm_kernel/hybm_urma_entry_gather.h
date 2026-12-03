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

#ifndef MF_HYBM_URMA_ENTRY_GATHER_H
#define MF_HYBM_URMA_ENTRY_GATHER_H

#include <cstdint>
#include <type_traits>
#include "hybm_batch_transfer.h"
#include "hybm_device_copy_common.h"

struct HybmUrmaGatherContext {
    uint32_t entryBytes;
    uint32_t rowsPerPeer;
    uint64_t *importedBases;
    uint64_t peerBytes;
    uint32_t *cursors;
    HybmBatchTransferParam batch;
};

struct HybmUrmaGatherArgs {
    const HybmUrmaGatherContext *context;
    const int64_t *ids;
    const uint32_t *count;
    uint64_t destination;
    uint64_t destinationBytes;
};

static_assert(std::is_trivially_copyable<HybmUrmaGatherContext>::value, "gather context ABI");
static_assert(std::is_trivially_copyable<HybmUrmaGatherArgs>::value, "gather arguments ABI");

extern "C" int32_t HybmUrmaEntryGather(HybmUrmaGatherArgs *args);

#endif // MF_HYBM_URMA_ENTRY_GATHER_H
