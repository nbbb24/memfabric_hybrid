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
#include "hybm_copy_group_classifier.h"

namespace ock {
namespace mf {

void GvaWindowResolver::Init(uint64_t base, uint64_t windowSize, uint64_t totalSize) noexcept
{
    base_ = base;
    windowSize_ = windowSize;
    totalSize_ = totalSize;
    lastRank_ = INVALID_RANK;
    lastWindowBase_ = 0U;
}

bool GvaWindowResolver::Resolve(uint64_t va, uint32_t &rank) noexcept
{
    if (base_ == 0U || windowSize_ == 0U || totalSize_ == 0U || va < base_) {
        return false;
    }
    const uint64_t offset = va - base_;
    if (offset >= totalSize_) {
        return false;
    }
    if (lastRank_ != INVALID_RANK && va >= lastWindowBase_ && va - lastWindowBase_ < windowSize_) {
        rank = lastRank_;
        return true;
    }
    rank = static_cast<uint32_t>(offset / windowSize_);
    lastRank_ = rank;
    lastWindowBase_ = base_ + windowSize_ * rank;
    return true;
}

void ClassifyCopyAddress(CopyGroupClassifyContext &ctx, uint64_t va, HybmConnBasedSegment::AddressScope scope,
                         uint32_t &rank, bool &local) noexcept
{
    uint32_t hbmRank = 0U;
    uint32_t dramRank = 0U;
    const bool hbmHit = ctx.hbm.Resolve(va, hbmRank);
    const bool dramHit = ctx.dram.Resolve(va, dramRank);
    rank = ctx.selfRank;
    if (hbmHit || dramHit) {
        rank = hbmHit ? hbmRank : dramRank;
        if (ctx.hostProxy && scope == HybmConnBasedSegment::AddressScope::LOCAL_PROVIDER_SHM) {
            rank = ctx.selfRank;
        }
    }
    // 与 IsLocalCopyAddress 同判据：device VA 与未知归属一律按远端处理。
    local = !(hbmHit && !dramHit) && IsLocalAddressScope(scope);
}

void BuildCopyGroupMaps(size_t count, const uint64_t *srcVas, const uint64_t *dstVas,
                        const HybmConnBasedSegment::AddressScope *srcScopes,
                        const HybmConnBasedSegment::AddressScope *dstScopes, CopyGroupClassifyContext &ctx,
                        CopyGroupMap &localGroupMap, CopyGroupMap &remoteGroupMap) noexcept
{
    for (size_t i = 0; i < count; ++i) {
        uint32_t srcRank = ctx.selfRank;
        uint32_t dstRank = ctx.selfRank;
        bool srcLocal = true;
        bool dstLocal = true;
        ClassifyCopyAddress(ctx, srcVas[i], srcScopes[i], srcRank, srcLocal);
        ClassifyCopyAddress(ctx, dstVas[i], dstScopes[i], dstRank, dstLocal);
        const std::pair<uint32_t, uint32_t> p2pInfo{srcRank, dstRank};
        if (srcLocal && dstLocal) {
            localGroupMap[p2pInfo].push_back(static_cast<uint32_t>(i));
        } else {
            remoteGroupMap[p2pInfo].push_back(static_cast<uint32_t>(i));
        }
    }
}

} // namespace mf
} // namespace ock
