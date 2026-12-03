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

#include "hybm_urma_entry_gather.h"
#include "hybm_def.h"
#include "hybm_kernel_log.h"
#include <algorithm>

namespace {
int32_t BuildGatherTile(const HybmUrmaGatherArgs &args, HybmUrmaGatherContext &ctx, uint32_t startIndex,
                        uint32_t tileCount)
{
    auto &batch = ctx.batch;
    if (tileCount != 0) {
        HybmDeviceCopyCacheRange(args.ids + startIndex, tileCount * sizeof(*args.ids), true);
    }
    std::fill_n(batch.rank_list_num_list, batch.rank_num, 0U);
    const auto ranksEnd = batch.rank_id_list + batch.rank_num;
    const uint64_t totalRows = (static_cast<uint64_t>(batch.rank_id_list[batch.rank_num - 1]) + 1) * ctx.rowsPerPeer;
    auto findOwner = [&](uint64_t id) {
        return std::lower_bound(batch.rank_id_list, ranksEnd, static_cast<uint32_t>(id / ctx.rowsPerPeer));
    };
    for (uint32_t j = 0; j < tileCount; ++j) {
        const auto id = args.ids[startIndex + j];
        if (id < 0 || static_cast<uint64_t>(id) >= totalRows) {
            HYBM_LOGE(BM_INVALID_PARAM, "invalid gather id=%ld index=%u totalRows=%lu", id, startIndex + j, totalRows);
            return BM_INVALID_PARAM;
        }
        const auto owner = findOwner(static_cast<uint64_t>(id));
        if (owner == ranksEnd || *owner != static_cast<uint64_t>(id) / ctx.rowsPerPeer) {
            HYBM_LOGE(BM_INVALID_PARAM, "gather id refers to an empty rank, id=%ld index=%u", id, startIndex + j);
            return BM_INVALID_PARAM;
        }
        ++batch.rank_list_num_list[owner - batch.rank_id_list];
    }
    uint32_t offset = 0;
    for (uint32_t peer = 0; peer < batch.rank_num; ++peer) {
        batch.rank_start_idx_list[peer] = offset;
        ctx.cursors[peer] = offset;
        offset += batch.rank_list_num_list[peer];
    }
    for (uint32_t j = 0; j < tileCount; ++j) {
        const uint32_t index = startIndex + j;
        const uint64_t id = static_cast<uint64_t>(args.ids[index]);
        const auto owner = findOwner(id) - batch.rank_id_list;
        const uint64_t row = id % ctx.rowsPerPeer;
        auto &desc = batch.transfer_descs[ctx.cursors[owner]++];
        desc = {};
        desc.transType = ock::mf::HCOMM_TRANSFER_TYPE_READ;
        desc.transferInfo.read = {
            ctx.entryBytes, reinterpret_cast<void *>(args.destination + static_cast<uint64_t>(index) * ctx.entryBytes),
            reinterpret_cast<void *>(ctx.importedBases[owner] + row * ctx.entryBytes)};
    }
    batch.total_list_num = tileCount;
    if (tileCount != 0) {
        HybmDeviceCopyCacheRange(batch.transfer_descs, tileCount * sizeof(*batch.transfer_descs), false);
    }
    return BM_OK;
}
} // namespace

extern "C" int32_t HybmUrmaEntryGather(HybmUrmaGatherArgs *args)
{
    if (args == nullptr || args->context == nullptr || args->ids == nullptr || args->count == nullptr ||
        args->destination == 0) {
        HYBM_LOGE(BM_INVALID_PARAM, "invalid entry gather arguments");
        return BM_INVALID_PARAM;
    }
    HybmDeviceCopyCacheRange(args->context, sizeof(*args->context), true);
    auto ctx = *args->context;
    if (ctx.rowsPerPeer == 0 || ctx.entryBytes == 0 || ctx.importedBases == nullptr || ctx.peerBytes == 0 ||
        ctx.cursors == nullptr || ctx.batch.rank_num == 0 || ctx.batch.rank_id_list == nullptr ||
        ctx.batch.rank_start_idx_list == nullptr || ctx.batch.rank_list_num_list == nullptr ||
        ctx.batch.thread_list == nullptr || ctx.batch.channel_list == nullptr || ctx.batch.transfer_descs == nullptr ||
        ctx.batch.marker_descs == nullptr) {
        HYBM_LOGE(BM_INVALID_PARAM, "invalid entry gather context, peers=%u entryBytes=%u", ctx.batch.rank_num,
                  ctx.entryBytes);
        return BM_INVALID_PARAM;
    }
    HybmDeviceCopyCacheRange(ctx.importedBases, ctx.peerBytes, true);

    HybmDeviceCopyCacheRange(args->count, sizeof(*args->count), true);
    const uint32_t count = *args->count;
    if (static_cast<uint64_t>(count) * ctx.entryBytes > args->destinationBytes) {
        HYBM_LOGE(BM_INVALID_PARAM, "gather output too small, count=%u entryBytes=%u bytes=%lu", count, ctx.entryBytes,
                  args->destinationBytes);
        return BM_INVALID_PARAM;
    }
    uint32_t startIndex = 0;
    do {
        const uint32_t tileCount = std::min(ock::mf::HCOMM_BATCH_TRANSFER_MAX_DESC_NUM, count - startIndex);
        auto ret = BuildGatherTile(*args, ctx, startIndex, tileCount);
        if (ret != BM_OK) {
            return ret;
        }
        // Flush every tile for HCOMM queue progress; only the last tile signals the captured waits.
        const bool signalCompletion = tileCount == count - startIndex;
        ret = HybmSubmitBatchTransfer(&ctx.batch, "", signalCompletion);
        if (ret != BM_OK) {
            return ret;
        }
        startIndex += tileCount;
    } while (startIndex < count);
    return BM_OK;
}
