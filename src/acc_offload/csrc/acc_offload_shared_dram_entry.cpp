/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * MemFabric_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <new>
#include "hybm_big_mem.h"
#include "smem_net_common.h"
#include "smem_store_factory.h"
#include "network_endpoint_util.h"
#include "mf_env_define.h"
#include "mf_env_util.h"
#include "mf_ipv4_validator.h"
#include "vendor/vendor_api.h"
#include "acc_offload_launch.h"
#include "acc_offload_pool_fingerprint.h"
#include "acc_offload_shared_dram_entry.h"

namespace ock {
namespace offload {

using namespace ock::smem;

constexpr uint64_t GB = 1024ULL * 1024ULL * 1024ULL;

std::mutex AccOffloadSharedDramEntry::gStoreMutex;
std::set<std::string> AccOffloadSharedDramEntry::gStores;

static uint64_t AlignUp(uint64_t value, uint64_t align) noexcept
{
    return (value + align - 1) & ~(align - 1);
}

/* Wire format of one serialized exchange info: [descLen (4B)][desc (descLen)].
 * desc is a process-local pointer and must never be gathered as-is — the old
 * struct-array gather shipped raw pointers and mis-parsed every rank past 0. */
static int32_t SerializeExchangeInfos(const std::vector<hybm_exchange_info> &infos, uint32_t selfRank,
                                      std::vector<uint8_t> &payload)
{
    for (const auto &info : infos) {
        if (info.desc == nullptr || info.descLen == 0) {
            OFFLOAD_LOG_ERROR("exchange info invalid, descLen: " << info.descLen << ", rankId: " << selfRank);
            return OFFLOAD_ERROR;
        }
        const auto *lenBytes = reinterpret_cast<const uint8_t *>(&info.descLen);
        payload.insert(payload.end(), lenBytes, lenBytes + sizeof(info.descLen));
        payload.insert(payload.end(), info.desc, info.desc + info.descLen);
    }
    return OFFLOAD_OK;
}

/* Rebuild one peer rank's infos from its gathered byte chunk. desc buffers are
 * new[]-allocated so the later hybm_export_info_free is the matching free. */
static int32_t ParseExchangeInfos(const uint8_t *chunk, uint32_t chunkLen, uint32_t peerRank, uint32_t selfRank,
                                  std::vector<hybm_exchange_info> &out)
{
    uint32_t offset = 0;
    while (offset + sizeof(uint32_t) <= chunkLen) {
        uint32_t descLen = 0;
        memcpy(&descLen, chunk + offset, sizeof(descLen));
        offset += sizeof(descLen);
        if (descLen == 0 || offset + descLen > chunkLen) {
            OFFLOAD_LOG_ERROR("exchange payload corrupt, peerRank: " << peerRank << ", offset: " << offset
                                                                     << ", descLen: " << descLen << ", chunkLen: "
                                                                     << chunkLen << ", rankId: " << selfRank);
            return OFFLOAD_ERROR;
        }
        auto *desc = new (std::nothrow) uint8_t[descLen];
        if (desc == nullptr) {
            OFFLOAD_LOG_ERROR("alloc exchange desc failed, descLen: " << descLen << ", peerRank: " << peerRank
                                                                      << ", rankId: " << selfRank);
            return OFFLOAD_ERROR;
        }
        memcpy(desc, chunk + offset, descLen);
        offset += descLen;
        out.push_back({desc, descLen});
    }
    return OFFLOAD_OK;
}

static void FreeExchangeInfos(std::vector<hybm_exchange_info> &infos)
{
    for (auto &info : infos) {
        hybm_export_info_free(&info);
    }
    infos.clear();
}

static int32_t AllGatherAndImportPeers(const SmemGroupEnginePtr &group,
                                       const std::vector<hybm_exchange_info> &localInfos, hybm_entity_t entity,
                                       uint32_t importFlags, uint32_t rankCount, uint32_t selfRank)
{
    std::vector<uint8_t> localPayload;
    auto ret = SerializeExchangeInfos(localInfos, selfRank, localPayload);
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    uint32_t payloadSize = static_cast<uint32_t>(localPayload.size());
    std::vector<uint32_t> payloadSizes(rankCount, 0);
    ret = group->GroupAllGather(reinterpret_cast<const char *>(&payloadSize), sizeof(uint32_t),
                                reinterpret_cast<char *>(payloadSizes.data()), rankCount * sizeof(uint32_t));
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("exchange size allgather failed, result: " << ret << ", rankId: " << selfRank
                                                                     << ", rankCount: " << rankCount);
        return ret;
    }
    uint32_t maxPayload = *std::max_element(payloadSizes.cbegin(), payloadSizes.cend());
    if (maxPayload == 0) {
        return group->GroupBarrier();
    }
    localPayload.resize(maxPayload, 0);
    std::vector<uint8_t> allPayloads(static_cast<size_t>(rankCount) * maxPayload, 0);
    ret = group->GroupAllGather(reinterpret_cast<const char *>(localPayload.data()), maxPayload,
                                reinterpret_cast<char *>(allPayloads.data()), rankCount * maxPayload);
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("exchange payload allgather failed, result: " << ret << ", rankId: " << selfRank
                                                                        << ", maxPayload: " << maxPayload);
        return ret;
    }

