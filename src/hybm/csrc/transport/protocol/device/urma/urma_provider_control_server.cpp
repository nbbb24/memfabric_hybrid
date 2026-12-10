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

#include "urma_provider_control_server.h"
#include "hybm_conn_based_segment.h"
#include "urma_proxy_transport_manager.h"
#include <algorithm>
#include "vendor/vendor_api.h"
#include "provider_device_context.h"
#include "hybm_networks_common.h"
#include "hybm_common_include.h"
#include <arpa/inet.h>
#include <cerrno>
#include <sys/socket.h>
#include <unistd.h>
#include <poll.h>
#include <limits>
namespace ock::mf::transport::device {
UrmaProviderControlServer::Session::~Session()
{
    if (fd >= 0)
        close(fd);
}
UrmaProviderControlServer::~UrmaProviderControlServer()
{
    Stop();
}
bool UrmaProviderControlServer::Init(const ProviderServiceOptions &options)
{
    UrmaProviderContext restore;
    Stop();
    if (!cards_.empty()) {
        BM_LOG_ERROR("URMA provider initialization has retained resources");
        return false;
    }
    uint16_t port = options.listenPort;
    if (!provider_control::ResolveListenPort(port)) {
        BM_LOG_ERROR("URMA provider control port must be an integer in [1, 65535]");
        return false;
    }
    options_ = options;
    options_.transport.protocol = HYBM_DOP_TYPE_DEVICE_URMA;
    for (auto userId : options.userDeviceIds) {
        auto device = std::make_shared<UrmaProviderDevice>();
        cards_.push_back(device);
        if (device->Open(userId, options_.transport, true) != BM_OK) {
            BM_LOG_ERROR("URMA provider device initialization failed, userId=" << userId);
            Stop();
            return false;
        }
    }
    if (cards_.empty()) {
        BM_LOG_ERROR("URMA provider has no devices");
        return false;
    }
    listenFd_ = provider_control::CreateListenSocket(port);
    if (listenFd_ < 0) {
        const int listenError = errno;
        BM_LOG_ERROR("URMA provider listen failed, port=" << port << " errno=" << listenError);
        Stop();
        return false;
    }
    auto ips = NetworkGetIpAddresses();
    in_addr address{};
    address.s_addr = ips.empty() ? htonl(INADDR_LOOPBACK) : htonl(ips.front());
    controlUrl_ = std::string(inet_ntoa(address)) + ":" + std::to_string(port);
    BM_LOG_INFO("URMA provider control server listening at " << controlUrl_);
    return true;
}
bool UrmaProviderControlServer::RegisterMemory(void *hostAddr, uint64_t size, uint64_t gvaBase, uint32_t providerRank)
{
    UrmaProviderContext restore;
    if (hostAddr_ != nullptr || hostAddr == nullptr || size == 0 || gvaBase > UINT64_MAX - size || running_) {
        BM_LOG_ERROR("URMA provider invalid pool registration, size=" << size);
        return false;
    }
    hostAddr_ = hostAddr;
    size_ = size;
    gvaBase_ = gvaBase;
    rank_ = providerRank;
    for (auto &device : cards_) {
        if (!device->RegisterMemory(hostAddr, size)) {
            BM_LOG_ERROR("URMA provider pool registration failed, phyId=" << device->GetPhysicalId());
            return false;
        }
    }
    return true;
}
bool UrmaProviderControlServer::Start()
{
    if (listenFd_ < 0 || hostAddr_ == nullptr || running_)
        return false;
    for (const auto &card : cards_)
        if (!card->IsMemoryRegistered())
            return false;
    running_ = true;
    accepting_ = true;
    acceptThread_ = std::thread(&UrmaProviderControlServer::AcceptLoop, this);
    return true;
}
Result UrmaProviderControlServer::Send(const std::shared_ptr<Session> &session, const UrmaProviderMessage &message,
                                       ProviderDeadline deadline)
{
    std::lock_guard<std::mutex> lock(session->sendMutex);
    return SendUrmaProviderMessage(session->fd, message, deadline);
}
void UrmaProviderControlServer::AcceptLoop()
{
    while (accepting_) {
        pollfd item{listenFd_, POLLIN, 0};
        if (poll(&item, 1, 100) <= 0 || (item.revents & POLLIN) == 0)
            continue;
        uint64_t removalGeneration;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            removalGeneration = removalGeneration_;
        }
        int fd = accept4(listenFd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0)
            continue;
        auto session = std::make_shared<Session>(fd);
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0; i < accepted_.size();) {
            if (!accepted_[i]->ended) {
                ++i;
                continue;
            }
            workers_[i].join();
            accepted_.erase(accepted_.begin() + i);
            workers_.erase(workers_.begin() + i);
        }
        if (accepted_.size() >= static_cast<size_t>(options_.transport.rankCount) + 16U) {
            BM_LOG_ERROR("URMA provider pending connection limit reached");
            continue;
        }
        accepted_.push_back(session);
        workers_.emplace_back(&UrmaProviderControlServer::HandleClient, this, session, removalGeneration);
    }
}
void UrmaProviderControlServer::HandleClient(std::shared_ptr<Session> session, uint64_t removalGeneration)
{
    auto deadline = UrmaProviderDeadline();
    UrmaProviderMessage hello;
    Result ret = ReceiveUrmaProviderMessage(session->fd, hello, deadline);
    UrmaProviderMessage offer;
    offer.type = UrmaProviderMessageType::OFFER;
    if (ret == BM_OK && hello.type == UrmaProviderMessageType::HELLO && hello.status == BM_OK &&
        hello.protocols == HYBM_DOP_TYPE_DEVICE_URMA && hello.rank < options_.transport.rankCount &&
        hello.rank != rank_) {
        RemoveEndedSession(hello.rank);
        std::lock_guard<std::mutex> lock(mutex_);
        auto removed = rankRemovalGenerations_.find(hello.rank);
        const bool expired = removed != rankRemovalGenerations_.end() && removalGeneration < removed->second;
        if (expired) {
            BM_LOG_ERROR("URMA provider stale handshake, rank=" << hello.rank
                                                                << " handshakeGeneration=" << removalGeneration
                                                                << " removedGeneration=" << removed->second);
        }
        if (accepting_ && !expired && sessions_.count(hello.rank) == 0) {
            std::vector<std::shared_ptr<UrmaProviderDevice>> candidates;
            for (auto &card : cards_) {
                if (card->Transport().CanConnectPeer(hello.privateData))
                    candidates.push_back(card);
            }
            if (!candidates.empty()) {
                session->rank = hello.rank;
                session->card = candidates[hello.rank % candidates.size()];
                for (auto &card : candidates)
                    if (card->GetPhysicalId() == hello.phyId)
                        session->card = card;
                sessions_[hello.rank] = session;
            }
        }
    }
    if (session->card == nullptr) {
        offer.status = BM_NOT_CONNECTED;
        Send(session, offer, deadline);
    } else {
        auto &manager = session->card->Transport();
        ret = UrmaProviderContext::SetCurrentContext(session->card->GetContext());
        offer.rank = rank_;
        offer.phyId = session->card->GetPhysicalId();
        offer.gvaBase = gvaBase_;
        offer.poolSize = size_;
        offer.privateData = manager.GetPrivateData();
        if (ret == BM_OK)
            ret = manager.QueryMemoryKey(reinterpret_cast<uint64_t>(hostAddr_), offer.memoryKey);
        HybmTransPrepareOptions prepare;
        prepare.options[hello.rank].privateData = hello.privateData;
        if (ret == BM_OK)
            ret = manager.Prepare(prepare);
        offer.status = ret;
        if (Send(session, offer, deadline) != BM_OK)
            ret = BM_ERROR;
        if (ret == BM_OK) {
            auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            ret = manager.WaitRankReady(hello.rank, remaining);
        }
        UrmaProviderMessage ready;
        if (ret == BM_OK)
            ret = ReceiveUrmaProviderMessage(session->fd, ready, deadline);
        if (ret == BM_OK && (ready.type != UrmaProviderMessageType::READY || ready.status != BM_OK)) {
            BM_LOG_ERROR("URMA provider READY failed, proxyRank=" << hello.rank
                                                                  << " type=" << static_cast<uint16_t>(ready.type)
                                                                  << " peerStatus=" << ready.status);
            ret = BM_ERROR;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (session->closing || !running_)
                ret = BM_NOT_CONNECTED;
            if (ret == BM_OK)
                session->exposed = true;
        }
        UrmaProviderMessage ack;
        ack.type = UrmaProviderMessageType::ACK;
        ack.status = ret;
        auto ackRet = Send(session, ack, deadline);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            session->ready = ret == BM_OK && ackRet == BM_OK && !session->closing;
        }
        if (ret == BM_OK && ackRet == BM_OK) {
            if (session->ready) {
                BM_LOG_INFO("URMA provider link established, providerRank=" << offer.rank << " proxyRank=" << hello.rank
                                                                            << " selectedPhy=" << offer.phyId);
            }
            while (running_) {
                pollfd item{session->fd, POLLIN, 0};
                if (poll(&item, 1, 100) <= 0)
                    continue;
                UrmaProviderMessage message;
                auto receiveRet = ReceiveUrmaProviderMessage(session->fd, message, UrmaProviderDeadline());
                if (receiveRet != BM_OK) {
                    BM_LOG_INFO("URMA provider peer control session ended, proxyRank=" << session->rank
                                                                                       << " ret=" << receiveRet);
                    break;
                }
                if (message.type != UrmaProviderMessageType::QUIESCED || message.status != BM_OK) {
                    BM_LOG_ERROR("URMA provider unexpected active control frame, rank=" << session->rank);
                    break;
                }
                std::lock_guard<std::mutex> lock(mutex_);
                session->ready = false;
                session->closing = true;
                session->quiesced = true;
                changed_.notify_all();
                // QUIESCED is the final peer frame; RemoveRanks owns resource cleanup.
                break;
            }
        }
        if (!session->exposed) {
            manager.BeginRankDrain(hello.rank);
            auto cleanup = manager.RemoveRanks({hello.rank});
            std::lock_guard<std::mutex> lock(mutex_);
            session->quiesced = cleanup == BM_OK;
            auto current = sessions_.find(hello.rank);
            if (cleanup == BM_OK && !session->closing && current != sessions_.end() && current->second == session)
                sessions_.erase(current);
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    session->ready = false;
    session->ended = true;
    changed_.notify_all();
}
Result UrmaProviderControlServer::RemoveRanks(const std::vector<uint32_t> &ranks)
{
    UrmaProviderContext restore;
    std::lock_guard<std::mutex> removeLock(removeMutex_);
    Result result = BM_OK;
    if (!ranks.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++removalGeneration_;
        for (auto rank : ranks) {
            rankRemovalGenerations_[rank] = removalGeneration_;
        }
    }
    for (auto rank : ranks) {
        std::shared_ptr<Session> session;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = sessions_.find(rank);
            if (it == sessions_.end())
                continue;
            session = it->second;
            session->ready = false;
            session->closing = true;
        }
        auto deadline = UrmaProviderDeadline();
        UrmaProviderMessage drain;
        drain.type = UrmaProviderMessageType::DRAIN;
        if (session->exposed && !session->quiesced && !session->ended)
            Send(session, drain, deadline);
        {
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait_until(lock, deadline, [&] { return session->quiesced || session->ended; });
            if (!session->quiesced && !session->ended) {
                BM_LOG_ERROR("URMA provider cannot prove peer drained, rank=" << rank);
                result = BM_NOT_CONNECTED;
                continue;
            }
        }
        const auto ret = ReleaseSession(session);
        if (ret != BM_OK) {
            result = ret;
        }
    }
    return result;
}

