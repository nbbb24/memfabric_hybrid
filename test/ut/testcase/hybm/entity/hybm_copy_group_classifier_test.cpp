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

#include <gtest/gtest.h>

#include <vector>

#include "hybm_copy_group_classifier.h"

using namespace ock::mf;

namespace {
constexpr uint64_t WINDOW = 1ULL << 20U; // 1MB 窗口，方便构造 rank 边界
constexpr uint32_t SELF_RANK = 1U;
constexpr uint64_t HBM_BASE = 0x100000000ULL;
constexpr uint64_t DRAM_BASE = 0x200000000ULL;
constexpr uint64_t RANK_CNT = 4U;

CopyGroupClassifyContext MakeContext(bool hostProxy = true)
{
    CopyGroupClassifyContext ctx{};
    ctx.selfRank = SELF_RANK;
    ctx.hostProxy = hostProxy;
    ctx.hbm.Init(HBM_BASE, WINDOW, WINDOW * RANK_CNT);
    ctx.dram.Init(DRAM_BASE, WINDOW, WINDOW * RANK_CNT);
    return ctx;
}
} // namespace

// 窗口 rank 解析：边界、跨窗口回跳与未初始化都要正确。
TEST(HybmGvaWindowResolverTest, Resolve_MapsAddressToRankWindow)
{
    GvaWindowResolver resolver;
    resolver.Init(HBM_BASE, WINDOW, WINDOW * RANK_CNT);
    uint32_t rank = 0U;
    EXPECT_FALSE(resolver.Resolve(HBM_BASE - 1U, rank)); // 基址之前
    EXPECT_TRUE(resolver.Resolve(HBM_BASE, rank));       // 第 0 个窗口起点
    EXPECT_EQ(rank, 0U);
    EXPECT_TRUE(resolver.Resolve(HBM_BASE + WINDOW * 3U + 8U, rank));
    EXPECT_EQ(rank, 3U);
    EXPECT_FALSE(resolver.Resolve(HBM_BASE + WINDOW * RANK_CNT, rank)); // 总长之外
    // 命中缓存后回跳到低窗口，缓存不能给出错误 rank
    EXPECT_TRUE(resolver.Resolve(HBM_BASE + 16U, rank));
    EXPECT_EQ(rank, 0U);

    GvaWindowResolver uninitialized;
    EXPECT_FALSE(uninitialized.Resolve(HBM_BASE, rank));
}

// 单条分类：HBM-only、远端 provider、本机 provider SHM、窗口内池外空洞、窗口外地址。
TEST(HybmCopyGroupClassifierTest, ClassifyCopyAddress_HandlesAllScopes)
{
    auto ctx = MakeContext(true);
    uint32_t rank = 0U;
    bool local = false;

    // HBM-only：命中 HBM 窗口但不在 DRAM 窗口，按 device 远端路径处理
    ClassifyCopyAddress(ctx, HBM_BASE + WINDOW * 2U + 8U, HybmConnBasedSegment::AddressScope::LOCAL_HOST, rank, local);
    EXPECT_EQ(rank, 2U);
    EXPECT_FALSE(local);

    // 远端 provider 的 DRAM：远端路径，rank 取窗口 rank
    ClassifyCopyAddress(ctx, DRAM_BASE + 8U, HybmConnBasedSegment::AddressScope::REMOTE_PROVIDER, rank, local);
    EXPECT_EQ(rank, 0U);
    EXPECT_FALSE(local);

    // 本机 provider SHM + proxy 角色：rank 回收为本 rank，走本地拷贝
    ClassifyCopyAddress(ctx, DRAM_BASE + WINDOW + 8U, HybmConnBasedSegment::AddressScope::LOCAL_PROVIDER_SHM, rank,
                        local);
    EXPECT_EQ(rank, SELF_RANK);
    EXPECT_TRUE(local);

    // 窗口内、池外的空洞：未知归属一律按远端
    ClassifyCopyAddress(ctx, DRAM_BASE + WINDOW * 3U + 8U, HybmConnBasedSegment::AddressScope::UNKNOWN, rank, local);
    EXPECT_EQ(rank, 3U);
    EXPECT_FALSE(local);

    // 窗外的普通主机内存：本 rank 本地拷贝
    ClassifyCopyAddress(ctx, DRAM_BASE + WINDOW * RANK_CNT, HybmConnBasedSegment::AddressScope::LOCAL_HOST, rank,
                        local);
    EXPECT_EQ(rank, SELF_RANK);
    EXPECT_TRUE(local);

    // 非 proxy 角色下本机 provider SHM 不再强制回本 rank
    auto nonProxyCtx = MakeContext(false);
    ClassifyCopyAddress(nonProxyCtx, DRAM_BASE + WINDOW + 8U, HybmConnBasedSegment::AddressScope::LOCAL_PROVIDER_SHM,
                        rank, local);
    EXPECT_EQ(rank, SELF_RANK); // 窗口本身就是 rank1
    EXPECT_TRUE(local);
}

