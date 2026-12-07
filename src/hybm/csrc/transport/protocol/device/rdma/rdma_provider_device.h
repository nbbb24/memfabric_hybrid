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

#pragma once

#include <memory>
#include <mutex>

#include "vendor/ascend/dl_hccp_def.h"
#include "provider_device_context.h"

namespace ock {
namespace mf {
namespace transport {
namespace device {

class RdmaProviderControlServer;
class RdmaProxyTransportManager;

// 本端 RDMA 设备（当前进程自己 NPU 上的 HCCP rdev），不是对端 provider 对象：provider 进程
// （RdmaProviderControlServer，每卡一个实例）与 proxy 进程（RdmaProxyTransportManager，一个实例）
// 各自持有本端设备，对端只以 link 数据（fd/QP/rkey/notify 地址）的形式出现。
struct RdmaProviderDevice {
    ~RdmaProviderDevice();
    uint32_t userId{0};
    uint32_t logicId{0};
    uint32_t phyId{0};
    void *rdmaHandle{nullptr};
    void *mrHandle{nullptr};
    void *dvaBase{nullptr};
    void *hostAddr{nullptr};
    uint64_t mrSize{0};
    HccpMrInfo mrInfo{};
    std::mutex qpMutex;
    std::shared_ptr<RdmaProviderDeviceContext> context;

    // ---- 本端设备与建链：proxy、provider 两侧共用 ----
    bool Open(uint32_t userDeviceId, uint32_t rankCount);
    void Close();
    bool RegisterMemory(void *hostAddr, uint64_t size);
    bool RegisterMr(void *addr, uint64_t size, bool isHbm, HccpMrInfo &info, void *&mrHandle);
    void UnregisterMemory();
    bool CreateQp(void *&qpHandle, TypicalQp &localQp);
    bool ModifyQp(void *qpHandle, TypicalQp &localQp, TypicalQp &remoteQp);
    bool GetNotifySource(uint64_t &addr, uint32_t &rkey);
    void DestroyQp(void *qpHandle);

    // ---- 发起端数据面：仅 proxy 侧使用，provider 进程只提供内存与 QP，不提交数据 ----
    // 创建 AI QP（RaQpAiCreate）：额外返回 device 侧 QP 地址与 SQ doorbell 信息，供 AICPU 直发使用。
    bool CreateAiQp(void *&qpHandle, TypicalQp &localQp, HccpAiQpInfo &aiInfo);
    // 本端 AI QP 创建时实际配置的发送 CQ 深度。cq_cstm=0 时 hccp 不回填 data_plane_info.scq，
    // 调用方（proxy）需要用它按 CQE 预算限制单批大小。
    uint32_t GetAiSendCqDepth() const noexcept
    {
        return aiSendCqDepth;
    }
    uint32_t aiSendCqDepth{0};
    bool UsesNotifyCompletion() const;
    // 只提交一笔数据 WR（含敲 doorbell），不做完成等待：批量提交 N 笔后由 WaitTransfer 统一等一次。
    bool SubmitTransfer(void *qpHandle, uint64_t localDva, uint32_t lkey, uint64_t remoteAddr, uint32_t rkey,
                        uint64_t size, bool write);
    // 一次完成等待，覆盖该 QP 上此前提交的全部 WR（fence 读 + notify），实现"一批一次往返"。
    bool WaitTransfer(void *qpHandle, uint64_t notifySourceAddr, uint32_t notifySourceRkey);

private:
    friend class RdmaProviderControlServer;
    friend class RdmaProxyTransportManager;
    bool TryDestroyQp(void *&qpHandle);
    bool cleanupBlocked_{false};
};

bool RdmaProviderLinkReady(const RdmaProviderDevice &device, void *qp, int fd);
bool ReleaseRegisteredMr(RdmaProviderDevice &device, void *&handle, void *hostAddress, bool isHbm);

} // namespace device
} // namespace transport
} // namespace mf
} // namespace ock