void UrmaProviderControlServer::RemoveEndedSession(uint32_t rank)
{
    std::shared_ptr<Session> ended;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = sessions_.find(rank);
        if (it == sessions_.end() || !it->second->ended) {
            return;
        }
        ended = it->second;
    }
    std::lock_guard<std::mutex> removeLock(removeMutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = sessions_.find(rank);
        if (it == sessions_.end() || it->second != ended) {
            return;
        }
    }
    UrmaProviderContext restore;
    (void)ReleaseSession(ended);
}

Result UrmaProviderControlServer::ReleaseSession(const std::shared_ptr<Session> &session)
{
    const auto rank = session->rank;
    auto ret = UrmaProviderContext::SetCurrentContext(session->card->GetContext());
    if (ret == BM_OK) {
        ret = session->card->Transport().RemoveRanks({rank});
    }
    if (ret != BM_OK) {
        BM_LOG_ERROR("URMA provider session cleanup failed, providerRank=" << rank_ << " peerRank=" << rank
                                                                           << " ret=" << ret);
        return ret;
    }
    shutdown(session->fd, SHUT_RDWR);
    std::lock_guard<std::mutex> lock(mutex_);
    const auto current = sessions_.find(rank);
    if (current != sessions_.end() && current->second == session) {
        sessions_.erase(current);
    }
    accepted_.erase(std::remove(accepted_.begin(), accepted_.end(), session), accepted_.end());
    return BM_OK;
}
std::vector<uint32_t> UrmaProviderControlServer::GetConnectedProtocols(uint32_t rankId)
{
    std::shared_ptr<Session> session;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sessions_.find(rankId);
        if (it == sessions_.end() || !it->second->ready || it->second->closing ||
            !provider_control::SocketAlive(it->second->fd))
            return {};
        session = it->second;
    }
    UrmaProviderContext context(session->card->GetContext());
    if (!context.Valid())
        return {};
    auto protocols = session->card->Transport().GetConnectedProtocols(rankId);
    std::lock_guard<std::mutex> lock(mutex_);
    return session->ready && !session->closing ? protocols : std::vector<uint32_t>{};
}
std::vector<uint32_t> UrmaProviderControlServer::GetPeerRanks()
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<uint32_t> result;
    for (const auto &entry : sessions_)
        result.push_back(entry.first);
    return result;
}
bool UrmaProviderControlServer::CleanupCards()
{
    if (!sessions_.empty())
        return false;
    for (auto &device : cards_) {
        if (device->Close() != BM_OK || !device->CleanupComplete()) {
            return false;
        }
    }
    cards_.clear();
    hostAddr_ = nullptr;
    size_ = 0;
    return true;
}
Result UrmaProviderControlServer::CheckCopyOptions(hybm_data_copy_direction direction,
                                                   const UrmaProviderCopyOptions &options) const noexcept
{
    BM_ASSERT_LOG_AND_RETURN(direction == HYBM_GLOBAL_HOST_TO_GLOBAL_HOST && options.stream == nullptr &&
                                 options.flags == 0U,
                             "URMA provider requires synchronous G2G, rank=" << rank_ << " direction=" << direction
                                                                             << " flags=" << options.flags,
                             BM_ERROR);
    BM_ASSERT_LOG_AND_RETURN(options.peerClient != nullptr, "URMA provider peer client is unavailable, rank=" << rank_,
                             BM_NOT_CONNECTED);
    BM_ASSERT_LOG_AND_RETURN(options.segment != nullptr, "URMA provider memory segment is unavailable, rank=" << rank_,
                             BM_NOT_INITIALIZED);
    return BM_OK;
}

