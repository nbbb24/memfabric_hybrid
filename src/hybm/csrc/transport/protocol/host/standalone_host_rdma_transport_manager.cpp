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
#include "standalone_host_rdma_transport_manager.h"
#include "hybm_logger.h"

using namespace ock::mf;
using namespace ock::mf::transport;
using namespace ock::mf::transport::host;

Result StandaloneHostRdmaTransportManager::OpenDevice(const TransportOptions &options)
{
    std::unique_lock<std::shared_mutex> ioLock(ioGate_);
    if (rpcService_ == 0) {
        isProxy_ = options.isProxy;
        brokenChannels_.assign(options.rankCount, 0);
    }
    return OpenService(options, ReconnectMode::EXPLICIT);
}

Result StandaloneHostRdmaTransportManager::CloseDevice()
{
    std::unique_lock<std::shared_mutex> ioLock(ioGate_);
    if (rpcService_ != 0 && openRefCnt_ == 1) {
        for (uint32_t rank = 0; rank < rankCount_; ++rank) {
            ReleaseRankChannel(rank, false);
            if (rank != rankId_) {
                std::lock_guard<std::mutex> mrLock(mrMutex_[rank]);
                mrs_[rank].clear(); // Imported keys have no local HCOM MR handle.
            }
        }
    }
    return HcomTransportManager::CloseDevice();
}

Result StandaloneHostRdmaTransportManager::UnregisterMemoryRegion(uint64_t addr)
{
    std::unique_lock<std::shared_mutex> lock(ioGate_);
    return rpcService_ == 0 ? BM_OK : HcomTransportManager::UnregisterMemoryRegion(addr);
}

Result StandaloneHostRdmaTransportManager::Prepare(const HybmTransPrepareOptions &param)
{
    return UpdateRankOptions(param);
}

Result StandaloneHostRdmaTransportManager::UpdateRankOptions(const HybmTransPrepareOptions &param)
{
    std::unique_lock<std::shared_mutex> ioLock(ioGate_);
    for (const auto &[rank, info] : param.options) {
        if (rank >= rankCount_) {
            BM_LOG_ERROR("invalid host RDMA peer rank=" << rank << " world=" << rankCount_);
            return BM_INVALID_PARAM;
        }
    }
    auto ret = UpdateRankMrInfos(param.options);
    if (ret != BM_OK) {
        return ret;
    }
    for (const auto &[rank, info] : param.options) {
        nics_[rank] = info.nic;
    }
    return BM_OK;
}

Result StandaloneHostRdmaTransportManager::RemoveRanks(const std::vector<uint32_t> &removedRanks)
{
    std::unique_lock<std::shared_mutex> ioLock(ioGate_);
    for (auto rank : removedRanks) {
        if (rank >= rankCount_) {
            BM_LOG_ERROR("invalid host RDMA removed rank=" << rank << " world=" << rankCount_);
            return BM_INVALID_PARAM;
        }
    }
    for (auto rank : removedRanks) {
        if (rank == rankId_) {
            continue;
        }
        ReleaseRankChannel(rank, false);
        nics_[rank].clear();
        std::lock_guard<std::mutex> mrLock(mrMutex_[rank]);
        mrs_[rank].clear();
    }
    return BM_OK;
}

Result StandaloneHostRdmaTransportManager::ConnectRank(uint32_t rankId)
{
    std::unique_lock<std::shared_mutex> ioLock(ioGate_);
    if (!isProxy_) {
        return BM_OK;
    }
    if (rankId >= rankCount_ || nics_[rankId].empty()) {
        BM_LOG_ERROR("host RDMA provider endpoint unavailable, rank=" << rankId);
        return BM_NOT_INITIALIZED;
    }
    {
        std::lock_guard<std::mutex> mrLock(mrMutex_[rankId]);
        if (mrs_[rankId].empty()) {
            BM_LOG_ERROR("host RDMA provider pool MR unavailable, rank=" << rankId);
            return BM_NOT_INITIALIZED;
        }
    }
    ReleaseRankChannel(rankId, true);
    auto ret = ConnectHcomChannel(rankId, nics_[rankId]);
    if (ret == BM_OK && !IsPeerReady(rankId)) {
        BM_LOG_ERROR("host RDMA channel is not ready after connect, rank=" << rankId);
        return BM_NOT_CONNECTED;
    }
    return ret;
}

