/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2026. All rights reserved.
 * MemFabric_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
*/
#ifndef MF_STANDALONE_HOST_RDMA_TRANSPORT_MANAGER_H
#define MF_STANDALONE_HOST_RDMA_TRANSPORT_MANAGER_H

#include <shared_mutex>
#include "host_hcom_transport_manager.h"

namespace ock::mf::transport::host {
class StandaloneHostRdmaTransportManager : public HcomTransportManager {
public:
    Result OpenDevice(const TransportOptions &options) override;
    Result CloseDevice() override;
    Result UnregisterMemoryRegion(uint64_t addr) override;
    Result Prepare(const HybmTransPrepareOptions &param) override;
    Result UpdateRankOptions(const HybmTransPrepareOptions &param) override;
    Result RemoveRanks(const std::vector<uint32_t> &removedRanks) override;
    Result ConnectRank(uint32_t rankId) override;
    std::vector<uint32_t> GetConnectedProtocols(uint32_t rankId) const override;
    std::vector<uint32_t> GetPeerRanks() const;
    Result ReadRemote(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size) override;
    Result WriteRemote(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size) override;
    // Keep the channel and its registered buffers alive through the final HCOM completion.
    std::shared_lock<std::shared_mutex> LockForCopy()
    {
        return std::shared_lock<std::shared_mutex>(ioGate_);
    }

private:
    bool IsPeerReady(uint32_t rankId) const;
    void ReleaseRankChannel(uint32_t rankId, bool brokenOnly);
    void HcomChannelDisconnected(uint32_t rankId, Hcom_Channel ch) override;
    bool PublishConnectedChannel(uint32_t rankId, Hcom_Channel ch, bool incoming) override;

    bool isProxy_{false};
    std::vector<Hcom_Channel> brokenChannels_;
    std::shared_mutex ioGate_;
};
} // namespace ock::mf::transport::host
#endif