Result UrmaProviderControlServer::DataCopy(hybm_copy_params &params, hybm_data_copy_direction direction,
                                           const UrmaProviderCopyOptions &options) noexcept
{
    const auto prepare = CheckCopyOptions(direction, options);
    if (prepare != BM_OK) {
        return prepare;
    }

    auto &client = *options.peerClient;
    const auto src = reinterpret_cast<uint64_t>(params.src);
    const auto dst = reinterpret_cast<uint64_t>(params.dest);
    const auto size = params.dataSize;
    const auto &segment = *options.segment;
    const bool write = ContainsAddressRange(gvaBase_, size_, src, size);
    const auto remote = write ? dst : src;
    uint32_t peer{};
    if ((!write && !ContainsAddressRange(gvaBase_, size_, dst, size)) || !segment.FindRemoteRankByVa(remote, peer) ||
        peer == rank_) {
        BM_LOG_ERROR("invalid URMA provider copy range, rank=" << rank_ << " src=" << VaToStr(src)
                                                               << " dst=" << VaToStr(dst) << " size=" << size);
        return BM_INVALID_PARAM;
    }

    auto ret = RegisterPeerPool(client);
    if (ret != BM_OK) {
        return ret;
    }
    const auto local = reinterpret_cast<uint64_t>(hostAddr_) + ((write ? src : dst) - gvaBase_);
    ret = write ? client.WriteRemote(peer, local, remote, size) : client.ReadRemote(peer, local, remote, size);
    BM_ASSERT_LOG_AND_RETURN(ret == BM_OK,
                             "URMA provider copy failed, rank=" << rank_ << " peer=" << peer << " src=" << VaToStr(src)
                                                                << " dst=" << VaToStr(dst) << " size=" << size
                                                                << " ret=" << ret,
                             ret);
    return BM_OK;
}