// 整批分组：同批交错多种 scope 时，分组结果必须与逐条分类一致。
TEST(HybmCopyGroupClassifierTest, BuildCopyGroupMaps_SplitsLocalAndRemoteByPerItemClassification)
{
    auto ctx = MakeContext(true);

    const std::vector<uint64_t> srcVas = {
        HBM_BASE + WINDOW * 2U + 8U,   // rank2 HBM（HBM-only，远端）
        DRAM_BASE + WINDOW + 8U,       // 本机 provider SHM
        DRAM_BASE + WINDOW * 3U + 8U,  // 窗口内池外空洞
        DRAM_BASE + WINDOW * RANK_CNT, // 窗口外
    };
    const std::vector<uint64_t> dstVas = {
        DRAM_BASE + 8U,               // rank0 远端 provider
        DRAM_BASE + WINDOW + 8U,      // 本机 provider SHM
        DRAM_BASE + WINDOW * 2U + 8U, // rank2 远端 provider
        DRAM_BASE + 8U,               // rank0 远端 provider
    };
    const auto localHost = HybmConnBasedSegment::AddressScope::LOCAL_HOST;
    const auto localShm = HybmConnBasedSegment::AddressScope::LOCAL_PROVIDER_SHM;
    const auto remote = HybmConnBasedSegment::AddressScope::REMOTE_PROVIDER;
    const auto unknown = HybmConnBasedSegment::AddressScope::UNKNOWN;
    const std::vector<HybmConnBasedSegment::AddressScope> srcScopes = {localHost, localShm, unknown, localHost};
    const std::vector<HybmConnBasedSegment::AddressScope> dstScopes = {remote, localShm, remote, remote};

    CopyGroupMap localMap;
    CopyGroupMap remoteMap;
    BuildCopyGroupMaps(srcVas.size(), srcVas.data(), dstVas.data(), srcScopes.data(), dstScopes.data(), ctx, localMap,
                       remoteMap);

    // 逐条参考实现：同一判据下手工分组
    CopyGroupMap expectedLocal;
    CopyGroupMap expectedRemote;
    for (size_t i = 0; i < srcVas.size(); ++i) {
        uint32_t srcRank = ctx.selfRank;
        uint32_t dstRank = ctx.selfRank;
        bool srcLocal = true;
        bool dstLocal = true;
        ClassifyCopyAddress(ctx, srcVas[i], srcScopes[i], srcRank, srcLocal);
        ClassifyCopyAddress(ctx, dstVas[i], dstScopes[i], dstRank, dstLocal);
        const std::pair<uint32_t, uint32_t> p2pInfo{srcRank, dstRank};
        if (srcLocal && dstLocal) {
            expectedLocal[p2pInfo].push_back(static_cast<uint32_t>(i));
        } else {
            expectedRemote[p2pInfo].push_back(static_cast<uint32_t>(i));
        }
    }

    EXPECT_EQ(localMap, expectedLocal);
    EXPECT_EQ(remoteMap, expectedRemote);
    ASSERT_EQ(localMap.size(), 1U);
    EXPECT_EQ(localMap.at({SELF_RANK, SELF_RANK}), std::vector<uint32_t>({1U}));
    ASSERT_EQ(remoteMap.size(), 3U);
    EXPECT_EQ(remoteMap.at({2U, 0U}), std::vector<uint32_t>({0U}));
    EXPECT_EQ(remoteMap.at({3U, 2U}), std::vector<uint32_t>({2U}));
    EXPECT_EQ(remoteMap.at({SELF_RANK, 0U}), std::vector<uint32_t>({3U}));
}