    std::vector<hybm_exchange_info> peerInfos;
    for (uint32_t r = 0; r < rankCount; r++) {
        if (r == selfRank) {
            continue;
        }
        const uint8_t *chunk = allPayloads.data() + static_cast<size_t>(r) * maxPayload;
        if (ParseExchangeInfos(chunk, payloadSizes[r], r, selfRank, peerInfos) != OFFLOAD_OK) {
            FreeExchangeInfos(peerInfos);
            return OFFLOAD_ERROR;
        }
    }
    if (!peerInfos.empty()) {
        size_t peerCount = peerInfos.size();
        ret = hybm_import(entity, peerInfos.data(), peerCount, nullptr, importFlags);
        FreeExchangeInfos(peerInfos);
        if (ret != OFFLOAD_OK) {
            OFFLOAD_LOG_ERROR("hybm import peer infos failed, result: " << ret << ", count: " << peerCount
                                                                        << ", rankId: " << selfRank);
            return ret;
        }
    }
    return group->GroupBarrier();
}

int32_t AccOffloadSharedDramEntry::AllocAndExportHostSlices()
{
    // 整池一次性申请（单 allocation = 单 share handle）：分片申请会使跨片的注册区域
    // 携带多个 share handle，超出交换协议容量；单次申请失败时直接暴露容量/碎片问题
    const uint64_t totalSize = options_.hostVASpace;
    OFFLOAD_LOG_INFO("alloc host slice: totalSize: " << totalSize << ", rankId: " << options_.rankId);
    auto memSlice = hybm_alloc_local_memory(entity_, HYBM_MEM_TYPE_HOST, totalSize, 0);
    if (memSlice == nullptr) {
        OFFLOAD_LOG_ERROR("alloc local host mem failed, totalSize: " << totalSize << ", rankId: " << options_.rankId);
        return OFFLOAD_ERROR;
    }
    hybm_exchange_info sliceInfo{};
    auto ret = hybm_export(entity_, memSlice, 0, &sliceInfo);
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("export host slice failed, result: " << ret << ", totalSize: " << totalSize
                                                               << ", rankId: " << options_.rankId);
        return ret;
    }
    slices_.push_back(memSlice);
    sliceInfos_.push_back(sliceInfo);
    OFFLOAD_LOG_INFO("alloc and export host slices done, sliceCount: " << sliceInfos_.size() << ", totalSize: "
                                                                       << totalSize << ", rankId: " << options_.rankId);
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramEntry::ValidateSharedConfig(const offload_config_t &config)
{
    if (config.worldSize == 0) {
        OFFLOAD_LOG_ERROR("shared dram world size is 0, rankId: " << config.rankId);
        return OFFLOAD_ERROR;
    }
    if (config.rankId >= config.worldSize) {
        OFFLOAD_LOG_ERROR("rankId out of range, rankId: " << config.rankId << ", worldSize: " << config.worldSize);
        return OFFLOAD_ERROR;
    }
    /* machines carry a uniform rank count: machineRank = rankId / localWorldSize */
    if (config.localWorldSize != 0 &&
        (config.localWorldSize > config.worldSize || config.worldSize % config.localWorldSize != 0)) {
        OFFLOAD_LOG_ERROR("invalid localWorldSize, localWorldSize: " << config.localWorldSize
                                                                     << ", worldSize: " << config.worldSize
                                                                     << ", rankId: " << config.rankId);
        return OFFLOAD_ERROR;
    }

    if (AlignUp(config.allocSize, GB) > AlignUp(config.reserveSize, GB)) {
        OFFLOAD_LOG_ERROR("allocSize exceeds reserveSize, allocSize: " << config.allocSize
                                                                       << ", reserveSize: " << config.reserveSize
                                                                       << ", rankId: " << config.rankId);
        return OFFLOAD_ERROR;
    }
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramEntry::ResolveStoreUrl(const offload_config_t &config)
{
    if (config.storeUrl[0] != '\0') {
        storeUrl_ = config.storeUrl;
        return OFFLOAD_OK;
    }
    const std::string &envUrl = mf::env::MF_CONFIG_STORE_URL;
    if (!envUrl.empty()) {
        storeUrl_ = envUrl;
        return OFFLOAD_OK;
    }
    uint32_t localWorld = NormalizeLocalWorldSize(config.worldSize, config.localWorldSize);
    if (localWorld != config.worldSize) {
        OFFLOAD_LOG_ERROR("multi-machine pool needs an explicit store (config.storeUrl or ASCEND_MF_STORE_URL), "
                          "rankId: "
                          << config.rankId << ", worldSize: " << config.worldSize
                          << ", localWorldSize: " << config.localWorldSize);
        return OFFLOAD_ERROR;
    }
    constexpr int portBase = 8500;
    storeUrl_ = "tcp://127.0.0.1:" + std::to_string(portBase + config.deviceId / localWorld);
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramEntry::CreateGroupStore(const offload_config_t &config, uint32_t timeoutSeconds)
{
    if (group_ != nullptr) {
        return OFFLOAD_OK;
    }
    UrlExtraction extraction;
    if (extraction.ExtractIpPortFromUrl(storeUrl_) != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("extract ip port from url failed, storeUrl: " << storeUrl_ << ", rankId: " << config.rankId);
        return OFFLOAD_ERROR;
    }

    if (timeoutSeconds == 0) {
        timeoutSeconds = mf::MfEnvUtil::GetUintOrDefault(mf::env::MF_GROUP_JOIN_MAX_TIMEOUT, SMEM_DEFAUT_WAIT_TIME);
    }
    groupConfig_ = config;
    auto baseStore = AcquireStore(groupConfig_, timeoutSeconds);
    if (baseStore == nullptr) {
        return OFFLOAD_ERROR;
    }

    auto prefix = "(" + std::to_string(HYBM_ENTITY_ID_OFFLOAD_BASE) + ")_";
    auto offloadStore = StoreFactory::PrefixStore(baseStore, "OFFLOAD_");
    entryStore_ = StoreFactory::PrefixStore(offloadStore, prefix);
    if (entryStore_ == nullptr) {
        OFFLOAD_LOG_ERROR("create prefix store failed, storeUrl: " << storeUrl_);
        return OFFLOAD_ERROR;
    }

    SmemGroupOption groupOpt = {config.worldSize,
                                groupConfig_.rankId,
                                static_cast<uint64_t>(timeoutSeconds) * SECOND_TO_MILLSEC,
                                false,
                                nullptr,
                                nullptr,
                                nullptr,
                                nullptr};
    group_ = SmemNetGroupEngine::Create(entryStore_, groupOpt);
    if (group_ == nullptr) {
        OFFLOAD_LOG_ERROR("create net group failed, rankId: " << config.rankId << ", worldSize: " << config.worldSize
                                                              << ", storeUrl: " << storeUrl_);
        return OFFLOAD_ERROR;
    }
    auto ret = group_->GroupBarrier();
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("group barrier after create failed, result: " << ret << ", rankId: " << config.rankId);
        return OFFLOAD_ERROR;
    }
    return OFFLOAD_OK;
}

StorePtr AccOffloadSharedDramEntry::AcquireStore(offload_config_t &config, uint32_t timeoutSeconds)
{
    std::lock_guard<std::mutex> lock(gStoreMutex);
    if (gStores.count(storeUrl_) != 0) {
        OFFLOAD_LOG_ERROR("store URL is already used by another offload instance, storeUrl: "
                          << storeUrl_ << ", worldSize: " << config.worldSize << ", rankId: " << config.rankId
                          << ", entityId: " << entityId_);
        storeUrl_.clear();
        return nullptr;
    }
    smem_tls_config tlsCfg{};
    StoreFactory::SetTlsInfo(tlsCfg);
    const bool autoRanking = config.rankId == UINT32_MAX;
    uint16_t model = config.rankId == 0 ? CSM_BOTH : CSM_CLIENT;
    if (autoRanking) {
        UrlExtraction extraction;
        std::string localIp;
        if (extraction.ExtractIpPortFromUrl(storeUrl_) != OFFLOAD_OK ||
            !NetworkEndpointUtil::GetLocalIpWithTarget(extraction.ip, localIp)) {
            OFFLOAD_LOG_ERROR("cannot resolve local store endpoint, storeUrl: " << storeUrl_);
            return nullptr;
        }
        model = (localIp == extraction.ip || mf::NetValidator::IsZeroIpV4(extraction.ip)) ? CSM_BOTH : CSM_CLIENT;
    }
    auto store = StoreFactory::CreateStoreByUrl(storeUrl_, model, config.worldSize,
                                                autoRanking ? -1 : static_cast<int32_t>(config.rankId),
                                                autoRanking ? static_cast<int32_t>(timeoutSeconds) : -1);
    if (autoRanking && model == CSM_BOTH && store == nullptr && StoreFactory::GetFailedReason() == SM_RESOURCE_IN_USE) {
        store = StoreFactory::CreateStoreByUrl(storeUrl_, CSM_CLIENT, config.worldSize, -1, timeoutSeconds);
    }
    if (store == nullptr) {
        OFFLOAD_LOG_ERROR("create store failed, storeUrl: " << storeUrl_ << ", rankId: " << config.rankId
                                                            << ", worldSize: " << config.worldSize);
        return nullptr;
    }
    gStores.insert(storeUrl_);
    if (autoRanking && (StoreFactory::AssignRank(store, config.rankId,
                                                 static_cast<uint64_t>(timeoutSeconds) * SECOND_TO_MILLSEC) != SM_OK ||
                        config.rankId >= config.worldSize)) {
        OFFLOAD_LOG_ERROR("assign offload rank failed, rankId: " << config.rankId
                                                                 << ", worldSize: " << config.worldSize);
        return nullptr;
    }
    return store;
}

int32_t AccOffloadSharedDramEntry::GatherStrings(const std::string &value, std::vector<std::string> &values)
{
    constexpr uint32_t maxMetadataBytes = 64 * 1024;
    if (group_ == nullptr || value.size() > maxMetadataBytes) {
        OFFLOAD_LOG_ERROR("invalid pool metadata exchange, bytes: " << value.size());
        return OFFLOAD_ERROR;
    }
    const uint32_t size = value.size();
    std::vector<uint32_t> sizes(groupConfig_.worldSize);
    auto ret = group_->GroupAllGather(reinterpret_cast<const char *>(&size), sizeof(size),
                                      reinterpret_cast<char *>(sizes.data()), sizes.size() * sizeof(size));
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("metadata size exchange failed, rank: " << groupConfig_.rankId << ", ret: " << ret);
        return ret;
    }
    const auto stride = std::max(1U, *std::max_element(sizes.begin(), sizes.end()));
    if (stride > maxMetadataBytes) {
        OFFLOAD_LOG_ERROR("peer metadata exceeds limit, bytes: " << stride);
        return OFFLOAD_ERROR;
    }
    std::string padded = value;
    padded.resize(stride, '\0');
    std::vector<char> received(static_cast<size_t>(stride) * sizes.size());
    ret = group_->GroupAllGather(padded.data(), stride, received.data(), received.size());
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("metadata exchange failed, rank: " << groupConfig_.rankId << ", ret: " << ret);
        return ret;
    }
    values.clear();
    for (size_t peer = 0; peer < sizes.size(); ++peer) {
        values.emplace_back(received.data() + peer * stride, sizes[peer]);
    }
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramEntry::JoinGroup(const offload_config_t &config, bool contribute, uint32_t timeoutSeconds,
                                             uint32_t &rank, std::vector<uint32_t> &owners)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (group_ != nullptr || config.worldSize == 0 || config.worldSize > MAX_RANK_COUNT || config.storeUrl[0] == '\0' ||
        timeoutSeconds == 0 || timeoutSeconds > INT32_MAX) {
        OFFLOAD_LOG_ERROR("invalid shared pool join, worldSize: " << config.worldSize
                                                                  << ", timeout: " << timeoutSeconds);
        return OFFLOAD_ERROR;
    }
    auto resolved = config;
    resolved.rankId = UINT32_MAX;
    auto ret = ResolveStoreUrl(resolved);
    if (ret != OFFLOAD_OK || (ret = CreateGroupStore(resolved, timeoutSeconds)) != OFFLOAD_OK) {
        return ret;
    }
    ret = DiscoverMembers(contribute, owners);
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    rank = groupConfig_.rankId;
    contribute_ = contribute;
    joined_ = true;
    OFFLOAD_LOG_INFO("joined shared pool, rank: " << rank << ", worldSize: " << config.worldSize
                                                  << ", contributors: " << owners.size());
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramEntry::DiscoverMembers(bool contribute, std::vector<uint32_t> &owners)
{
    struct Member {
        std::array<char, 36> host;
        uint32_t contribute;
        int32_t device;
        uint32_t soc;
    } self{};
    std::string bootId;
    std::ifstream("/proc/sys/kernel/random/boot_id") >> bootId;
    if (bootId.size() != self.host.size()) {
        OFFLOAD_LOG_ERROR("read pool host identity failed, rank: " << groupConfig_.rankId);
        return OFFLOAD_ERROR;
    }
    std::copy(bootId.begin(), bootId.end(), self.host.begin());
    self.contribute = contribute;
    self.soc = mf::VendorApi::Api()->GetSocName();
    auto ret = mf::VendorApi::Api()->GetPhyDevIdByLogicDevId(groupConfig_.deviceId, &self.device);
    if (ret != OFFLOAD_OK || self.device < 0) {
        OFFLOAD_LOG_ERROR("query pool physical device failed, device: " << groupConfig_.deviceId << ", ret: " << ret);
        return OFFLOAD_ERROR;
    }
    std::vector<Member> members(groupConfig_.worldSize);
    ret = group_->GroupAllGather(reinterpret_cast<const char *>(&self), sizeof(self),
                                 reinterpret_cast<char *>(members.data()), members.size() * sizeof(self));
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("pool membership exchange failed, rank: " << groupConfig_.rankId << ", ret: " << ret);
        return ret;
    }
    owners.clear();
    bool singleHost = true;
    std::set<std::pair<std::array<char, 36>, int32_t>> devices;
    for (uint32_t peer = 0; peer < members.size(); ++peer) {
        if (members[peer].soc != self.soc || !devices.emplace(members[peer].host, members[peer].device).second) {
            OFFLOAD_LOG_ERROR("pool device type differs or physical NPU is duplicated, peer: " << peer);
            return OFFLOAD_ERROR;
        }
        if (members[peer].contribute) {
            owners.push_back(peer);
        }
        singleHost = singleHost && members[peer].host == self.host;
    }
    if (owners.empty()) {
        OFFLOAD_LOG_ERROR("shared pool has no contributors, worldSize: " << groupConfig_.worldSize);
        return OFFLOAD_ERROR;
    }
    // Auto-ranked peers need not be contiguous; this field only selects local/cross-host backend support.
    groupConfig_.localWorldSize = singleHost ? groupConfig_.worldSize : 1;
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramEntry::Synchronize(const std::string &tag, const std::string &error)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!joined_ || tag.empty() || tag.find('\0') != std::string::npos) {
        OFFLOAD_LOG_ERROR("invalid shared pool synchronization, tag: " << tag << ", joined: " << joined_);
        return OFFLOAD_ERROR;
    }
    const auto prefix = tag + '\0';
    std::vector<std::string> values;
    auto ret = GatherStrings(prefix + error, values);
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    for (uint32_t peer = 0; peer < values.size(); ++peer) {
        if (values[peer].compare(0, prefix.size(), prefix) != 0) {
            OFFLOAD_LOG_ERROR("pool synchronization step differs, tag: " << tag << ", peer: " << peer);
            return OFFLOAD_ERROR;
        }
        if (values[peer].size() != prefix.size()) {
            OFFLOAD_LOG_ERROR("pool participant failed, tag: " << tag << ", peer: " << peer
                                                               << ", error: " << values[peer].substr(prefix.size()));
            ret = OFFLOAD_ERROR;
        }
    }
    return ret;
}

