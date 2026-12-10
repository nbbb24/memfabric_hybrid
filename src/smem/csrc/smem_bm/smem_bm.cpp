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
#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <new>
#include <numeric>
#include "smem_common_includes.h"
#include "hybm_big_mem.h"
#include "hybm_ptracer.h"
#include "smem_logger.h"
#include "smem_bm_entry_manager.h"
#include "smem_config_store.h"
#include "smem_store_factory.h"
#include "smem_hybm_helper.h"
#include "mf_rwlock.h"
#include "mf_env_define.h"
#include "mf_env_util.h"
#include "mf_fault_injection_point_registry.h"
#include "network_endpoint_util.h"
#include "smem_bm.h"

using namespace ock::smem;
using namespace ock::mf;
ReadWriteLock g_smemBmMutex_;
bool g_smemBmInited = false;

SMEM_API int32_t smem_bm_config_init(smem_bm_config_t *config)
{
    SM_VALIDATE_RETURN(config != nullptr, "Invalid config", SM_INVALID_PARAM);
    config->initTimeout = SMEM_DEFAUT_WAIT_TIME;
    config->createTimeout = SMEM_DEFAUT_WAIT_TIME;
    config->controlOperationTimeout =
        MfEnvUtil::GetOptionalUintOrDefault(env::MF_GROUP_JOIN_MAX_TIMEOUT, MF_GROUP_JOIN_DEFAULT_TIMEOUT);
    config->startConfigStoreServer = true;
    config->startConfigStoreOnly = false;
    config->dynamicWorldSize = false;
    config->unifiedAddressSpace = true;
    config->autoRanking = true;
    config->rankId = std::numeric_limits<uint16_t>::max();
    config->flags = 0;
    bzero(config->hcomUrl, sizeof(config->hcomUrl));
    bzero(&config->hcomTlsConfig, sizeof(config->hcomTlsConfig));
    bzero(&config->storeTlsConfig, sizeof(config->storeTlsConfig));
    return SM_OK;
}

