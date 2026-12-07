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

#include <atomic>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "hybm_transport_manager.h"
#include "rdma_provider_device.h"
#include "hybm_acl_notify.h"
#include "hybm_rdma_aicpu.h"
#include "hybm_kernel_hepler.h"
#include "device_chip_info.h"
#include "vendor/ascend/acl_rt_def.h"

namespace ock {
namespace mf {
namespace transport {
namespace device {

class RdmaProxyTransportManager : public TransportManager {
public:
    explicit RdmaProxyTransportManager() = default;
    ~RdmaProxyTransportManager() override;

    Result OpenDevice(const TransportOptions &options) override;
    Result CloseDevice() override;
    Result RegisterMemoryRegion(const TransportMemoryRegion &mr) override;
    Result UnregisterMemoryRegion(uint64_t addr) override;
    bool QueryHasRegistered(uint64_t addr, uint64_t size) override;
    bool QueryRegisteredRange(uint64_t addr, uint64_t size, uint64_t &mrBegin, uint64_t &mrEnd) override;
    bool SupportsRegisteredRange() const noexcept override
    {
        return true;
    }
    Result QueryMemoryKey(uint64_t addr, TransportMemoryKey &key) override;
    void UpdateMemoryKey(TransportMemoryKey &key, void *addr) override;
    std::vector<uint32_t> GetConnectedProtocols(uint32_t rankId) const override;
    Result Prepare(const HybmTransPrepareOptions &options) override;
    Result ConnectRank(uint32_t rankId) override;
    Result RemoveRanks(const std::vector<uint32_t> &removedRanks) override;
    Result UpdateRankOptions(const HybmTransPrepareOptions &options) override;
    const std::string &GetNic() const override;
    const TransportPrivateData GetPrivateData() const override;
    Result ReadRemote(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size) override;
    Result WriteRemote(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size) override;
    Result ReadRemoteAsync(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size) override;
    Result WriteRemoteAsync(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size) override;
    Result Synchronize(uint32_t rankId) override;
    Result WriteRemoteBatchAsync(uint32_t rankId, const CopyDescriptor &descriptor) override;
    Result ReadRemoteBatchAsync(uint32_t rankId, const CopyDescriptor &descriptor) override;

private:
    struct RegisterEntry {
        uint64_t hostAddr{0};
        uint64_t size{0};
        uint64_t dva{0};
        uint32_t lkey{0};
        uint32_t rkey{0};
        void *mrHandle{nullptr};
        bool ownsHostMapping{false};
        bool active{true};
    };
    struct DirectLink {
        std::string controlUrl;
        uint64_t requestedGvaBase{0};
        int fd{-1};
        void *qpHandle{nullptr};
        uint64_t npuAddrBase{0};
        uint64_t providerGvaBase{0};
        uint64_t totalSize{0};
        uint32_t rkey{0};
        uint64_t notifySourceAddr{0};
        uint32_t notifySourceRkey{0};
        bool pendingWait{false};
        // AICPU 直发（AI QP）场景：device 侧 QP 地址、SQ doorbell 寄存器地址与深度
        uint64_t aiQpAddr{0};
        uint64_t doorbellAddr{0};
        uint32_t dbIndex{0};
        uint32_t sqDepth{0};
        // 本端 AI QP 创建时配置的发送 CQ 深度，用于按 CQE 预算限制单批大小
        uint32_t sendCqDepth{0};
    };
    struct AicpuPending {
        bool pending{false};
        uint32_t rankId{0};
        uint64_t outAddr{0};
        uint32_t expectedPosted{0};
        uint32_t sqId{0};
        uint32_t sqStreamId{0};
        uint32_t devId{0};
    };
    struct DoorbellStream {
        ~DoorbellStream();
        void Reset();

        void *stream{nullptr};
        uint32_t sqId{0};
        uint32_t streamId{0};
    };
    Result ConnectProvider(uint32_t rankId, const TransportRankPrepareInfo &info);
    bool FindRegister(uint64_t addr, RegisterEntry &entry);
    Result ReleaseRegister(RegisterEntry &entry);
    Result RemoteIO(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size, bool write, bool wait = true);
    Result RemoteBatchIO(uint32_t rankId, const CopyDescriptor &descriptor, bool write);
    std::shared_ptr<std::mutex> LinkMutexFor(uint32_t rankId);
    void InvalidateLinkLocked(uint32_t rankId);
    // AICPU 直发：AI QP + AICPU kernel 提交，host 只敲一次的路径
    bool InitAicpu();
    void CloseAicpu();
    int SubmitAicpuBatch(uint32_t rankId, const DirectLink &link, const std::vector<uint64_t> &localDvas,
                         const std::vector<uint32_t> &lkeys, const std::vector<uint64_t> &remoteAddrs,
                         const std::vector<uint64_t> &sizes, bool write);
    int EnsureAicpuNotify();
    int ReadAndCheckAicpuOut(uint32_t rankId);

private:
    bool closeFailed_{false};
    RdmaProviderDevice device_;
    std::string nic_;
    uint32_t rankId_{0};
    uint32_t deviceId_{0};
    mutable std::mutex mutex_;
    // 结构变更（建链/拆链/注册）与数据面互斥；数据面之间按 rank 并发。
    std::shared_mutex ioGate_;
    std::mutex operationMutex_;
    std::unordered_map<uint32_t, std::shared_ptr<std::mutex>> linkMutexes_;
    std::vector<RegisterEntry> registers_;
    std::unordered_map<uint32_t, DirectLink> links_;
    std::unordered_map<uint32_t, TransportRankPrepareInfo> preparedProviders_;

    bool useAicpu_{false};
    aclrtBinHandle aicpuBin_{nullptr};
    DeviceFuncHandles aicpuPostSend_{};
    std::shared_ptr<DeviceChipInfo> deviceChipInfo_;
    uint64_t notifyBlockAddr_{0};
    uint32_t notifyLkey_{0};
    uint32_t aicpuMaxSendNum_{1024U};
    std::atomic<uint64_t> wrIdx_{0};
    // AICPU 资源代际：Init/Close 时递增，用于判定 thread_local 缓存是否属于当前这次初始化。
    // Close 只能清理调用线程的 thread_local，其它线程的缓存靠代际比对失效。
    static std::atomic<uint64_t> aicpuGeneration_;
    static thread_local HybmAclNotifyPtr aicpuNotify_;
    static thread_local RdmaProxyTransportManager *aicpuNotifyOwner_;
    static thread_local uint64_t aicpuNotifyGeneration_;
    static thread_local uint64_t aicpuBufferGeneration_;
    static thread_local AicpuPending aicpuPending_;
    static thread_local DoorbellStream aicpuDoorbell_;
};

} // namespace device
} // namespace transport
} // namespace mf
} // namespace ock