void AccOffloadSharedDramEntry::ReleaseStore()
{
    std::lock_guard<std::mutex> lock(gStoreMutex);
    if (!storeUrl_.empty()) {
        StoreFactory::DestroyStore(storeUrl_);
        gStores.erase(storeUrl_);
        storeUrl_.clear();
    }
}

int32_t AccOffloadSharedDramEntry::ReserveSharedPool()
{
    uint64_t address = 0;
    std::vector<uint64_t> candidates(options_.rankCount);

    auto ret = hybm_query_mem_space(entity_, &address, 0);
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("query VA space failed, rankId: " << options_.rankId << ", result: " << ret);
        return ret;
    }

    ret = group_->GroupAllGather(reinterpret_cast<const char *>(&address), sizeof(address),
                                 reinterpret_cast<char *>(candidates.data()), sizeof(address) * candidates.size());
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("VA candidate allgather failed, rankId: " << options_.rankId << ", result: " << ret);
        return ret;
    }

    for (auto candidate : candidates) {
        address = std::max(candidate, address);
    }
    ret = hybm_reserve_mem_space_at(entity_, address, 0);
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("reserve shared VA failed, rankId: " << options_.rankId << ", address: " << address
                                                               << ", result: " << ret);
    }
    return ret;
}

int32_t AccOffloadSharedDramEntry::CreateEntity()
{
    entity_ = hybm_create_entity(entityId_, &options_, 0);
    if (entity_ == nullptr) {
        OFFLOAD_LOG_ERROR("create entity failed, rankId: " << options_.rankId << ", worldSize: " << options_.rankCount);
        return OFFLOAD_ERROR;
    }
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramEntry::ExportAndImportEntityInfo()
{
    hybm_exchange_info entityInfo{};
    auto ret = hybm_export(entity_, nullptr, HYBM_FLAG_EXPORT_ENTITY, &entityInfo);
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("export entity failed, result: " << ret << ", rankId: " << options_.rankId);
        hybm_export_info_free(&entityInfo);
        return OFFLOAD_ERROR;
    }
    if (entityInfo.descLen == 0) {
        return OFFLOAD_OK;
    }
    std::vector<hybm_exchange_info> entityInfos{entityInfo};
    ret = AllGatherAndImportPeers(group_, entityInfos, entity_, HYBM_FLAG_EXPORT_ENTITY, options_.rankCount,
                                  options_.rankId);
    hybm_export_info_free(&entityInfo);
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("allgather/import entity info failed, result: " << ret << ", rankId: " << options_.rankId);
        return OFFLOAD_ERROR;
    }
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramEntry::MapPool(const offload_config_t &config)
{
    auto ret = hybm_mmap(entity_, 0);
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("hybm mmap failed, result: " << ret << ", rankId: " << config.rankId);
        return OFFLOAD_ERROR;
    }
    hostGva_ = hybm_get_memory_ptr(entity_, HYBM_MEM_TYPE_HOST);
    if (hostGva_ == nullptr) {
        OFFLOAD_LOG_ERROR("get host gva failed, rankId: " << config.rankId);
        return OFFLOAD_ERROR;
    }

    base_ = reinterpret_cast<uint8_t *>(hostGva_) + options_.maxDRAMSize * options_.rankId;
    size_ = options_.hostVASpace;

    memMng_ = std::make_shared<AccOffloadMemManager>(base_, size_);
    if (memMng_ == nullptr) {
        OFFLOAD_LOG_ERROR("create mem manager failed, rankId: " << config.rankId);
        return OFFLOAD_ERROR;
    }
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramEntry::ExchangeAndValidatePoolFingerprint(const offload_config_t &config)
{
    ock::mf::AscendSocType socType = ock::mf::VendorApi::Api()->GetSocName();
    PoolFingerprint self =
        MakePoolFingerprint(reinterpret_cast<uint64_t>(hostGva_), options_.maxDRAMSize, options_.hostVASpace,
                            config.worldSize, NormalizeLocalWorldSize(config.worldSize, config.localWorldSize),
                            config.rankId, static_cast<uint32_t>(socType));
    std::vector<PoolFingerprint> all(config.worldSize);
    auto ret = group_->GroupAllGather(reinterpret_cast<const char *>(&self), sizeof(PoolFingerprint),
                                      reinterpret_cast<char *>(all.data()), sizeof(PoolFingerprint) * config.worldSize);
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("pool fingerprint allgather failed, result: " << ret << ", rankId: " << config.rankId
                                                                        << ", worldSize: " << config.worldSize
                                                                        << ", storeUrl: " << storeUrl_);
        return OFFLOAD_ERROR;
    }

    return ValidatePoolFingerprints(all.data(), static_cast<uint32_t>(all.size()));
}