static int32_t SmemBmConfigCheck(const smem_bm_config_t *config)
{
    SM_VALIDATE_RETURN(config != nullptr, "config is null", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(config->unifiedAddressSpace == true, "unifiedAddressSpace must be true", SM_INVALID_PARAM);

    SM_VALIDATE_RETURN(config->initTimeout != 0, "initTimeout is zero", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(config->initTimeout <= SMEM_BM_TIMEOUT_MAX,
                       "initTimeout too large, value: " << config->initTimeout << " max: " << SMEM_BM_TIMEOUT_MAX,
                       SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(config->createTimeout != 0, "createTimeout is zero", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(config->createTimeout <= SMEM_BM_TIMEOUT_MAX,
                       "createTimeout too large, value: " << config->createTimeout << " max: " << SMEM_BM_TIMEOUT_MAX,
                       SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(config->controlOperationTimeout != 0, "controlOperationTimeout is zero", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(config->controlOperationTimeout <= SMEM_BM_TIMEOUT_MAX,
                       "controlOperationTimeout too large, value: " << config->controlOperationTimeout
                                                                    << " max: " << SMEM_BM_TIMEOUT_MAX,
                       SM_INVALID_PARAM);

    // config->rank 在SmemBmEntryManager::PrepareStore中check
    return 0;
}

SMEM_API int32_t smem_bm_init(const char *storeURL, uint32_t worldSize, uint16_t deviceId,
                              const smem_bm_config_t *config)
{
    SM_VALIDATE_RETURN(worldSize != 0, "invalid param, worldSize is 0", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(worldSize <= SMEM_WORLD_SIZE_MAX,
                       "worldSize too large, value: " << worldSize << " max: " << SMEM_WORLD_SIZE_MAX,
                       SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(storeURL != nullptr, "invalid param, storeURL is null", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(SmemBmConfigCheck(config) == 0, "config is invalid", SM_INVALID_PARAM);

    WriteGuard locker(g_smemBmMutex_);
    if (g_smemBmInited) {
        SM_LOG_INFO("smem bm initialized already");
        return SM_OK;
    }

    auto faultInjectionPointStatus = ::ock::mf::FaultInjectionPointRegistry::Register();
    if (faultInjectionPointStatus != ::ock::mf::FaultInjectionPointStatus::OK) {
        SM_LOG_WARN(
            "unable to register fault injection points, status: " << static_cast<int>(faultInjectionPointStatus));
    }

    int32_t ret = SmemBmEntryManager::Instance().Initialize(storeURL, worldSize, deviceId, *config);
    if (ret != 0) {
        (void)::ock::mf::FaultInjectionPointRegistry::Unregister();
        SM_LOG_AND_SET_LAST_ERROR("init bm entry manager failed, result: " << ret);
        return SM_ERROR;
    }

    uint64_t initFlags = SmemHybmHelper::TransHybmFlags(config->flags);
    if ((config->flags & SMEM_BM_FLAG_PROVIDER) != 0U) {
        // Provider 由传输层管理多设备初始化，此处跳过单设备初始化。
        initFlags |= HYBM_FLAG_SKIP_DEVICE_INIT;
    }
    ret = hybm_init(deviceId, initFlags);
    if (ret != 0) {
        (void)::ock::mf::FaultInjectionPointRegistry::Unregister();
        SM_LOG_AND_SET_LAST_ERROR("init hybm failed, result: " << ret << ", flags: 0x" << std::hex << config->flags);
        SmemBmEntryManager::Instance().Destroy();
        return SM_ERROR;
    }

    g_smemBmInited = true;
    SM_LOG_TRACE("smem_bm_init success. " << " config_ip: " << storeURL);
    return SM_OK;
}

SMEM_API void smem_bm_uninit(uint32_t flags)
{
    WriteGuard locker(g_smemBmMutex_);
    if (!g_smemBmInited) {
        SM_LOG_WARN("smem bm not initialized yet");
        return;
    }

    (void)::ock::mf::FaultInjectionPointRegistry::Unregister();

    // Destroy entries first (may call GroupLeave and hybm_* cleanup) before tearing
    // down the underlying hybm layer. Reversing the old order prevents use-after-free
    // when Uninitialize() accesses entity_ or hybm resources during Destroy().
    SmemBmEntryManager::Instance().Destroy();
    hybm_uninit();
    g_smemBmInited = false;
    SM_LOG_TRACE("smem_bm_uninit finished");
}

SMEM_API uint32_t smem_bm_get_rank_id()
{
    return SmemBmEntryManager::Instance().GetRankId();
}

SMEM_API int32_t smem_bm_update_store_url(const char *storeURL)
{
    SM_VALIDATE_RETURN(storeURL != nullptr, "invalid param, storeURL is null", SM_INVALID_PARAM);

    ReadGuard locker(g_smemBmMutex_);
    if (!g_smemBmInited) {
        SM_LOG_AND_SET_LAST_ERROR("smem bm not initialized yet");
        return SM_NOT_INITIALIZED;
    }

    return SmemBmEntryManager::Instance().UpdateStoreUrl(std::string(storeURL));
}

SMEM_API int32_t smem_bm_get_bindable_leader_address(char *ip, size_t ipLen, uint16_t *port)
{
    if (ip == nullptr || port == nullptr) {
        SM_LOG_ERROR("smem_bm_get_bindable_leader_address: null parameter");
        return SM_INVALID_PARAM;
    }
    std::string ipStr;
    auto ret = SmemBmEntryManager::Instance().GetBindableLeaderAddress(ipStr, port);
    if (ret == SM_OK) {
        size_t copyLen = std::min(ipStr.size(), ipLen > 0 ? ipLen - 1 : 0);
        std::copy_n(ipStr.begin(), copyLen, ip);
        ip[copyLen] = '\0';
    }
    return ret;
}

namespace {
// client-only 发现用的 store：进程内惰性创建并缓存，不随每次发现创建/销毁。
// 工厂按 URL 缓存且忽略 model，反复 create+destroy 会抹掉工厂表项并新建重复连接。
std::mutex g_upperLeaderStoreMutex;
StorePtr g_upperLeaderStore = nullptr;
} // namespace

SMEM_API int32_t smem_bm_get_bindable_leader_address_by_store_url(const char *storeUrl,
                                                                  const smem_tls_config *tlsOption, uint32_t worldSize,
                                                                  char *ip, size_t ipLen, uint16_t *port)
{
    if (storeUrl == nullptr || ip == nullptr || port == nullptr) {
        SM_LOG_ERROR("smem_bm_get_bindable_leader_address_by_store_url: null parameter");
        return SM_INVALID_PARAM;
    }
    std::lock_guard<std::mutex> guard(g_upperLeaderStoreMutex);

    // TLS 为进程级全局状态，必须在创建 store 之前设置（与 smem_bm_init 的做法一致）。
    if (tlsOption != nullptr) {
        StoreFactory::SetTlsInfo(*tlsOption);
    }

    if (g_upperLeaderStore == nullptr) {
        // 与 BM 初始化时的 client 分支同构：CSM_CLIENT 只创建客户端、不参与选举、不注册 rank。
        const std::string storeUrlStr(storeUrl);
        g_upperLeaderStore = StoreFactory::CreateStoreByUrl(storeUrlStr, ConfigStoreModel::CSM_CLIENT, worldSize);
        if (g_upperLeaderStore == nullptr) {
            SM_LOG_ERROR("smem_bm_get_bindable_leader_address_by_store_url: create store failed, url: "
                         << storeUrlStr << ", worldSize: " << worldSize);
            return StoreFactory::GetFailedReason();
        }
    }

    std::string ipStr;
    auto ret = SmemBmEntryManager::ReadBindableLeaderAddress(g_upperLeaderStore, ipStr, port);
    if (ret != SM_OK) {
        return ret;
    }
    size_t copyLen = std::min(ipStr.size(), ipLen > 0 ? ipLen - 1 : 0);
    std::copy_n(ipStr.begin(), copyLen, ip);
    ip[copyLen] = '\0';
    SM_LOG_INFO("smem_bm_get_bindable_leader_address_by_store_url: ip=" << ip << ", port=" << *port);
    return SM_OK;
}

SMEM_API void smem_bm_release_leader_address_store(void)
{
    std::lock_guard<std::mutex> guard(g_upperLeaderStoreMutex);
    g_upperLeaderStore = nullptr;
}

SMEM_API int32_t smem_bm_register_leader_change_callback(smem_bm_leader_change_cb callback, void *userData)
{
    ReadGuard locker(g_smemBmMutex_);
    if (!g_smemBmInited) {
        SM_LOG_AND_SET_LAST_ERROR("smem bm not initialized yet");
        return SM_NOT_INITIALIZED;
    }
    return SmemBmEntryManager::Instance().RegisterLeaderChangeCallback(callback, userData);
}

/* return 1 means check ok */
static inline int32_t SmemBmDataOpCheck(smem_bm_data_op_type dataOpType)
{
    constexpr uint32_t dataOpTypeMask = SMEMB_DATA_OP_SDMA | SMEMB_DATA_OP_HOST_RDMA | SMEMB_DATA_OP_HOST_URMA |
                                        SMEMB_DATA_OP_HOST_TCP | SMEMB_DATA_OP_DEVICE_RDMA | SMEMB_DATA_OP_DEVICE_URMA |
                                        SMEMB_DATA_OP_HOST_SHM;
    return (dataOpType & dataOpTypeMask) != 0;
}

SMEM_API smem_bm_t smem_bm_create(uint32_t id, uint32_t memberSize, smem_bm_data_op_type dataOpType,
                                  uint64_t localDRAMSize, uint64_t localHBMSize, uint32_t flags)
{
    smem_bm_create_option_t option{};
    option.maxDramSize = localDRAMSize;
    option.maxHbmSize = localHBMSize;
    option.localDRAMSize = localDRAMSize;
    option.localHBMSize = localHBMSize;
    option.dataOpType = dataOpType;
    option.flags = (flags & (~SMEM_BM_FLAG_CREATE_WITH_SHM));
    option.dramShmFd = -1;
    option.enable56BitsGva = false;
    option.flags = flags;
    return smem_bm_create2(id, &option);
}

static inline bool SmemBmCreateOptionCheck(const smem_bm_create_option_t *option)
{
    SM_VALIDATE_RETURN(option != nullptr, "option is null", false);
    SM_VALIDATE_RETURN(!(option->maxDramSize == 0UL && option->maxHbmSize == 0UL), "maxMemorySize is 0", false);
    SM_VALIDATE_RETURN(option->localDRAMSize <= SMEM_LOCAL_DRAM_SIZE_MAX, "local DRAM size exceeded", false);
    SM_VALIDATE_RETURN(option->localHBMSize <= SMEM_LOCAL_HBM_SIZE_MAX, "local HBM size exceeded", false);
    SM_VALIDATE_RETURN(option->maxDramSize >= option->localDRAMSize, "maxDramSize less than localMemorySize", false);
    SM_VALIDATE_RETURN(option->maxHbmSize >= option->localHBMSize, "maxHBMSize less than localMemorySize", false);
    SM_VALIDATE_RETURN(
        (option->flags & SMEM_BM_FLAG_CREATE_WITH_SHM) == 0U || (option->dramShmFd >= 0 && option->localDRAMSize > 0),
        "share memory flag set, but input fd invalid: " << option->dramShmFd << ", or local dram size zero.", false);
    return true;
}

static void SmemBmFillDramFdInOptions(const smem_bm_create_option_t &smemOpts, hybm_options &hybmOpts)
{
    if (smemOpts.dramShmFd >= 0 && (smemOpts.flags & SMEM_BM_FLAG_CREATE_WITH_SHM) != 0) {
        hybmOpts.flags |= HYBM_FLAG_CREATE_WITH_SHM;
        hybmOpts.dramShmFd = smemOpts.dramShmFd;
    } else {
        hybmOpts.flags &= (~HYBM_FLAG_CREATE_WITH_SHM);
        hybmOpts.dramShmFd = -1;
    }
}

static int32_t SmemBmResolveClusterRole(const smem_bm_create_option_t &option, bool isHostCombo,
                                        hybm_cluster_role_type &role)
{
    role = HYBM_CLUSTER_ROLE_DEFAULT;
    if (isHostCombo) {
        role = option.localDRAMSize > 0U ? HYBM_CLUSTER_ROLE_PROVIDER : HYBM_CLUSTER_ROLE_PROXY;
    }

    const uint32_t roleFlags = option.flags & (SMEM_BM_FLAG_PROXY | SMEM_BM_FLAG_PROVIDER);
    if (roleFlags == 0U || (roleFlags == SMEM_BM_FLAG_PROVIDER && role == HYBM_CLUSTER_ROLE_PROVIDER) ||
        (roleFlags == SMEM_BM_FLAG_PROXY && role == HYBM_CLUSTER_ROLE_PROXY)) {
        return SM_OK;
    }

    SM_LOG_AND_SET_LAST_ERROR_CODE(SM_INVALID_PARAM, "role flags conflict with protocol or local DRAM size, flags: 0x"
                                                         << std::hex << roleFlags
                                                         << ", dataOpType: " << option.dataOpType
                                                         << ", localDRAMSize: " << std::dec << option.localDRAMSize);
    return SM_INVALID_PARAM;
}

static int32_t SmemBmFillNodeIdentity(const SmemBmEntryManager &manager, hybm_options &options)
{
    if (options.clusterRole == HYBM_CLUSTER_ROLE_DEFAULT) {
        return SM_OK;
    }

    const auto metaIp = manager.GetMetaIp();
    std::string localIp;
    if (metaIp.empty() || !NetworkEndpointUtil::GetLocalIpWithTarget(metaIp, localIp)) {
        SM_LOG_AND_SET_LAST_ERROR_CODE(SM_NOT_INITIALIZED,
                                       "resolve node identity failed: metaIp="
                                           << metaIp << " localIp=" << localIp
                                           << " reason=" << (metaIp.empty() ? "empty meta ip" : "meta ip unreachable"));
        return SM_NOT_INITIALIZED;
    }
    if (!SmemHybmHelper::FillIpAddr(localIp, options.localIp) || !SmemHybmHelper::FillIpAddr(metaIp, options.metaIp)) {
        SM_LOG_AND_SET_LAST_ERROR_CODE(SM_INVALID_PARAM,
                                       "resolve node identity failed: metaIp=" << metaIp << " localIp=" << localIp
                                                                               << " reason=invalid ip literal");
        return SM_INVALID_PARAM;
    }
    const char *rawGroup = std::getenv(env::TEST_MF_STANDALONE_NODE_GROUP_ENV);
    uint32_t nodeGroup = 0U;
    if (rawGroup != nullptr && MfEnvUtil::GetOptionalUint(rawGroup, nodeGroup)) {
        SmemHybmHelper::ApplyTestStandaloneNodeGroup(nodeGroup, options.localIp);
        SM_LOG_WARN("test standalone node group configured, rank=" << options.rankId << " group=" << nodeGroup
                                                                   << ", real localIp=" << localIp
                                                                   << ", metaIp=" << metaIp);
    }
    return SM_OK;
}

static int32_t smem_bm_create2_inner(uint32_t id, const smem_bm_create_option_t *option, smem_bm_t *out)
{
    *out = nullptr;
    if (!g_smemBmInited) {
        SM_LOG_AND_SET_LAST_ERROR_CODE(SM_NOT_INITIALIZED, "smem bm not initialized yet");
        return SM_NOT_INITIALIZED;
    }
    if (!SmemBmCreateOptionCheck(option)) {
        SM_LOG_AND_SET_LAST_ERROR_CODE(SM_INVALID_PARAM, "option is invalid");
        return SM_INVALID_PARAM;
    }

    SmemBmEntryPtr entry;
    auto &manager = SmemBmEntryManager::Instance();
    if (SmemBmDataOpCheck(option->dataOpType) == 0) {
        SM_LOG_AND_SET_LAST_ERROR_CODE(SM_INVALID_PARAM, "invalid data op type: " << option->dataOpType);
        return SM_INVALID_PARAM;
    }
    constexpr uint32_t standaloneTransportMask =
        SMEMB_DATA_OP_DEVICE_RDMA | SMEMB_DATA_OP_DEVICE_URMA | SMEMB_DATA_OP_HOST_RDMA;
    const bool isHostShm = (option->dataOpType & SMEMB_DATA_OP_HOST_SHM) != 0;
    const uint32_t standaloneTransport = option->dataOpType & standaloneTransportMask;
    const bool isHostCombo = isHostShm && standaloneTransport != 0U;
    if (isHostShm) {
        // HOST_SHM 最多搭配一种跨节点传输协议。
        if ((standaloneTransport & (standaloneTransport - 1U)) != 0U) {
            SM_LOG_AND_SET_LAST_ERROR_CODE(
                SM_INVALID_PARAM,
                "HOST_SHM can only pair with one network transport, dataOpType=" << option->dataOpType);
            return SM_INVALID_PARAM;
        }
        // HOST_SHM 不允许本地贡献 HBM；与跨节点协议组合时，maxHbmSize 也必须为零。
        if (option->localHBMSize != 0U || (isHostCombo && option->maxHbmSize != 0U)) {
            SM_LOG_AND_SET_LAST_ERROR_CODE(SM_INVALID_PARAM,
                                           "HOST_SHM op type only supports DRAM shared memory without HBM");
            return SM_INVALID_PARAM;
        }
        constexpr uint32_t forbidden = SMEMB_DATA_OP_SDMA | SMEMB_DATA_OP_HOST_URMA | SMEMB_DATA_OP_HOST_TCP;
        if ((option->dataOpType & forbidden) != 0U) {
            SM_LOG_AND_SET_LAST_ERROR_CODE(
                SM_INVALID_PARAM, "HOST_SHM cannot mix with SDMA or host URMA/TCP, dataOpType=" << option->dataOpType);
            return SM_INVALID_PARAM;
        }
    }
    auto ret = manager.CreateEntryById(id, entry);
    if (ret != 0 || entry == nullptr) {
        SM_LOG_AND_SET_LAST_ERROR_CODE(ret != 0 ? ret : SM_ERROR, "create BM entity(" << id << ") failed: " << ret);
        return ret != 0 ? ret : SM_ERROR;
    }

    hybm_options options{};
    options.bmType = HYBM_TYPE_HOST_INITIATE;
    options.memType = SmemHybmHelper::TransHybmMemType(option->maxDramSize, option->maxHbmSize);
    options.bmDataOpType = SmemHybmHelper::TransHybmDataOpType(option->dataOpType);
#if !defined(ASCEND_NPU)
    if ((options.bmDataOpType & HYBM_DOP_TYPE_SDMA) ||
        (options.bmDataOpType & (HYBM_DOP_TYPE_DEVICE_RDMA | HYBM_DOP_TYPE_DEVICE_URMA))) {
        SM_LOG_AND_SET_LAST_ERROR_CODE(SM_ERROR, "create BM entity(" << id << ") failed, invalid opType "
                                                                     << options.bmDataOpType
                                                                     << " for non-cann based backend");
        (void)manager.RemoveEntryByPtr(reinterpret_cast<uintptr_t>(entry.Get()));
        return SM_ERROR;
    }
#endif
    options.rankCount = manager.GetWorldSize();
    options.rankId = manager.GetRankId();
    options.devId = manager.GetDeviceId();
    options.maxHBMSize = option->maxHbmSize;
    options.maxDRAMSize = option->maxDramSize;
    options.deviceVASpace = option->localHBMSize;
    options.hostVASpace = option->localDRAMSize;
    ret = SmemBmResolveClusterRole(*option, isHostCombo, options.clusterRole);
    if (ret != SM_OK) {
        (void)manager.RemoveEntryByPtr(reinterpret_cast<uintptr_t>(entry.Get()));
        return ret;
    }
    options.flags = SmemHybmHelper::TransHybmFlags(option->flags);

    ret = SmemBmFillNodeIdentity(manager, options);
    if (ret != SM_OK) {
        (void)manager.RemoveEntryByPtr(reinterpret_cast<uintptr_t>(entry.Get()));
        return ret;
    }

    constexpr uint64_t SMEM_56BITS_GVA_REQUIRED_THRESHOLD = 32ULL << 40; // 32TB
    const uint64_t totalAddrSpace =
        (option->maxDramSize + option->maxHbmSize) * static_cast<uint64_t>(options.rankCount);
    if (!option->enable56BitsGva && totalAddrSpace > SMEM_56BITS_GVA_REQUIRED_THRESHOLD) {
        SM_LOG_AND_SET_LAST_ERROR_CODE(SM_INVALID_PARAM,
                                       "total address space ("
                                           << totalAddrSpace << " B) exceeds 32TB but enable56BitsGva is false. "
                                           << "Please set enable56BitsGva = true, "
                                           << "maxDram=" << option->maxDramSize << ", maxHbm=" << option->maxHbmSize
                                           << ", rankCount=" << options.rankCount);
        (void)manager.RemoveEntryByPtr(reinterpret_cast<uintptr_t>(entry.Get()));
        return SM_INVALID_PARAM;
    }
    options.enable56BitsGva = option->enable56BitsGva;
    bzero(options.transUrl, sizeof(options.transUrl));
    bzero(options.tag, sizeof(options.tag));
    bzero(options.tagOpInfo, sizeof(options.tagOpInfo));

    smem_tls_config hcomTlsConfig = manager.GetHcomTlsOption();
    options.tlsOption.tlsEnable = hcomTlsConfig.tlsEnable;
    std::copy_n(hcomTlsConfig.caPath, SMEM_TLS_PATH_SIZE, options.tlsOption.caPath);
    std::copy_n(hcomTlsConfig.crlPath, SMEM_TLS_PATH_SIZE, options.tlsOption.crlPath);
    std::copy_n(hcomTlsConfig.certPath, SMEM_TLS_PATH_SIZE, options.tlsOption.certPath);
    std::copy_n(hcomTlsConfig.keyPath, SMEM_TLS_PATH_SIZE, options.tlsOption.keyPath);
    std::copy_n(hcomTlsConfig.keyPassPath, SMEM_TLS_PATH_SIZE, options.tlsOption.keyPassPath);
    std::copy_n(hcomTlsConfig.packagePath, SMEM_TLS_PATH_SIZE, options.tlsOption.packagePath);
    std::copy_n(hcomTlsConfig.decrypterLibPath, SMEM_TLS_PATH_SIZE, options.tlsOption.decrypterLibPath);

    if (manager.GetHcomUrl().size() > 64u) {
        SM_LOG_AND_SET_LAST_ERROR_CODE(SM_INVALID_PARAM, "url size is " << manager.GetHcomUrl().size());
        (void)manager.RemoveEntryByPtr(reinterpret_cast<uintptr_t>(entry.Get()));
        return SM_INVALID_PARAM;
    }
    (void)std::copy_n(manager.GetHcomUrl().c_str(), manager.GetHcomUrl().size(), options.transUrl);
    (void)std::copy_n(option->tag, sizeof(options.tag), options.tag);
    (void)std::copy_n(option->tagOpInfo, sizeof(options.tagOpInfo), options.tagOpInfo);

    options.scene = HYBM_SCENE_DEFAULT;
    SmemBmFillDramFdInOptions(*option, options);
    ret = entry->Initialize(options);
    if (ret != 0) {
        SM_LOG_AND_SET_LAST_ERROR_CODE(ret, "entry init failed, result: " << ret);
        (void)manager.RemoveEntryByPtr(reinterpret_cast<uintptr_t>(entry.Get()));
        return ret;
    }
    *out = reinterpret_cast<void *>(entry.Get());
    return SM_OK;
}

SMEM_API smem_bm_t smem_bm_create2(uint32_t id, const smem_bm_create_option_t *option)
{
    smem_bm_t handle = nullptr;
    int32_t ret = smem_bm_create2_inner(id, option, &handle);
    if (ret != SM_OK) {
        SM_LOG_AND_SET_LAST_ERROR_CODE(ret, "smem_bm_create2 failed");
        return nullptr;
    }
    return handle;
}

SMEM_API void smem_bm_destroy(smem_bm_t handle)
{
    SM_ASSERT_RET_VOID(handle != nullptr);
    SM_ASSERT_RET_VOID(g_smemBmInited);
    SmemBmEntryPtr entry = nullptr;
    auto ret = SmemBmEntryManager::Instance().GetEntryByPtr(reinterpret_cast<uintptr_t>(handle), entry);
    if (ret != SM_OK || entry == nullptr) {
        SM_LOG_WARN("input handle is invalid, result: " << ret);
        return;
    }
    entry->Uninitialize();
    entry = nullptr;
    ret = SmemBmEntryManager::Instance().RemoveEntryByPtr(reinterpret_cast<uintptr_t>(handle));
    SM_ASSERT_RET_VOID(ret == SM_OK);
    SM_LOG_INFO("smem_bm_destroy success, handle: " << handle);
}

SMEM_API int32_t smem_bm_join(smem_bm_t handle, uint32_t flags)
{
    SM_VALIDATE_RETURN(handle != nullptr, "invalid param, handle is NULL", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(g_smemBmInited, "smem bm not initialized yet", SM_NOT_INITIALIZED);

    SmemBmEntryPtr entry = nullptr;
    auto ret = SmemBmEntryManager::Instance().GetEntryByPtr(reinterpret_cast<uintptr_t>(handle), entry);
    if (ret != SM_OK || entry == nullptr) {
        SM_LOG_AND_SET_LAST_ERROR("input handle is invalid, result: " << ret);
        return SM_INVALID_PARAM;
    }
    return entry->Join(flags);
}

SMEM_API int32_t smem_bm_leave(smem_bm_t handle, uint32_t flags)
{
    SM_VALIDATE_RETURN(handle != nullptr, "invalid param, handle is NULL", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(g_smemBmInited, "smem bm not initialized yet", SM_NOT_INITIALIZED);

    SmemBmEntryPtr entry = nullptr;
    auto ret = SmemBmEntryManager::Instance().GetEntryByPtr(reinterpret_cast<uintptr_t>(handle), entry);
    if (ret != SM_OK || entry == nullptr) {
        SM_LOG_AND_SET_LAST_ERROR("input handle is invalid, result: " << ret);
        return SM_INVALID_PARAM;
    }

    return entry->Leave(flags);
}

SMEM_API int32_t smem_bm_extend_local_mem(smem_bm_t handle, smem_bm_mem_type memType, uint64_t size)
{
    SM_VALIDATE_RETURN(handle != nullptr, "invalid param, handle is NULL", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(g_smemBmInited, "smem bm not initialized yet", SM_NOT_INITIALIZED);
    SM_VALIDATE_RETURN(size > 0, "invalid param, size is 0", SM_INVALID_PARAM);

    SmemBmEntryPtr entry = nullptr;
    auto ret = SmemBmEntryManager::Instance().GetEntryByPtr(reinterpret_cast<uintptr_t>(handle), entry);
    if (ret != SM_OK || entry == nullptr) {
        SM_LOG_AND_SET_LAST_ERROR("input handle is invalid, result: " << ret);
        return SM_INVALID_PARAM;
    }

    return entry->ExtendLocalMem(memType, size);
}

SMEM_API uint64_t smem_bm_get_local_mem_size_by_mem_type(smem_bm_t handle, smem_bm_mem_type memType)
{
    SM_VALIDATE_RETURN(handle != nullptr, "invalid param, handle is NULL", 0UL);

    SmemBmEntryPtr entry = nullptr;
    auto ret = SmemBmEntryManager::Instance().GetEntryByPtr(reinterpret_cast<uintptr_t>(handle), entry);
    if (ret != SM_OK || entry == nullptr) {
        SM_LOG_AND_SET_LAST_ERROR("input handle is invalid, result: " << ret);
        return 0UL;
    }
    switch (memType) {
        case SMEM_MEM_TYPE_DEVICE:
            return entry->GetRealHBMSize();
        case SMEM_MEM_TYPE_HOST:
            return entry->GetRealDRAMSize();
        default:
            SM_LOG_AND_SET_LAST_ERROR("input mem type is invalid, memType: " << memType);
            return 0UL;
    }
}

SMEM_API void *smem_bm_ptr_by_mem_type(smem_bm_t handle, smem_bm_mem_type memType, uint16_t peerRankId)
{
    SM_VALIDATE_RETURN(handle != nullptr, "invalid param, handle is NULL", nullptr);
    SM_VALIDATE_RETURN(g_smemBmInited, "smem bm not initialized yet", nullptr);

    SmemBmEntryPtr entry = nullptr;
    auto ret = SmemBmEntryManager::Instance().GetEntryByPtr(reinterpret_cast<uintptr_t>(handle), entry);
    if (ret != SM_OK || entry == nullptr) {
        SM_LOG_AND_SET_LAST_ERROR("input handle is invalid, result: " << ret);
        return nullptr;
    }

    auto &coreOption = entry->GetCoreOptions();
    SM_VALIDATE_RETURN(peerRankId < coreOption.rankCount,
                       "peerRankId too large, peerRankId: " << peerRankId << " rankCount: " << coreOption.rankCount,
                       nullptr);

    void *addr = nullptr;
    switch (memType) {
        case SMEM_MEM_TYPE_DEVICE:
            addr = entry->GetDeviceGvaAddress();
            return static_cast<uint8_t *>(addr) + coreOption.maxHBMSize * peerRankId;
        case SMEM_MEM_TYPE_HOST:
            addr = entry->GetHostGvaAddress();
            return static_cast<uint8_t *>(addr) + coreOption.maxDRAMSize * peerRankId;
        default:
            SM_LOG_AND_SET_LAST_ERROR("input mem type is invalid, memType: " << memType);
            return nullptr;
    }
}

SMEM_API int32_t smem_bm_gva_to_va(smem_bm_t handle, void *gva, smem_bm_mem_type vaMemType, void **va)
{
    SM_VALIDATE_RETURN(handle != nullptr, "invalid param, handle is NULL", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(gva != nullptr, "invalid param, gva is NULL", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(va != nullptr, "invalid param, va is NULL", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(g_smemBmInited, "smem bm not initialized yet", SM_NOT_INITIALIZED);
    SM_VALIDATE_RETURN(vaMemType == SMEM_MEM_TYPE_LOCAL_DEVICE || vaMemType == SMEM_MEM_TYPE_LOCAL_HOST,
                       "invalid param, memType must be SMEM_MEM_TYPE_LOCAL_DEVICE or SMEM_MEM_TYPE_LOCAL_HOST",
                       SM_INVALID_PARAM);

    uint64_t convertedVa = 0;
    // Convert vaMemType to hybm_mem_type
    hybm_mem_type hybmMemType = vaMemType == SMEM_MEM_TYPE_LOCAL_DEVICE ? HYBM_MEM_TYPE_DEVICE : HYBM_MEM_TYPE_HOST;
    // Convert GVA to VA using hybm_gva_to_va
    auto ret = hybm_gva_to_va(reinterpret_cast<uint64_t>(gva), hybmMemType, &convertedVa);
    if (ret != 0) {
        SM_LOG_AND_SET_LAST_ERROR("hybm_gva_to_va failed, result: " << ret);
        return SM_ERROR;
    }

    *va = reinterpret_cast<void *>(convertedVa);
    return SM_OK;
}

SMEM_API int32_t smem_bm_copy(smem_bm_t handle, smem_copy_params *params, smem_bm_copy_type t, uint32_t flags)
{
    SM_VALIDATE_RETURN(handle != nullptr, "invalid param, handle is NULL", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(params != nullptr, "params is null", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(g_smemBmInited, "smem bm not initialized yet", SM_NOT_INITIALIZED);

    SmemBmEntryPtr entry = nullptr;
    auto ret = SmemBmEntryManager::Instance().GetEntryByPtr(reinterpret_cast<uintptr_t>(handle), entry);
    if (ret != SM_OK || entry == nullptr) {
        SM_LOG_AND_SET_LAST_ERROR("input handle is invalid, result: " << ret);
        return SM_INVALID_PARAM;
    }

    smem_copy_params paramsCopy = {params->src, params->dest, params->dataSize, params->stream};
    return entry->DataCopy(paramsCopy.src, paramsCopy.dest, paramsCopy.dataSize, t, paramsCopy.stream, flags);
}

SMEM_API int32_t smem_bm_copy_batch(smem_bm_t handle, smem_batch_copy_params *params, smem_bm_copy_type t,
                                    uint32_t flags)
{
    SM_VALIDATE_RETURN(handle != nullptr, "invalid param, handle is NULL", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(params != nullptr, "params is null", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(g_smemBmInited, "smem bm not initialized yet", SM_NOT_INITIALIZED);
    SM_VALIDATE_RETURN(params->sources != nullptr, "src is NULL", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(params->destinations != nullptr, "dest is NULL", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(params->batchSize != 0, "batchSizes is 0", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(params->dataSizes != nullptr, "dataSizes is NULL", SM_INVALID_PARAM);

    TP_TRACE_BEGIN(TP_SMEM_BM_COPY_BATCH);
    TP_TRACE_BEGIN(TP_SMEM_BM_BATCH_GET_ENTRY);
    SmemBmEntryPtr entry = nullptr;
    auto ret = SmemBmEntryManager::Instance().GetEntryByPtr(reinterpret_cast<uintptr_t>(handle), entry);
    TP_TRACE_END(TP_SMEM_BM_BATCH_GET_ENTRY, ret == SM_OK && entry != nullptr ? SM_OK : SM_INVALID_PARAM);
    if (ret != SM_OK || entry == nullptr) {
        TP_TRACE_END(TP_SMEM_BM_COPY_BATCH, SM_INVALID_PARAM);
        SM_LOG_AND_SET_LAST_ERROR("input handle is invalid, handle: " << handle << ", result: " << ret);
        return SM_INVALID_PARAM;
    }

    TP_TRACE_BEGIN(TP_SMEM_BM_BATCH_PREPARE_PARAMS);
    void **sources = new (std::nothrow) void *[params->batchSize];
    void **destinations = new (std::nothrow) void *[params->batchSize];
    uint64_t *dataSizes = new (std::nothrow) uint64_t[params->batchSize];
    if (sources == nullptr || destinations == nullptr || dataSizes == nullptr) {
        delete[] sources;
        delete[] destinations;
        delete[] dataSizes;
        TP_TRACE_END(TP_SMEM_BM_BATCH_PREPARE_PARAMS, SM_ERROR);
        TP_TRACE_END(TP_SMEM_BM_COPY_BATCH, SM_ERROR);
        SM_LOG_AND_SET_LAST_ERROR("failed to allocate batch copy params, batchSize: " << params->batchSize);
        return SM_ERROR;
    }
    for (uint32_t i = 0; i < params->batchSize; ++i) {
        sources[i] = params->sources[i];
        destinations[i] = params->destinations[i];
        dataSizes[i] = params->dataSizes[i];
    }
    TP_TRACE_END(TP_SMEM_BM_BATCH_PREPARE_PARAMS, SM_OK);
    smem_batch_copy_params paramsCopy = {sources, destinations, dataSizes, params->batchSize, params->stream};
    ret = entry->DataCopyBatch(&paramsCopy, t, flags);
    TP_TRACE_BEGIN(TP_SMEM_BM_BATCH_RELEASE_PARAMS);
    delete[] sources;
    delete[] destinations;
    delete[] dataSizes;
    TP_TRACE_END(TP_SMEM_BM_BATCH_RELEASE_PARAMS, SM_OK);
    TP_TRACE_END(TP_SMEM_BM_COPY_BATCH, ret);
    return ret;
}

SMEM_API int32_t smem_bm_wait(smem_bm_t handle)
{
    SM_VALIDATE_RETURN(handle != nullptr, "invalid param, handle is NULL", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(g_smemBmInited, "smem bm not initialized yet", SM_NOT_INITIALIZED);

    SmemBmEntryPtr entry = nullptr;
    auto ret = SmemBmEntryManager::Instance().GetEntryByPtr(reinterpret_cast<uintptr_t>(handle), entry);
    if (ret != SM_OK || entry == nullptr) {
        SM_LOG_AND_SET_LAST_ERROR("input handle is invalid, result: " << ret);
        return SM_INVALID_PARAM;
    }

    return entry->Wait();
}

SMEM_API uint32_t smem_bm_get_rank_id_by_gva(smem_bm_t handle, void *gva)
{
    SM_VALIDATE_RETURN(handle != nullptr, "invalid param, handle is NULL", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(g_smemBmInited, "smem bm not initialized yet", SM_NOT_INITIALIZED);

    SmemBmEntryPtr entry = nullptr;
    auto ret = SmemBmEntryManager::Instance().GetEntryByPtr(reinterpret_cast<uintptr_t>(handle), entry);
    if (ret != SM_OK || entry == nullptr) {
        SM_LOG_AND_SET_LAST_ERROR("input handle is invalid, result: " << ret);
        return SM_INVALID_PARAM;
    }

    return entry->GetRankIdByGva(gva);
}

SMEM_API int32_t smem_bm_register_user_mem(smem_bm_t handle, uint64_t addr, uint64_t size)
{
    SM_VALIDATE_RETURN(handle != nullptr, "invalid param, handle is NULL", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(addr != 0, "invalid param, addr eq 0", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(g_smemBmInited, "smem bm not initialized yet", SM_NOT_INITIALIZED);

    SmemBmEntryPtr entry = nullptr;
    auto ret = SmemBmEntryManager::Instance().GetEntryByPtr(reinterpret_cast<uintptr_t>(handle), entry);
    if (ret != SM_OK || entry == nullptr) {
        SM_LOG_AND_SET_LAST_ERROR("input handle is invalid, result: " << ret);
        return SM_INVALID_PARAM;
    }

    return entry->RegisterMem(addr, size);
}

int32_t smem_bm_unregister_user_mem(smem_bm_t handle, uint64_t addr)
{
    SM_VALIDATE_RETURN(handle != nullptr, "invalid param, handle is NULL", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(addr != 0, "invalid param, addr eq 0", SM_INVALID_PARAM);
    SM_VALIDATE_RETURN(g_smemBmInited, "smem bm not initialized yet", SM_NOT_INITIALIZED);

    SmemBmEntryPtr entry = nullptr;
    auto ret = SmemBmEntryManager::Instance().GetEntryByPtr(reinterpret_cast<uintptr_t>(handle), entry);
    if (ret != SM_OK || entry == nullptr) {
        SM_LOG_AND_SET_LAST_ERROR("input handle is invalid, result: " << ret);
        return SM_INVALID_PARAM;
    }

    return entry->UnRegisterMem(addr);
}