void StandaloneHostRdmaTransportManager::ReleaseRankChannel(uint32_t rankId, bool brokenOnly)
{
    Hcom_Channel channel;
    {
        std::lock_guard<std::mutex> lock(channelMutex_[rankId]);
        if (brokenOnly && channels_[rankId] != 0 && channels_[rankId] != brokenChannels_[rankId]) {
            return;
        }
        channel = std::exchange(channels_[rankId], 0);
        brokenChannels_[rankId] = 0;
    }
    if (channel != 0) {
        DisConnectHcomChannel(rankId, channel);
    }
}

void StandaloneHostRdmaTransportManager::HcomChannelDisconnected(uint32_t rankId, Hcom_Channel ch)
{
    if (rankId >= channelMutex_.size()) {
        BM_LOG_ERROR("broken host RDMA channel with invalid rank=" << rankId);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(channelMutex_[rankId]);
        if (channels_[rankId] == ch || (isProxy_ && channels_[rankId] == 0)) {
            brokenChannels_[rankId] = ch;
        }
        // Proxy releases the broken handle under ioGate_ after its in-flight batch returns.
        if (isProxy_ || channels_[rankId] != ch) {
            return;
        }
        channels_[rankId] = 0;
    }
    DisConnectHcomChannel(rankId, ch);
}

bool StandaloneHostRdmaTransportManager::PublishConnectedChannel(uint32_t rankId, Hcom_Channel ch, bool incoming)
{
    Hcom_Channel previous;
    {
        std::lock_guard<std::mutex> lock(channelMutex_[rankId]);
        // HCOM can report a broken channel before ServiceConnect returns its handle.
        if (ch == 0 || (!incoming && brokenChannels_[rankId] == ch)) {
            return false;
        }
        previous = std::exchange(channels_[rankId], ch);
        brokenChannels_[rankId] = 0;
    }
    if (previous != 0 && previous != ch) {
        DisConnectHcomChannel(rankId, previous);
    }
    return true;
}

bool StandaloneHostRdmaTransportManager::IsPeerReady(uint32_t rankId) const
{
    if (rankId >= rankCount_) {
        return false;
    }
    std::lock_guard<std::mutex> channelLock(channelMutex_[rankId]);
    if (channels_[rankId] == 0 || channels_[rankId] == brokenChannels_[rankId]) {
        return false;
    }
    if (isProxy_) {
        std::lock_guard<std::mutex> mrLock(mrMutex_[rankId]);
        return !mrs_[rankId].empty();
    }
    return true;
}

std::vector<uint32_t> StandaloneHostRdmaTransportManager::GetConnectedProtocols(uint32_t rankId) const
{
    return IsPeerReady(rankId) ? std::vector<uint32_t>{HYBM_DOP_TYPE_HOST_RDMA} : std::vector<uint32_t>{};
}

std::vector<uint32_t> StandaloneHostRdmaTransportManager::GetPeerRanks() const
{
    std::vector<uint32_t> peers;
    for (uint32_t rank = 0; rank < rankCount_; ++rank) {
        std::lock_guard<std::mutex> lock(channelMutex_[rank]);
        if (channels_[rank] != 0 || brokenChannels_[rank] != 0) {
            peers.push_back(rank);
        }
    }
    return peers;
}

Result StandaloneHostRdmaTransportManager::ReadRemote(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size)
{
    auto ret = ReadRemoteAsync(rankId, lAddr, rAddr, size);
    return ret == BM_OK ? Synchronize(rankId) : ret;
}

Result StandaloneHostRdmaTransportManager::WriteRemote(uint32_t rankId, uint64_t lAddr, uint64_t rAddr, uint64_t size)
{
    auto ret = WriteRemoteAsync(rankId, lAddr, rAddr, size);
    return ret == BM_OK ? Synchronize(rankId) : ret;
}
