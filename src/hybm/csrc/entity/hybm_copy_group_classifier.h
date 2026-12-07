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
#ifndef MEMFABRIC_HYBRID_HYBM_COPY_GROUP_CLASSIFIER_H
#define MEMFABRIC_HYBRID_HYBM_COPY_GROUP_CLASSIFIER_H

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

#include "hybm_conn_based_segment.h"
#include "hybm_data_operator.h"

namespace ock {
namespace mf {

// 批量拷贝分组使用的 groupMap 类型，与 ExtOptions::groupMap 保持一致。
using CopyGroupMap = std::unordered_map<std::pair<uint32_t, uint32_t>, std::vector<uint32_t>, PairHash, PairEqual>;

// GVA 窗口 rank 解析：缓存上一个命中的窗口，连续地址只需一次除法。
class GvaWindowResolver {
public:
    void Init(uint64_t base, uint64_t windowSize, uint64_t totalSize) noexcept;

    // 地址落在 [base, base + totalSize) 时返回 true 并给出窗口 rank。
    bool Resolve(uint64_t va, uint32_t &rank) noexcept;

private:
    static constexpr uint32_t INVALID_RANK = 0xFFFFFFFFU;
    uint64_t base_{0U};
    uint64_t windowSize_{0U};
    uint64_t totalSize_{0U};
    uint32_t lastRank_{INVALID_RANK};
    uint64_t lastWindowBase_{0U};
};

// 一次批量拷贝的分类上下文：HBM/DRAM 两套窗口 + 本 rank 与 proxy 角色。
struct CopyGroupClassifyContext {
    uint32_t selfRank{0U};
    bool hostProxy{false};
    GvaWindowResolver hbm;
    GvaWindowResolver dram;
};

inline bool IsLocalAddressScope(HybmConnBasedSegment::AddressScope scope) noexcept
{
    return scope == HybmConnBasedSegment::AddressScope::LOCAL_HOST ||
           scope == HybmConnBasedSegment::AddressScope::LOCAL_PROVIDER_SHM;
}

// 单条地址分类：返回归属 rank，并按 IsLocalCopyAddress 判据给出是否本地拷贝（HBM-only 一律走远端）。
// ctx 内的窗口解析带缓存，因此按引用传入。
void ClassifyCopyAddress(CopyGroupClassifyContext &ctx, uint64_t va, HybmConnBasedSegment::AddressScope scope,
                         uint32_t &rank, bool &local) noexcept;

// 整批分类：按 (srcRank, dstRank) 分组，并按本地/远端拆成两张 groupMap。
void BuildCopyGroupMaps(size_t count, const uint64_t *srcVas, const uint64_t *dstVas,
                        const HybmConnBasedSegment::AddressScope *srcScopes,
                        const HybmConnBasedSegment::AddressScope *dstScopes, CopyGroupClassifyContext &ctx,
                        CopyGroupMap &localGroupMap, CopyGroupMap &remoteGroupMap) noexcept;

} // namespace mf
} // namespace ock
#endif // MEMFABRIC_HYBRID_HYBM_COPY_GROUP_CLASSIFIER_H
