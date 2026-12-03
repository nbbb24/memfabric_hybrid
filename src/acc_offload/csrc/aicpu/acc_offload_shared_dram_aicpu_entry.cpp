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
#include <cerrno>
#include <cstring>
#include <thread>
#include <numeric>
#include <fcntl.h>
#include <fstream>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "hybm_big_mem.h"
#include "hybm_device_copy.h"
#include "vendor/vendor_api.h"
#include "mf_env_define.h"
#include "mf_env_util.h"
#include "acc_offload_entry_manager.h"
#include "acc_offload_pool_fingerprint.h"
#include "acc_offload_shared_dram_aicpu_entry.h"

namespace ock::offload {

using namespace ock::mf;

struct ExportedAicpuInfos {
    hybm_exchange_info host{};
    hybm_exchange_info device{};
    hybm_exchange_info slice{};
    ~ExportedAicpuInfos()
    {
        hybm_export_info_free(&host);
        hybm_export_info_free(&device);
        hybm_export_info_free(&slice);
    }
};

struct HostContribution {
    uint64_t poolBase;
    uint64_t poolSize;
};

int32_t AccOffloadSharedDramAicpuEntry::InitializePool(const offload_config_t &config)
{
    socType_ = VendorApi::Api()->GetSocName();
    switch (socType_) {
        case ASCEND_910B:
            return InitializePoolRdma(config);
        case ASCEND_950:
            return InitializePoolUrma(config);
        default:
            OFFLOAD_LOG_ERROR("unsupported shared AICPU SoC, soc=" << socType_ << " rank=" << config.rankId);
            return OFFLOAD_ERROR;
    }
}

int32_t AccOffloadSharedDramAicpuEntry::RegisterMemory(const void *address, uint64_t size)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!inited_) {
        OFFLOAD_LOG_ERROR("pool not initialized, memory registration failed, address=" << address << " size=" << size);
        return OFFLOAD_ERROR;
    }

    auto slice = hybm_register_local_memory(entity_, address, size, 0);
    if (slice == nullptr) {
        OFFLOAD_LOG_ERROR("offload memory registration failed, address=" << address << " size=" << size);
        return OFFLOAD_ERROR;
    }
    slices_.push_back(slice);
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramAicpuEntry::RegisterEntryTable(uint32_t entryBytes, uint32_t rowsPerSlot)
{
    switch (socType_) {
        case ASCEND_910B:
            return AccOffloadSharedDramEntry::RegisterEntryTable(entryBytes, rowsPerSlot);
        case ASCEND_950:
            return RegisterEntryTableUrma(entryBytes, rowsPerSlot);
        default:
            OFFLOAD_LOG_ERROR("entry table backend unavailable, soc=" << socType_ << " entryBytes=" << entryBytes
                                                                      << " rowsPerSlot=" << rowsPerSlot);
            return OFFLOAD_ERROR;
    }
}

int32_t AccOffloadSharedDramAicpuEntry::EntryGather(uint64_t dstPtr, uint64_t idsPtr, uint64_t countPtr, uint8_t devIdx)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!inited_ || !entryTableRegistered_) {
        OFFLOAD_LOG_ERROR("entry not initialized or no table registered, inited="
                          << inited_ << " tableRegistered=" << entryTableRegistered_ << " rank=" << options_.rankId);
        return OFFLOAD_ERROR;
    }
    switch (socType_) {
        case ASCEND_910B:
            return EntryGatherRdma(dstPtr, idsPtr, countPtr, devIdx);
        case ASCEND_950:
            return EntryGatherUrma(dstPtr, idsPtr, countPtr, devIdx);
        default:
            OFFLOAD_LOG_ERROR("entry gather backend unavailable, soc=" << socType_);
            return OFFLOAD_ERROR;
    }
}

int32_t AccOffloadSharedDramAicpuEntry::GetDva(uint64_t hostPtr, uint64_t *dvaPtr)
{
    return OFFLOAD_FUNCTION_FAILED;
}

int32_t AccOffloadSharedDramAicpuEntry::SparseCopy(uint64_t *srcPtrs, uint64_t *dstPtrs, uint32_t *lenPtrs,
                                                   uint32_t *sizePtr, uint8_t devIdx)
{
    return OFFLOAD_FUNCTION_FAILED;
}