Result UrmaProviderControlServer::BatchDataCopy(hybm_batch_copy_params &params, hybm_data_copy_direction direction,
                                                const UrmaProviderCopyOptions &options) noexcept
{
    const auto prepare = CheckCopyOptions(direction, options);
    if (prepare != BM_OK) {
        return prepare;
    }

    auto &client = *options.peerClient;
    const auto &segment = *options.segment;
    const auto providers = segment.GetImportedProviders();
    constexpr auto limit = HCOMM_BATCH_TRANSFER_MAX_DESC_NUM;
    std::vector<RankGroupMap> groups((params.batchSize - 1U) / limit + 1U);
    for (uint32_t i = 0; i < params.batchSize; ++i) {
        const auto src = reinterpret_cast<uint64_t>(params.sources[i]);
        const auto dst = reinterpret_cast<uint64_t>(params.destinations[i]);
        const auto size = params.dataSizes[i];
        uint32_t peer{};
        if (!ContainsAddressRange(gvaBase_, size_, src, size) || !segment.FindRemoteRankByVa(dst, peer) ||
            peer == rank_) {
            BM_LOG_ERROR("invalid URMA provider copy range, rank=" << rank_ << " index=" << i << " src=" << VaToStr(src)
                                                                   << " dst=" << VaToStr(dst) << " size=" << size);
            return BM_INVALID_PARAM;
        }
        const auto pool = providers.find(peer);
        if (pool == providers.end()) {
            BM_LOG_ERROR("URMA provider peer is not imported, rank=" << rank_ << " peer=" << peer << " index=" << i);
            return BM_NOT_CONNECTED;
        }
        if (!ContainsAddressRange(pool->second.gva, pool->second.size, dst, size)) {
            BM_LOG_ERROR("invalid URMA provider peer range, rank=" << rank_ << " peer=" << peer << " index=" << i
                                                                   << " gva=" << VaToStr(dst) << " size=" << size);
            return BM_INVALID_PARAM;
        }
        groups[i / limit][{rank_, peer}].push_back(i % limit);
    }

    const auto ret = RegisterPeerPool(client);
    return ret == BM_OK ? SubmitPeerBatch(client, params, groups) : ret;
}