int32_t AccOffloadSharedDramEntry::ExchangeSliceInfos()
{
    return AllGatherAndImportPeers(group_, sliceInfos_, entity_, 0, options_.rankCount, options_.rankId);
}

int32_t AccOffloadSharedDramEntry::Initialize(const offload_config_t &input)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (inited_) {
        return OFFLOAD_OK;
    }

    auto config = input;
    if (joined_) {
        if (input.worldSize != groupConfig_.worldSize || input.deviceId != groupConfig_.deviceId ||
            std::string(input.storeUrl) != storeUrl_ || (input.allocSize != 0) != contribute_) {
            OFFLOAD_LOG_ERROR("initialization differs from joined pool, worldSize: "
                              << input.worldSize << ", deviceId: " << input.deviceId);
            return OFFLOAD_ERROR;
        }
        config.rankId = groupConfig_.rankId;
        config.localWorldSize = groupConfig_.localWorldSize;
    }
    int32_t ret = ValidateSharedConfig(config);
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    uint32_t localWorld = NormalizeLocalWorldSize(config.worldSize, config.localWorldSize);

    ret = hybm_init(config.deviceId, 0);
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("hybm_init failed, result: " << ret << ", deviceId: " << config.deviceId);
        return ret;
    }

    hybmInitialized_ = true;
    ret = AccOffloadLaunchApi::TryLoadLibrary();
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("offload launch load library failed, deviceId: " << config.deviceId << ", ret: " << ret);
        Cleanup();
        return ret;
    }
    launchLoaded_ = true;
    ret = InitializePool(config);
    if (ret != OFFLOAD_OK) {
        Cleanup();
        return ret;
    }

    inited_ = true;
    OFFLOAD_LOG_INFO("shared dram entry initialized, rankId(global): "
                     << config.rankId << ", worldSize: " << config.worldSize << ", localWorldSize: " << localWorld
                     << ", storeUrl: " << storeUrl_ << ", poolGva: " << reinterpret_cast<uint64_t>(hostGva_)
                     << ", deviceId: " << config.deviceId << ", base: " << reinterpret_cast<void *>(base_)
                     << ", slotStride: " << options_.maxDRAMSize << ", localAllocSize: " << options_.hostVASpace);
    return OFFLOAD_OK;
}