void AccOffloadSharedDramAicpuEntry::ReleaseBackendResources()
{
    if (hostEntity_ != nullptr) {
        hybm_destroy_entity(hostEntity_, 0);
        hostEntity_ = nullptr;
    }
    contributors_.clear();
    if (backingFd_ >= 0) {
        if (close(backingFd_) != 0) {
            OFFLOAD_LOG_ERROR("close shared pool backing failed, fd=" << backingFd_ << " errno=" << errno);
        }
        backingFd_ = -1;
    }
    options_.dramShmFd = -1;
    peerPoolSize_ = 0;
}

int32_t AccOffloadSharedDramAicpuEntry::InitializePoolRdma(const offload_config_t &config)
{
    auto ret = ResolveStoreUrl(config);
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    ret = CreateGroupStore(config);
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    constexpr uint64_t gibMask = (1ULL << 30) - 1;
    options_ = {};
    options_.bmType = HYBM_TYPE_HOST_INITIATE;
    options_.memType = HYBM_MEM_TYPE_HOST;
    options_.bmDataOpType = HYBM_DOP_TYPE_DEVICE_RDMA;
    options_.rankCount = config.worldSize;
    options_.rankId = config.rankId;
    options_.devId = config.deviceId;
    options_.maxDRAMSize = (config.reserveSize + gibMask) & ~gibMask;
    options_.hostVASpace = (config.allocSize + gibMask) & ~gibMask;
    options_.scene = HYBM_SCENE_OFFLOAD; // offload 独立 VA 区段(常规 GVM 区最前2T)，与 BM 物理隔离
    options_.flags = HYBM_FLAG_DRAM_MAP_HOST_VA;
    options_.dramShmFd = -1;
    if (options_.hostVASpace != 0) {
        const auto enable4K = MfEnvUtil::GetOptionalUintOrDefault(env::MF_HYBM_ENABLE_4K_PAGE, 0U) != 0U;
        backingFd_ = memfd_create("mf-offload", MFD_CLOEXEC | (enable4K ? 0U : MFD_HUGETLB));
        if (backingFd_ < 0) {
            OFFLOAD_LOG_ERROR("create shared DRAM backing failed, rank=" << config.rankId << " errno=" << errno);
            return OFFLOAD_ERROR;
        }
        options_.dramShmFd = backingFd_;
        options_.flags |= HYBM_FLAG_CREATE_WITH_SHM;
    }
    options_.enable56BitsGva = false;
    if (storeUrl_.size() >= sizeof(options_.transUrl)) {
        OFFLOAD_LOG_ERROR("store url too long, storeUrl: " << storeUrl_ << ", rankId: " << config.rankId);
        return OFFLOAD_ERROR;
    }
    std::copy_n(storeUrl_.c_str(), storeUrl_.size(), options_.transUrl);

    ret = CreateEntity();
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    ret = ReserveSharedPool();
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("reserve mem failed, result: " << ret << ", rankId: " << config.rankId);
        return OFFLOAD_ERROR;
    }
    ret = AllocAndExportHostSlices();
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("alloc and export host slices failed, hostVASpace: " << options_.hostVASpace
                                                                               << ", rankId: " << config.rankId);
        return OFFLOAD_ERROR;
    }
    ret = RegisterPeerPoolRdma();
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    ret = ExportAndImportEntityInfo();
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    ret = ExchangeSliceInfos();
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("allgather/import slice info failed, result: " << ret << ", rankId: " << config.rankId
                                                                         << ", worldSize: " << config.worldSize);
        return OFFLOAD_ERROR;
    }
    for (uint32_t rank = 0; rank < options_.rankCount; ++rank) {
        if (rank == options_.rankId) {
            continue;
        }
        ret = hybm_transport_connect(entity_, &rank, 1, 0);
        if (ret != OFFLOAD_OK) {
            OFFLOAD_LOG_ERROR("offload transport connect failed, rank=" << rank << " ret=" << ret);
            return ret;
        }
    }
    ret = MapPool(config);
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    ret = ExchangeAndValidatePoolFingerprint(config);
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    return PrepareSharedCopyRdma();
}