Result UrmaProviderControlServer::SubmitPeerBatch(UrmaProxyTransportManager &client,
                                                  const hybm_batch_copy_params &params,
                                                  const std::vector<RankGroupMap> &groups)
{
    for (uint32_t offset = 0; offset < params.batchSize;) {
        const auto count = std::min(HCOMM_BATCH_TRANSFER_MAX_DESC_NUM, params.batchSize - offset);
        const hybm_batch_copy_params slice{params.sources + offset, params.destinations + offset,
                                           params.dataSizes + offset, count};
        std::vector<uint32_t> local;
        RankGroupMap unregistered;
        std::set<uint32_t> ranks;
        const auto ret = client.TransferRemoteBatchAsync(slice, HYBM_GLOBAL_HOST_TO_GLOBAL_HOST,
                                                         groups[offset / HCOMM_BATCH_TRANSFER_MAX_DESC_NUM], local,
                                                         unregistered, ranks);
        if (ret != BM_OK) {
            BM_LOG_ERROR("URMA provider batch failed, rank=" << rank_ << " offset=" << offset << " count=" << count
                                                             << " ret=" << ret);
            return ret;
        }
        const auto syncRet = client.SynchronizeRanks(ranks);
        if (syncRet != BM_OK || !local.empty() || !unregistered.empty()) {
            BM_LOG_ERROR("URMA provider batch incomplete, rank=" << rank_ << " offset=" << offset << " count=" << count
                                                                 << " ret=" << syncRet << " local=" << local.size()
                                                                 << " unregistered groups=" << unregistered.size());
            return syncRet != BM_OK ? syncRet : BM_INVALID_PARAM;
        }
        offset += count;
    }
    return BM_OK;
}

Result UrmaProviderControlServer::RegisterPeerPool(UrmaProxyTransportManager &client) const
{
    const auto hostBase = reinterpret_cast<uint64_t>(hostAddr_);
    if (client.QueryHasRegistered(hostBase, size_)) {
        return BM_OK;
    }
    TransportMemoryRegion mr{};
    mr.addr = hostBase;
    mr.size = size_;
    mr.flags = REG_MR_FLAG_DRAM;
    const auto ret = client.RegisterMappedHostMemory(mr, cards_.front()->GetMappedHostAddress());
    if (ret != BM_OK) {
        BM_LOG_ERROR("URMA provider local pool registration failed, rank=" << rank_ << " host=" << VaToStr(hostBase)
                                                                           << " size=" << size_ << " ret=" << ret);
    }
    return ret;
}

void UrmaProviderControlServer::Stop()
{
    UrmaProviderContext restore;
    std::lock_guard<std::mutex> stopLock(stopMutex_);
    accepting_ = false;
    if (listenFd_ >= 0)
        shutdown(listenFd_, SHUT_RDWR);
    if (acceptThread_.joinable())
        acceptThread_.join();
    auto ranks = GetPeerRanks();
    RemoveRanks(ranks);
    running_ = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto &session : accepted_) {
            shutdown(session->fd, SHUT_RDWR);
        }
    }
    for (auto &thread : workers_)
        if (thread.joinable())
            thread.join();
    workers_.clear();
    if (listenFd_ >= 0)
        close(listenFd_);
    listenFd_ = -1;
    CleanupCards();
    accepted_.clear();
}
bool UrmaProviderControlServer::CleanupComplete()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return cards_.empty() && sessions_.empty();
}
} // namespace ock::mf::transport::device