void AccOffloadSharedDramEntry::UnInitialize()
{
    std::lock_guard<std::mutex> lock(mutex_);
    Cleanup();
}

void AccOffloadSharedDramEntry::Cleanup()
{
    entryTable_ = {};
    entryTableRegistered_ = false;
    uint32_t flags = 0;
    memMng_.reset();
    if (group_ != nullptr) {
        group_->GroupSnClean();
        group_ = nullptr;
    }
    if (entity_ != nullptr) {
        for (auto slice : slices_) {
            hybm_free_local_memory(entity_, slice, 1, flags);
        }
        slices_.clear();
        for (auto &info : sliceInfos_) {
            hybm_export_info_free(&info);
        }
        sliceInfos_.clear();
        hybm_unreserve_mem_space(entity_, flags);
        hybm_destroy_entity(entity_, flags);
        entity_ = nullptr;
    }
    ReleaseBackendResources();
    entryStore_ = nullptr;
    ReleaseStore();
    joined_ = false;
    groupConfig_ = {};
    if (launchLoaded_) {
        AccOffloadLaunchApi::CleanupLibrary();
        launchLoaded_ = false;
    }
    if (hybmInitialized_) {
        hybm_uninit();
        hybmInitialized_ = false;
    }

    base_ = nullptr;
    hostGva_ = nullptr;
    size_ = 0;
    inited_ = false;
}