int32_t AccOffloadSharedDramAicpuEntry::GetPoolBacking(PoolBacking &backing) const
{
    std::ifstream bootIdFile("/proc/sys/kernel/random/boot_id");
    std::string bootId;
    bootIdFile >> bootId;
    struct stat status {};
    if (bootId.size() != backing.bootId.size() || stat("/proc/self/ns/pid", &status) != 0) {
        OFFLOAD_LOG_ERROR("read local host identity failed, rank=" << options_.rankId << " errno=" << errno);
        return OFFLOAD_ERROR;
    }
    std::copy(bootId.begin(), bootId.end(), backing.bootId.begin());
    backing.pidNamespace = status.st_ino;
    auto ret = mf::VendorApi::Api()->GetPhyDevIdByLogicDevId(options_.devId, &backing.physicalDevice);
    if (ret != OFFLOAD_OK || backing.physicalDevice < 0) {
        OFFLOAD_LOG_ERROR("query physical device failed, rank=" << options_.rankId << " device=" << options_.devId
                                                                << " ret=" << ret);
        return OFFLOAD_ERROR;
    }
    status = {};
    if (options_.dramShmFd >= 0 && fstat(options_.dramShmFd, &status) != 0) {
        OFFLOAD_LOG_ERROR("stat shared DRAM failed, rank=" << options_.rankId << " errno=" << errno);
        return OFFLOAD_ERROR;
    }
    backing.size = options_.hostVASpace;
    backing.device = status.st_dev;
    backing.inode = status.st_ino;
    backing.pid = getpid();
    backing.fd = options_.dramShmFd;
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramAicpuEntry::SelectLocalPeers(const std::vector<PoolBacking> &pools)
{
    const auto &self = pools[options_.rankId];
    std::vector<uint32_t> localRanks;
    for (uint32_t rank = 0; rank < pools.size(); ++rank) {
        if (pools[rank].bootId == self.bootId && pools[rank].pidNamespace == self.pidNamespace) {
            localRanks.push_back(rank);
        }
    }
    if (localRanks.size() < 2U) {
        OFFLOAD_LOG_ERROR("shared AICPU requires two local NPUs in the same PID namespace, rank="
                          << options_.rankId << " localRanks=" << localRanks.size());
        return OFFLOAD_ERROR;
    }
    std::sort(localRanks.begin(), localRanks.end(), [&pools](uint32_t left, uint32_t right) {
        return pools[left].physicalDevice < pools[right].physicalDevice;
    });
    for (size_t i = 1; i < localRanks.size(); ++i) {
        if (pools[localRanks[i - 1]].physicalDevice == pools[localRanks[i]].physicalDevice) {
            OFFLOAD_LOG_ERROR("shared AICPU ranks use the same physical NPU, ranks="
                              << localRanks[i - 1] << "," << localRanks[i]
                              << " device=" << pools[localRanks[i]].physicalDevice);
            return OFFLOAD_ERROR;
        }
    }
    const auto index = std::find(localRanks.begin(), localRanks.end(), options_.rankId) - localRanks.begin();
    previousPeerRank_ = localRanks[(index + localRanks.size() - 1) % localRanks.size()];
    nextPeerRank_ = localRanks[(index + 1) % localRanks.size()];
    OFFLOAD_LOG_INFO("shared AICPU local peers, rank=" << options_.rankId << " previous=" << previousPeerRank_
                                                       << " next=" << nextPeerRank_);
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramAicpuEntry::RegisterPeerPoolRdma()
{
    PoolBacking self{};
    auto ret = GetPoolBacking(self);
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    std::vector<PoolBacking> pools(options_.rankCount);
    ret = group_->GroupAllGather(reinterpret_cast<const char *>(&self), sizeof(self),
                                 reinterpret_cast<char *>(pools.data()), pools.size() * sizeof(self));
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("shared DRAM backing exchange failed, rank=" << options_.rankId << " ret=" << ret);
        return ret;
    }
    ret = SelectLocalPeers(pools);
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    const auto rank = previousPeerRank_;
    const auto &peer = pools[rank];
    if (peer.size == 0) {
        return OFFLOAD_OK;
    }
    auto path = "/proc/" + std::to_string(peer.pid) + "/fd/" + std::to_string(peer.fd);
    auto fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
    struct stat status {};
    if (fd < 0 || fstat(fd, &status) != 0 || status.st_dev != peer.device || status.st_ino != peer.inode ||
        peer.size > options_.maxDRAMSize || status.st_size < 0 || static_cast<uint64_t>(status.st_size) != peer.size) {
        OFFLOAD_LOG_ERROR("open local peer DRAM failed, rank=" << options_.rankId << " peer=" << rank << " path="
                                                               << path << " size=" << peer.size << " errno=" << errno);
        if (fd >= 0) {
            close(fd);
        }
        return OFFLOAD_ERROR;
    }
    ret = MapPeerPoolRdma(fd, rank, peer.size);
    close(fd);
    return ret;
}

int32_t AccOffloadSharedDramAicpuEntry::MapPeerPoolRdma(int fd, uint32_t rank, uint64_t size)
{
    auto base = static_cast<uint8_t *>(hybm_get_memory_ptr(entity_, HYBM_MEM_TYPE_HOST));
    if (base == nullptr) {
        OFFLOAD_LOG_ERROR("get shared pool address failed, rank=" << options_.rankId);
        return OFFLOAD_ERROR;
    }
    auto address = base + options_.maxDRAMSize * rank;
    auto mapped = mmap(address, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED | MAP_POPULATE, fd, 0);
    if (mapped == MAP_FAILED) {
        OFFLOAD_LOG_ERROR("map local peer DRAM failed, rank=" << rank << " size=" << size << " errno=" << errno);
        return OFFLOAD_ERROR;
    }
    auto slice = hybm_register_local_memory(entity_, mapped, size, 0);
    if (slice == nullptr) {
        OFFLOAD_LOG_ERROR("register local peer DRAM failed, rank=" << rank << " size=" << size);
        return OFFLOAD_ERROR;
    }
    slices_.push_back(slice);
    hybm_exchange_info info{};
    auto ret = hybm_export(entity_, slice, 0, &info);
    if (ret != OFFLOAD_OK) {
        hybm_export_info_free(&info);
        return ret;
    }
    sliceInfos_.push_back(info);
    peerPoolSize_ = size;
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramAicpuEntry::PrepareSharedCopyRdma()
{
    auto ret = OFFLOAD_OK;
    if (size_ != 0) {
        ret = hybm_prepare_device_copy(entity_, nextPeerRank_, reinterpret_cast<uint64_t>(base_), size_);
        if (ret != OFFLOAD_OK) {
            OFFLOAD_LOG_ERROR("prepare own shared pool failed, peer=" << nextPeerRank_ << " ret=" << ret);
            return ret;
        }
    }
    if (peerPoolSize_ != 0) {
        auto address = reinterpret_cast<uint64_t>(hostGva_) + options_.maxDRAMSize * previousPeerRank_;
        ret = hybm_prepare_device_copy(entity_, previousPeerRank_, address, peerPoolSize_);
        if (ret != OFFLOAD_OK) {
            OFFLOAD_LOG_ERROR("prepare mapped peer pool failed, peer=" << previousPeerRank_ << " ret=" << ret);
        }
    }
    return ret;
}

int32_t AccOffloadSharedDramAicpuEntry::EntryGatherRdma(uint64_t dstPtr, uint64_t idsPtr, uint64_t countPtr,
                                                        uint8_t devIdx)
{
    AccOffloadEntryGatherLayout layout = entryTable_;
    layout.poolGva = reinterpret_cast<uint64_t>(hostGva_);
    uint32_t capacity = 0;
    for (const auto slice : slices_) {
        const auto base = reinterpret_cast<uint64_t>(hybm_get_slice_va(entity_, slice, 0));
        const auto bytes = hybm_get_slice_size(entity_, slice);
        if (dstPtr >= base && dstPtr - base < bytes) {
            capacity = static_cast<uint32_t>(std::min<uint64_t>((bytes - (dstPtr - base)) / layout.entryBytes, 65536U));
            break;
        }
    }
    if (capacity == 0) {
        OFFLOAD_LOG_ERROR("entry gather destination has no registered space for one entry, destination="
                          << dstPtr << " entryBytes=" << layout.entryBytes << " rank=" << options_.rankId);
        return OFFLOAD_ERROR;
    }
    auto submit = [](void *entity, uint64_t *sources, uint64_t *destinations, uint32_t *lengths, uint32_t *count,
                     void *stream) {
        const hybm_device_copy_params params{sources, destinations, lengths, count, 0U, stream, {}};
        return hybm_data_device_copy(entity, &params);
    };
    return AccOffloadLaunchApi::AccOffloadTransportEntryGather(submit, entity_, dstPtr, idsPtr, countPtr, capacity,
                                                               layout, devIdx);
}

int32_t AccOffloadSharedDramAicpuEntry::InitializePoolUrma(const offload_config_t &config)
{
    if (std::memchr(config.storeUrl, '\0', sizeof(config.storeUrl)) == nullptr ||
        (config.storeUrl[0] == '\0' && env::MF_CONFIG_STORE_URL.empty())) {
        OFFLOAD_LOG_ERROR("shared A5 gather requires an explicit common store URL, rank=" << config.rankId);
        return OFFLOAD_ERROR;
    }
    auto ret = ResolveStoreUrl(config);
    if (ret == OFFLOAD_OK) {
        ret = CreateGroupStore(config);
    }
    if (ret != OFFLOAD_OK) {
        return ret;
    }

    constexpr uint64_t gibMask = (1ULL << 30) - 1;
    options_ = {};
    options_.bmType = HYBM_TYPE_HOST_INITIATE;
    options_.memType = HYBM_MEM_TYPE_HOST;
    options_.bmDataOpType = HYBM_DOP_TYPE_HOST_URMA;
    options_.scene = HYBM_SCENE_OFFLOAD;
    options_.devId = config.deviceId;
    options_.rankId = config.rankId;
    options_.rankCount = config.worldSize;
    options_.maxDRAMSize = (config.reserveSize + gibMask) & ~gibMask;
    options_.hostVASpace = (config.allocSize + gibMask) & ~gibMask;
    options_.dramShmFd = -1;
    uint16_t deviceEntityId = 0;
    ret = AccOffloadEntryManager::AllocateEntityId(deviceEntityId);
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    auto option = options_;
    option.rankCount = 2 * config.worldSize;
    option.rankId = config.worldSize + config.rankId;
    option.bmDataOpType = HYBM_DOP_TYPE_DEVICE_URMA;
    option.hostVASpace = 0;
    entity_ = hybm_create_entity(deviceEntityId, &option, 0);
    if (entity_ == nullptr) {
        OFFLOAD_LOG_ERROR("create shared A5 device entity failed, entityId=" << deviceEntityId);
        return OFFLOAD_ERROR;
    }
    ret = hybm_reserve_mem_space(entity_, 0);
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("reserve shared A5 device entity failed, ret=" << ret);
        return ret;
    }
    option.rankId = config.rankId;
    option.bmDataOpType = HYBM_DOP_TYPE_HOST_URMA;
    option.hostVASpace = options_.hostVASpace;
    hostEntity_ = hybm_create_entity(entityId_, &option, 0);
    if (hostEntity_ == nullptr) {
        OFFLOAD_LOG_ERROR("create shared A5 host entity failed, entityId=" << entityId_);
        return OFFLOAD_ERROR;
    }
    ret = hybm_reserve_mem_space(hostEntity_, 0);
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("reserve shared A5 host pool failed, ret=" << ret);
        return ret;
    }
    size_ = options_.hostVASpace;
    auto hostSlice = hybm_alloc_local_memory(hostEntity_, HYBM_MEM_TYPE_HOST, size_, 0);
    if (hostSlice == nullptr) {
        OFFLOAD_LOG_ERROR("allocate shared A5 host slice failed, size=" << size_);
        return OFFLOAD_ERROR;
    }
    base_ = static_cast<uint8_t *>(hybm_get_slice_va(hostEntity_, hostSlice, 0));
    if (base_ == nullptr) {
        OFFLOAD_LOG_ERROR("get shared A5 host slice address failed, rank=" << options_.rankId);
        return OFFLOAD_ERROR;
    }
    ret = BootstrapUrmaGroup(hostSlice);
    if (ret == OFFLOAD_OK && size_ != 0) {
        memMng_ = std::make_shared<AccOffloadMemManager>(base_, size_);
    }
    return ret;
}

int32_t AccOffloadSharedDramAicpuEntry::GatherExchangeInfo(const hybm_exchange_info &info, std::vector<uint8_t> &bytes,
                                                           std::vector<hybm_exchange_info> &views)
{
    if (info.desc == nullptr || info.descLen == 0) {
        OFFLOAD_LOG_ERROR("empty AICPU export descriptor, rank: " << options_.rankId);
        return OFFLOAD_ERROR;
    }

    std::vector<uint32_t> sizes(options_.rankCount);
    auto ret = group_->GroupAllGather(reinterpret_cast<const char *>(&info.descLen), sizeof(info.descLen),
                                      reinterpret_cast<char *>(sizes.data()),
                                      static_cast<uint32_t>(sizes.size() * sizeof(uint32_t)));
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("AICPU descriptor sizes exchange failed, rank: " << options_.rankId << " ret: " << ret);
        return ret;
    }
    const auto width = *std::max_element(sizes.begin(), sizes.end());
    std::vector<uint8_t> input(width, 0);
    std::copy_n(info.desc, info.descLen, input.data());
    bytes.resize(static_cast<size_t>(options_.rankCount) * width);
    ret = group_->GroupAllGather(reinterpret_cast<const char *>(input.data()), width,
                                 reinterpret_cast<char *>(bytes.data()), static_cast<uint32_t>(bytes.size()));
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("AICPU descriptors exchange failed, rank: " << options_.rankId << " ret: " << ret);
        return ret;
    }
    views.resize(options_.rankCount);
    for (uint32_t rank = 0; rank < options_.rankCount; ++rank) {
        views[rank] = {bytes.data() + static_cast<size_t>(rank) * width, sizes[rank]};
    }
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramAicpuEntry::GatherContributions()
{
    const HostContribution local{reinterpret_cast<uint64_t>(base_), size_};
    std::vector<HostContribution> all(options_.rankCount, local);

    const auto ret =
        group_->GroupAllGather(reinterpret_cast<const char *>(&local), sizeof(local),
                               reinterpret_cast<char *>(all.data()), static_cast<uint32_t>(all.size() * sizeof(local)));
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("AICPU contributions exchange failed, rank: " << options_.rankId << " ret: " << ret);
        return ret;
    }

    contributors_.clear();
    for (uint32_t rank = 0; rank < options_.rankCount; ++rank) {
        if (all[rank].poolSize != 0) {
            contributors_.push_back({rank, 0, all[rank].poolBase, all[rank].poolSize, {}});
        }
    }
    if (contributors_.empty()) {
        OFFLOAD_LOG_ERROR("AICPU group has no DRAM contributors, worldSize: " << options_.rankCount);
        return OFFLOAD_ERROR;
    }
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramAicpuEntry::ConnectUrmaGroup()
{
    void *aclContext = nullptr;
    auto ret = VendorApi::Api()->GetCurrentContext(&aclContext);
    if (ret != OFFLOAD_OK || aclContext == nullptr) {
        OFFLOAD_LOG_ERROR("AICPU connection context unavailable, rank: " << options_.rankId << " ret: " << ret);
        return OFFLOAD_ERROR;
    }

    std::vector<uint32_t> hosts(options_.rankCount);
    std::vector<uint32_t> devices(options_.rankCount);
    std::iota(hosts.begin(), hosts.end(), 0U);
    std::iota(devices.begin(), devices.end(), options_.rankCount);
    int32_t hostResult = OFFLOAD_OK;
    int32_t deviceResult = OFFLOAD_OK;
    std::thread hostWorker([&]() {
        hostResult = VendorApi::Api()->SetCurrentContext(aclContext);
        if (hostResult == OFFLOAD_OK) {
            hostResult = hybm_transport_connect(hostEntity_, devices.data(), options_.rankCount, 0);
        }
    });
    std::thread deviceWorker([&]() {
        deviceResult = VendorApi::Api()->SetCurrentContext(aclContext);
        if (deviceResult == OFFLOAD_OK) {
            deviceResult = hybm_transport_connect(entity_, hosts.data(), options_.rankCount, 0);
        }
    });
    hostWorker.join();
    deviceWorker.join();
    if (hostResult != OFFLOAD_OK || deviceResult != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("AICPU connection failed, rank: " << options_.rankId << " hostResult: " << hostResult
                                                            << " deviceResult: " << deviceResult);
        return OFFLOAD_ERROR;
    }

    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramAicpuEntry::BootstrapUrmaGroup(hybm_mem_slice_t hostSlice)
{
    ExportedAicpuInfos infos;
    auto ret = hybm_export(hostEntity_, nullptr, HYBM_FLAG_EXPORT_ENTITY, &infos.host);
    if (ret == OFFLOAD_OK) {
        ret = hybm_export(entity_, nullptr, HYBM_FLAG_EXPORT_ENTITY, &infos.device);
    }
    if (ret == OFFLOAD_OK) {
        ret = hybm_export(hostEntity_, hostSlice, 0, &infos.slice);
    }
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    std::vector<uint8_t> hostBytes;
    std::vector<uint8_t> deviceBytes;
    std::vector<uint8_t> sliceBytes;
    std::vector<hybm_exchange_info> hosts;
    std::vector<hybm_exchange_info> devices;
    std::vector<hybm_exchange_info> slices;
    ret = GatherExchangeInfo(infos.host, hostBytes, hosts);
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    ret = GatherExchangeInfo(infos.device, deviceBytes, devices);
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    ret = GatherExchangeInfo(infos.slice, sliceBytes, slices);
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    ret = GatherContributions();
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    ret = hybm_import(hostEntity_, devices.data(), options_.rankCount, nullptr, HYBM_FLAG_EXPORT_ENTITY);
    if (ret == OFFLOAD_OK) {
        ret = hybm_import(entity_, hosts.data(), options_.rankCount, nullptr, HYBM_FLAG_EXPORT_ENTITY);
    }
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    ret = ConnectUrmaGroup();
    if (ret != OFFLOAD_OK) {
        return ret;
    }
    ret = hybm_import(entity_, slices.data(), options_.rankCount, nullptr, 0);
    if (ret == OFFLOAD_OK) {
        ret = hybm_mmap(entity_, 0);
    }
    return ret;
}

int32_t AccOffloadSharedDramAicpuEntry::RegisterEntryTableUrma(uint32_t entryBytes, uint32_t rowsPerSlot)
{
    std::lock_guard<std::mutex> lock(mutex_);

    hybm_device_gather_layout layout{contributors_.data(), static_cast<uint32_t>(contributors_.size()), entryBytes,
                                     rowsPerSlot};
    auto ret = hybm_prepare_device_gather(entity_, &layout);
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("entry table setup failed; reinitialize the instance, rank: " << options_.rankId
                                                                                        << " ret: " << ret);
        return ret;
    }

    entryTableRegistered_ = true;
    return OFFLOAD_OK;
}

int32_t AccOffloadSharedDramAicpuEntry::EntryGatherUrma(uint64_t dstPtr, uint64_t idsPtr, uint64_t countPtr,
                                                        uint8_t devIdx)
{
    const AccOffloadAicpuGatherParam input{entity_, dstPtr, reinterpret_cast<const int64_t *>(idsPtr),
                                           reinterpret_cast<const uint32_t *>(countPtr)};
    auto callback = [](const AccOffloadAicpuGatherParam &param, void *stream) {
        const hybm_device_gather_params args{param.destination, param.ids, param.count, stream};
        return hybm_data_device_gather(param.entity, &args);
    };
    return AccOffloadLaunchApi::AccOffloadAicpuGatherLaunch(callback, input, devIdx);
}

} // namespace ock::offload