void *AccOffloadSharedDramEntry::MallocHost(size_t size)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!inited_ || memMng_ == nullptr) {
        OFFLOAD_LOG_ERROR("pool not initialized, malloc failed, size (bytes): " << size << ", entityId: " << entityId_);
        return nullptr;
    }
    return memMng_->Allocate(size);
}

void AccOffloadSharedDramEntry::FreeHost(void *ptr)
{
    (void)HostFree(reinterpret_cast<uint64_t>(ptr), 0);
}

int32_t AccOffloadSharedDramEntry::HostFree(uint64_t hostPtr, uint64_t flags)
{
    (void)flags;
    std::lock_guard<std::mutex> lock(mutex_);
    if (ValidateHostPointer(hostPtr) != OFFLOAD_OK) {
        return OFFLOAD_ERROR;
    }
    auto ret = memMng_->Release(reinterpret_cast<void *>(hostPtr));
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("release host block failed, hostPtr: " << hostPtr << ", entityId: " << entityId_
                                                                 << ", rankId: " << options_.rankId
                                                                 << ", ret: " << ret);
    }
    return ret;
}

int32_t AccOffloadSharedDramEntry::ValidateHostPointer(uint64_t hostPtr) const
{
    if (!inited_ || memMng_ == nullptr) {
        OFFLOAD_LOG_ERROR("pool not initialized, hostPtr: " << hostPtr << ", entityId: " << entityId_);
        return OFFLOAD_ERROR;
    }
    const auto base = reinterpret_cast<uint64_t>(base_);
    if (base_ == nullptr || hostPtr < base || hostPtr - base >= size_) {
        OFFLOAD_LOG_ERROR("host pointer outside pool, hostPtr: " << hostPtr << ", poolBase: " << base
                                                                 << ", poolSize (bytes): " << size_ << ", entityId: "
                                                                 << entityId_ << ", rankId: " << options_.rankId);
        return OFFLOAD_ERROR;
    }
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramEntry::HostRegister(uint64_t hostPtr)
{
    std::lock_guard<std::mutex> lock(mutex_);
    // Registration is local and idempotent; initialize already mapped all ranks.
    return ValidateHostPointer(hostPtr);
}

int32_t AccOffloadSharedDramEntry::RegisterEntryTable(uint32_t entryBytes, uint32_t rowsPerSlot)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!inited_) {
        OFFLOAD_LOG_ERROR("entry not initialized, register entry table failed, rankId: " << options_.rankId);
        return OFFLOAD_ERROR;
    }
    if (entryTableRegistered_) {
        OFFLOAD_LOG_ERROR("entry table already registered (one uniform grid per pool lifetime; the registry is "
                          "cleared by uninit), rankId: "
                          << options_.rankId);
        return OFFLOAD_ERROR;
    }
    if (entryBytes == 0 || entryBytes > OFFLOAD_ENTRY_GATHER_MAX_ENTRY_BYTES) {
        OFFLOAD_LOG_ERROR("invalid entryBytes " << entryBytes << ", must be in (0, "
                                                << OFFLOAD_ENTRY_GATHER_MAX_ENTRY_BYTES
                                                << "], rankId: " << options_.rankId);
        return OFFLOAD_ERROR;
    }
    if (rowsPerSlot == 0) {
        OFFLOAD_LOG_ERROR("invalid rowsPerSlot 0, rankId: " << options_.rankId);
        return OFFLOAD_ERROR;
    }

    const auto span = options_.maxDRAMSize;
    if (static_cast<uint64_t>(rowsPerSlot) * entryBytes > span) {
        OFFLOAD_LOG_ERROR("row grid " << rowsPerSlot << " rows x " << entryBytes << "B does not fit the locally "
                                      << "available " << span << "B span, rankId: " << options_.rankId);
        return OFFLOAD_ERROR;
    }

    entryTable_ = AccOffloadEntryGatherLayout{0, options_.maxDRAMSize, entryBytes, rowsPerSlot};
    entryTableRegistered_ = true;
    return OFFLOAD_OK;
}

} // namespace offload
} // namespace ock
