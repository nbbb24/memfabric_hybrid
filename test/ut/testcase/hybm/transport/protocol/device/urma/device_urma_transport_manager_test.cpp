/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * MemFabric_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>

#include <gtest/gtest.h>
#include <mockcpp/mockcpp.hpp>
#include <sys/stat.h>
#include <sys/socket.h>
#include <unistd.h>

#include "mf_env_define.h"
#include "mf_env_util.h"
#include "../../../../data_operator/hybm_data_op_test_helper.h"

#define private   public
#define protected public
#include "hybm_gva_version.h"
#include "urma_topo_helper.h"
#include "urma_topo_manager.h"
#include "urma_topo_json_parser.h"
#include "device_urma_transport_manager.h"
#include "hybm_data_op_device_urma.h"
#include "urma_proxy_transport_manager.h"
#include "host_urma_transport_manager.h"
#include "vendor/ascend/dl_hccl_api.h"
#include "vendor/ascend/dl_hcomm_api.h"
#include "hybm_stream_manager.h"
#include "hybm_va_manager.h"
#include "vendor/vendor_api.h"
#undef private
#undef protected

using namespace ock::mf;
using namespace ock::mf::transport::device;

#define MOCKER_CPP(api, TT) MOCKCPP_NS::mockAPI(#api, reinterpret_cast<TT>(api))

static AscendApiImpl &AscendRtApi()
{
    return *static_cast<AscendApiImpl *>(VendorApi::Api());
}
using ock::mf::transport::HybmTransPrepareOptions;
using ock::mf::transport::REG_MR_FLAG_DRAM;
using ock::mf::transport::REG_MR_FLAG_ACL_DRAM;
using ock::mf::transport::REG_MR_FLAG_HBM;
using ock::mf::transport::TransportMemoryKey;
using ock::mf::transport::TransportMemoryRegion;
using ock::mf::transport::TransportOptions;
using ock::mf::transport::TransportPrivateData;
using ock::mf::transport::TransportRankPrepareInfo;
using ock::mf::transport::UrmaTopoManager;

namespace {
const EndpointHandle MOCK_ENDPOINT = reinterpret_cast<EndpointHandle>(0xA501UL);
const HcommMemHandle MOCK_MEM_HANDLE = reinterpret_cast<HcommMemHandle>(0xA502UL);
const HcommMemHandle MOCK_FLAG_HANDLE = reinterpret_cast<HcommMemHandle>(0xA505UL);
const HcommMemHandle MOCK_SECOND_NOTIFY_HANDLE = reinterpret_cast<HcommMemHandle>(0xA50FUL);
const aclrtBinHandle MOCK_BIN_HANDLE = reinterpret_cast<aclrtBinHandle>(0xA506UL);
const aclrtFuncHandle MOCK_READ_FUNC = reinterpret_cast<aclrtFuncHandle>(0xA507UL);
const aclrtFuncHandle MOCK_WRITE_FUNC = reinterpret_cast<aclrtFuncHandle>(0xA508UL);
const HcommMemHandle MOCK_NOTIFY_HANDLE = reinterpret_cast<HcommMemHandle>(0xA509UL);
void *const MOCK_NOTIFY = reinterpret_cast<void *>(0xA50AUL);
void *const MOCK_SECOND_NOTIFY = reinterpret_cast<void *>(0xA50EUL);
void *const MOCK_STREAM = reinterpret_cast<void *>(0xA50BUL);
const aclrtArgsHandle MOCK_ARGS_HANDLE = reinterpret_cast<aclrtArgsHandle>(0xA50CUL);
const aclrtParamHandle MOCK_PARAM_HANDLE = reinterpret_cast<aclrtParamHandle>(0xA50DUL);
constexpr ChannelHandle MOCK_CHANNEL = 0xA503UL;
constexpr HcommThreadHandle MOCK_THREAD = 0xA504UL;
constexpr uint64_t MOCK_LOCAL_ADDR = 0x100000UL;
constexpr uint64_t MOCK_REMOTE_ADDR = 0x200000UL;
constexpr uint64_t MOCK_IMPORTED_ADDR = 0x600000UL;
constexpr uint64_t MOCK_NOTIFY_ADDR = 0x300000UL;
constexpr uint64_t MOCK_SECOND_NOTIFY_ADDR = 0x301000UL;
constexpr uint64_t MOCK_SIZE = 0x1000UL;
constexpr uint64_t MOCK_MEM_TAG = 7UL;
constexpr uint32_t MOCK_HCOMM_DESC_LEN = 4U;
constexpr uint32_t MOCK_NOTIFY_ID = 11U;
constexpr uint32_t MOCK_SECOND_NOTIFY_ID = 12U;
constexpr uint32_t MOCK_NOTIFY_LEN = sizeof(int64_t);
constexpr uint32_t QOS_NOT_SET = UINT32_MAX;
uint32_t g_memExportCallCount = 0;
uint32_t g_memImportCallCount = 0;
uint32_t g_memUnregCallCount = 0;
uint32_t g_kernelLaunchCallCount = 0;
uint32_t g_lastHcommChannelQos = QOS_NOT_SET;
uint32_t g_aclrtMallocCallCount = 0;
uint32_t g_aclrtMemcpyCallCount = 0;
uint32_t g_aclrtFreeCallCount = 0;
uint32_t g_aclrtFreeFailAt = UINT32_MAX;
size_t g_lastHostAllocationSize = 0U;
uint32_t g_waitAndResetCallCount = 0;
uint32_t g_streamSyncCallCount = 0;
uint32_t g_streamSyncFailAt = UINT32_MAX;
std::vector<void *> g_waitedNotifies;
uint32_t g_notifyDestroyCallCount = 0U;
uint32_t g_notifyUnregCallCount = 0U;
bool g_useFm16Topology = false;
std::mutex g_kernelLaunchMutex;
std::vector<HybmUrmaDeviceCopyArgs> g_deviceCopyArgs;

struct TestHybmBatchTransferParam {
    uint32_t rankNum;
    uint32_t *rankIdList;
    uint32_t *rankStartIdxList;
    uint32_t *rankListNumList;
    ock::mf::ThreadHandle *threadList;
    ock::mf::ChannelHandle *channelList;
    uint32_t totalListNum;
    HcommBatchTransferDesc *transferDescs;
    HcommBatchTransferDesc *markerDescs;
    uint32_t notifyId;
    uint32_t requireDrain;
};

TestHybmBatchTransferParam g_lastKernelArgs{};

HcommBatchTransferDesc MakeTransferDescriptor(bool isRead, uint64_t local = MOCK_LOCAL_ADDR,
                                              uint64_t remote = MOCK_REMOTE_ADDR, uint64_t size = MOCK_SIZE)
{
    HcommBatchTransferDesc desc{};
    desc.transType = isRead ? HCOMM_TRANSFER_TYPE_READ : HCOMM_TRANSFER_TYPE_WRITE;
    if (isRead) {
        desc.transferInfo.read = {size, reinterpret_cast<void *>(local), reinterpret_cast<void *>(remote)};
    } else {
        desc.transferInfo.write = {size, reinterpret_cast<void *>(remote), reinterpret_cast<void *>(local)};
    }
    return desc;
}

struct MockcppScope {
    ~MockcppScope()
    {
        GlobalMockObject::reset();
    }
};

struct Fm16TopologyGuard {
    Fm16TopologyGuard()
    {
        ock::mf::transport::UrmaTopoManager::GetInstance().Uninitialize();
        g_useFm16Topology = true;
    }

    ~Fm16TopologyGuard()
    {
        ock::mf::transport::UrmaTopoManager::GetInstance().Uninitialize();
        g_useFm16Topology = false;
    }
};

struct EnvVarGuard {
    explicit EnvVarGuard(const char *name) : name_(name)
    {
        const char *oldValue = std::getenv(name_.c_str());
        if (oldValue != nullptr) {
            hadOldValue_ = true;
            oldValue_ = oldValue;
        }
    }

    ~EnvVarGuard()
    {
        if (hadOldValue_) {
            (void)setenv(name_.c_str(), oldValue_.c_str(), 1);
        } else {
            (void)unsetenv(name_.c_str());
        }
    }

    std::string name_;
    bool hadOldValue_{false};
    std::string oldValue_{};
};

struct DlHcommApiFnGuard {
    hcommEndpointCreateFunc oldEndpointCreate{DlHcommApi::gHcommEndpointCreate};
    hcommEndpointDestroyFunc oldEndpointDestroy{DlHcommApi::gHcommEndpointDestroy};
    hcommMemRegFunc oldMemReg{DlHcommApi::gHcommMemReg};
    hcommMemUnregFunc oldMemUnreg{DlHcommApi::gHcommMemUnreg};
    hcommMemExportFunc oldMemExport{DlHcommApi::gHcommMemExport};
    hcommMemImportFunc oldMemImport{DlHcommApi::gHcommMemImport};
    hcommMemUnimportFunc oldMemUnimport{DlHcommApi::gHcommMemUnimport};
    hcommChannelCreateFunc oldChannelCreate{DlHcommApi::gHcommChannelCreate};
    hcommChannelDestroyFunc oldChannelDestroy{DlHcommApi::gHcommChannelDestroy};
    hcommThreadAllocFunc oldThreadAlloc{DlHcommApi::gHcommThreadAlloc};
    hcommThreadFreeFunc oldThreadFree{DlHcommApi::gHcommThreadFree};
    hcommReadOnThreadFunc oldReadOnThread{DlHcommApi::gHcommReadOnThread};
    hcommWriteOnThreadFunc oldWriteOnThread{DlHcommApi::gHcommWriteOnThread};
    hcommChannelFenceOnThreadFunc oldChannelFenceOnThread{DlHcommApi::gHcommChannelFenceOnThread};
    hcommChannelGetStatusFunc oldChannelGetStatus{DlHcommApi::gHcommChannelGetStatus};

    ~DlHcommApiFnGuard()
    {
        DlHcommApi::gHcommEndpointCreate = oldEndpointCreate;
        DlHcommApi::gHcommEndpointDestroy = oldEndpointDestroy;
        DlHcommApi::gHcommMemReg = oldMemReg;
        DlHcommApi::gHcommMemUnreg = oldMemUnreg;
        DlHcommApi::gHcommMemExport = oldMemExport;
        DlHcommApi::gHcommMemImport = oldMemImport;
        DlHcommApi::gHcommMemUnimport = oldMemUnimport;
        DlHcommApi::gHcommChannelCreate = oldChannelCreate;
        DlHcommApi::gHcommChannelDestroy = oldChannelDestroy;
        DlHcommApi::gHcommThreadAlloc = oldThreadAlloc;
        DlHcommApi::gHcommThreadFree = oldThreadFree;
        DlHcommApi::gHcommReadOnThread = oldReadOnThread;
        DlHcommApi::gHcommWriteOnThread = oldWriteOnThread;
        DlHcommApi::gHcommChannelFenceOnThread = oldChannelFenceOnThread;
        DlHcommApi::gHcommChannelGetStatus = oldChannelGetStatus;
    }
};

struct AclFnGuard {
    aclrtGetDeviceFunc oldGetDevice{AscendRtApi().pAclrtGetDevice_};
    rtGetLogicDevIdByUserDevIdFunc oldRtGetLogicDevId{AscendRtApi().pRtGetLogicDevIdByUserDevId_};
    aclrtCreateNotifyFunc oldCreateNotify{AscendRtApi().pAclrtCreateNotify_};
    aclrtGetNotifyIdFunc oldGetNotifyId{AscendRtApi().pAclrtGetNotifyId_};
    aclrtDestroyNotifyFunc oldDestroyNotify{AscendRtApi().pAclrtDestroyNotify_};
    aclrtWaitAndResetNotifyFunc oldWaitAndResetNotify{AscendRtApi().pAclrtWaitAndResetNotify_};
    aclrtSynchronizeStreamFunc oldSynchronizeStream{AscendRtApi().pAclrtSynchronizeStream_};
    aclrtCreateStreamWithConfigFunc oldCreateStreamWithConfig{AscendRtApi().pAclrtCreateStreamWithConfig_};
    aclrtStreamAbortFunc oldStreamAbort{AscendRtApi().pAclrtStreamAbort_};
    aclrtBinaryLoadFromFileFunc oldBinaryLoadFromFile{AscendRtApi().pAclrtBinaryLoadFromFile_};
    aclrtBinaryGetFunctionFunc oldBinaryGetFunction{AscendRtApi().pAclrtBinaryGetFunction_};
    aclrtKernelArgsInitFunc oldKernelArgsInit{AscendRtApi().pAclrtKernelArgsInit_};
    aclrtKernelArgsAppendFunc oldKernelArgsAppend{AscendRtApi().pAclrtKernelArgsAppend_};
    aclrtKernelArgsFinalizeFunc oldKernelArgsFinalize{AscendRtApi().pAclrtKernelArgsFinalize_};
    aclrtLaunchKernelWithConfigFunc oldLaunchKernelWithConfig{AscendRtApi().pAclrtLaunchKernelWithConfig_};
    aclrtMallocFunc oldMalloc{AscendRtApi().pAclrtMalloc_};
    aclrtFreeFunc oldFree{AscendRtApi().pAclrtFree_};
    aclrtMallocHostFunc oldMallocHost{AscendRtApi().pAclrtMallocHost_};
    aclrtFreeHostFunc oldFreeHost{AscendRtApi().pAclrtFreeHost_};
    aclrtMemcpyFunc oldMemcpy{AscendRtApi().pAclrtMemcpy_};
    aclrtMemcpyAsyncFunc oldMemcpyAsync{AscendRtApi().pAclrtMemcpyAsync_};
    rtGetDeviceInfoFunc oldRtGetDeviceInfo{AscendRtApi().pRtGetDeviceInfo_};
    aclrtGetPhyDevIdByLogicDevIdFunc oldGetPhyDevIdByLogicDevId{AscendRtApi().pAclrtGetPhyDevIdByLogicDevId_};

    ~AclFnGuard()
    {
        AscendRtApi().pAclrtGetDevice_ = oldGetDevice;
        AscendRtApi().pRtGetLogicDevIdByUserDevId_ = oldRtGetLogicDevId;
        AscendRtApi().pAclrtCreateNotify_ = oldCreateNotify;
        AscendRtApi().pAclrtGetNotifyId_ = oldGetNotifyId;
        AscendRtApi().pAclrtDestroyNotify_ = oldDestroyNotify;
        AscendRtApi().pAclrtWaitAndResetNotify_ = oldWaitAndResetNotify;
        AscendRtApi().pAclrtSynchronizeStream_ = oldSynchronizeStream;
        AscendRtApi().pAclrtCreateStreamWithConfig_ = oldCreateStreamWithConfig;
        AscendRtApi().pAclrtStreamAbort_ = oldStreamAbort;
        AscendRtApi().pAclrtBinaryLoadFromFile_ = oldBinaryLoadFromFile;
        AscendRtApi().pAclrtBinaryGetFunction_ = oldBinaryGetFunction;
        AscendRtApi().pAclrtKernelArgsInit_ = oldKernelArgsInit;
        AscendRtApi().pAclrtKernelArgsAppend_ = oldKernelArgsAppend;
        AscendRtApi().pAclrtKernelArgsFinalize_ = oldKernelArgsFinalize;
        AscendRtApi().pAclrtLaunchKernelWithConfig_ = oldLaunchKernelWithConfig;
        AscendRtApi().pAclrtMalloc_ = oldMalloc;
        AscendRtApi().pAclrtFree_ = oldFree;
        AscendRtApi().pAclrtMallocHost_ = oldMallocHost;
        AscendRtApi().pAclrtFreeHost_ = oldFreeHost;
        AscendRtApi().pAclrtMemcpy_ = oldMemcpy;
        AscendRtApi().pAclrtMemcpyAsync_ = oldMemcpyAsync;
        AscendRtApi().pRtGetDeviceInfo_ = oldRtGetDeviceInfo;
        AscendRtApi().pAclrtGetPhyDevIdByLogicDevId_ = oldGetPhyDevIdByLogicDevId;
    }
};

struct RtDevResFnGuard {
    rtGetDevResAddressFunc oldGetDevResAddress{AscendRtApi().pRtGetDevResAddress_};

    ~RtDevResFnGuard()
    {
        AscendRtApi().pRtGetDevResAddress_ = oldGetDevResAddress;
    }
};

UrmaEndpointDesc MakeEndpointDesc()
{
    UrmaEndpointDesc desc{};
    desc.devPhyId = 2UL;
    desc.superDevId = 2UL;
    desc.serverIdx = 3UL;
    desc.superPodIdx = 4UL;
    desc.protocol = UrmaProtocol::UBC_TP;
    desc.type = COMM_ADDR_TYPE_EID;
    for (uint32_t i = 0; i < COMM_ADDR_EID_LEN; ++i) {
        desc.raws[i] = static_cast<uint8_t>(i + 1);
    }
    return desc;
}

int32_t MockHcommEndpointCreate(const EndpointDesc *endpoint, EndpointHandle *endpointHandle)
{
    EXPECT_NE(endpoint, nullptr);
    EXPECT_NE(endpointHandle, nullptr);
    EXPECT_EQ(endpoint->protocol, COMM_PROTOCOL_UBC_TP);
    EXPECT_EQ(endpoint->commAddr.type, COMM_ADDR_TYPE_EID);
    EXPECT_EQ(endpoint->loc.locType, ENDPOINT_LOC_TYPE_DEVICE);
    EXPECT_EQ(endpoint->loc.device.devPhyId, 2U);
    EXPECT_EQ(endpoint->loc.device.superDevId, 2U);
    EXPECT_EQ(endpoint->loc.device.serverIdx, 3U);
    EXPECT_EQ(endpoint->loc.device.superPodIdx, 4U);
    *endpointHandle = MOCK_ENDPOINT;
    return BM_OK;
}

int32_t MockHcommEndpointCreateOpenDevice(const EndpointDesc *endpoint, EndpointHandle *endpointHandle)
{
    EXPECT_NE(endpoint, nullptr);
    EXPECT_NE(endpointHandle, nullptr);
    EXPECT_EQ(endpoint->protocol, COMM_PROTOCOL_UBC_CTP);
    EXPECT_EQ(endpoint->commAddr.type, COMM_ADDR_TYPE_EID);
    EXPECT_EQ(endpoint->loc.locType, ENDPOINT_LOC_TYPE_DEVICE);
    EXPECT_EQ(endpoint->loc.device.devPhyId, 2U);
    EXPECT_EQ(endpoint->loc.device.superDevId, 3U);
    EXPECT_EQ(endpoint->loc.device.serverIdx, 4U);
    EXPECT_EQ(endpoint->loc.device.superPodIdx, 5U);
    for (uint32_t i = 0; i < COMM_ADDR_EID_LEN; ++i) {
        EXPECT_EQ(endpoint->commAddr.raws[i], static_cast<uint8_t>(0xE0U + i));
    }
    *endpointHandle = MOCK_ENDPOINT;
    return BM_OK;
}

int32_t MockHcommEndpointCreateOpenDeviceUboe(const EndpointDesc *endpoint, EndpointHandle *endpointHandle)
{
    EXPECT_NE(endpoint, nullptr);
    EXPECT_NE(endpointHandle, nullptr);
    EXPECT_EQ(endpoint->protocol, COMM_PROTOCOL_UBOE);
    EXPECT_EQ(endpoint->commAddr.type, COMM_ADDR_TYPE_IP_V4);
    EXPECT_EQ(endpoint->commAddr.raws[0], 10U);
    EXPECT_EQ(endpoint->commAddr.raws[1], 10U);
    EXPECT_EQ(endpoint->commAddr.raws[2], 21U);
    EXPECT_EQ(endpoint->commAddr.raws[3], 2U);
    EXPECT_EQ(endpoint->loc.locType, ENDPOINT_LOC_TYPE_DEVICE);
    EXPECT_EQ(endpoint->loc.device.devPhyId, 2U);
    *endpointHandle = MOCK_ENDPOINT;
    return BM_OK;
}

int32_t MockHcommEndpointDestroy(EndpointHandle endpoint)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    return BM_OK;
}

int32_t MockHcommMemReg(EndpointHandle endpoint, const char *memTag, const HcommCommMem *mem, HcommMemHandle *memHandle)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_STREQ(memTag, "7");
    EXPECT_NE(mem, nullptr);
    EXPECT_EQ(mem->type, COMM_MEM_TYPE_HOST);
    EXPECT_EQ(mem->addr, reinterpret_cast<void *>(MOCK_LOCAL_ADDR));
    EXPECT_EQ(mem->size, MOCK_SIZE);
    EXPECT_NE(memHandle, nullptr);
    *memHandle = MOCK_MEM_HANDLE;
    return BM_OK;
}

int32_t MockHcommMemUnreg(EndpointHandle endpoint, HcommMemHandle memHandle)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_EQ(memHandle, MOCK_MEM_HANDLE);
    return BM_OK;
}

int32_t MockHcommMemUnregCounted(EndpointHandle endpoint, HcommMemHandle memHandle)
{
    g_memUnregCallCount++;
    return MockHcommMemUnreg(endpoint, memHandle);
}

int32_t MockHcommMemExport(EndpointHandle endpoint, HcommMemHandle memHandle, void **memDesc, uint32_t *memDescLen)
{
    static uint8_t desc[] = {0xA5, 0x01, 0x02, 0x03};
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_EQ(memHandle, MOCK_MEM_HANDLE);
    EXPECT_NE(memDesc, nullptr);
    EXPECT_NE(memDescLen, nullptr);
    *memDesc = desc;
    *memDescLen = sizeof(desc);
    return BM_OK;
}

int32_t MockHcommMemExportCounted(EndpointHandle endpoint, HcommMemHandle memHandle, void **memDesc,
                                  uint32_t *memDescLen)
{
    g_memExportCallCount++;
    return MockHcommMemExport(endpoint, memHandle, memDesc, memDescLen);
}

int32_t MockHcommMemRegAny(EndpointHandle endpoint, const char *memTag, const HcommCommMem *mem,
                           HcommMemHandle *memHandle)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_NE(memTag, nullptr);
    EXPECT_NE(mem, nullptr);
    EXPECT_NE(memHandle, nullptr);
    EXPECT_NE(mem->addr, nullptr);
    EXPECT_GT(mem->size, 0U);
    *memHandle = reinterpret_cast<HcommMemHandle>(reinterpret_cast<uintptr_t>(mem->addr) + 0x10U);
    return BM_OK;
}

int32_t MockHcommMemRegFailAny(EndpointHandle, const char *, const HcommCommMem *, HcommMemHandle *)
{
    return BM_ERROR;
}

int32_t MockHcommMemUnregTrackNotify(EndpointHandle endpoint, HcommMemHandle memHandle)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    if (memHandle == MOCK_NOTIFY_HANDLE) {
        g_notifyUnregCallCount++;
    }
    return BM_OK;
}

int32_t MockHcommMemUnregAny(EndpointHandle endpoint, HcommMemHandle memHandle)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_NE(memHandle, nullptr);
    return BM_OK;
}

int32_t MockHcommMemRegOpenDevice(EndpointHandle endpoint, const char *memTag, const HcommCommMem *mem,
                                  HcommMemHandle *memHandle)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_NE(memTag, nullptr);
    EXPECT_NE(mem, nullptr);
    EXPECT_NE(memHandle, nullptr);
    EXPECT_EQ(mem->type, COMM_MEM_TYPE_DEVICE);
    if (mem->addr == reinterpret_cast<void *>(MOCK_NOTIFY_ADDR)) {
        EXPECT_EQ(mem->size, MOCK_NOTIFY_LEN);
        *memHandle = MOCK_NOTIFY_HANDLE;
    } else if (mem->addr == reinterpret_cast<void *>(MOCK_SECOND_NOTIFY_ADDR)) {
        EXPECT_EQ(mem->size, MOCK_NOTIFY_LEN);
        *memHandle = MOCK_SECOND_NOTIFY_HANDLE;
    } else {
        EXPECT_EQ(mem->size, sizeof(int64_t));
        *memHandle = MOCK_FLAG_HANDLE;
    }
    return BM_OK;
}

int32_t MockHcommMemUnregOpenDevice(EndpointHandle endpoint, HcommMemHandle memHandle)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_TRUE(memHandle == MOCK_NOTIFY_HANDLE || memHandle == MOCK_SECOND_NOTIFY_HANDLE ||
                memHandle == MOCK_FLAG_HANDLE || memHandle == MOCK_MEM_HANDLE);
    return BM_OK;
}

int32_t MockHcommMemExportAny(EndpointHandle endpoint, HcommMemHandle memHandle, void **memDesc, uint32_t *memDescLen)
{
    static uint8_t desc[] = {0xA5, 0x01, 0x02, 0x03};
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_NE(memHandle, nullptr);
    EXPECT_NE(memDesc, nullptr);
    EXPECT_NE(memDescLen, nullptr);
    *memDesc = desc;
    *memDescLen = sizeof(desc);
    return BM_OK;
}

int32_t MockHcommMemExportOversized(EndpointHandle endpoint, HcommMemHandle memHandle, void **memDesc,
                                    uint32_t *memDescLen)
{
    static uint8_t desc[DEVICE_URMA_EXPORT_KEY_DATA_BYTES]{};
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_NE(memHandle, nullptr);
    *memDesc = desc;
    *memDescLen = sizeof(desc);
    return BM_OK;
}

int32_t MockHcommMemExportSecondFails(EndpointHandle endpoint, HcommMemHandle memHandle, void **memDesc,
                                      uint32_t *memDescLen)
{
    g_memExportCallCount++;
    if (g_memExportCallCount == 1U) {
        return MockHcommMemExportAny(endpoint, memHandle, memDesc, memDescLen);
    }
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_NE(memHandle, nullptr);
    EXPECT_NE(memDesc, nullptr);
    EXPECT_NE(memDescLen, nullptr);
    *memDesc = nullptr;
    *memDescLen = 0;
    return BM_ERROR;
}

int32_t MockHcommMemImport(EndpointHandle endpoint, const void *memDesc, uint32_t descLen, HcommCommMem *commMem)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_NE(memDesc, nullptr);
    EXPECT_EQ(descLen, MOCK_HCOMM_DESC_LEN);
    EXPECT_NE(commMem, nullptr);
    commMem->type = COMM_MEM_TYPE_HOST;
    commMem->addr = reinterpret_cast<void *>(MOCK_REMOTE_ADDR);
    commMem->size = MOCK_SIZE;
    return BM_OK;
}

int32_t MockHcommMemImportInvalidType(EndpointHandle endpoint, const void *memDesc, uint32_t descLen,
                                      HcommCommMem *commMem)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_NE(memDesc, nullptr);
    EXPECT_EQ(descLen, MOCK_HCOMM_DESC_LEN);
    EXPECT_NE(commMem, nullptr);
    commMem->type = COMM_MEM_TYPE_INVALID;
    commMem->addr = reinterpret_cast<void *>(MOCK_REMOTE_ADDR);
    commMem->size = MOCK_SIZE;
    return BM_OK;
}

int32_t MockHcommMemImportTranslated(EndpointHandle endpoint, const void *desc, uint32_t size, HcommCommMem *mem)
{
    auto ret = MockHcommMemImport(endpoint, desc, size, mem);
    if (*static_cast<const uint8_t *>(desc) != 0xF1U) {
        mem->addr = reinterpret_cast<void *>(MOCK_IMPORTED_ADDR);
    }
    return ret;
}

int32_t MockHcommMemImportFail(EndpointHandle, const void *, uint32_t, HcommCommMem *)
{
    return BM_ERROR;
}

int32_t MockHcommMemImportSecondFails(EndpointHandle endpoint, const void *memDesc, uint32_t descLen,
                                      HcommCommMem *commMem)
{
    g_memImportCallCount++;
    if (g_memImportCallCount == 1U) {
        return MockHcommMemImport(endpoint, memDesc, descLen, commMem);
    }
    return BM_ERROR;
}

int32_t MockHcommMemImportSecondInvalidType(EndpointHandle endpoint, const void *memDesc, uint32_t descLen,
                                            HcommCommMem *commMem)
{
    g_memImportCallCount++;
    if (g_memImportCallCount == 1U) {
        return MockHcommMemImport(endpoint, memDesc, descLen, commMem);
    }
    return MockHcommMemImportInvalidType(endpoint, memDesc, descLen, commMem);
}

int32_t MockHcommMemUnimport(EndpointHandle endpoint, const void *memDesc, uint32_t descLen)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_NE(memDesc, nullptr);
    EXPECT_EQ(descLen, MOCK_HCOMM_DESC_LEN);
    return BM_OK;
}

std::vector<uint8_t> MakeRawExportDesc(uint64_t remoteAddr = MOCK_REMOTE_ADDR, uint64_t size = MOCK_SIZE,
                                       uint64_t memTag = MOCK_MEM_TAG)
{
    UrmaExportDesc exportDesc{};
    exportDesc.headerSize = sizeof(UrmaExportDesc);
    exportDesc.memoryType = UrmaMemoryType::HOST_DRAM;
    exportDesc.addr = remoteAddr;
    exportDesc.size = size;
    exportDesc.memTag = memTag;
    exportDesc.hcommDescLen = MOCK_HCOMM_DESC_LEN;
    std::vector<uint8_t> bytes(sizeof(UrmaExportDesc) + MOCK_HCOMM_DESC_LEN, 0x5A);
    std::memcpy(bytes.data(), &exportDesc, sizeof(exportDesc));
    return bytes;
}

int32_t MockHcommChannelCreate(EndpointHandle endpoint, CommEngine engine, HcommChannelDesc *channelDescs,
                               uint32_t channelNum, ChannelHandle *channels)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_EQ(engine, COMM_ENGINE_AICPU);
    EXPECT_NE(channelDescs, nullptr);
    EXPECT_EQ(channelNum, 1U);
    EXPECT_NE(channels, nullptr);
    EXPECT_EQ(channelDescs->header.version, HCOMM_CHANNEL_VERSION);
    EXPECT_EQ(channelDescs->header.magicWord, HCOMM_CHANNEL_MAGIC_WORD);
    EXPECT_EQ(channelDescs->header.size, sizeof(HcommChannelDesc));
    EXPECT_NE(channelDescs->channelName, nullptr);
    EXPECT_TRUE(channelDescs->exchangeAllMems);
    EXPECT_TRUE(channelDescs->remoteEndpoint.protocol == COMM_PROTOCOL_UBC_TP ||
                channelDescs->remoteEndpoint.protocol == COMM_PROTOCOL_UBC_CTP);
    g_lastHcommChannelQos = channelDescs->qos;
    *channels = MOCK_CHANNEL;
    return BM_OK;
}

int32_t MockHcommChannelCreateFail(EndpointHandle, CommEngine, HcommChannelDesc *, uint32_t, ChannelHandle *)
{
    return BM_ERROR;
}

int32_t MockHcommChannelCreateZero(EndpointHandle endpoint, CommEngine engine, HcommChannelDesc *channelDescs,
                                   uint32_t channelNum, ChannelHandle *channels)
{
    const auto ret = MockHcommChannelCreate(endpoint, engine, channelDescs, channelNum, channels);
    *channels = 0;
    return ret;
}

// 计数 mock，用于验证轮询/回滚行为
static int g_getStatusCallCount = 0;
static int g_channelDestroyCallCount = 0;
static int g_threadFreeCallCount = 0;
enum class PrepareEvent : uint8_t {
    CHANNEL_CREATE,
    CHANNEL_STATUS,
};
static std::vector<PrepareEvent> g_prepareEvents;

int32_t MockHcommChannelCreateRecordOrder(EndpointHandle endpoint, CommEngine engine, HcommChannelDesc *channelDescs,
                                          uint32_t channelNum, ChannelHandle *channels)
{
    g_prepareEvents.push_back(PrepareEvent::CHANNEL_CREATE);
    return MockHcommChannelCreate(endpoint, engine, channelDescs, channelNum, channels);
}

int32_t MockHcommChannelGetStatusReady(const ChannelHandle *channelList, uint32_t listNum, int32_t *statusList)
{
    EXPECT_NE(channelList, nullptr);
    EXPECT_EQ(listNum, 1U);
    EXPECT_EQ(channelList[0], MOCK_CHANNEL);
    EXPECT_NE(statusList, nullptr);
    *statusList = 0UL; // READY
    return BM_OK;
}

int32_t MockHcommChannelGetStatusRecordOrder(const ChannelHandle *channelList, uint32_t listNum, int32_t *statusList)
{
    g_prepareEvents.push_back(PrepareEvent::CHANNEL_STATUS);
    return MockHcommChannelGetStatusReady(channelList, listNum, statusList);
}

int32_t MockHcommChannelGetStatusInProgressThenReady(const ChannelHandle *channelList, uint32_t listNum,
                                                     int32_t *statusList)
{
    EXPECT_NE(channelList, nullptr);
    EXPECT_EQ(listNum, 1U);
    EXPECT_EQ(channelList[0], MOCK_CHANNEL);
    EXPECT_NE(statusList, nullptr);
    g_getStatusCallCount++;
    if (g_getStatusCallCount <= 2UL) {
        *statusList = 1UL; // IN_PROGRESS
    } else {
        *statusList = 0UL; // READY
    }
    return BM_OK;
}

int32_t MockHcommChannelGetStatusApiFail(const ChannelHandle *channelList, uint32_t listNum, int32_t *statusList)
{
    EXPECT_NE(channelList, nullptr);
    EXPECT_EQ(listNum, 1U);
    EXPECT_EQ(channelList[0], MOCK_CHANNEL);
    EXPECT_NE(statusList, nullptr);
    return BM_ERROR;
}

int32_t MockHcommChannelGetStatusFailed(const ChannelHandle *channelList, uint32_t listNum, int32_t *statusList)
{
    EXPECT_NE(channelList, nullptr);
    EXPECT_EQ(listNum, 1U);
    EXPECT_EQ(channelList[0], MOCK_CHANNEL);
    EXPECT_NE(statusList, nullptr);
    *statusList = 2UL; // FAILED
    return BM_OK;
}

int32_t MockHcommChannelGetStatusTimeout(const ChannelHandle *channelList, uint32_t listNum, int32_t *statusList)
{
    EXPECT_NE(channelList, nullptr);
    EXPECT_EQ(listNum, 1U);
    EXPECT_EQ(channelList[0], MOCK_CHANNEL);
    EXPECT_NE(statusList, nullptr);
    *statusList = 3UL; // TIMEOUT
    return BM_OK;
}

int32_t MockHcommChannelGetStatusUnknown(const ChannelHandle *channelList, uint32_t listNum, int32_t *statusList)
{
    EXPECT_NE(channelList, nullptr);
    EXPECT_EQ(listNum, 1U);
    EXPECT_EQ(channelList[0], MOCK_CHANNEL);
    EXPECT_NE(statusList, nullptr);
    *statusList = 99UL; // 未知状态
    return BM_OK;
}

// 前向声明（原 mock 定义在后）
int32_t MockHcommChannelDestroy(const ChannelHandle *channels, uint32_t channelNum);
int32_t MockHcommThreadFree(const ThreadHandle *threads, uint32_t threadNum);

int32_t MockHcommChannelDestroyCounted(const ChannelHandle *channels, uint32_t channelNum)
{
    g_channelDestroyCallCount++;
    return MockHcommChannelDestroy(channels, channelNum);
}

int32_t MockHcommThreadFreeCounted(const ThreadHandle *threads, uint32_t threadNum)
{
    g_threadFreeCallCount++;
    return MockHcommThreadFree(threads, threadNum);
}

TransportPrivateData MakePrivateData(const UrmaEndpointDesc &desc)
{
    TransportPrivateData data{};
    struct Header {
        uint32_t magic;
        uint16_t version;
        uint16_t payloadLen;
    } header{0xA5FAC003U, 2U, static_cast<uint16_t>(sizeof(UrmaEndpointDesc))};
    data.key.ResizeBytes(sizeof(header) + sizeof(desc));
    std::memcpy(data.key.ByteData(), &header, sizeof(header));
    std::memcpy(data.key.ByteData() + sizeof(header), &desc, sizeof(desc));
    return data;
}

TransportMemoryKey MakeImportKey(uint64_t remoteAddr, uint64_t size, uint64_t memTag)
{
    TransportMemoryKey key{};
    key.ResizeWords(DEVICE_URMA_MAX_EXPORT_KEY_LENGTH);
    key.keys[0] = URMA_EXPORT_DESC_MAGIC;
    key.keys[1] = remoteAddr;
    UrmaExportDesc exportDesc{};
    exportDesc.headerSize = sizeof(UrmaExportDesc);
    exportDesc.memoryType = UrmaMemoryType::HOST_DRAM;
    exportDesc.addr = remoteAddr;
    exportDesc.size = size;
    exportDesc.memTag = memTag;
    exportDesc.hcommDescLen = MOCK_HCOMM_DESC_LEN;
    auto *payload = key.ByteData() + DEVICE_URMA_EXPORT_KEY_HEADER_SLOTS * sizeof(uint64_t);
    std::memcpy(payload, &exportDesc, sizeof(exportDesc));
    std::memset(payload + sizeof(exportDesc), 0, MOCK_HCOMM_DESC_LEN);
    static_assert(sizeof(UrmaExportDesc) + MOCK_HCOMM_DESC_LEN <= DEVICE_URMA_EXPORT_KEY_DATA_BYTES);
    return key;
}

TransportMemoryKey MakeImportKeyWithFlag(uint64_t remoteAddr, uint64_t size, uint64_t memTag)
{
    auto key = MakeImportKey(remoteAddr, size, memTag);
    auto *payload = key.ByteData() + DEVICE_URMA_EXPORT_KEY_HEADER_SLOTS * sizeof(uint64_t);
    UrmaExportDesc exportDesc{};
    std::memcpy(&exportDesc, payload, sizeof(exportDesc));
    exportDesc.deviceMarkerDescLen = MOCK_HCOMM_DESC_LEN;
    std::memcpy(payload, &exportDesc, sizeof(exportDesc));
    std::memset(payload + sizeof(exportDesc) + exportDesc.hcommDescLen, 0xF1, MOCK_HCOMM_DESC_LEN);
    static_assert(sizeof(UrmaExportDesc) + MOCK_HCOMM_DESC_LEN * 2 <= DEVICE_URMA_EXPORT_KEY_DATA_BYTES);
    return key;
}

int32_t MockHcommChannelDestroy(const ChannelHandle *channels, uint32_t channelNum)
{
    EXPECT_NE(channels, nullptr);
    EXPECT_EQ(channelNum, 1U);
    EXPECT_EQ(channels[0], MOCK_CHANNEL);
    return BM_OK;
}

int32_t MockHcommThreadAlloc(CommEngine engine, uint32_t threadNum, const uint32_t *notifyNumPerThread,
                             ThreadHandle *threads)
{
    EXPECT_EQ(engine, COMM_ENGINE_AICPU_TS);
    EXPECT_EQ(threadNum, 1U);
    EXPECT_NE(notifyNumPerThread, nullptr);
    EXPECT_NE(threads, nullptr);
    *threads = MOCK_THREAD;
    return BM_OK;
}

int32_t MockHcommThreadAllocFail(CommEngine, uint32_t, const uint32_t *, ThreadHandle *)
{
    return BM_ERROR;
}

int32_t MockHcommThreadFree(const ThreadHandle *threads, uint32_t threadNum)
{
    EXPECT_NE(threads, nullptr);
    EXPECT_EQ(threadNum, 1U);
    EXPECT_EQ(threads[0], MOCK_THREAD);
    return BM_OK;
}

int32_t MockHcommReadOnThread(ThreadHandle thread, ChannelHandle channel, void *dst, const void *src, uint64_t len)
{
    EXPECT_EQ(thread, MOCK_THREAD);
    EXPECT_EQ(channel, MOCK_CHANNEL);
    EXPECT_EQ(dst, reinterpret_cast<void *>(MOCK_LOCAL_ADDR));
    EXPECT_EQ(src, reinterpret_cast<const void *>(MOCK_REMOTE_ADDR));
    EXPECT_EQ(len, MOCK_SIZE);
    return BM_OK;
}

int32_t MockHcommWriteOnThread(ThreadHandle thread, ChannelHandle channel, void *dst, const void *src, uint64_t len)
{
    EXPECT_EQ(thread, MOCK_THREAD);
    EXPECT_EQ(channel, MOCK_CHANNEL);
    EXPECT_EQ(dst, reinterpret_cast<void *>(MOCK_REMOTE_ADDR));
    EXPECT_EQ(src, reinterpret_cast<const void *>(MOCK_LOCAL_ADDR));
    EXPECT_EQ(len, MOCK_SIZE);
    return BM_OK;
}

int32_t MockHcommChannelFenceOnThread(ThreadHandle thread, ChannelHandle channel)
{
    EXPECT_EQ(thread, MOCK_THREAD);
    EXPECT_EQ(channel, MOCK_CHANNEL);
    return BM_OK;
}

int32_t MockHcommEndpointCreateFail(const EndpointDesc *, EndpointHandle *)
{
    return BM_DL_FUNCTION_FAILED;
}

void MakeDirectories(const std::string &dir)
{
    if (dir.empty()) {
        return;
    }
    size_t pos = (dir.front() == '/') ? 1U : 0U;
    while ((pos = dir.find('/', pos)) != std::string::npos) {
        (void)mkdir(dir.substr(0, pos).c_str(), 0755);
        ++pos;
    }
    (void)mkdir(dir.c_str(), 0755);
}

std::string PrepareKernelJson()
{
    const std::string base = std::string(testing::TempDir()) + "device_urma_kernel_" + std::to_string(getpid());
    const std::string dir = base + "/opp/vendors/cust/op_impl/aicpu/hybm/config";
    MakeDirectories(dir);
    const std::string path = dir + "/libcann_hybm_kernel.json";
    std::ofstream json(path);
    json << "{}";
    json.close();
    (void)setenv("ASCEND_HOME_PATH", base.c_str(), 1);
    return base;
}

ock::mf::Result MockGetPeer2NetEid(UrmaTopoManager *, CommProtocol protocol,
                                   std::array<uint8_t, COMM_ADDR_EID_LEN> &eidData)
{
    (void)protocol;
    for (uint32_t i = 0; i < COMM_ADDR_EID_LEN; ++i) {
        eidData[i] = static_cast<uint8_t>(0xE0U + i);
    }
    return BM_OK;
}

void InstallPeer2NetEidMock()
{
    using Query = ock::mf::Result (*)(UrmaTopoManager *, CommProtocol, std::array<uint8_t, COMM_ADDR_EID_LEN> &);
    MOCKER(reinterpret_cast<Query>(&UrmaTopoManager::GetPeer2NetEid)).stubs().will(invoke(MockGetPeer2NetEid));
}

ock::mf::Result MockGetDeviceUBoEIpAddr(uint32_t phyDeviceId, uint32_t rankId, CommAddrType &addrType,
                                        std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> &addrData)
{
    EXPECT_EQ(phyDeviceId, 2U);
    EXPECT_EQ(rankId, 0U);
    addrType = COMM_ADDR_TYPE_IP_V4;
    addrData.fill(0);
    addrData[0] = 10U;
    addrData[1U] = 10U;
    addrData[2U] = 21U;
    addrData[3U] = 2U;
    return BM_OK;
}

// OpenDevice 全流程需要 UrmaTopoManager::Initialize 解析 rootinfo 与 950 topo 文件。
// 无真实 Ascend driver 的环境通过 mock ReadFileToString 提供最小合法 JSON，保证 UT 不依赖真机。
const std::string FAKE_ROOT_INFO_JSON = R"({
    "topo_file_path": "/usr/local/Ascend/driver/topo/950/atlas_950_1.json",
    "version": "2.0",
    "rank_count": 1,
    "rank_list": [
        {
            "device_id": 2,
            "local_id": 34,
            "level_list": [
                {
                    "net_layer": 1,
                    "net_instance_id": "superpod_5",
                    "net_type": "CLOS",
                    "net_attr": "",
                    "rank_addr_list": [
                        {
                            "addr_type": "EID",
                            "addr": "00000000003f020000100000df12eb01",
                            "ports": ["0/0", "0/1", "0/2", "0/3", "0/4", "0/5"],
                            "plane_id": "plane_pg_0"
                        }
                    ]
                }
            ]
        }
    ]
})";

const std::string FAKE_TOPO_JSON = R"({
    "version": "1.0",
    "hardwareType": "atlas_950",
    "peer_count": 1,
    "edge_count": 1,
    "peer_list": [{"local_id": 34}],
    "edge_list": [
        {
            "net_layer": 1,
            "link_type": "PEER2NET",
            "topo_type": "CLOS",
            "topo_instance_id": 0,
            "topo_attr": "",
            "local_a": 34,
            "local_a_ports": ["0/0", "0/1", "0/2", "0/3", "0/4", "0/5"],
            "local_b": 36,
            "local_b_ports": ["0/0"],
            "protocols": ["UB_CTP", "UB_MEM"],
            "position": "DEVICE"
        }
    ]
})";

constexpr const char *NORMAL_TOPO_PATH = "/usr/local/Ascend/driver/topo/950/atlas_950_1.json";
constexpr const char *FM16_TOPO_PATH = "/usr/local/Ascend/driver/topo/950/atlas_850_2.json";

ock::mf::Result MockReadFileToString(const std::string &path, std::string &buf)
{
    if (path == "/etc/hccl_rootinfo.json") {
        buf = FAKE_ROOT_INFO_JSON;
        if (g_useFm16Topology) {
            const auto topoPathPos = buf.find(NORMAL_TOPO_PATH);
            if (topoPathPos == std::string::npos) {
                return BM_ERROR;
            }
            buf.replace(topoPathPos, std::strlen(NORMAL_TOPO_PATH), FM16_TOPO_PATH);
        }
        return BM_OK;
    }
    if (path == NORMAL_TOPO_PATH || path == FM16_TOPO_PATH) {
        buf = FAKE_TOPO_JSON;
        return BM_OK;
    }
    return BM_ERROR;
}

int32_t MockRtGetLogicDevIdByUserDevId(const int32_t userDevId, int32_t *const logicDevId)
{
    EXPECT_EQ(userDevId, 0);
    EXPECT_NE(logicDevId, nullptr);
    *logicDevId = 1;
    return BM_OK;
}

int32_t MockAclrtGetDevice(int32_t *deviceId)
{
    EXPECT_NE(deviceId, nullptr);
    *deviceId = 0;
    return BM_OK;
}

int32_t MockAclrtGetPhyDevIdByLogicDevId(const int32_t logicDevId, int32_t *const phyDevId)
{
    EXPECT_EQ(logicDevId, 0);
    EXPECT_NE(phyDevId, nullptr);
    *phyDevId = 2UL;
    return BM_OK;
}

int32_t MockRtGetDeviceInfo(uint32_t deviceId, int32_t moduleType, int32_t infoType, int64_t *val)
{
    EXPECT_EQ(deviceId, 0U);
    EXPECT_EQ(moduleType, 0);
    EXPECT_NE(val, nullptr);
    if (infoType == INFO_TYPE_SDID) {
        *val = 3ULL;
    } else if (infoType == INFO_TYPE_SERVER_ID) {
        *val = 4ULL;
    } else if (infoType == INFO_TYPE_SUPER_POD_ID) {
        *val = 5ULL;
    } else if (infoType == INFO_TYPE_MAINBOARD_ID) {
        *val = MAIN_BOARD_ID_POD;
    } else if (infoType == INFO_TYPE_CHASSI_ID) {
        *val = 0ULL;
    } else if (infoType == INFO_TYPE_SPOD_TYPE) {
        *val = 0ULL;
    } else {
        return BM_INVALID_PARAM;
    }
    return BM_OK;
}

int32_t MockAclrtCreateNotify(void **notify, uint64_t flag)
{
    EXPECT_NE(notify, nullptr);
    EXPECT_EQ(flag, 1U);
    *notify = MOCK_NOTIFY;
    return BM_OK;
}

int32_t MockAclrtGetNotifyId(void *notify, uint32_t *notifyId)
{
    EXPECT_EQ(notify, MOCK_NOTIFY);
    EXPECT_NE(notifyId, nullptr);
    *notifyId = MOCK_NOTIFY_ID;
    return BM_OK;
}

int32_t MockAclrtDestroyNotify(void *notify)
{
    EXPECT_EQ(notify, MOCK_NOTIFY);
    return BM_OK;
}

int32_t MockAclrtDestroyNotifyCounted(void *notify)
{
    EXPECT_EQ(notify, MOCK_NOTIFY);
    g_notifyDestroyCallCount++;
    return BM_OK;
}

int32_t MockRtGetDevResAddress(rtDevResInfo *resInfo, rtDevResAddrInfo *addrInfo)
{
    EXPECT_NE(resInfo, nullptr);
    EXPECT_NE(addrInfo, nullptr);
    EXPECT_EQ(resInfo->dieId, 0U);
    EXPECT_EQ(resInfo->procType, RT_PROCESS_HCCP);
    EXPECT_EQ(resInfo->resType, RT_RES_TYPE_STARS_NOTIFY_RECORD);
    EXPECT_EQ(resInfo->resId, MOCK_NOTIFY_ID);
    EXPECT_EQ(resInfo->flag, 0U);
    EXPECT_NE(addrInfo->resAddress, nullptr);
    EXPECT_NE(addrInfo->len, nullptr);
    *addrInfo->resAddress = MOCK_NOTIFY_ADDR;
    *addrInfo->len = MOCK_NOTIFY_LEN;
    return BM_OK;
}

int32_t MockAclrtMallocOk(void **ptr, size_t count, uint32_t)
{
    EXPECT_NE(ptr, nullptr);
    EXPECT_GT(count, 0U);
    *ptr = std::malloc(count);
    return (*ptr == nullptr) ? BM_ERROR : BM_OK;
}

int32_t MockAclrtMallocCounting(void **ptr, size_t count, uint32_t policy)
{
    ++g_aclrtMallocCallCount;
    return MockAclrtMallocOk(ptr, count, policy);
}

int32_t MockAclrtMallocHostOk(void **ptr, size_t count)
{
    return MockAclrtMallocOk(ptr, count, 0U);
}

int32_t MockAclrtMallocHostRecordingSize(void **ptr, size_t count)
{
    g_lastHostAllocationSize = count;
    return MockAclrtMallocHostOk(ptr, count);
}

int32_t MockAclrtFreeOk(void *ptr)
{
    std::free(ptr);
    return BM_OK;
}

int32_t MockAclrtFreeAtCall(void *ptr)
{
    const uint32_t callIndex = ++g_aclrtFreeCallCount;
    if (callIndex == g_aclrtFreeFailAt) {
        return BM_ERROR;
    }
    std::free(ptr);
    return BM_OK;
}

int32_t MockAclrtMemcpyOk(void *dst, size_t destMax, const void *src, size_t count, uint32_t)
{
    EXPECT_NE(dst, nullptr);
    EXPECT_NE(src, nullptr);
    EXPECT_LE(count, destMax);
    std::memcpy(dst, src, count);
    return BM_OK;
}

int32_t MockAclrtMemcpyCounting(void *dst, size_t destMax, const void *src, size_t count, uint32_t kind)
{
    ++g_aclrtMemcpyCallCount;
    return MockAclrtMemcpyOk(dst, destMax, src, count, kind);
}

int32_t MockAclrtMemcpyFail(void *, size_t, const void *, size_t, uint32_t)
{
    return BM_ERROR;
}

int32_t MockAclrtMemcpyAsyncOk(void *dst, size_t destMax, const void *src, size_t count, uint32_t kind, void *stream)
{
    EXPECT_EQ(stream, MOCK_STREAM);
    return MockAclrtMemcpyOk(dst, destMax, src, count, kind);
}

int32_t MockAclrtBinaryLoadFromFile(const char *binPath, aclrtBinaryLoadOptions *options, aclrtBinHandle *binHandle)
{
    EXPECT_NE(binPath, nullptr);
    EXPECT_NE(options, nullptr);
    EXPECT_NE(binHandle, nullptr);
    EXPECT_EQ(options->numOpt, 1U);
    *binHandle = MOCK_BIN_HANDLE;
    return BM_OK;
}

int32_t MockAclrtBinaryLoadFromFileFail(const char *binPath, aclrtBinaryLoadOptions *options, aclrtBinHandle *binHandle)
{
    EXPECT_NE(binPath, nullptr);
    EXPECT_NE(options, nullptr);
    EXPECT_NE(binHandle, nullptr);
    return BM_ERROR;
}

int32_t MockAclrtBinaryGetFunction(aclrtBinHandle binHandle, const char *kernelName, aclrtFuncHandle *funcHandle)
{
    EXPECT_EQ(binHandle, MOCK_BIN_HANDLE);
    EXPECT_NE(kernelName, nullptr);
    EXPECT_NE(funcHandle, nullptr);
    const std::string name(kernelName);
    EXPECT_EQ(name, "HybmBatchTransfer");
    *funcHandle = MOCK_WRITE_FUNC;
    return BM_OK;
}

int32_t MockAclrtBinaryGetFunctionFail(aclrtBinHandle, const char *, aclrtFuncHandle *)
{
    return BM_ERROR;
}

int32_t MockAclrtBinaryGetFunctionNull(aclrtBinHandle, const char *, aclrtFuncHandle *funcHandle)
{
    EXPECT_NE(funcHandle, nullptr);
    *funcHandle = nullptr;
    return BM_OK;
}

int32_t MockAclrtMallocFail(void **ptr, size_t count, uint32_t)
{
    EXPECT_NE(ptr, nullptr);
    EXPECT_GT(count, 0U);
    *ptr = nullptr;
    return BM_ERROR;
}

int32_t MockAclrtKernelArgsInit(aclrtFuncHandle funcHandle, aclrtArgsHandle *argsHandle)
{
    EXPECT_TRUE(funcHandle == MOCK_READ_FUNC || funcHandle == MOCK_WRITE_FUNC);
    EXPECT_NE(argsHandle, nullptr);
    *argsHandle = MOCK_ARGS_HANDLE;
    return BM_OK;
}

int32_t MockAclrtKernelArgsAppend(aclrtArgsHandle argsHandle, void *param, size_t paramSize,
                                  aclrtParamHandle *paramHandle)
{
    EXPECT_EQ(argsHandle, MOCK_ARGS_HANDLE);
    EXPECT_NE(param, nullptr);
    EXPECT_EQ(paramSize, sizeof(TestHybmBatchTransferParam));
    EXPECT_NE(paramHandle, nullptr);
    const auto *args = static_cast<const TestHybmBatchTransferParam *>(param);
    g_lastKernelArgs = *args;
    EXPECT_NE(args->threadList, nullptr);
    EXPECT_NE(args->channelList, nullptr);
    EXPECT_EQ(args->threadList[0], MOCK_THREAD);
    EXPECT_EQ(args->channelList[0], MOCK_CHANNEL);
    EXPECT_NE(args->rankIdList, nullptr);
    EXPECT_NE(args->transferDescs, nullptr);
    *paramHandle = MOCK_PARAM_HANDLE;
    return BM_OK;
}

int32_t MockAclrtKernelArgsFinalize(aclrtArgsHandle argsHandle)
{
    EXPECT_EQ(argsHandle, MOCK_ARGS_HANDLE);
    return BM_OK;
}

int32_t MockAclrtLaunchKernelWithConfig(aclrtFuncHandle funcHandle, uint32_t blockDim, void *stream,
                                        aclrtLaunchKernelCfg *cfg, aclrtArgsHandle argsHandle, void *reserved)
{
    EXPECT_TRUE(funcHandle == MOCK_READ_FUNC || funcHandle == MOCK_WRITE_FUNC);
    EXPECT_EQ(blockDim, 1U);
    EXPECT_EQ(stream, MOCK_STREAM);
    EXPECT_NE(cfg, nullptr);
    EXPECT_EQ(cfg->numAttrs, 1U);
    EXPECT_EQ(argsHandle, MOCK_ARGS_HANDLE);
    EXPECT_EQ(reserved, nullptr);
    std::lock_guard<std::mutex> guard(g_kernelLaunchMutex);
    g_kernelLaunchCallCount++;
    return BM_OK;
}

int32_t MockAclrtWaitAndResetNotify(void *notify, void *stream, uint32_t timeout)
{
    EXPECT_TRUE(notify == MOCK_NOTIFY || notify == MOCK_SECOND_NOTIFY);
    EXPECT_EQ(stream, MOCK_STREAM);
    EXPECT_EQ(timeout, 60U);
    return BM_OK;
}

int32_t MockAclrtWaitAndResetNotifyCounting(void *notify, void *stream, uint32_t timeout)
{
    ++g_waitAndResetCallCount;
    return MockAclrtWaitAndResetNotify(notify, stream, timeout);
}

int32_t MockAclrtSynchronizeStream(void *stream)
{
    EXPECT_EQ(stream, MOCK_STREAM);
    return BM_OK;
}

int32_t MockAclrtSynchronizeStreamAtCall(void *stream)
{
    const uint32_t callIndex = ++g_streamSyncCallCount;
    if (callIndex == g_streamSyncFailAt) {
        return BM_ERROR;
    }
    return MockAclrtSynchronizeStream(stream);
}

static int32_t g_syncCallCount = 0;
int32_t MockAclrtSynchronizeStreamFirstOkThenFail(void *stream)
{
    if (g_syncCallCount++ == 0) {
        return MockAclrtSynchronizeStream(stream);
    }
    return BM_ERROR;
}

void InstallLaunchBufferMocks()
{
    AscendRtApi().pAclrtMallocHost_ = MockAclrtMallocHostOk;
    AscendRtApi().pAclrtFreeHost_ = MockAclrtFreeOk;
    AscendRtApi().pAclrtMemcpyAsync_ = MockAclrtMemcpyAsyncOk;
    AscendRtApi().pAclrtSynchronizeStream_ = MockAclrtSynchronizeStream;
}

void InstallOpenDeviceMocks()
{
    InstallLaunchBufferMocks();
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreateOpenDevice;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommMemReg = MockHcommMemRegOpenDevice;
    DlHcommApi::gHcommMemUnreg = MockHcommMemUnregOpenDevice;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusReady;
    AscendRtApi().pAclrtGetDevice_ = MockAclrtGetDevice;
    AscendRtApi().pRtGetLogicDevIdByUserDevId_ = MockRtGetLogicDevIdByUserDevId;
    AscendRtApi().pAclrtGetPhyDevIdByLogicDevId_ = MockAclrtGetPhyDevIdByLogicDevId;
    AscendRtApi().pRtGetDeviceInfo_ = MockRtGetDeviceInfo;
    AscendRtApi().pAclrtCreateNotify_ = MockAclrtCreateNotify;
    AscendRtApi().pAclrtGetNotifyId_ = MockAclrtGetNotifyId;
    AscendRtApi().pAclrtDestroyNotify_ = MockAclrtDestroyNotify;
    AscendRtApi().pRtGetDevResAddress_ = MockRtGetDevResAddress;
    AscendRtApi().pAclrtMalloc_ = MockAclrtMallocOk;
    AscendRtApi().pAclrtFree_ = MockAclrtFreeOk;
    AscendRtApi().pAclrtMemcpy_ = MockAclrtMemcpyOk;
    AscendRtApi().pAclrtBinaryLoadFromFile_ = MockAclrtBinaryLoadFromFile;
    AscendRtApi().pAclrtBinaryGetFunction_ = MockAclrtBinaryGetFunction;
    MOCKER(&ock::mf::transport::device::ReadFileToString).stubs().will(invoke(MockReadFileToString));
}

void InstallKernelLaunchMocks()
{
    AscendRtApi().pAclrtKernelArgsInit_ = MockAclrtKernelArgsInit;
    AscendRtApi().pAclrtKernelArgsAppend_ = MockAclrtKernelArgsAppend;
    AscendRtApi().pAclrtKernelArgsFinalize_ = MockAclrtKernelArgsFinalize;
    AscendRtApi().pAclrtLaunchKernelWithConfig_ = MockAclrtLaunchKernelWithConfig;
    AscendRtApi().pAclrtWaitAndResetNotify_ = MockAclrtWaitAndResetNotify;
    AscendRtApi().pAclrtSynchronizeStream_ = MockAclrtSynchronizeStream;
}

void ResetTlsContextForTest()
{
    auto &ctx = DeviceUrmaTransportManager::GetTlsContext();
    // These mocks complete copies inline and use malloc for both buffers. Guards may already have restored ACL APIs.
    std::free(ctx.launchBuffers.base);
    std::free(ctx.launchBuffers.hostBuffer.release());
    ctx.launchBuffers.hostBuffer.get_deleter().pendingStream = nullptr;
    ctx = DeviceUrmaTransportManager::CompletionContext{};
}

struct TlsContextGuard {
    TlsContextGuard()
    {
        ResetTlsContextForTest();
    }

    ~TlsContextGuard()
    {
        ResetTlsContextForTest();
    }
};

// Helper: bundles guards for tests that do OpenDevice+Prepare+kernel launch
struct DeviceTestFixture {
    TlsContextGuard tlsContextGuard;
    EnvVarGuard envGuard;
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    RtDevResFnGuard rtGuard;
    MockcppScope mockcpp;

    DeviceTestFixture() : envGuard("ASCEND_HOME_PATH") {}

    void InstallAll()
    {
        PrepareKernelJson();
        InstallOpenDeviceMocks();
        InstallKernelLaunchMocks();
        DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
        DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
        DlHcommApi::gHcommMemImport = MockHcommMemImport;
        DlHcommApi::gHcommMemUnimport = MockHcommMemUnimport;
        DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
        DlHcommApi::gHcommThreadFree = MockHcommThreadFree;
        MOCKER_CPP(&ock::mf::AscendApiImpl::GetSocName, ock::mf::AscendSocType(*)(ock::mf::AscendApiImpl *))
            .stubs()
            .will(returnValue(ock::mf::AscendSocType::ASCEND_950));
        InstallPeer2NetEidMock();
        MOCKER(&ock::mf::HybmStreamManager::GetThreadAclStream).stubs().will(returnValue(MOCK_STREAM));
    }

    void OpenAndPreparePeers(DeviceUrmaTransportManager &manager, const std::vector<uint32_t> &rankIds) const
    {
        TransportOptions opts;
        opts.rankId = 0U;
        opts.rankCount = static_cast<uint32_t>(rankIds.size()) + 1U;
        opts.protocol = HYBM_DOP_TYPE_DEVICE_URMA;
        ASSERT_EQ(manager.OpenDevice(opts), BM_OK);
        HybmTransPrepareOptions prep;
        for (uint32_t rankId : rankIds) {
            TransportRankPrepareInfo info;
            auto pd = MakeEndpointDesc();
            pd.protocol = UrmaProtocol::UBC_CTP;
            pd.type = COMM_ADDR_TYPE_IP_V6;
            info.privateData = MakePrivateData(pd);
            info.memKeys = {MakeImportKeyWithFlag(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG)};
            prep.options.emplace(rankId, std::move(info));
        }
        ASSERT_EQ(manager.Prepare(prep), BM_OK);
    }

    void InstallDeviceCopyMocks()
    {
        InstallAll();
        g_deviceCopyArgs.clear();
        AscendRtApi().pAclrtBinaryGetFunction_ = [](aclrtBinHandle handle, const char *name,
                                                    aclrtFuncHandle *function) {
            EXPECT_EQ(handle, MOCK_BIN_HANDLE);
            EXPECT_TRUE(std::strcmp(name, "HybmBatchTransfer") == 0 || std::strcmp(name, "HybmUrmaDeviceCopy") == 0);
            *function = MOCK_WRITE_FUNC;
            return BM_OK;
        };
        AscendRtApi().pAclrtKernelArgsAppend_ = [](aclrtArgsHandle handle, void *param, size_t size,
                                                   aclrtParamHandle *paramHandle) {
            EXPECT_EQ(handle, MOCK_ARGS_HANDLE);
            EXPECT_EQ(size, sizeof(HybmUrmaDeviceCopyArgs));
            g_deviceCopyArgs.push_back(*static_cast<const HybmUrmaDeviceCopyArgs *>(param));
            *paramHandle = MOCK_PARAM_HANDLE;
            return BM_OK;
        };
    }

    void OpenAndPreparePeer(DeviceUrmaTransportManager &manager) const
    {
        OpenAndPreparePeers(manager, {1U});
    }

    void AddLocalReg(DeviceUrmaTransportManager &manager, uint64_t addr, uint64_t size, uint32_t flags,
                     uint64_t dva) const
    {
        DeviceUrmaTransportManager::LocalRegistration reg;
        reg.mr.addr = addr;
        reg.mr.size = size;
        reg.mr.flags = flags;
        reg.handle.push_back(MOCK_MEM_HANDLE);
        reg.memTag = addr;
        reg.refCount = 1U;
        reg.deviceVa = dva;
        manager.localRegistrations_.emplace(addr, reg);
    }

    void CleanupAndClose(DeviceUrmaTransportManager &manager) const
    {
        manager.localRegistrations_.clear();
        EXPECT_EQ(manager.CloseDevice(), BM_OK);
    }
};

void ExpectPrepareWithQos(const char *envValue, uint32_t expectedQos)
{
    g_lastHcommChannelQos = QOS_NOT_SET;
    EnvVarGuard envGuard("MF_DEVICE_UB_QOS");
    if (envValue == nullptr) {
        (void)unsetenv("MF_DEVICE_UB_QOS");
    } else {
        (void)setenv("MF_DEVICE_UB_QOS", envValue, 1);
    }

    DeviceTestFixture fixture;
    fixture.InstallAll();
    DeviceUrmaTransportManager manager;
    fixture.OpenAndPreparePeer(manager);
    EXPECT_EQ(g_lastHcommChannelQos, expectedQos);
}

void ExpectNotifyReusable(DeviceUrmaTransportManager &manager, DeviceUrmaTransportManager::NotifyResource *expected)
{
    DeviceUrmaTransportManager::NotifyResource *resource = nullptr;
    ASSERT_EQ(manager.AcquireNotifyResource(resource), BM_OK);
    EXPECT_EQ(resource, expected);
    manager.ReleaseNotifyResource(*resource);
}

void InstallSecondNotifyResourceMocks()
{
    AscendRtApi().pAclrtCreateNotify_ = [](void **notify, uint64_t flag) {
        EXPECT_NE(notify, nullptr);
        EXPECT_EQ(flag, 1U);
        *notify = MOCK_SECOND_NOTIFY;
        return BM_OK;
    };
    AscendRtApi().pAclrtGetNotifyId_ = [](void *notify, uint32_t *notifyId) {
        EXPECT_EQ(notify, MOCK_SECOND_NOTIFY);
        EXPECT_NE(notifyId, nullptr);
        *notifyId = MOCK_SECOND_NOTIFY_ID;
        return BM_OK;
    };
    AscendRtApi().pAclrtDestroyNotify_ = [](void *notify) {
        EXPECT_TRUE(notify == MOCK_NOTIFY || notify == MOCK_SECOND_NOTIFY);
        return BM_OK;
    };
    AscendRtApi().pRtGetDevResAddress_ = [](rtDevResInfo *resInfo, rtDevResAddrInfo *addrInfo) {
        EXPECT_NE(resInfo, nullptr);
        EXPECT_EQ(resInfo->resId, MOCK_SECOND_NOTIFY_ID);
        EXPECT_NE(addrInfo, nullptr);
        *addrInfo->resAddress = MOCK_SECOND_NOTIFY_ADDR;
        *addrInfo->len = MOCK_NOTIFY_LEN;
        return BM_OK;
    };
}

void InstallDistinctSecondNotifyMocks()
{
    InstallSecondNotifyResourceMocks();
    AscendRtApi().pAclrtWaitAndResetNotify_ = [](void *notify, void *stream, uint32_t timeout) {
        EXPECT_TRUE(notify == MOCK_NOTIFY || notify == MOCK_SECOND_NOTIFY);
        EXPECT_EQ(stream, MOCK_STREAM);
        EXPECT_EQ(timeout, 60U);
        g_waitedNotifies.push_back(notify);
        return BM_OK;
    };
    g_waitedNotifies.clear();
    g_streamSyncCallCount = 0U;
    g_streamSyncFailAt = UINT32_MAX;
    AscendRtApi().pAclrtSynchronizeStream_ = MockAclrtSynchronizeStreamAtCall;
}

bool RunConcurrentRegisterAndQuery(DeviceUrmaTransportManager &manager, const TransportMemoryRegion &mr)
{
    constexpr uint32_t READER_COUNT = 4U;
    constexpr uint32_t ITERATION_COUNT = 200U;
    std::atomic<bool> start{false};
    std::atomic<bool> failed{false};
    std::vector<std::thread> threads;
    threads.reserve(READER_COUNT + 1U);
    threads.emplace_back([&]() {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (uint32_t i = 0U; i < ITERATION_COUNT; ++i) {
            if (manager.RegisterMemoryRegion(mr) != BM_OK || manager.UnregisterMemoryRegion(mr.addr) != BM_OK) {
                failed.store(true, std::memory_order_release);
                return;
            }
        }
    });
    for (uint32_t reader = 0U; reader < READER_COUNT; ++reader) {
        threads.emplace_back([&]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (uint32_t i = 0U; i < ITERATION_COUNT; ++i) {
                if (!manager.QueryHasRegistered(mr.addr, mr.size)) {
                    failed.store(true, std::memory_order_release);
                    return;
                }
            }
        });
    }

    start.store(true, std::memory_order_release);
    for (auto &thread : threads) {
        thread.join();
    }
    return !failed.load(std::memory_order_acquire);
}

// ── DTS2026100704144: 对端退出后的「快速失败 + 中止本线程 stream」测试辅助 ──
uint32_t g_streamAbortCallCount = 0U;
std::vector<void *> g_abortedStreams;
void *const MOCK_REGISTERED_STREAM = reinterpret_cast<void *>(0xA520UL);

int FakeCreateStreamWithConfig(void **stream, int32_t priority, uint32_t flags)
{
    (void)priority;
    (void)flags;
    if (stream == nullptr) {
        return -1;
    }
    *stream = MOCK_REGISTERED_STREAM;
    return 0;
}

int FakeStreamAbort(void *stream)
{
    ++g_streamAbortCallCount;
    g_abortedStreams.push_back(stream);
    return 0;
}

void InstallFakeStreamApis()
{
    AscendRtApi().pAclrtCreateStreamWithConfig_ = FakeCreateStreamWithConfig;
    AscendRtApi().pAclrtStreamAbort_ = FakeStreamAbort;
    g_streamAbortCallCount = 0U;
    g_abortedStreams.clear();
}

// 用例结束清理：摘除本用例登记的注册表项，避免同进程内后续用例的故障处理再 abort 到它
void CleanupRegisteredStream()
{
    HybmStreamManager::UnregisterThreadAclStream(Func::GetCurTid(), MOCK_REGISTERED_STREAM);
}

void InstallSingleRankHcommMocks()
{
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusReady;
    DlHcommApi::gHcommMemImport = MockHcommMemImport;
    DlHcommApi::gHcommMemUnimport = MockHcommMemUnimport;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;
}

void PrepareSinglePeerManually(DeviceUrmaTransportManager &manager)
{
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());
}

HybmTransPrepareOptions MakeSingleRankPrepareOptions(uint32_t rankId)
{
    HybmTransPrepareOptions options{};
    TransportRankPrepareInfo info{};
    info.privateData = MakePrivateData(MakeEndpointDesc());
    info.memKeys = {MakeImportKey(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG)};
    options.options.emplace(rankId, std::move(info));
    return options;
}

} // namespace

TEST(DeviceUrmaTransportManagerTest, GetPrivateDataEncodesLocalEndpointDesc)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;

    DeviceUrmaTransportManager manager;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    EXPECT_FALSE(manager.localEndpoint_.empty());
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());
    manager.opened_ = true;

    const auto data = manager.GetPrivateData();
    const auto *raw = data.key.ByteData();
    uint32_t magic = 0;
    uint16_t version = 0;
    uint16_t payloadLen = 0;
    std::memcpy(&magic, raw, sizeof(magic));
    std::memcpy(&version, raw + sizeof(magic), sizeof(version));
    std::memcpy(&payloadLen, raw + sizeof(magic) + sizeof(version), sizeof(payloadLen));
    EXPECT_EQ(magic, 0xA5FAC003U);
    EXPECT_EQ(version, 2U);
    EXPECT_EQ(payloadLen, sizeof(UrmaEndpointDesc));
    manager.opened_ = false;
}

TEST(DeviceUrmaTransportManagerTest, PrepareCreatesThreadChannelAndImportsMemKeys)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusReady;
    DlHcommApi::gHcommMemImport = MockHcommMemImport;
    DlHcommApi::gHcommMemUnimport = MockHcommMemUnimport;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_.empty(), true);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    const auto peerDesc = MakeEndpointDesc();
    auto privateData = MakePrivateData(peerDesc);
    auto key = MakeImportKey(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG);
    HybmTransPrepareOptions options{};
    TransportRankPrepareInfo info{};
    info.nic = "tcp://127.0.0.1:8000";
    info.privateData = privateData;
    info.memKeys = {key};
    options.options.emplace(1, std::move(info));

    EXPECT_EQ(manager.Prepare(options), BM_OK);
    EXPECT_EQ(g_lastHcommChannelQos, 0U);
    auto &state = manager.remoteRanks_[1];
    EXPECT_EQ(state.thread, MOCK_THREAD);
    EXPECT_EQ(state.channel, MOCK_CHANNEL);
    ASSERT_EQ(state.imports.size(), 1U);
    EXPECT_EQ(state.imports.front().memTag, MOCK_MEM_TAG);
    EXPECT_EQ(state.imports.front().addr, MOCK_REMOTE_ADDR);
}

TEST(DeviceUrmaTransportManagerTest, PrepareCreatesAllChannelsAndConnectRankWaitsAfterwards)
{
    constexpr uint32_t PEER_COUNT = 3U;
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreateRecordOrder;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusRecordOrder;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0U;
    manager.rankCount_ = PEER_COUNT + 1U;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    HybmTransPrepareOptions options{};
    for (uint32_t peerRank = 1U; peerRank <= PEER_COUNT; ++peerRank) {
        TransportRankPrepareInfo info{};
        info.privateData = MakePrivateData(MakeEndpointDesc());
        options.options.emplace(peerRank, std::move(info));
    }

    g_prepareEvents.clear();
    ASSERT_EQ(manager.Prepare(options), BM_OK);
    ASSERT_EQ(g_prepareEvents.size(), PEER_COUNT);
    EXPECT_TRUE(std::all_of(g_prepareEvents.begin(), g_prepareEvents.end(),
                            [](PrepareEvent event) { return event == PrepareEvent::CHANNEL_CREATE; }));
    g_prepareEvents.clear();
    ASSERT_EQ(manager.ConnectRank(1U), BM_OK);
    ASSERT_EQ(g_prepareEvents.size(), PEER_COUNT);
    for (size_t i = 0U; i < PEER_COUNT; ++i) {
        EXPECT_EQ(g_prepareEvents[i], PrepareEvent::CHANNEL_STATUS);
    }
    EXPECT_EQ(manager.RemoveRanks({1U, 2U, 3U}), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, ConnectRankWaitFailureKeepsPreparedChannels)
{
    constexpr uint32_t PEER_COUNT = 3U;
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusFailed;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroyCounted;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFreeCounted;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0U;
    manager.rankCount_ = PEER_COUNT + 1U;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    HybmTransPrepareOptions options{};
    for (uint32_t peerRank = 1U; peerRank <= PEER_COUNT; ++peerRank) {
        TransportRankPrepareInfo info{};
        info.privateData = MakePrivateData(MakeEndpointDesc());
        options.options.emplace(peerRank, std::move(info));
    }

    g_channelDestroyCallCount = 0;
    g_threadFreeCallCount = 0;
    ASSERT_EQ(manager.Prepare(options), BM_OK);
    EXPECT_EQ(g_channelDestroyCallCount, 0);
    EXPECT_EQ(g_threadFreeCallCount, 0);
    EXPECT_EQ(manager.ConnectRank(1U), BM_NOT_CONNECTED);
    EXPECT_EQ(g_channelDestroyCallCount, 0);
    EXPECT_EQ(g_threadFreeCallCount, 0);
    EXPECT_EQ(manager.remoteRanks_.size(), PEER_COUNT);
    EXPECT_EQ(manager.RemoveRanks({1U, 2U, 3U}), BM_OK);
    EXPECT_EQ(g_channelDestroyCallCount, PEER_COUNT);
    EXPECT_EQ(g_threadFreeCallCount, PEER_COUNT);
}

TEST(DeviceUrmaTransportManagerTest, PrepareUsesConfiguredUbQos)
{
    ExpectPrepareWithQos(nullptr, 0U);
    ExpectPrepareWithQos("0", 0U);
    ExpectPrepareWithQos("7", 7U);
    ExpectPrepareWithQos("8", 0U);
    ExpectPrepareWithQos("-1", 0U);
    ExpectPrepareWithQos("not-a-number", 0U);
    ExpectPrepareWithQos("", 0U);
}

TEST(DeviceUrmaTransportManagerTest, OpenDeviceInitializesResourcesAndCloseCleansUp)
{
    EnvVarGuard envGuard("ASCEND_HOME_PATH");
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    RtDevResFnGuard rtGuard;
    MockcppScope mockcpp;
    PrepareKernelJson();
    InstallOpenDeviceMocks();
    MOCKER_CPP(&ock::mf::AscendApiImpl::GetSocName, ock::mf::AscendSocType(*)(ock::mf::AscendApiImpl *))
        .stubs()
        .will(returnValue(ock::mf::AscendSocType::ASCEND_950));
    InstallPeer2NetEidMock();

    DeviceUrmaTransportManager manager;
    TransportOptions options{};
    options.rankId = 0;
    options.rankCount = 2;
    options.protocol = HYBM_DOP_TYPE_DEVICE_URMA;

    EXPECT_EQ(manager.OpenDevice(options), BM_OK);
    EXPECT_TRUE(manager.opened_);
    EXPECT_EQ(manager.rankId_, 0U);
    EXPECT_EQ(manager.rankCount_, 2U);
    EXPECT_EQ(manager.phyDeviceId_, 2U);
    EXPECT_EQ(manager.sdid_, 3U);
    EXPECT_EQ(manager.serverId_, 4U);
    EXPECT_EQ(manager.superPodId_, 5U);
    ASSERT_NE(manager.localEndpoint_.empty(), true);
    EXPECT_NE(manager.localEndpoint_[0], nullptr);
    ASSERT_NE(manager.deviceMarkerPtr_, nullptr);
    EXPECT_EQ(manager.deviceMarkerSize_, sizeof(int64_t));
    EXPECT_EQ(*static_cast<const int64_t *>(manager.deviceMarkerPtr_), 1);
    EXPECT_EQ(manager.deviceMarkerHcommHandle_[0], MOCK_FLAG_HANDLE);
    EXPECT_TRUE(manager.deviceKernelLoaded_);

    EXPECT_EQ(manager.OpenDevice(options), BM_OK);
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
    EXPECT_FALSE(manager.opened_);
    EXPECT_TRUE(manager.localEndpoint_.empty());
    EXPECT_EQ(manager.deviceMarkerPtr_, nullptr);
    EXPECT_TRUE(manager.deviceMarkerHcommHandle_.empty());
}

TEST(DeviceUrmaTransportManagerTest, OpenDevice350LSelectsCtpProtocol)
{
    struct TopologyGuard {
        ~TopologyGuard()
        {
            ock::mf::transport::UrmaTopoManager::GetInstance().Uninitialize();
        }
    } topologyGuard;
    ock::mf::transport::UrmaTopoManager::GetInstance().Uninitialize();
    DeviceTestFixture fixture;
    fixture.InstallAll();
    AscendRtApi().pRtGetDeviceInfo_ = [](uint32_t deviceId, int32_t moduleType, int32_t infoType, int64_t *value) {
        auto ret = MockRtGetDeviceInfo(deviceId, moduleType, infoType, value);
        if (ret == BM_OK && infoType == INFO_TYPE_MAINBOARD_ID) {
            *value = MAIN_BOARD_ID_SERVER_350L;
        }
        return ret;
    };
    DeviceUrmaTransportManager manager;
    TransportOptions options{};
    options.rankId = 0U;
    options.rankCount = 2U;
    options.protocol = HYBM_DOP_TYPE_DEVICE_URMA;

    ASSERT_EQ(manager.OpenDevice(options), BM_OK);
    EXPECT_EQ(manager.mainboardId_, MAIN_BOARD_ID_SERVER_350L);
    EXPECT_EQ(manager.protocol_, UrmaProtocol::UBC_CTP);
    ASSERT_FALSE(manager.localEndpointDesc_.empty());
    EXPECT_EQ(manager.localEndpointDesc_[0].protocol, UrmaProtocol::UBC_CTP);
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

// 银河 550EL_100 与 UBX 350L 同为 UBC_CTP 单协议机型：协议表命中 + 拓扑产品工厂非空都要覆盖，
// 缺任一处 OpenDevice 会在 UrmaTopoManager::SetDeviceBaseInfo 提前失败。
TEST(DeviceUrmaTransportManagerTest, OpenDevice550EL100SelectsCtpProtocol)
{
    struct TopologyGuard {
        ~TopologyGuard()
        {
            ock::mf::transport::UrmaTopoManager::GetInstance().Uninitialize();
        }
    } topologyGuard;
    ock::mf::transport::UrmaTopoManager::GetInstance().Uninitialize();
    DeviceTestFixture fixture;
    fixture.InstallAll();
    AscendRtApi().pRtGetDeviceInfo_ = [](uint32_t deviceId, int32_t moduleType, int32_t infoType, int64_t *value) {
        auto ret = MockRtGetDeviceInfo(deviceId, moduleType, infoType, value);
        if (ret == BM_OK && infoType == INFO_TYPE_MAINBOARD_ID) {
            *value = MAIN_BOARD_ID_SERVER_550EL_100;
        }
        return ret;
    };
    DeviceUrmaTransportManager manager;
    TransportOptions options{};
    options.rankId = 0U;
    options.rankCount = 2U;
    options.protocol = HYBM_DOP_TYPE_DEVICE_URMA;

    ASSERT_EQ(manager.OpenDevice(options), BM_OK);
    EXPECT_EQ(manager.mainboardId_, MAIN_BOARD_ID_SERVER_550EL_100);
    EXPECT_EQ(manager.protocol_, UrmaProtocol::UBC_CTP);
    ASSERT_FALSE(manager.localEndpointDesc_.empty());
    EXPECT_EQ(manager.localEndpointDesc_[0].protocol, UrmaProtocol::UBC_CTP);
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, CreatingContextsDoesNotLeaseNotify)
{
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    TransportOptions options{};
    options.rankId = 0;
    options.rankCount = 2;
    options.protocol = HYBM_DOP_TYPE_DEVICE_URMA;
    ASSERT_EQ(manager.OpenDevice(options), BM_OK);
    ASSERT_EQ(manager.notifyPoolSize_.load(), 1U);

    DeviceUrmaTransportManager::CompletionContext *first = nullptr;
    DeviceUrmaTransportManager::CompletionContext *second = nullptr;
    first = manager.LookupOrCreateContextLocked();
    second = manager.LookupOrCreateContextLocked();
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(first, second);
    EXPECT_EQ(manager.notifyPoolSize_.load(), 1U);
    DeviceUrmaTransportManager::NotifyResource *resource = nullptr;
    ASSERT_EQ(manager.AcquireNotifyResource(resource), BM_OK);
    EXPECT_EQ(resource, manager.notifyPoolSlots_[0]);
    manager.ReleaseNotifyResource(*resource);
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, NotifyPoolGrowsOnlyWhileResourcesAreLeased)
{
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    InstallSecondNotifyResourceMocks();
    DeviceUrmaTransportManager::NotifyResource *first = nullptr;
    DeviceUrmaTransportManager::NotifyResource *second = nullptr;
    ASSERT_EQ(manager.AcquireNotifyResource(first), BM_OK);
    ASSERT_EQ(manager.AcquireNotifyResource(second), BM_OK);
    EXPECT_NE(first, second);
    EXPECT_EQ(manager.notifyPoolSize_.load(), 2U);
    manager.ReleaseNotifyResource(*first);
    ExpectNotifyReusable(manager, first);
    manager.ReleaseNotifyResource(*second);
    fix.CleanupAndClose(manager);
}

TEST(DeviceUrmaTransportManagerTest, SynchronizationReturnsNotifyForOtherThreads)
{
    constexpr uint32_t CONST_REMOTE_RANK = 1U;
    constexpr uint32_t CONST_WORKER_COUNT = 3U;
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_DRAM, 0U);
    auto *resource = manager.notifyPoolSlots_[0];
    for (uint32_t i = 0U; i < CONST_WORKER_COUNT; ++i) {
        std::thread worker([&]() {
            TlsContextGuard tlsContextGuard;
            ASSERT_EQ(manager.ReadRemoteAsync(CONST_REMOTE_RANK, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
            ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
            const auto &pending = DeviceUrmaTransportManager::GetTlsContext().pendingTransfers.back();
            ASSERT_NE(pending.notifyPoolIndex, UINT32_MAX);
            EXPECT_EQ(manager.notifyPoolSlots_[pending.notifyPoolIndex], resource);
            ASSERT_EQ(manager.Synchronize(CONST_REMOTE_RANK), BM_OK);
            ExpectNotifyReusable(manager, resource);
        });
        worker.join();
    }
    EXPECT_FALSE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    EXPECT_EQ(manager.notifyPoolSize_.load(), 1U);
    fix.CleanupAndClose(manager);
}

TEST(DeviceUrmaTransportManagerTest, NotifyAcquisitionFailureRejectsRemoteIoWithoutPending)
{
    constexpr uint32_t CONST_REMOTE_RANK = 1U;
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_DRAM, 0U);
    DeviceUrmaTransportManager::NotifyResource *held = nullptr;
    ASSERT_EQ(manager.AcquireNotifyResource(held), BM_OK);
    AscendRtApi().pAclrtCreateNotify_ = [](void **, uint64_t) { return BM_ERROR; };
    EXPECT_EQ(manager.ReadRemoteAsync(CONST_REMOTE_RANK, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_ERROR);
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    EXPECT_TRUE(DeviceUrmaTransportManager::GetTlsContext().pendingTransfers.empty());
    manager.ReleaseNotifyResource(*held);
    AscendRtApi().pAclrtCreateNotify_ = MockAclrtCreateNotify;
    EXPECT_EQ(manager.ReadRemoteAsync(CONST_REMOTE_RANK, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    EXPECT_EQ(manager.Synchronize(CONST_REMOTE_RANK), BM_OK);
    ExpectNotifyReusable(manager, held);
    fix.CleanupAndClose(manager);
}

TEST(DeviceUrmaTransportManagerTest, WaitAndResetFailureIsTerminalAndKeepsNotifyQuarantined)
{
    constexpr uint32_t CONST_REMOTE_RANK = 1U;
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_DRAM, 0U);
    ASSERT_EQ(manager.ReadRemoteAsync(CONST_REMOTE_RANK, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    auto *failedNotify = manager.notifyPoolSlots_[0];
    AscendRtApi().pAclrtWaitAndResetNotify_ = [](void *, void *, uint32_t) { return BM_ERROR; };
    EXPECT_EQ(manager.Synchronize(CONST_REMOTE_RANK), BM_ERROR);
    ASSERT_EQ(DeviceUrmaTransportManager::GetTlsContext().pendingTransfers.size(), 1U);
    EXPECT_EQ(DeviceUrmaTransportManager::GetTlsContext().pendingTransfers[0U].notifyPoolIndex, UINT32_MAX);
    AscendRtApi().pAclrtWaitAndResetNotify_ = MockAclrtWaitAndResetNotify;
    EXPECT_EQ(manager.Synchronize(CONST_REMOTE_RANK), BM_ERROR);
    ASSERT_EQ(manager.notifyPoolSize_.load(), 1U);
    EXPECT_EQ(manager.notifyPoolSlots_[0U], failedNotify);
    fix.CleanupAndClose(manager);
}

TEST(DeviceUrmaTransportManagerTest, OpenDeviceRollsBackWhenFlagMemcpyFails)
{
    EnvVarGuard envGuard("ASCEND_HOME_PATH");
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    RtDevResFnGuard rtGuard;
    MockcppScope mockcpp;
    PrepareKernelJson();
    InstallOpenDeviceMocks();
    AscendRtApi().pAclrtMemcpy_ = MockAclrtMemcpyFail;
    MOCKER_CPP(&ock::mf::AscendApiImpl::GetSocName, ock::mf::AscendSocType(*)(ock::mf::AscendApiImpl *))
        .stubs()
        .will(returnValue(ock::mf::AscendSocType::ASCEND_950));
    InstallPeer2NetEidMock();

    DeviceUrmaTransportManager manager;
    TransportOptions options{};
    options.rankId = 0;
    options.rankCount = 2;
    options.protocol = HYBM_DOP_TYPE_DEVICE_URMA;

    EXPECT_EQ(manager.OpenDevice(options), BM_ERROR);
    EXPECT_FALSE(manager.opened_);
    EXPECT_TRUE(manager.localEndpoint_.empty());
    EXPECT_EQ(manager.deviceMarkerPtr_, nullptr);
}

TEST(DeviceUrmaTransportManagerTest, OpenDeviceRejectsInvalidOptionsAndUnsupportedSoc)
{
    DeviceUrmaTransportManager manager;
    TransportOptions options{};
    options.rankId = 1;
    options.rankCount = 1;
    EXPECT_EQ(manager.OpenDevice(options), BM_INVALID_PARAM);

    MockcppScope mockcpp;
    options.rankId = 0;
    options.rankCount = 2;
    MOCKER_CPP(&ock::mf::AscendApiImpl::GetSocName, ock::mf::AscendSocType(*)(ock::mf::AscendApiImpl *))
        .stubs()
        .will(returnValue(ock::mf::AscendSocType::ASCEND_UNKNOWN));
    EXPECT_EQ(manager.OpenDevice(options), BM_NOT_SUPPORTED);
}

// OpenDevice: MF_DEVICE_URMA_ENABLE_UBOE 开启时 DEVICE_URMA 应选择 UrmaProtocol::UBOE 并走 IP 地址读取路径。
TEST(DeviceUrmaTransportManagerTest, OpenDeviceSelectsUboeFromEnv)
{
    EnvVarGuard envGuard("ASCEND_HOME_PATH");
    EnvVarGuard uboeEnvGuard("MF_DEVICE_URMA_ENABLE_UBOE");
    (void)setenv("MF_DEVICE_URMA_ENABLE_UBOE", "1", 1);
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    RtDevResFnGuard rtGuard;
    MockcppScope mockcpp;
    PrepareKernelJson();
    InstallOpenDeviceMocks();
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreateOpenDeviceUboe;
    MOCKER_CPP(&ock::mf::AscendApiImpl::GetSocName, ock::mf::AscendSocType(*)(ock::mf::AscendApiImpl *))
        .stubs()
        .will(returnValue(ock::mf::AscendSocType::ASCEND_950));
    MOCKER(&ock::mf::transport::device::GetDeviceUBoEIpAddr).stubs().will(invoke(MockGetDeviceUBoEIpAddr));

    DeviceUrmaTransportManager manager;
    TransportOptions options{};
    options.rankId = 0;
    options.rankCount = 2;
    options.protocol = HYBM_DOP_TYPE_DEVICE_URMA;
    EXPECT_EQ(manager.OpenDevice(options), BM_OK);
    ASSERT_NE(manager.localEndpoint_.empty(), true);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    EXPECT_EQ(manager.localEndpointDesc_[0].protocol, UrmaProtocol::UBOE);
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, OpenDeviceFm16UboeUsesSingleEndpoint)
{
    Fm16TopologyGuard topologyGuard;
    EnvVarGuard envGuard("ASCEND_HOME_PATH");
    EnvVarGuard uboeEnvGuard("MF_DEVICE_URMA_ENABLE_UBOE");
    (void)setenv("MF_DEVICE_URMA_ENABLE_UBOE", "1", 1);
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    RtDevResFnGuard rtGuard;
    MockcppScope mockcpp;
    PrepareKernelJson();
    InstallOpenDeviceMocks();
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreateOpenDeviceUboe;
    MOCKER_CPP(&ock::mf::AscendApiImpl::GetSocName, ock::mf::AscendSocType(*)(ock::mf::AscendApiImpl *))
        .stubs()
        .will(returnValue(ock::mf::AscendSocType::ASCEND_950));
    MOCKER(&ock::mf::transport::device::GetDeviceUBoEIpAddr).stubs().will(invoke(MockGetDeviceUBoEIpAddr));

    DeviceUrmaTransportManager manager;
    TransportOptions options{};
    options.rankId = 0U;
    options.rankCount = 2U;
    options.protocol = HYBM_DOP_TYPE_DEVICE_URMA;

    ASSERT_EQ(manager.OpenDevice(options), BM_OK);
    ASSERT_EQ(manager.localEndpoint_.size(), 1U);
    ASSERT_EQ(manager.localEndpointDesc_.size(), 1U);
    EXPECT_EQ(manager.localEndpointDesc_[0].protocol, UrmaProtocol::UBOE);
    EXPECT_EQ(manager.localEndpointDesc_[0].remoteId, -1);
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

// OpenDevice: protocol 不含 DEVICE_URMA 位时应返回 BM_NOT_SUPPORTED。
TEST(DeviceUrmaTransportManagerTest, OpenDeviceRejectsUnsupportedProtocolBits)
{
    EnvVarGuard envGuard("ASCEND_HOME_PATH");
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    RtDevResFnGuard rtGuard;
    MockcppScope mockcpp;
    PrepareKernelJson();
    InstallOpenDeviceMocks();
    MOCKER_CPP(&ock::mf::AscendApiImpl::GetSocName, ock::mf::AscendSocType(*)(ock::mf::AscendApiImpl *))
        .stubs()
        .will(returnValue(ock::mf::AscendSocType::ASCEND_950));
    InstallPeer2NetEidMock();

    DeviceUrmaTransportManager manager;
    TransportOptions options{};
    options.rankId = 0;
    options.rankCount = 2;
    options.protocol = 0U; // No requested protocol matches the board's supported protocols.
    EXPECT_EQ(manager.OpenDevice(options), BM_NOT_SUPPORTED);
    EXPECT_FALSE(manager.opened_);
    EXPECT_TRUE(manager.localEndpoint_.empty());
}

TEST(DeviceUrmaTransportManagerTest, RemoteIoAndSynchronizeUseDeviceKernel)
{
    TlsContextGuard tlsContextGuard;
    EnvVarGuard envGuard("ASCEND_HOME_PATH");
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    RtDevResFnGuard rtGuard;
    MockcppScope mockcpp;
    PrepareKernelJson();
    InstallOpenDeviceMocks();
    InstallKernelLaunchMocks();
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusReady;
    DlHcommApi::gHcommMemImport = MockHcommMemImport;
    DlHcommApi::gHcommMemUnimport = MockHcommMemUnimport;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;
    MOCKER_CPP(&ock::mf::AscendApiImpl::GetSocName, ock::mf::AscendSocType(*)(ock::mf::AscendApiImpl *))
        .stubs()
        .will(returnValue(ock::mf::AscendSocType::ASCEND_950));
    InstallPeer2NetEidMock();
    MOCKER(&ock::mf::HybmStreamManager::GetThreadAclStream).stubs().will(returnValue(MOCK_STREAM));

    g_kernelLaunchCallCount = 0;
    DeviceUrmaTransportManager manager;
    TransportOptions openOptions{};
    openOptions.rankId = 0U;
    openOptions.rankCount = 2U;
    openOptions.protocol = HYBM_DOP_TYPE_DEVICE_URMA;
    ASSERT_EQ(manager.OpenDevice(openOptions), BM_OK);

    HybmTransPrepareOptions prepareOptions{};
    TransportRankPrepareInfo info{};
    auto peerDesc = MakeEndpointDesc();
    peerDesc.protocol = UrmaProtocol::UBC_CTP;
    peerDesc.type = COMM_ADDR_TYPE_IP_V6;
    info.privateData = MakePrivateData(peerDesc);
    info.memKeys = {MakeImportKeyWithFlag(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG)};
    prepareOptions.options.emplace(1U, std::move(info));
    ASSERT_EQ(manager.Prepare(prepareOptions), BM_OK);

    constexpr uint64_t LOCAL_DVA = 0x124000000000ULL;
    DeviceUrmaTransportManager::LocalRegistration localReg{};
    localReg.mr.addr = MOCK_LOCAL_ADDR;
    localReg.mr.size = 0x2000U;
    localReg.mr.flags = REG_MR_FLAG_DRAM;
    localReg.deviceVa = LOCAL_DVA;
    manager.localRegistrations_.emplace(MOCK_LOCAL_ADDR, localReg);

    EXPECT_EQ(manager.ReadRemoteAsync(1U, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    EXPECT_EQ(manager.Synchronize(1U), BM_OK);

    EXPECT_EQ(manager.WriteRemote(1U, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);

    EXPECT_GE(g_kernelLaunchCallCount, 2U);
    manager.localRegistrations_.clear();
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, UpdateRankOptionsAndRemoveRanksReusePreparedResources)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusReady;
    DlHcommApi::gHcommMemImport = MockHcommMemImport;
    DlHcommApi::gHcommMemUnimport = MockHcommMemUnimport;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    HybmTransPrepareOptions prepareOptions{};
    TransportRankPrepareInfo info{};
    info.privateData = MakePrivateData(MakeEndpointDesc());
    info.memKeys = {MakeImportKey(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG)};
    prepareOptions.options.emplace(1, std::move(info));
    ASSERT_EQ(manager.Prepare(prepareOptions), BM_OK);

    HybmTransPrepareOptions updateOptions{};
    TransportRankPrepareInfo updateInfo{};
    updateInfo.privateData = MakePrivateData(MakeEndpointDesc());
    updateInfo.memKeys = {MakeImportKey(MOCK_REMOTE_ADDR + MOCK_SIZE, MOCK_SIZE, MOCK_MEM_TAG + 1U)};
    updateOptions.options.emplace(1, std::move(updateInfo));
    EXPECT_EQ(manager.UpdateRankOptions(updateOptions), BM_OK);
    ASSERT_EQ(manager.remoteRanks_[1].imports.size(), 2U);

    EXPECT_EQ(manager.RemoveRanks({1}), BM_OK);
    EXPECT_TRUE(manager.remoteRanks_.empty());
}

TEST(DeviceUrmaTransportManagerTest, PrepareRollsBackNewResourcesWhenImportFails)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusReady;
    DlHcommApi::gHcommMemImport = MockHcommMemImportFail;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroyCounted;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFreeCounted;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    HybmTransPrepareOptions options{};
    TransportRankPrepareInfo info{};
    info.privateData = MakePrivateData(MakeEndpointDesc());
    info.memKeys = {MakeImportKey(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG)};
    options.options.emplace(1, std::move(info));

    g_channelDestroyCallCount = 0;
    g_threadFreeCallCount = 0;
    EXPECT_EQ(manager.Prepare(options), BM_DL_FUNCTION_FAILED);
    EXPECT_EQ(g_channelDestroyCallCount, 1);
    EXPECT_EQ(g_threadFreeCallCount, 1);
    EXPECT_TRUE(manager.remoteRanks_.empty());
}

TEST(DeviceUrmaTransportManagerTest, PrepareRejectsRankEdgesAndChangedEndpoint)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusReady;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    HybmTransPrepareOptions invalidOptions{};
    TransportRankPrepareInfo invalidInfo{};
    invalidInfo.privateData = MakePrivateData(MakeEndpointDesc());
    invalidOptions.options.emplace(2, std::move(invalidInfo));
    EXPECT_EQ(manager.Prepare(invalidOptions), BM_INVALID_PARAM);

    HybmTransPrepareOptions selfOptions{};
    TransportRankPrepareInfo selfInfo{};
    selfInfo.privateData = MakePrivateData(MakeEndpointDesc());
    selfOptions.options.emplace(0, std::move(selfInfo));
    EXPECT_EQ(manager.Prepare(selfOptions), BM_OK);

    HybmTransPrepareOptions options{};
    TransportRankPrepareInfo info{};
    info.privateData = MakePrivateData(MakeEndpointDesc());
    options.options.emplace(1, std::move(info));
    ASSERT_EQ(manager.Prepare(options), BM_OK);

    auto changedDesc = MakeEndpointDesc();
    changedDesc.devPhyId++;
    HybmTransPrepareOptions changedOptions{};
    TransportRankPrepareInfo changedInfo{};
    changedInfo.privateData = MakePrivateData(changedDesc);
    changedOptions.options.emplace(1, std::move(changedInfo));
    EXPECT_EQ(manager.Prepare(changedOptions), BM_INVALID_PARAM);
}

TEST(DeviceUrmaTransportManagerTest, PrepareFailsWhenCreatingThreadOrChannel)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    HybmTransPrepareOptions options{};
    TransportRankPrepareInfo info{};
    info.privateData = MakePrivateData(MakeEndpointDesc());
    options.options.emplace(1, std::move(info));

    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAllocFail;
    EXPECT_EQ(manager.Prepare(options), BM_ERROR);

    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreateFail;
    EXPECT_EQ(manager.Prepare(options), BM_DL_FUNCTION_FAILED);

    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreateZero;
    EXPECT_EQ(manager.Prepare(options), BM_DL_FUNCTION_FAILED);
    EXPECT_EQ(manager.remoteRanks_[1].channel, 0U);
    EXPECT_EQ(manager.remoteRanks_[1].thread, 0U);
}

TEST(DeviceUrmaTransportManagerTest, ConnectRankPollsInProgressUntilReady)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusInProgressThenReady;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    g_getStatusCallCount = 0;
    HybmTransPrepareOptions options{};
    TransportRankPrepareInfo info{};
    info.privateData = MakePrivateData(MakeEndpointDesc());
    options.options.emplace(1, std::move(info));

    // 无 memKeys，验证 Prepare 不轮询，ConnectRank 两次 IN_PROGRESS 后才完成。
    EXPECT_EQ(manager.Prepare(options), BM_OK);
    EXPECT_EQ(g_getStatusCallCount, 0UL);
    EXPECT_EQ(manager.ConnectRank(1U), BM_OK);
    EXPECT_EQ(g_getStatusCallCount, 3UL); // 两次 IN_PROGRESS + 一次 READY
    EXPECT_EQ(manager.remoteRanks_[1].channel, MOCK_CHANNEL);
    EXPECT_EQ(manager.remoteRanks_[1].thread, MOCK_THREAD);
    EXPECT_EQ(manager.RemoveRanks({1U}), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, ConnectRankUsesRdmaTimeoutAndKeepsResourcesForRetry)
{
    DlHcommApiFnGuard guard;
    MockcppScope mockcpp;
    // Check the wait budget without spending the real connection timeout in this test.
    MOCKER(&HcommApiWrapper::WaitForChannelsReady)
        .stubs()
        .will(invoke(+[](const std::vector<HcommChannelReadyPeer> &peers, std::chrono::milliseconds timeout,
                         uint32_t localRank) -> ock::mf::Result {
            EXPECT_EQ(peers.size(), 1U);
            if (peers.size() == 1U) {
                EXPECT_EQ(peers.front().peerRank, 1U);
                EXPECT_EQ(peers.front().channel, MOCK_CHANNEL);
            }
            EXPECT_EQ(localRank, 0U);
            const auto baseSeconds = MfEnvUtil::GetOptionalUintOrDefault(env::MF_QP_READY_CHECK_TIMEOUT_BASE, 100);
            EXPECT_EQ(timeout, std::chrono::seconds(baseSeconds) + std::chrono::milliseconds(100));
            return BM_TIMEOUT;
        }));
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroyCounted;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFreeCounted;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0U;
    manager.rankCount_ = 2U;
    manager.remoteRanks_[1].channel = MOCK_CHANNEL;
    manager.remoteRanks_[1].thread = MOCK_THREAD;
    g_channelDestroyCallCount = 0;
    g_threadFreeCallCount = 0;

    EXPECT_EQ(manager.ConnectRank(1U), BM_TIMEOUT);
    EXPECT_EQ(manager.remoteRanks_[1].channel, MOCK_CHANNEL);
    EXPECT_EQ(manager.remoteRanks_[1].thread, MOCK_THREAD);
    EXPECT_EQ(g_channelDestroyCallCount, 0);
    EXPECT_EQ(g_threadFreeCallCount, 0);
    GlobalMockObject::reset();
    MOCKER(&HcommApiWrapper::WaitForChannelsReady).stubs().will(returnValue(BM_OK));
    EXPECT_EQ(manager.ConnectRank(1U), BM_OK);
    EXPECT_EQ(g_channelDestroyCallCount, 0);
    EXPECT_EQ(g_threadFreeCallCount, 0);
    EXPECT_EQ(manager.RemoveRanks({1U}), BM_OK);
    EXPECT_EQ(g_channelDestroyCallCount, 1);
    EXPECT_EQ(g_threadFreeCallCount, 1);
}

TEST(DeviceUrmaTransportManagerTest, ConnectRankValidatesStateAndAllowsNoPeers)
{
    DeviceUrmaTransportManager manager;
    manager.rankCount_ = 2U;
    EXPECT_EQ(manager.ConnectRank(0U), BM_ERROR);

    manager.opened_ = true;
    EXPECT_EQ(manager.ConnectRank(2U), BM_INVALID_PARAM);
    EXPECT_EQ(manager.ConnectRank(1U), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, ConnectRankGetStatusApiFailureKeepsChannelAndThread)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusApiFail;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroyCounted;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFreeCounted;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    g_channelDestroyCallCount = 0;
    g_threadFreeCallCount = 0;
    HybmTransPrepareOptions options{};
    TransportRankPrepareInfo info{};
    info.privateData = MakePrivateData(MakeEndpointDesc());
    options.options.emplace(1, std::move(info));

    ASSERT_EQ(manager.Prepare(options), BM_OK);
    EXPECT_EQ(manager.ConnectRank(1U), BM_DL_FUNCTION_FAILED);
    EXPECT_EQ(g_channelDestroyCallCount, 0);
    EXPECT_EQ(g_threadFreeCallCount, 0);
    EXPECT_EQ(manager.remoteRanks_[1].channel, MOCK_CHANNEL);
    EXPECT_EQ(manager.remoteRanks_[1].thread, MOCK_THREAD);
    EXPECT_EQ(manager.RemoveRanks({1U}), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, ConnectRankGetStatusFailedKeepsChannelAndThread)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusFailed;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroyCounted;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFreeCounted;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    g_channelDestroyCallCount = 0;
    g_threadFreeCallCount = 0;
    HybmTransPrepareOptions options{};
    TransportRankPrepareInfo info{};
    info.privateData = MakePrivateData(MakeEndpointDesc());
    options.options.emplace(1, std::move(info));

    ASSERT_EQ(manager.Prepare(options), BM_OK);
    EXPECT_EQ(manager.ConnectRank(1U), BM_NOT_CONNECTED);
    EXPECT_EQ(g_channelDestroyCallCount, 0);
    EXPECT_EQ(g_threadFreeCallCount, 0);
    EXPECT_EQ(manager.remoteRanks_[1].channel, MOCK_CHANNEL);
    EXPECT_EQ(manager.remoteRanks_[1].thread, MOCK_THREAD);
    EXPECT_EQ(manager.RemoveRanks({1U}), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, ConnectRankGetStatusTimeoutKeepsChannelAndThread)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusTimeout;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroyCounted;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFreeCounted;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    g_channelDestroyCallCount = 0;
    g_threadFreeCallCount = 0;
    HybmTransPrepareOptions options{};
    TransportRankPrepareInfo info{};
    info.privateData = MakePrivateData(MakeEndpointDesc());
    options.options.emplace(1, std::move(info));

    ASSERT_EQ(manager.Prepare(options), BM_OK);
    EXPECT_EQ(manager.ConnectRank(1U), BM_TIMEOUT);
    EXPECT_EQ(g_channelDestroyCallCount, 0);
    EXPECT_EQ(g_threadFreeCallCount, 0);
    EXPECT_EQ(manager.remoteRanks_[1].channel, MOCK_CHANNEL);
    EXPECT_EQ(manager.remoteRanks_[1].thread, MOCK_THREAD);
    EXPECT_EQ(manager.RemoveRanks({1U}), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, ConnectRankGetStatusUnknownKeepsChannelAndThread)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusUnknown;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroyCounted;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFreeCounted;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    g_channelDestroyCallCount = 0;
    g_threadFreeCallCount = 0;
    HybmTransPrepareOptions options{};
    TransportRankPrepareInfo info{};
    info.privateData = MakePrivateData(MakeEndpointDesc());
    options.options.emplace(1, std::move(info));

    ASSERT_EQ(manager.Prepare(options), BM_OK);
    EXPECT_EQ(manager.ConnectRank(1U), BM_DL_FUNCTION_FAILED);
    EXPECT_EQ(g_channelDestroyCallCount, 0);
    EXPECT_EQ(g_threadFreeCallCount, 0);
    EXPECT_EQ(manager.remoteRanks_[1].channel, MOCK_CHANNEL);
    EXPECT_EQ(manager.remoteRanks_[1].thread, MOCK_THREAD);
    EXPECT_EQ(manager.RemoveRanks({1U}), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, UpdateRankOptionsFallsBackForNewRankAndChecksEdges)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommChannelGetStatus = MockHcommChannelGetStatusReady;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 3;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    HybmTransPrepareOptions invalidOptions{};
    TransportRankPrepareInfo invalidInfo{};
    invalidInfo.privateData = MakePrivateData(MakeEndpointDesc());
    invalidOptions.options.emplace(3, std::move(invalidInfo));
    EXPECT_EQ(manager.UpdateRankOptions(invalidOptions), BM_INVALID_PARAM);

    HybmTransPrepareOptions selfOptions{};
    TransportRankPrepareInfo selfInfo{};
    selfInfo.privateData = MakePrivateData(MakeEndpointDesc());
    selfOptions.options.emplace(0, std::move(selfInfo));
    EXPECT_EQ(manager.UpdateRankOptions(selfOptions), BM_OK);

    HybmTransPrepareOptions fallbackOptions{};
    TransportRankPrepareInfo fallbackInfo{};
    fallbackInfo.privateData = MakePrivateData(MakeEndpointDesc());
    fallbackOptions.options.emplace(2, std::move(fallbackInfo));
    EXPECT_EQ(manager.UpdateRankOptions(fallbackOptions), BM_OK);
    ASSERT_TRUE(manager.remoteRanks_.count(2) != 0);
    EXPECT_EQ(manager.remoteRanks_[2].thread, MOCK_THREAD);
    EXPECT_EQ(manager.remoteRanks_[2].channel, MOCK_CHANNEL);

    manager.remoteRanks_[2].channel = 0;
    EXPECT_EQ(manager.UpdateRankOptions(fallbackOptions), BM_OK);
    EXPECT_EQ(manager.remoteRanks_[2].thread, MOCK_THREAD);
    EXPECT_EQ(manager.remoteRanks_[2].channel, MOCK_CHANNEL);
}

TEST(DeviceUrmaTransportManagerTest, CloseDeviceReleasesRemoteLocalAndDeviceResources)
{
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommMemReg = MockHcommMemRegAny;
    DlHcommApi::gHcommMemUnreg = MockHcommMemUnregAny;
    DlHcommApi::gHcommMemUnimport = MockHcommMemUnimport;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;
    AscendRtApi().pAclrtDestroyNotify_ = MockAclrtDestroyNotify;
    AscendRtApi().pAclrtFree_ = MockAclrtFreeOk;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.deviceMarkerPtr_ = std::malloc(sizeof(int64_t));
    ASSERT_NE(manager.deviceMarkerPtr_, nullptr);
    manager.deviceMarkerSize_ = sizeof(int64_t);
    HcommMemHandle flagHandle = nullptr;
    HcommCommMem flagMem{COMM_MEM_TYPE_DEVICE,
                         reinterpret_cast<void *>(reinterpret_cast<uint64_t>(manager.deviceMarkerPtr_)),
                         sizeof(int64_t)};
    ASSERT_EQ(manager.hcommApi_.RegisterMemory(manager.localEndpoint_[0], 1, flagMem, flagHandle), BM_OK);
    manager.deviceMarkerHcommHandle_.push_back(flagHandle);

    // A quarantined notify is owned and cleaned up by the pool without a context binding.
    manager.notifyPoolSize_.store(1U);
    manager.notifyPoolSlots_.reset(new DeviceUrmaTransportManager::NotifyResource *[1U]);
    auto *resource = new DeviceUrmaTransportManager::NotifyResource();
    auto &notifyResource = *resource;
    notifyResource.poolIndex = 0U;
    manager.notifyPoolSlots_[0] = resource;
    notifyResource.notify = MOCK_NOTIFY;
    notifyResource.notifyId = MOCK_NOTIFY_ID;
    notifyResource.notifyAddr = MOCK_NOTIFY_ADDR;
    notifyResource.notifyLen = MOCK_NOTIFY_LEN;
    manager.notifyFreeHead_.store(UINT32_MAX);
    HcommMemHandle notifyHandle = nullptr;
    const HcommCommMem notifyMem{COMM_MEM_TYPE_DEVICE, reinterpret_cast<void *>(MOCK_NOTIFY_ADDR), MOCK_NOTIFY_LEN};
    ASSERT_EQ(manager.hcommApi_.RegisterMemory(manager.localEndpoint_[0], MOCK_NOTIFY_ADDR, notifyMem, notifyHandle),
              BM_OK);
    notifyResource.notifyHcommHandle.push_back(notifyHandle);

    auto &state = manager.remoteRanks_[1];
    state.channel = MOCK_CHANNEL;
    state.thread = MOCK_THREAD;
    DeviceUrmaTransportManager::RemoteRegistration remote{};
    remote.addr = MOCK_REMOTE_ADDR;
    remote.size = MOCK_SIZE;
    remote.memTag = MOCK_MEM_TAG;
    // descBytes stores only the raw hcomm descriptor (not wrapped with UrmaExportDesc)
    remote.descBytes.assign(MOCK_HCOMM_DESC_LEN, 0xA5);
    remote.view = {MOCK_REMOTE_ADDR, MOCK_SIZE, UrmaMemoryType::HOST_DRAM};
    state.imports.push_back(remote);
    state.remoteFlagAddr = MOCK_REMOTE_ADDR;
    state.remoteFlagSize = MOCK_SIZE;
    state.remoteFlagDescBytes.assign(MOCK_HCOMM_DESC_LEN, 0xF1);

    HcommMemHandle localHandle = nullptr;
    const HcommCommMem localMem{COMM_MEM_TYPE_HOST, reinterpret_cast<void *>(MOCK_LOCAL_ADDR), MOCK_SIZE};
    ASSERT_EQ(manager.hcommApi_.RegisterMemory(manager.localEndpoint_[0], MOCK_MEM_TAG, localMem, localHandle), BM_OK);

    DeviceUrmaTransportManager::LocalRegistration local{};
    local.mr.addr = MOCK_LOCAL_ADDR;
    local.mr.size = MOCK_SIZE;
    local.mr.flags = REG_MR_FLAG_DRAM;
    local.handle.push_back(localHandle);
    local.memTag = MOCK_LOCAL_ADDR;
    local.refCount = 1U;
    manager.localRegistrations_.emplace(MOCK_LOCAL_ADDR, local);

    EXPECT_EQ(manager.CloseDevice(), BM_OK);
    EXPECT_FALSE(manager.opened_);
    EXPECT_TRUE(manager.remoteRanks_.empty());
    EXPECT_TRUE(manager.localRegistrations_.empty());
    EXPECT_TRUE(manager.localEndpoint_.empty());
    EXPECT_EQ(manager.deviceMarkerPtr_, nullptr);
    EXPECT_TRUE(manager.deviceMarkerHcommHandle_.empty());
}

// ============================================================================
// DeviceUrmaTransportManager tests — kernel failure / sync paths
// ============================================================================

TEST(DeviceUrmaTransportManagerTest, RemoteBatchInterfacesAreUnsupported)
{
    DeviceUrmaTransportManager manager;
    CopyDescriptor desc{};
    desc.localAddrs = {reinterpret_cast<void *>(MOCK_LOCAL_ADDR)};
    desc.globalAddrs = {reinterpret_cast<void *>(MOCK_REMOTE_ADDR)};
    desc.counts = {MOCK_SIZE};

    EXPECT_EQ(manager.WriteRemoteBatchAsync(1U, desc), BM_NOT_SUPPORTED);
    EXPECT_EQ(manager.ReadRemoteBatchAsync(1U, desc), BM_NOT_SUPPORTED);
}

TEST(DeviceUrmaTransportManagerTest, PrepareKernelLaunchBuffersRejectsMallocFailure)
{
    AclFnGuard guard;
    InstallLaunchBufferMocks();
    AscendRtApi().pAclrtMalloc_ = MockAclrtMallocFail;
    DeviceUrmaTransportManager manager;
    DeviceUrmaTransportManager::DeviceTransferBuffers buffers{};
    EXPECT_EQ(manager.PrepareKernelLaunchBuffers({MakeTransferDescriptor(false)}, 0U, 1U, {1U}, {0U}, {1U},
                                                 {MOCK_THREAD}, {MOCK_CHANNEL}, buffers),
              BM_ERROR);
}

TEST(DeviceUrmaTransportManagerTest, PrepareKernelLaunchBuffersReusesAndGrowsContextBuffer)
{
    constexpr size_t LARGE_BATCH_SIZE = 256U;
    AclFnGuard guard;
    InstallLaunchBufferMocks();
    AscendRtApi().pAclrtMallocHost_ = MockAclrtMallocHostRecordingSize;
    AscendRtApi().pAclrtMalloc_ = MockAclrtMallocCounting;
    AscendRtApi().pAclrtMemcpy_ = MockAclrtMemcpyCounting;
    AscendRtApi().pAclrtFree_ = MockAclrtFreeAtCall;
    g_aclrtMallocCallCount = 0U;
    g_aclrtMemcpyCallCount = 0U;
    g_aclrtFreeCallCount = 0U;
    g_aclrtFreeFailAt = UINT32_MAX;

    DeviceUrmaTransportManager manager;
    DeviceUrmaTransportManager::DeviceTransferBuffers buffers{};
    ASSERT_EQ(manager.PrepareKernelLaunchBuffers({MakeTransferDescriptor(false)}, 0U, 1U, {1U}, {0U}, {1U},
                                                 {MOCK_THREAD}, {MOCK_CHANNEL}, buffers),
              BM_OK);
    void *initialBase = buffers.base;
    EXPECT_NE(initialBase, nullptr);
    EXPECT_GE(buffers.capacity, 4U * 1024U);
    EXPECT_EQ(g_lastHostAllocationSize, buffers.capacity);
    EXPECT_EQ(g_aclrtMallocCallCount, 1U);
    EXPECT_EQ(g_aclrtMemcpyCallCount, 1U);
    EXPECT_EQ(*static_cast<uint32_t *>(buffers.rankIdList), 1U);
    EXPECT_EQ(*static_cast<uint32_t *>(buffers.rankStartIdxList), 0U);
    EXPECT_EQ(*static_cast<uint32_t *>(buffers.rankListNumList), 1U);
    EXPECT_EQ(*static_cast<HcommThreadHandle *>(buffers.threadList), MOCK_THREAD);
    EXPECT_EQ(*static_cast<HcommChannelHandle *>(buffers.channelList), MOCK_CHANNEL);

    ASSERT_EQ(manager.PrepareKernelLaunchBuffers({MakeTransferDescriptor(true)}, 0U, 1U, {1U}, {0U}, {1U},
                                                 {MOCK_THREAD}, {MOCK_CHANNEL}, buffers),
              BM_OK);
    EXPECT_EQ(buffers.base, initialBase);
    EXPECT_EQ(g_aclrtMallocCallCount, 1U);
    EXPECT_EQ(g_aclrtMemcpyCallCount, 2U);

    std::vector<HcommBatchTransferDesc> transferDescs(LARGE_BATCH_SIZE, MakeTransferDescriptor(false));
    ASSERT_EQ(manager.PrepareKernelLaunchBuffers(transferDescs, 0U, transferDescs.size(), {1U}, {0U},
                                                 {static_cast<uint32_t>(LARGE_BATCH_SIZE)}, {MOCK_THREAD},
                                                 {MOCK_CHANNEL}, buffers),
              BM_OK);
    EXPECT_NE(buffers.base, initialBase);
    EXPECT_GT(buffers.capacity, 4U * 1024U);
    EXPECT_EQ(g_lastHostAllocationSize, buffers.capacity);
    EXPECT_EQ(g_aclrtMallocCallCount, 2U);
    EXPECT_EQ(g_aclrtMemcpyCallCount, 3U);
    EXPECT_EQ(g_aclrtFreeCallCount, 1U);
    EXPECT_EQ(manager.ReleaseDeviceTransferBuffers(buffers), BM_OK);
    EXPECT_EQ(g_aclrtFreeCallCount, 2U);
}

TEST(DeviceUrmaTransportManagerTest, MultiRankKernelFailureKeepsNotifiesWithoutPendingTransfer)
{
    constexpr uint32_t FIRST_RANK_ID = 1U;
    constexpr uint32_t SECOND_RANK_ID = 2U;
    constexpr uint32_t FIRST_RANK_START = 0U;
    constexpr uint32_t SECOND_RANK_START = 1U;
    constexpr uint32_t RANK_IO_NUM = 1U;
    constexpr size_t TRANSFER_COUNT = 2U;
    AclFnGuard aclGuard;
    MockcppScope mockcpp;
    InstallLaunchBufferMocks();
    AscendRtApi().pAclrtMalloc_ = MockAclrtMallocOk;
    AscendRtApi().pAclrtFree_ = MockAclrtFreeOk;
    AscendRtApi().pAclrtMemcpy_ = MockAclrtMemcpyOk;
    AscendRtApi().pAclrtKernelArgsInit_ = MockAclrtKernelArgsInit;
    AscendRtApi().pAclrtKernelArgsAppend_ = MockAclrtKernelArgsAppend;
    AscendRtApi().pAclrtKernelArgsFinalize_ = MockAclrtKernelArgsFinalize;
    AscendRtApi().pAclrtLaunchKernelWithConfig_ = MockAclrtLaunchKernelWithConfig;
    AscendRtApi().pAclrtSynchronizeStream_ = [](void *) { return BM_ERROR; };
    MOCKER(&ock::mf::HybmStreamManager::GetThreadAclStream).stubs().will(returnValue(MOCK_STREAM));

    DeviceUrmaTransportManager manager;
    manager.deviceFuncHandles_.batchTransfer = MOCK_WRITE_FUNC;
    (void)manager.remoteRanks_[FIRST_RANK_ID];
    (void)manager.remoteRanks_[SECOND_RANK_ID];
    DeviceUrmaTransportManager::CompletionContext ctx{};
    std::vector<HcommBatchTransferDesc> markerDescs{MakeTransferDescriptor(true), MakeTransferDescriptor(true)};
    DeviceUrmaTransportManager::NotifyResource firstNotify{};
    DeviceUrmaTransportManager::NotifyResource secondNotify{};
    std::vector<DeviceUrmaTransportManager::NotifyResource *> notifyResources{&firstNotify, &secondNotify};
    auto ret = manager.StageAndLaunchMultiTransfer(
        ctx,
        {MakeTransferDescriptor(false),
         MakeTransferDescriptor(true, MOCK_LOCAL_ADDR + MOCK_SIZE, MOCK_REMOTE_ADDR + MOCK_SIZE)},
        0U, TRANSFER_COUNT, {FIRST_RANK_ID, SECOND_RANK_ID}, {FIRST_RANK_START, SECOND_RANK_START},
        {RANK_IO_NUM, RANK_IO_NUM}, {MOCK_THREAD, MOCK_THREAD}, {MOCK_CHANNEL, MOCK_CHANNEL}, &markerDescs,
        &notifyResources);

    EXPECT_EQ(ret, BM_ERROR);
    EXPECT_TRUE(ctx.pendingTransfers.empty());
    EXPECT_EQ(notifyResources[0U], &firstNotify);
    EXPECT_EQ(notifyResources[1U], &secondNotify);
    EXPECT_EQ(manager.ReleaseDeviceTransferBuffers(ctx.launchBuffers), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, SynchronizeNoOpsSucceeds)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;
    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    auto &state = manager.remoteRanks_[0];
    state.channel = MOCK_CHANNEL;
    state.thread = MOCK_THREAD;
    EXPECT_EQ(manager.Synchronize(0), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, SynchronizeUnknownRankFails)
{
    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    EXPECT_NE(manager.Synchronize(0), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, SynchronizeNotOpenedFails)
{
    DeviceUrmaTransportManager manager;
    EXPECT_NE(manager.Synchronize(0), BM_OK);
}

// ============================================================================
// DeviceUrmaTransportManager tests — pending transfer synchronization
// ============================================================================

TEST(DeviceUrmaTransportManagerTest, MultipleAsyncThenSynchronizeClearsAll)
{
    TlsContextGuard tlsContextGuard;
    EnvVarGuard envGuard("ASCEND_HOME_PATH");
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    RtDevResFnGuard rtGuard;
    MockcppScope mockcpp;
    PrepareKernelJson();
    InstallOpenDeviceMocks();
    InstallKernelLaunchMocks();
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommMemImport = MockHcommMemImport;
    DlHcommApi::gHcommMemUnimport = MockHcommMemUnimport;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;
    MOCKER_CPP(&ock::mf::AscendApiImpl::GetSocName, ock::mf::AscendSocType(*)(ock::mf::AscendApiImpl *))
        .stubs()
        .will(returnValue(ock::mf::AscendSocType::ASCEND_950));
    InstallPeer2NetEidMock();
    MOCKER(&ock::mf::HybmStreamManager::GetThreadAclStream).stubs().will(returnValue(MOCK_STREAM));

    DeviceUrmaTransportManager manager;
    TransportOptions openOptions{};
    openOptions.rankId = 0;
    openOptions.rankCount = 2;
    openOptions.protocol = HYBM_DOP_TYPE_DEVICE_URMA;
    ASSERT_EQ(manager.OpenDevice(openOptions), BM_OK);
    HybmTransPrepareOptions prepareOptions{};
    TransportRankPrepareInfo info{};
    auto peerDesc = MakeEndpointDesc();
    peerDesc.protocol = UrmaProtocol::UBC_CTP;
    peerDesc.type = COMM_ADDR_TYPE_IP_V6;
    info.privateData = MakePrivateData(peerDesc);
    info.memKeys = {MakeImportKeyWithFlag(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG)};
    prepareOptions.options.emplace(1, std::move(info));
    ASSERT_EQ(manager.Prepare(prepareOptions), BM_OK);

    DeviceUrmaTransportManager::LocalRegistration localReg{};
    localReg.mr.addr = MOCK_LOCAL_ADDR;
    localReg.mr.size = 0x2000U;
    localReg.mr.flags = REG_MR_FLAG_DRAM;
    localReg.deviceVa = 0;
    manager.localRegistrations_.emplace(MOCK_LOCAL_ADDR, localReg);

    EXPECT_EQ(manager.ReadRemoteAsync(1, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    EXPECT_EQ(manager.ReadRemoteAsync(1, MOCK_LOCAL_ADDR + 0x100U, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    auto *ctx = &DeviceUrmaTransportManager::GetTlsContext();
    ASSERT_NE(ctx, nullptr);
    EXPECT_EQ(ctx->pendingTransfers.size(), 2U);
    EXPECT_TRUE(ctx->pendingTransfers[0].inFlight);
    EXPECT_TRUE(ctx->pendingTransfers[1].inFlight);

    EXPECT_EQ(manager.Synchronize(1), BM_OK);
    EXPECT_TRUE(ctx->pendingTransfers.empty());
    manager.localRegistrations_.clear();
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
    manager.opened_ = false; // prevent double-close in destructor
}

TEST(DeviceUrmaTransportManagerTest, CrossRankAsyncSynchronizeOneClearsAll)
{
    TlsContextGuard tlsContextGuard;
    EnvVarGuard envGuard("ASCEND_HOME_PATH");
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    RtDevResFnGuard rtGuard;
    MockcppScope mockcpp;
    PrepareKernelJson();
    InstallOpenDeviceMocks();
    InstallKernelLaunchMocks();
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommMemImport = MockHcommMemImport;
    DlHcommApi::gHcommMemUnimport = MockHcommMemUnimport;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;
    MOCKER_CPP(&ock::mf::AscendApiImpl::GetSocName, ock::mf::AscendSocType(*)(ock::mf::AscendApiImpl *))
        .stubs()
        .will(returnValue(ock::mf::AscendSocType::ASCEND_950));
    InstallPeer2NetEidMock();
    MOCKER(&ock::mf::HybmStreamManager::GetThreadAclStream).stubs().will(returnValue(MOCK_STREAM));

    DeviceUrmaTransportManager manager;
    TransportOptions openOptions{};
    openOptions.rankId = 0;
    openOptions.rankCount = 3;
    openOptions.protocol = HYBM_DOP_TYPE_DEVICE_URMA;
    ASSERT_EQ(manager.OpenDevice(openOptions), BM_OK);
    for (uint32_t peer = 1; peer <= 2; ++peer) {
        HybmTransPrepareOptions prep{};
        TransportRankPrepareInfo pi{};
        auto pd = MakeEndpointDesc();
        pd.protocol = UrmaProtocol::UBC_CTP;
        pd.type = COMM_ADDR_TYPE_IP_V6;
        pi.privateData = MakePrivateData(pd);
        pi.memKeys = {MakeImportKeyWithFlag(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG)};
        prep.options.emplace(peer, std::move(pi));
        ASSERT_EQ(manager.Prepare(prep), BM_OK);
    }

    DeviceUrmaTransportManager::LocalRegistration localReg{};
    localReg.mr.addr = MOCK_LOCAL_ADDR;
    localReg.mr.size = 0x2000U;
    localReg.mr.flags = REG_MR_FLAG_DRAM;
    localReg.deviceVa = 0;
    manager.localRegistrations_.emplace(MOCK_LOCAL_ADDR, localReg);

    // Launch transfers on two different ranks from same thread (same context)
    EXPECT_EQ(manager.ReadRemoteAsync(1, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    EXPECT_EQ(manager.ReadRemoteAsync(2, MOCK_LOCAL_ADDR + 0x100U, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);

    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    auto *ctx = &DeviceUrmaTransportManager::GetTlsContext();
    ASSERT_NE(ctx, nullptr);
    EXPECT_EQ(ctx->pendingTransfers.size(), 2U);
    auto *rankOneNotify = manager.notifyPoolSlots_[ctx->pendingTransfers[0].notifyPoolIndex];
    auto *rankTwoNotify = manager.notifyPoolSlots_[ctx->pendingTransfers[1].notifyPoolIndex];
    ASSERT_NE(rankOneNotify, nullptr);
    ASSERT_NE(rankTwoNotify, nullptr);
    EXPECT_NE(rankOneNotify, rankTwoNotify);

    // Synchronize rank 1 clears only rank 1's pending; rank 2 remains
    EXPECT_EQ(manager.Synchronize(1), BM_OK);
    ExpectNotifyReusable(manager, rankOneNotify);
    EXPECT_EQ(ctx->pendingTransfers.size(), 1U);
    EXPECT_EQ(ctx->pendingTransfers[0].rankId, 2U);

    // Synchronize rank 2 clears the remaining pending
    EXPECT_EQ(manager.Synchronize(2), BM_OK);
    ExpectNotifyReusable(manager, rankTwoNotify);
    EXPECT_TRUE(ctx->pendingTransfers.empty());
    manager.localRegistrations_.clear();
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, LaunchFailureKeepsReusableBufferUntilClose)
{
    TlsContextGuard tlsContextGuard;
    EnvVarGuard envGuard("ASCEND_HOME_PATH");
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    RtDevResFnGuard rtGuard;
    MockcppScope mockcpp;
    PrepareKernelJson();
    InstallOpenDeviceMocks();
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommMemImport = MockHcommMemImport;
    DlHcommApi::gHcommMemUnimport = MockHcommMemUnimport;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;
    MOCKER_CPP(&ock::mf::AscendApiImpl::GetSocName, ock::mf::AscendSocType(*)(ock::mf::AscendApiImpl *))
        .stubs()
        .will(returnValue(ock::mf::AscendSocType::ASCEND_950));
    InstallPeer2NetEidMock();
    MOCKER(&ock::mf::HybmStreamManager::GetThreadAclStream).stubs().will(returnValue(MOCK_STREAM));
    // Make kernel launch fail
    AscendRtApi().pAclrtKernelArgsInit_ = MockAclrtKernelArgsInit;
    AscendRtApi().pAclrtKernelArgsAppend_ = MockAclrtKernelArgsAppend;
    AscendRtApi().pAclrtKernelArgsFinalize_ = [](aclrtArgsHandle) { return BM_ERROR; };

    DeviceUrmaTransportManager manager;
    TransportOptions openOptions{};
    openOptions.rankId = 0;
    openOptions.rankCount = 2;
    openOptions.protocol = HYBM_DOP_TYPE_DEVICE_URMA;
    ASSERT_EQ(manager.OpenDevice(openOptions), BM_OK);
    HybmTransPrepareOptions prepareOptions{};
    TransportRankPrepareInfo info{};
    auto peerDesc = MakeEndpointDesc();
    peerDesc.protocol = UrmaProtocol::UBC_CTP;
    peerDesc.type = COMM_ADDR_TYPE_IP_V6;
    info.privateData = MakePrivateData(peerDesc);
    info.memKeys = {MakeImportKeyWithFlag(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG)};
    prepareOptions.options.emplace(1, std::move(info));
    ASSERT_EQ(manager.Prepare(prepareOptions), BM_OK);

    DeviceUrmaTransportManager::LocalRegistration localReg{};
    localReg.mr.addr = MOCK_LOCAL_ADDR;
    localReg.mr.size = MOCK_SIZE;
    localReg.mr.flags = REG_MR_FLAG_DRAM;
    localReg.deviceVa = 0;
    manager.localRegistrations_.emplace(MOCK_LOCAL_ADDR, localReg);

    // Launch failure removes the pending record but keeps the context-owned buffer for reuse.
    EXPECT_NE(manager.ReadRemoteAsync(1, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    auto *ctx = &DeviceUrmaTransportManager::GetTlsContext();
    ASSERT_NE(ctx, nullptr);
    EXPECT_TRUE(ctx->pendingTransfers.empty());
    EXPECT_NE(ctx->launchBuffers.base, nullptr);
    manager.localRegistrations_.clear();
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, LaunchFailureDefersReusableBufferRelease)
{
    TlsContextGuard tlsContextGuard;
    EnvVarGuard envGuard("ASCEND_HOME_PATH");
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    RtDevResFnGuard rtGuard;
    MockcppScope mockcpp;
    PrepareKernelJson();
    InstallOpenDeviceMocks();
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommMemImport = MockHcommMemImport;
    DlHcommApi::gHcommMemUnimport = MockHcommMemUnimport;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;
    MOCKER_CPP(&ock::mf::AscendApiImpl::GetSocName, ock::mf::AscendSocType(*)(ock::mf::AscendApiImpl *))
        .stubs()
        .will(returnValue(ock::mf::AscendSocType::ASCEND_950));
    InstallPeer2NetEidMock();
    MOCKER(&ock::mf::HybmStreamManager::GetThreadAclStream).stubs().will(returnValue(MOCK_STREAM));
    // Make kernel launch fail. The context buffer must not be freed on this path.
    AscendRtApi().pAclrtKernelArgsInit_ = MockAclrtKernelArgsInit;
    AscendRtApi().pAclrtKernelArgsAppend_ = MockAclrtKernelArgsAppend;
    AscendRtApi().pAclrtKernelArgsFinalize_ = [](aclrtArgsHandle) { return BM_ERROR; };
    g_aclrtFreeCallCount = 0U;
    g_aclrtFreeFailAt = 1U;
    AscendRtApi().pAclrtFree_ = MockAclrtFreeAtCall;

    DeviceUrmaTransportManager manager;
    TransportOptions openOptions{};
    openOptions.rankId = 0;
    openOptions.rankCount = 2;
    openOptions.protocol = HYBM_DOP_TYPE_DEVICE_URMA;
    ASSERT_EQ(manager.OpenDevice(openOptions), BM_OK);
    HybmTransPrepareOptions prepareOptions{};
    TransportRankPrepareInfo info{};
    auto peerDesc = MakeEndpointDesc();
    peerDesc.protocol = UrmaProtocol::UBC_CTP;
    peerDesc.type = COMM_ADDR_TYPE_IP_V6;
    info.privateData = MakePrivateData(peerDesc);
    info.memKeys = {MakeImportKeyWithFlag(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG)};
    prepareOptions.options.emplace(1, std::move(info));
    ASSERT_EQ(manager.Prepare(prepareOptions), BM_OK);

    DeviceUrmaTransportManager::LocalRegistration localReg{};
    localReg.mr.addr = MOCK_LOCAL_ADDR;
    localReg.mr.size = MOCK_SIZE;
    localReg.mr.flags = REG_MR_FLAG_DRAM;
    localReg.deviceVa = 0;
    manager.localRegistrations_.emplace(MOCK_LOCAL_ADDR, localReg);

    EXPECT_NE(manager.ReadRemoteAsync(1, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    auto *ctx = &DeviceUrmaTransportManager::GetTlsContext();
    ASSERT_NE(ctx, nullptr);
    EXPECT_TRUE(ctx->pendingTransfers.empty());
    EXPECT_NE(ctx->launchBuffers.base, nullptr);
    EXPECT_EQ(g_aclrtFreeCallCount, 0U);

    AscendRtApi().pAclrtFree_ = MockAclrtFreeOk;
    EXPECT_EQ(manager.Synchronize(1), BM_OK);
    manager.localRegistrations_.clear();
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, AclrtSynchronizeStreamFailureIsTerminal)
{
    TlsContextGuard tlsContextGuard;
    g_kernelLaunchCallCount = 0U;
    EnvVarGuard envGuard("ASCEND_HOME_PATH");
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    RtDevResFnGuard rtGuard;
    MockcppScope mockcpp;
    PrepareKernelJson();
    InstallOpenDeviceMocks();
    InstallKernelLaunchMocks();
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommMemImport = MockHcommMemImport;
    DlHcommApi::gHcommMemUnimport = MockHcommMemUnimport;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;
    MOCKER_CPP(&ock::mf::AscendApiImpl::GetSocName, ock::mf::AscendSocType(*)(ock::mf::AscendApiImpl *))
        .stubs()
        .will(returnValue(ock::mf::AscendSocType::ASCEND_950));
    InstallPeer2NetEidMock();
    MOCKER(&ock::mf::HybmStreamManager::GetThreadAclStream).stubs().will(returnValue(MOCK_STREAM));
    g_syncCallCount = 0;
    AscendRtApi().pAclrtSynchronizeStream_ = MockAclrtSynchronizeStreamFirstOkThenFail;

    DeviceUrmaTransportManager manager;
    TransportOptions openOptions{};
    openOptions.rankId = 0;
    openOptions.rankCount = 2;
    openOptions.protocol = HYBM_DOP_TYPE_DEVICE_URMA;
    ASSERT_EQ(manager.OpenDevice(openOptions), BM_OK);
    HybmTransPrepareOptions prepareOptions{};
    TransportRankPrepareInfo info{};
    auto peerDesc = MakeEndpointDesc();
    peerDesc.protocol = UrmaProtocol::UBC_CTP;
    peerDesc.type = COMM_ADDR_TYPE_IP_V6;
    info.privateData = MakePrivateData(peerDesc);
    info.memKeys = {MakeImportKeyWithFlag(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG)};
    prepareOptions.options.emplace(1, std::move(info));
    ASSERT_EQ(manager.Prepare(prepareOptions), BM_OK);

    DeviceUrmaTransportManager::LocalRegistration localReg{};
    localReg.mr.addr = MOCK_LOCAL_ADDR;
    localReg.mr.size = MOCK_SIZE;
    localReg.mr.flags = REG_MR_FLAG_DRAM;
    localReg.deviceVa = 0;
    manager.localRegistrations_.emplace(MOCK_LOCAL_ADDR, localReg);

    EXPECT_EQ(manager.ReadRemoteAsync(1, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    auto *ctx = &DeviceUrmaTransportManager::GetTlsContext();
    ASSERT_NE(ctx, nullptr);
    EXPECT_EQ(ctx->pendingTransfers.size(), 1U);
    EXPECT_TRUE(ctx->pendingTransfers[0].inFlight);

    // Sync failure retains inFlight
    EXPECT_NE(manager.Synchronize(1), BM_OK);
    ASSERT_EQ(ctx->pendingTransfers.size(), 1U);
    EXPECT_TRUE(ctx->pendingTransfers[0].inFlight);
    EXPECT_EQ(ctx->pendingTransfers[0U].notifyPoolIndex, UINT32_MAX);
    auto *leasedNotify = manager.notifyPoolSlots_[0U];
    ASSERT_NE(leasedNotify, nullptr);
    const uint32_t launchCountAfterFailure = g_kernelLaunchCallCount;

    // The failed marker's notify stays quarantined and no fallback kernel is launched.
    AscendRtApi().pAclrtSynchronizeStream_ = MockAclrtSynchronizeStream;
    EXPECT_EQ(manager.Synchronize(1), BM_ERROR);
    EXPECT_EQ(ctx->pendingTransfers.size(), 1U);
    EXPECT_EQ(g_kernelLaunchCallCount, launchCountAfterFailure);
    ASSERT_EQ(manager.notifyPoolSize_.load(), 1U);
    EXPECT_EQ(manager.notifyPoolSlots_[0U], leasedNotify);
    manager.localRegistrations_.clear();
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, PreSubmittedMarkerSyncDoesNotLaunchKernel)
{
    constexpr uint32_t CONST_REMOTE_RANK = 1U;
    DeviceTestFixture fix;
    fix.InstallAll();
    g_kernelLaunchCallCount = 0U;
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_DRAM, 0U);

    ASSERT_EQ(manager.ReadRemoteAsync(CONST_REMOTE_RANK, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    auto *ctx = &DeviceUrmaTransportManager::GetTlsContext();
    ASSERT_NE(ctx, nullptr);
    auto *leasedNotify = manager.notifyPoolSlots_[0];
    ASSERT_NE(leasedNotify, nullptr);
    ASSERT_EQ(g_kernelLaunchCallCount, 1U);
    AscendRtApi().pAclrtMalloc_ = MockAclrtMallocFail;
    EXPECT_EQ(manager.Synchronize(CONST_REMOTE_RANK), BM_OK);
    EXPECT_EQ(g_kernelLaunchCallCount, 1U);
    EXPECT_TRUE(ctx->pendingTransfers.empty());
    ExpectNotifyReusable(manager, leasedNotify);
    AscendRtApi().pAclrtMalloc_ = MockAclrtMallocOk;
    fix.CleanupAndClose(manager);
}

TEST(DeviceUrmaTransportManagerTest, WaitStreamFailureQuarantinesNotifyUntilClose)
{
    constexpr uint32_t CONST_REMOTE_RANK = 1U;
    constexpr uint32_t WAIT_STREAM_SYNC_CALL = 2U;
    DeviceTestFixture fix;
    fix.InstallAll();
    g_kernelLaunchCallCount = 0U;
    g_waitAndResetCallCount = 0U;
    g_streamSyncCallCount = 0U;
    g_streamSyncFailAt = WAIT_STREAM_SYNC_CALL;
    AscendRtApi().pAclrtWaitAndResetNotify_ = MockAclrtWaitAndResetNotifyCounting;
    AscendRtApi().pAclrtSynchronizeStream_ = MockAclrtSynchronizeStreamAtCall;
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_DRAM, 0U);

    ASSERT_EQ(manager.ReadRemoteAsync(CONST_REMOTE_RANK, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    auto *ctx = &DeviceUrmaTransportManager::GetTlsContext();
    ASSERT_NE(ctx, nullptr);
    auto *leasedNotify = manager.notifyPoolSlots_[0U];
    ASSERT_NE(leasedNotify, nullptr);
    EXPECT_NE(manager.Synchronize(CONST_REMOTE_RANK), BM_OK);
    const uint32_t launchCountAfterFailure = g_kernelLaunchCallCount;
    EXPECT_EQ(g_waitAndResetCallCount, 1U);
    ASSERT_EQ(ctx->pendingTransfers.size(), 1U);
    EXPECT_EQ(ctx->pendingTransfers[0U].notifyPoolIndex, UINT32_MAX);

    AscendRtApi().pAclrtSynchronizeStream_ = MockAclrtSynchronizeStream;
    EXPECT_EQ(manager.Synchronize(CONST_REMOTE_RANK), BM_ERROR);
    EXPECT_EQ(g_waitAndResetCallCount, 1U);
    EXPECT_EQ(g_kernelLaunchCallCount, launchCountAfterFailure);
    ASSERT_EQ(manager.notifyPoolSize_.load(), 1U);
    EXPECT_EQ(manager.notifyPoolSlots_[0U], leasedNotify);
    fix.CleanupAndClose(manager);
}

TEST(DeviceUrmaTransportManagerTest, SynchronizeKeepsContextBufferForReuse)
{
    constexpr uint32_t CONST_REMOTE_RANK = 1U;
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_DRAM, 0U);

    ASSERT_EQ(manager.ReadRemoteAsync(CONST_REMOTE_RANK, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    auto *ctx = &DeviceUrmaTransportManager::GetTlsContext();
    ASSERT_NE(ctx, nullptr);
    auto *leasedNotify = manager.notifyPoolSlots_[0];
    ASSERT_NE(leasedNotify, nullptr);
    void *launchBufferBase = ctx->launchBuffers.base;
    ASSERT_NE(launchBufferBase, nullptr);
    g_aclrtFreeCallCount = 0U;
    g_aclrtFreeFailAt = 1U;
    AscendRtApi().pAclrtFree_ = MockAclrtFreeAtCall;
    EXPECT_EQ(manager.Synchronize(CONST_REMOTE_RANK), BM_OK);
    EXPECT_TRUE(ctx->pendingTransfers.empty());
    EXPECT_EQ(ctx->launchBuffers.base, launchBufferBase);
    EXPECT_EQ(g_aclrtFreeCallCount, 0U);
    ExpectNotifyReusable(manager, leasedNotify);
    AscendRtApi().pAclrtMalloc_ = MockAclrtMallocFail;
    EXPECT_EQ(manager.ReadRemoteAsync(CONST_REMOTE_RANK, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    EXPECT_EQ(ctx->launchBuffers.base, launchBufferBase);
    EXPECT_EQ(manager.Synchronize(CONST_REMOTE_RANK), BM_OK);
    AscendRtApi().pAclrtMalloc_ = MockAclrtMallocOk;
    AscendRtApi().pAclrtFree_ = MockAclrtFreeOk;
    fix.CleanupAndClose(manager);
}

// ============================================================================
// DeviceUrmaTransportManager tests — supplemental validation & edge cases
// ============================================================================

TEST(DeviceUrmaTransportManagerTest, GetPrivateDataBeforeEndpointReadyReturnsEmpty)
{
    DeviceUrmaTransportManager manager;
    // localEndpoint_ is null by default — GetPrivateData must not crash
    const auto data = manager.GetPrivateData();
    // Expect empty key (all zeros) — peer will reject with magic mismatch
    bool allZero = true;
    for (const auto &k : data.key.keys) {
        if (k != 0) {
            allZero = false;
            break;
        }
    }
    EXPECT_TRUE(allZero);
}

TEST(DeviceUrmaTransportManagerTest, GetPrivateDataContainsValidEndpointDesc)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;

    DeviceUrmaTransportManager manager;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    const auto expectedDesc = MakeEndpointDesc();
    manager.localEndpointDesc_.push_back(expectedDesc);
    manager.opened_ = true;

    const auto data = manager.GetPrivateData();
    const auto *raw = data.key.ByteData();
    // Check header (magic=0xA5FAC003, version=2, payloadLen=sizeof(UrmaEndpointDesc))
    uint32_t magic = 0;
    uint16_t version = 0;
    uint16_t payloadLen = 0;
    std::memcpy(&magic, raw, sizeof(magic));
    std::memcpy(&version, raw + sizeof(magic), sizeof(version));
    std::memcpy(&payloadLen, raw + sizeof(magic) + sizeof(version), sizeof(payloadLen));
    EXPECT_EQ(magic, 0xA5FAC003U);
    EXPECT_EQ(version, 2U);
    EXPECT_EQ(payloadLen, sizeof(UrmaEndpointDesc));

    // Check payload matches expectedDesc
    UrmaEndpointDesc decodedDesc{};
    std::memcpy(&decodedDesc, raw + sizeof(uint32_t) + sizeof(uint16_t) + sizeof(uint16_t), sizeof(UrmaEndpointDesc));
    EXPECT_EQ(decodedDesc.devPhyId, expectedDesc.devPhyId);
    EXPECT_EQ(decodedDesc.superDevId, expectedDesc.superDevId);
    EXPECT_EQ(decodedDesc.serverIdx, expectedDesc.serverIdx);
    EXPECT_EQ(decodedDesc.superPodIdx, expectedDesc.superPodIdx);
    EXPECT_EQ(decodedDesc.protocol, expectedDesc.protocol);
    EXPECT_EQ(decodedDesc.type, expectedDesc.type);
    EXPECT_EQ(std::memcmp(decodedDesc.raws, expectedDesc.raws, sizeof(decodedDesc.raws)), 0);
}

TEST(DeviceUrmaTransportManagerTest, ReadRemoteNotOpenedFails)
{
    DeviceUrmaTransportManager manager;
    EXPECT_NE(manager.ReadRemote(0, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, WriteRemoteNotOpenedFails)
{
    DeviceUrmaTransportManager manager;
    EXPECT_NE(manager.WriteRemote(0, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, RegisterMemoryRegionNotOpenedFails)
{
    DeviceUrmaTransportManager manager;
    TransportMemoryRegion mr{};
    mr.addr = MOCK_LOCAL_ADDR;
    mr.size = MOCK_SIZE;
    mr.flags = REG_MR_FLAG_DRAM;
    EXPECT_NE(manager.RegisterMemoryRegion(mr), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, UnregisterMemoryRegionUnknownAddrSucceeds)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    // UnregisterMemoryRegion for unknown addr should return BM_OK (no-op with warning)
    EXPECT_EQ(manager.UnregisterMemoryRegion(MOCK_LOCAL_ADDR), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, CloseDeviceNotOpenedSucceeds)
{
    DeviceUrmaTransportManager manager;
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, PrepareFailsOnBadPrivateDataMagic)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    // Private data with wrong magic
    TransportPrivateData badData{};
    badData.key.keys.assign(1, 0xDEADBEEFU);
    auto key = MakeImportKey(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG);
    HybmTransPrepareOptions options{};
    TransportRankPrepareInfo info{};
    info.nic = "tcp://127.0.0.1:8000";
    info.privateData = badData;
    info.memKeys = {key};
    options.options.emplace(1, std::move(info));

    EXPECT_NE(manager.Prepare(options), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, RegisterMemoryRegionInvalidFlagsFails)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);

    // DRAM | HBM flags simultaneously — IsSupportedMemoryFlags returns false
    TransportMemoryRegion mr{};
    mr.addr = MOCK_LOCAL_ADDR;
    mr.size = MOCK_SIZE;
    mr.flags = REG_MR_FLAG_DRAM | REG_MR_FLAG_HBM;
    EXPECT_NE(manager.RegisterMemoryRegion(mr), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, RegisterMemoryRegionTracksRefCountAndQueryMemoryKeyExportsFlag)
{
    AclFnGuard aclGuard;
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommMemReg = MockHcommMemRegAny;
    DlHcommApi::gHcommMemUnreg = MockHcommMemUnregAny;
    DlHcommApi::gHcommMemExport = MockHcommMemExportAny;
    AscendRtApi().pAclrtFree_ = MockAclrtFreeOk;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.deviceMarkerHcommHandle_.push_back(MOCK_FLAG_HANDLE);
    manager.deviceMarkerPtr_ = std::malloc(sizeof(int64_t));
    ASSERT_NE(manager.deviceMarkerPtr_, nullptr);
    manager.deviceMarkerSize_ = sizeof(int64_t);

    TransportMemoryRegion mr{};
    mr.addr = MOCK_LOCAL_ADDR;
    mr.size = MOCK_SIZE;
    mr.flags = REG_MR_FLAG_DRAM;
    EXPECT_EQ(manager.RegisterMemoryRegion(mr), BM_OK);
    EXPECT_EQ(manager.RegisterMemoryRegion(mr), BM_OK);
    auto conflict = mr;
    conflict.size = MOCK_SIZE + 1U;
    EXPECT_EQ(manager.RegisterMemoryRegion(conflict), BM_ERROR);
    ASSERT_EQ(manager.localRegistrations_.size(), 1U);
    EXPECT_EQ(manager.localRegistrations_[MOCK_LOCAL_ADDR].refCount, 2U);
    EXPECT_TRUE(manager.QueryHasRegistered(MOCK_LOCAL_ADDR + 0x10U, 0x20U));

    TransportMemoryKey key{};
    EXPECT_EQ(manager.QueryMemoryKey(MOCK_LOCAL_ADDR, key), BM_OK);
    EXPECT_EQ(key.keys[0], URMA_EXPORT_DESC_MAGIC);
    EXPECT_EQ(key.keys[1], MOCK_LOCAL_ADDR);
    constexpr uint32_t HEADER_SLOTS = DEVICE_URMA_EXPORT_KEY_HEADER_SLOTS;
    UrmaExportDesc exportDesc{};
    std::memcpy(&exportDesc, reinterpret_cast<uint8_t *>(&key.keys[HEADER_SLOTS]), sizeof(exportDesc));
    EXPECT_EQ(exportDesc.deviceMarkerDescLen, MOCK_HCOMM_DESC_LEN);

    EXPECT_EQ(manager.UnregisterMemoryRegion(MOCK_LOCAL_ADDR), BM_OK);
    ASSERT_EQ(manager.localRegistrations_.size(), 1U);
    EXPECT_EQ(manager.localRegistrations_[MOCK_LOCAL_ADDR].refCount, 1U);
    EXPECT_EQ(manager.UnregisterMemoryRegion(MOCK_LOCAL_ADDR), BM_OK);
    EXPECT_TRUE(manager.localRegistrations_.empty());
    // Free manually allocated deviceMarkerPtr_, then nullify handles set directly
    // (not via HcommMemReg) to avoid double-cleanup in destructor.
    (void)VendorApi::Api()->Free(manager.deviceMarkerPtr_);
    manager.deviceMarkerHcommHandle_[0] = nullptr;
    manager.deviceMarkerHcommHandle_.clear();
    manager.deviceMarkerPtr_ = nullptr;
}

TEST(DeviceUrmaTransportManagerTest, RegisterMemoryRegionPropagatesHcommRegFailure)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommMemReg = MockHcommMemRegFailAny;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);

    TransportMemoryRegion mr{};
    mr.addr = MOCK_LOCAL_ADDR;
    mr.size = MOCK_SIZE;
    mr.flags = REG_MR_FLAG_DRAM;
    EXPECT_EQ(manager.RegisterMemoryRegion(mr), BM_DL_FUNCTION_FAILED);
    EXPECT_TRUE(manager.localRegistrations_.empty());
}

TEST(DeviceUrmaTransportManagerTest, RegisterMemoryRegionRollsBackEarlierEndpointOnFailure)
{
    DlHcommApiFnGuard guard;
    constexpr uintptr_t FAILING_ENDPOINT_VALUE = 0xA510UL;
    constexpr int32_t FIRST_LOCAL_ID = 0;
    constexpr int32_t SECOND_LOCAL_ID = 1;
    DlHcommApi::gHcommEndpointDestroy = [](EndpointHandle) { return BM_OK; };
    DlHcommApi::gHcommMemReg = [](EndpointHandle endpoint, const char *, const HcommCommMem *, HcommMemHandle *handle) {
        if (endpoint != MOCK_ENDPOINT) {
            return BM_ERROR;
        }
        *handle = MOCK_MEM_HANDLE;
        return BM_OK;
    };
    g_memUnregCallCount = 0U;
    DlHcommApi::gHcommMemUnreg = [](EndpointHandle endpoint, HcommMemHandle handle) {
        EXPECT_EQ(endpoint, MOCK_ENDPOINT);
        EXPECT_EQ(handle, MOCK_MEM_HANDLE);
        g_memUnregCallCount++;
        return BM_OK;
    };

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.localEndpoint_ = {MOCK_ENDPOINT, reinterpret_cast<EndpointHandle>(FAILING_ENDPOINT_VALUE)};
    manager.localIds_ = {FIRST_LOCAL_ID, SECOND_LOCAL_ID};
    TransportMemoryRegion mr{};
    mr.addr = MOCK_LOCAL_ADDR;
    mr.size = MOCK_SIZE;
    mr.flags = REG_MR_FLAG_HBM;

    EXPECT_EQ(manager.RegisterMemoryRegion(mr), BM_DL_FUNCTION_FAILED);
    EXPECT_EQ(g_memUnregCallCount, 1U);
    EXPECT_TRUE(manager.localRegistrations_.empty());
    EXPECT_TRUE(manager.hcommApi_.memEntries_.empty());
    EXPECT_TRUE(manager.hcommApi_.tagIndex_.empty());

    manager.localEndpoint_.pop_back();
    manager.localIds_.pop_back();
    ASSERT_EQ(manager.RegisterMemoryRegion(mr), BM_OK);
    EXPECT_EQ(manager.UnregisterMemoryRegion(mr.addr), BM_OK);
    EXPECT_EQ(g_memUnregCallCount, 2U);
    EXPECT_TRUE(manager.hcommApi_.memEntries_.empty());
    EXPECT_TRUE(manager.hcommApi_.tagIndex_.empty());
}

TEST(DeviceUrmaTransportManagerTest, RegisterMemoryRegionRejectsInvalidRangesAndMissingEndpoint)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankCount_ = 2;

    TransportMemoryRegion mr{};
    mr.addr = MOCK_LOCAL_ADDR;
    mr.size = MOCK_SIZE;
    mr.flags = REG_MR_FLAG_DRAM;
    EXPECT_EQ(manager.RegisterMemoryRegion(mr), BM_NOT_INITIALIZED);

    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);

    mr.addr = 0;
    EXPECT_EQ(manager.RegisterMemoryRegion(mr), BM_INVALID_PARAM);
    mr.addr = MOCK_LOCAL_ADDR;
    mr.size = 0;
    EXPECT_EQ(manager.RegisterMemoryRegion(mr), BM_INVALID_PARAM);
    mr.addr = UINT64_MAX;
    mr.size = 2;
    EXPECT_EQ(manager.RegisterMemoryRegion(mr), BM_INVALID_PARAM);
}

TEST(DeviceUrmaTransportManagerTest, QueryMemoryKeyFailsWhenFlagHandleMissing)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommMemReg = MockHcommMemRegAny;
    DlHcommApi::gHcommMemUnreg = MockHcommMemUnregAny;
    DlHcommApi::gHcommMemExport = MockHcommMemExportAny;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);

    TransportMemoryRegion mr{};
    mr.addr = MOCK_LOCAL_ADDR;
    mr.size = MOCK_SIZE;
    mr.flags = REG_MR_FLAG_DRAM;
    ASSERT_EQ(manager.RegisterMemoryRegion(mr), BM_OK);

    TransportMemoryKey key{};
    EXPECT_EQ(manager.QueryMemoryKey(MOCK_LOCAL_ADDR, key), BM_ERROR);
}

TEST(DeviceUrmaTransportManagerTest, QueryMemoryKeyFailsWhenFlagExportFails)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommMemReg = MockHcommMemRegAny;
    DlHcommApi::gHcommMemUnreg = MockHcommMemUnregAny;
    DlHcommApi::gHcommMemExport = MockHcommMemExportSecondFails;

    g_memExportCallCount = 0;
    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.deviceMarkerHcommHandle_.push_back(MOCK_FLAG_HANDLE);

    TransportMemoryRegion mr{};
    mr.addr = MOCK_LOCAL_ADDR;
    mr.size = MOCK_SIZE;
    mr.flags = REG_MR_FLAG_DRAM;
    ASSERT_EQ(manager.RegisterMemoryRegion(mr), BM_OK);

    TransportMemoryKey key{};
    EXPECT_EQ(manager.QueryMemoryKey(MOCK_LOCAL_ADDR, key), BM_DL_FUNCTION_FAILED);
    manager.deviceMarkerHcommHandle_[0] = nullptr;
    manager.deviceMarkerHcommHandle_.clear();
}

TEST(DeviceUrmaTransportManagerTest, QueryMemoryKeyRejectsOversizedExportPayload)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommMemReg = MockHcommMemRegAny;
    DlHcommApi::gHcommMemUnreg = MockHcommMemUnregAny;
    DlHcommApi::gHcommMemExport = MockHcommMemExportOversized;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    manager.deviceMarkerHcommHandle_.push_back(MOCK_FLAG_HANDLE);

    TransportMemoryRegion mr{MOCK_LOCAL_ADDR, MOCK_SIZE, ock::mf::transport::REG_MR_ACCESS_FLAG_BOTH_READ_WRITE,
                             REG_MR_FLAG_DRAM};
    ASSERT_EQ(manager.RegisterMemoryRegion(mr), BM_OK);

    TransportMemoryKey key{};
    EXPECT_EQ(manager.QueryMemoryKey(MOCK_LOCAL_ADDR, key), BM_ERROR);
    manager.deviceMarkerHcommHandle_[0] = nullptr;
    manager.deviceMarkerHcommHandle_.clear();
}

TEST(DeviceUrmaTransportManagerTest, UpdateMemoryKeyRewritesAddressWhenProvided)
{
    DeviceUrmaTransportManager manager;
    TransportMemoryKey key{};
    key.ResizeWords(DEVICE_URMA_MAX_EXPORT_KEY_LENGTH);
    manager.UpdateMemoryKey(key, reinterpret_cast<void *>(MOCK_REMOTE_ADDR));
    EXPECT_EQ(key.keys[1], MOCK_REMOTE_ADDR);

    manager.UpdateMemoryKey(key, nullptr);
    EXPECT_EQ(key.keys[1], MOCK_REMOTE_ADDR);
}

TEST(DeviceUrmaTransportManagerTest, ImportRemoteMemKeysImportsFlagAndSkipsDuplicateMemTag)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommMemImport = MockHcommMemImport;
    DlHcommApi::gHcommMemUnimport = MockHcommMemUnimport;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    auto &state = manager.remoteRanks_[1];
    state.remoteEndpointDesc = MakeEndpointDesc();
    auto key = MakeImportKeyWithFlag(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG);
    EXPECT_EQ(manager.ImportRemoteMemKeysLocked(1, state, {key}), BM_OK);
    EXPECT_EQ(manager.ImportRemoteMemKeysLocked(1, state, {key}), BM_OK);
    ASSERT_EQ(state.imports.size(), 1U);
    EXPECT_EQ(state.imports.front().memTag, MOCK_MEM_TAG);
    EXPECT_EQ(state.remoteFlagAddr, MOCK_REMOTE_ADDR);
    EXPECT_EQ(state.remoteFlagSize, MOCK_SIZE);
    EXPECT_EQ(state.remoteFlagDescBytes.size(), MOCK_HCOMM_DESC_LEN);
}

TEST(DeviceUrmaTransportManagerTest, ImportRemoteMemKeysSkipsEmptyKey)
{
    DeviceUrmaTransportManager manager;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);

    auto &state = manager.remoteRanks_[1];
    TransportMemoryKey emptyKey{};
    EXPECT_EQ(manager.ImportRemoteMemKeysLocked(1, state, {emptyKey}), BM_OK);
    EXPECT_TRUE(state.imports.empty());
}

TEST(DeviceUrmaTransportManagerTest, ImportRemoteMemKeysRejectsBadInputsAndProtocolMismatch)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommMemImport = MockHcommMemImport;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());
    ASSERT_NE(manager.localEndpoint_[0], nullptr);

    auto &state = manager.remoteRanks_[1];
    state.remoteEndpointDesc = MakeEndpointDesc();

    auto badMagic = MakeImportKey(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG);
    badMagic.keys[0] = 0;
    EXPECT_EQ(manager.ImportRemoteMemKeysLocked(1, state, {badMagic}), BM_INVALID_PARAM);

    auto zeroAddr = MakeImportKey(0, MOCK_SIZE, MOCK_MEM_TAG);
    EXPECT_EQ(manager.ImportRemoteMemKeysLocked(1, state, {zeroAddr}), BM_INVALID_PARAM);

    auto badPayload = MakeImportKey(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG);
    auto *payload = reinterpret_cast<uint8_t *>(&badPayload.keys[DEVICE_URMA_EXPORT_KEY_HEADER_SLOTS]);
    UrmaExportDesc exportDesc{};
    std::memcpy(&exportDesc, payload, sizeof(exportDesc));
    exportDesc.hcommDescLen = 0;
    std::memcpy(payload, &exportDesc, sizeof(exportDesc));
    EXPECT_EQ(manager.ImportRemoteMemKeysLocked(1, state, {badPayload}), BM_INVALID_PARAM);

    state.remoteEndpointDesc.protocol = UrmaProtocol::ROCE;
    auto goodKey = MakeImportKey(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG);
    EXPECT_EQ(manager.ImportRemoteMemKeysLocked(1, state, {goodKey}), BM_INVALID_PARAM);
}

TEST(DeviceUrmaTransportManagerTest, ImportRemoteMemKeysRejectsMalformedPayloadsAndFlagImportFailures)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommMemImport = MockHcommMemImport;
    DlHcommApi::gHcommMemUnimport = MockHcommMemUnimport;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);
    manager.localEndpointDesc_.push_back(MakeEndpointDesc());

    auto &state = manager.remoteRanks_[1];
    state.remoteEndpointDesc = MakeEndpointDesc();

    auto badDescMagic = MakeImportKey(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG);
    auto *payload = reinterpret_cast<uint8_t *>(&badDescMagic.keys[DEVICE_URMA_EXPORT_KEY_HEADER_SLOTS]);
    UrmaExportDesc exportDesc{};
    std::memcpy(&exportDesc, payload, sizeof(exportDesc));
    exportDesc.magic = 0;
    std::memcpy(payload, &exportDesc, sizeof(exportDesc));
    EXPECT_EQ(manager.ImportRemoteMemKeysLocked(1, state, {badDescMagic}), BM_INVALID_PARAM);

    auto badHeaderSize = MakeImportKey(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG);
    payload = reinterpret_cast<uint8_t *>(&badHeaderSize.keys[DEVICE_URMA_EXPORT_KEY_HEADER_SLOTS]);
    std::memcpy(&exportDesc, payload, sizeof(exportDesc));
    exportDesc.headerSize = sizeof(UrmaExportDesc) + 1U;
    std::memcpy(payload, &exportDesc, sizeof(exportDesc));
    EXPECT_EQ(manager.ImportRemoteMemKeysLocked(1, state, {badHeaderSize}), BM_INVALID_PARAM);

    auto tooLarge = MakeImportKey(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG);
    payload = reinterpret_cast<uint8_t *>(&tooLarge.keys[DEVICE_URMA_EXPORT_KEY_HEADER_SLOTS]);
    std::memcpy(&exportDesc, payload, sizeof(exportDesc));
    exportDesc.hcommDescLen = static_cast<uint32_t>(tooLarge.ByteSize());
    exportDesc.deviceMarkerDescLen = 1U;
    std::memcpy(payload, &exportDesc, sizeof(exportDesc));
    EXPECT_EQ(manager.ImportRemoteMemKeysLocked(1, state, {tooLarge}), BM_INVALID_PARAM);

    g_memImportCallCount = 0;
    DlHcommApi::gHcommMemImport = MockHcommMemImportSecondFails;
    auto flagKey = MakeImportKeyWithFlag(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG);
    EXPECT_EQ(manager.ImportRemoteMemKeysLocked(1, state, {flagKey}), BM_DL_FUNCTION_FAILED);
    EXPECT_TRUE(state.imports.empty());
    EXPECT_TRUE(state.remoteFlagDescBytes.empty());

    g_memImportCallCount = 0;
    DlHcommApi::gHcommMemImport = MockHcommMemImportSecondInvalidType;
    EXPECT_EQ(manager.ImportRemoteMemKeysLocked(1, state, {flagKey}), BM_INVALID_PARAM);
    EXPECT_TRUE(state.imports.empty());
    EXPECT_TRUE(state.remoteFlagDescBytes.empty());
}

TEST(DeviceUrmaTransportManagerTest, RemoteIoZeroSizeAndFindRegistrationEdges)
{
    DeviceUrmaTransportManager manager;
    EXPECT_EQ(manager.ReadRemoteAsync(1, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, 0), BM_OK);

    manager.opened_ = true;
    manager.rankCount_ = 2;
    EXPECT_EQ(manager.FindLocalRegistrationLocked(0, MOCK_SIZE, nullptr), BM_INVALID_PARAM);
    EXPECT_EQ(manager.FindLocalRegistrationLocked(MOCK_LOCAL_ADDR, 0, nullptr), BM_INVALID_PARAM);
    EXPECT_EQ(manager.FindLocalRegistrationLocked(UINT64_MAX, 2, nullptr), BM_INVALID_PARAM);
    EXPECT_EQ(manager.FindRemoteRegistrationLocked(2, MOCK_REMOTE_ADDR, MOCK_SIZE, nullptr), BM_NOT_CONNECTED);
    EXPECT_EQ(manager.FindRemoteRegistrationLocked(2, MOCK_REMOTE_ADDR, 0, nullptr), BM_NOT_CONNECTED);
    manager.remoteRanks_.try_emplace(1);
    EXPECT_EQ(manager.FindRemoteRegistrationLocked(1, UINT64_MAX, 2, nullptr), BM_INVALID_PARAM);
}

TEST(DeviceUrmaTransportManagerTest, LocalRegistrationLookupHandlesRanges)
{
    DeviceUrmaTransportManager manager;
    EXPECT_FALSE(manager.QueryHasRegistered(MOCK_LOCAL_ADDR, MOCK_SIZE));

    auto &registration = manager.localRegistrations_[MOCK_LOCAL_ADDR];
    registration.mr.addr = MOCK_LOCAL_ADDR;
    registration.mr.size = MOCK_SIZE;
    DeviceUrmaTransportManager::LocalRegistration found{};
    EXPECT_EQ(manager.FindLocalRegistrationLocked(MOCK_LOCAL_ADDR, MOCK_SIZE, &found), BM_OK);
    EXPECT_EQ(found.mr.addr, MOCK_LOCAL_ADDR);
    EXPECT_EQ(found.mr.size, MOCK_SIZE);
    EXPECT_TRUE(manager.QueryHasRegistered(MOCK_LOCAL_ADDR + MOCK_SIZE - 1, 1));
    EXPECT_EQ(manager.FindLocalRegistrationLocked(MOCK_LOCAL_ADDR - 1, 1, nullptr), BM_INVALID_PARAM);
    EXPECT_EQ(manager.FindLocalRegistrationLocked(MOCK_LOCAL_ADDR + MOCK_SIZE, 1, nullptr), BM_INVALID_PARAM);
    EXPECT_EQ(manager.FindLocalRegistrationLocked(MOCK_LOCAL_ADDR + MOCK_SIZE - 1, 2, nullptr), BM_INVALID_PARAM);
    EXPECT_EQ(manager.FindLocalRegistrationLocked(UINT64_MAX, 2, nullptr), BM_INVALID_PARAM);
    EXPECT_FALSE(manager.QueryHasRegistered(MOCK_LOCAL_ADDR + MOCK_SIZE, 1));
    EXPECT_FALSE(manager.QueryHasRegistered(UINT64_MAX, 2));

    uint64_t correctedAddr = 0;
    EXPECT_EQ(manager.CorrectLocalRegAddressLocked(MOCK_LOCAL_ADDR + MOCK_SIZE, 1, correctedAddr), BM_INVALID_PARAM);
    EXPECT_EQ(correctedAddr, MOCK_LOCAL_ADDR + MOCK_SIZE);
    manager.opened_ = true;
    TransportMemoryKey key{};
    EXPECT_EQ(manager.QueryMemoryKey(MOCK_LOCAL_ADDR + MOCK_SIZE, key), BM_INVALID_PARAM);

    registration.unregistering = true;
    EXPECT_EQ(manager.FindLocalRegistrationLocked(MOCK_LOCAL_ADDR, MOCK_SIZE, nullptr), BM_ERROR);
    EXPECT_FALSE(manager.QueryHasRegistered(MOCK_LOCAL_ADDR, MOCK_SIZE));
    EXPECT_EQ(manager.CorrectLocalRegAddressLocked(MOCK_LOCAL_ADDR, MOCK_SIZE, correctedAddr), BM_ERROR);
    EXPECT_EQ(manager.QueryMemoryKey(MOCK_LOCAL_ADDR, key), BM_ERROR);
    registration.unregistering = false;
    manager.cleanupFailed_ = true;
    EXPECT_FALSE(manager.QueryHasRegistered(MOCK_LOCAL_ADDR, MOCK_SIZE));
}

TEST(DeviceUrmaTransportManagerTest, FindRemoteRegistrationReturnsStoredRegistration)
{
    constexpr uint32_t CONST_REMOTE_RANK = 1U;
    DeviceUrmaTransportManager manager;
    auto &imports = manager.remoteRanks_[CONST_REMOTE_RANK].imports;
    DeviceUrmaTransportManager::RemoteRegistration registration{};
    registration.addr = MOCK_REMOTE_ADDR;
    registration.size = MOCK_SIZE;
    registration.descBytes.assign(MOCK_HCOMM_DESC_LEN, 0U);
    imports.emplace_back(std::move(registration));

    const DeviceUrmaTransportManager::RemoteRegistration *found = nullptr;
    EXPECT_EQ(manager.FindRemoteRegistrationLocked(CONST_REMOTE_RANK, MOCK_REMOTE_ADDR, MOCK_SIZE, &found), BM_OK);
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found, &imports.front());
}

TEST(DeviceUrmaTransportManagerTest, SynchronizeNotConnectedFails)
{
    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    EXPECT_EQ(manager.Synchronize(1), BM_NOT_CONNECTED);
}

TEST(DeviceUrmaTransportManagerTest, LoadDeviceKernelGetsHandlesFromPreloadedBinary)
{
    AclFnGuard guard;
    AscendRtApi().pAclrtBinaryGetFunction_ = MockAclrtBinaryGetFunction;

    DeviceKernelNames names{};
    aclrtBinHandle binHandle = MOCK_BIN_HANDLE;
    DeviceFuncHandles handles{};
    names.funcTransfer = "HybmBatchTransfer";
    EXPECT_EQ(LoadDeviceKernelAndGetHandles(names, binHandle, handles), BM_OK);
    EXPECT_EQ(binHandle, MOCK_BIN_HANDLE);
    EXPECT_EQ(handles.batchTransfer, MOCK_WRITE_FUNC);
}

TEST(DeviceUrmaTransportManagerTest, LoadDeviceKernelUsesDefaultPathWhenBinaryAlreadyLoaded)
{
    EnvVarGuard envGuard("ASCEND_HOME_PATH");
    (void)unsetenv("ASCEND_HOME_PATH");
    AclFnGuard guard;
    AscendRtApi().pAclrtBinaryGetFunction_ = MockAclrtBinaryGetFunction;

    DeviceKernelNames names{};
    aclrtBinHandle binHandle = MOCK_BIN_HANDLE;
    DeviceFuncHandles handles{};
    names.funcTransfer = "HybmBatchTransfer";
    EXPECT_EQ(LoadDeviceKernelAndGetHandles(names, binHandle, handles), BM_OK);
    EXPECT_EQ(handles.batchTransfer, MOCK_WRITE_FUNC);
}

TEST(DeviceUrmaTransportManagerTest, LoadDeviceKernelRejectsMissingJsonAndBinaryLoadFailure)
{
    EnvVarGuard envGuard("ASCEND_HOME_PATH");
    AclFnGuard guard;
    const std::string missingBase =
        std::string(testing::TempDir()) + "missing_device_urma_kernel_" + std::to_string(getpid());
    (void)setenv("ASCEND_HOME_PATH", missingBase.c_str(), 1);

    DeviceKernelNames names{};
    aclrtBinHandle binHandle = nullptr;
    DeviceFuncHandles handles{};
    names.funcTransfer = "HybmBatchTransfer";
    EXPECT_EQ(LoadDeviceKernelAndGetHandles(names, binHandle, handles), BM_FILE_NOT_ACCESS);

    PrepareKernelJson();
    AscendRtApi().pAclrtBinaryLoadFromFile_ = MockAclrtBinaryLoadFromFileFail;
    EXPECT_EQ(LoadDeviceKernelAndGetHandles(names, binHandle, handles), BM_ERROR);
}

TEST(DeviceUrmaTransportManagerTest, LoadDeviceKernelPropagatesGetFunctionFailure)
{
    AclFnGuard guard;
    AscendRtApi().pAclrtBinaryGetFunction_ = MockAclrtBinaryGetFunctionFail;

    DeviceKernelNames names{};
    aclrtBinHandle binHandle = MOCK_BIN_HANDLE;
    DeviceFuncHandles handles{};
    names.funcTransfer = "HybmBatchTransfer";
    EXPECT_EQ(LoadDeviceKernelAndGetHandles(names, binHandle, handles), BM_ERROR);
}

TEST(DeviceUrmaTransportManagerTest, LoadDeviceKernelRejectsNullFuncAndNullReturnedHandle)
{
    AclFnGuard guard;

    DeviceKernelNames names{};
    aclrtBinHandle binHandle = MOCK_BIN_HANDLE;
    DeviceFuncHandles handles{};
    EXPECT_EQ(LoadDeviceKernelAndGetHandles(names, binHandle, handles), BM_OK);

    AscendRtApi().pAclrtBinaryGetFunction_ = MockAclrtBinaryGetFunctionNull;
    names.funcTransfer = "HybmBatchTransfer";
    EXPECT_EQ(LoadDeviceKernelAndGetHandles(names, binHandle, handles), BM_DL_FUNCTION_FAILED);
}

// ============================================================================
// DeviceUrmaTransportManager tests — DRAM DVA conversion in RegisterMemoryRegion
// ============================================================================

constexpr uint64_t MOCK_DRAM_HVA = 0xFFF000001000ULL;
constexpr uint64_t MOCK_DRAM_DVA = 0x124000000000ULL;
constexpr uint64_t MOCK_DRAM_SIZE = 0x100000ULL;

struct VaManagerGuard {
    ~VaManagerGuard()
    {
        HybmVaManager::GetInstance().ClearAll();
    }
};

int32_t MockHcommMemRegVerifyDva(EndpointHandle endpoint, const char *memTag, const HcommCommMem *mem,
                                 HcommMemHandle *memHandle)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_NE(memTag, nullptr);
    EXPECT_NE(mem, nullptr);
    EXPECT_NE(memHandle, nullptr);
    EXPECT_EQ(mem->addr, reinterpret_cast<void *>(MOCK_DRAM_DVA));
    EXPECT_EQ(mem->size, MOCK_DRAM_SIZE);
    EXPECT_EQ(mem->type, COMM_MEM_TYPE_HOST);
    *memHandle = MOCK_MEM_HANDLE;
    return BM_OK;
}

int32_t MockHcommMemRegVerifyHva(EndpointHandle endpoint, const char *memTag, const HcommCommMem *mem,
                                 HcommMemHandle *memHandle)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_NE(memTag, nullptr);
    EXPECT_NE(mem, nullptr);
    EXPECT_NE(memHandle, nullptr);
    EXPECT_EQ(mem->addr, reinterpret_cast<void *>(MOCK_DRAM_HVA));
    EXPECT_EQ(mem->size, MOCK_DRAM_SIZE);
    EXPECT_EQ(mem->type, COMM_MEM_TYPE_HOST);
    *memHandle = MOCK_MEM_HANDLE;
    return BM_OK;
}

int32_t MockHcommMemRegVerifyHbm(EndpointHandle endpoint, const char *memTag, const HcommCommMem *mem,
                                 HcommMemHandle *memHandle)
{
    EXPECT_EQ(endpoint, MOCK_ENDPOINT);
    EXPECT_NE(memTag, nullptr);
    EXPECT_NE(mem, nullptr);
    EXPECT_NE(memHandle, nullptr);
    EXPECT_EQ(mem->type, COMM_MEM_TYPE_DEVICE);
    *memHandle = MOCK_MEM_HANDLE;
    return BM_OK;
}

TEST(DeviceUrmaTransportManagerTest, RegisterMemoryRegionAclDramExportsDvaAndHostType)
{
    VaManagerGuard vaGuard;
    DlHcommApiFnGuard hcommGuard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommMemReg = MockHcommMemRegVerifyDva;
    DlHcommApi::gHcommMemUnreg = MockHcommMemUnregAny;
    DlHcommApi::gHcommMemExport = MockHcommMemExportAny;

    auto &vaManager = HybmVaManager::GetInstance();
    vaManager.ClearAll();
    vaManager.Initialize(AscendSocType::ASCEND_910B);
    BaseAllocatedGvaInfo baseInfo{};
    baseInfo.va[HVM_GVA] = 0;
    baseInfo.va[HVM_DVA] = MOCK_DRAM_DVA;
    baseInfo.va[HVM_HVA] = MOCK_DRAM_HVA;
    baseInfo.size = MOCK_DRAM_SIZE;
    baseInfo.memType = HYBM_MEM_TYPE_HOST;
    ASSERT_EQ(vaManager.AddVaInfo(baseInfo), BM_OK);

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2UL;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    manager.deviceMarkerHcommHandle_.push_back(MOCK_FLAG_HANDLE);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);

    TransportMemoryRegion mr{};
    mr.addr = MOCK_DRAM_HVA;
    mr.size = MOCK_DRAM_SIZE;
    mr.flags = REG_MR_FLAG_ACL_DRAM;
    EXPECT_EQ(manager.RegisterMemoryRegion(mr), BM_OK);

    ASSERT_EQ(manager.localRegistrations_.size(), 1U);
    const auto &reg = manager.localRegistrations_[MOCK_DRAM_HVA];
    EXPECT_EQ(reg.mr.addr, MOCK_DRAM_HVA);
    EXPECT_EQ(reg.deviceVa, MOCK_DRAM_DVA);
    EXPECT_EQ(reg.handle[0], MOCK_MEM_HANDLE);

    TransportMemoryKey key{};
    ASSERT_EQ(manager.QueryMemoryKey(MOCK_DRAM_HVA, key), BM_OK);
    UrmaExportDesc exportDesc{};
    std::memcpy(&exportDesc, &key.keys[DEVICE_URMA_EXPORT_KEY_HEADER_SLOTS], sizeof(exportDesc));
    EXPECT_EQ(exportDesc.memoryType, UrmaMemoryType::HOST_DRAM);
    EXPECT_EQ(exportDesc.addr, MOCK_DRAM_DVA);
    manager.deviceMarkerHcommHandle_[0] = nullptr;
    manager.deviceMarkerHcommHandle_.clear();
}

TEST(DeviceUrmaTransportManagerTest, RegisterMemoryRegionDramFallsBackToHvaWhenNoDvaMapping)
{
    VaManagerGuard vaGuard;
    DlHcommApiFnGuard hcommGuard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommMemReg = MockHcommMemRegVerifyHva;
    DlHcommApi::gHcommMemUnreg = MockHcommMemUnregAny;

    auto &vaManager = HybmVaManager::GetInstance();
    vaManager.ClearAll();
    vaManager.Initialize(AscendSocType::ASCEND_910B);

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2UL;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);

    TransportMemoryRegion mr{};
    mr.addr = MOCK_DRAM_HVA;
    mr.size = MOCK_DRAM_SIZE;
    mr.flags = REG_MR_FLAG_DRAM;
    EXPECT_EQ(manager.RegisterMemoryRegion(mr), BM_OK);

    ASSERT_EQ(manager.localRegistrations_.size(), 1U);
    const auto &reg = manager.localRegistrations_[MOCK_DRAM_HVA];
    EXPECT_EQ(reg.mr.addr, MOCK_DRAM_HVA);
    EXPECT_EQ(reg.deviceVa, 0U);
    EXPECT_EQ(reg.handle[0], MOCK_MEM_HANDLE);
}

TEST(DeviceUrmaTransportManagerTest, RegisterMemoryRegionHbmSkipsDvaConversion)
{
    VaManagerGuard vaGuard;
    DlHcommApiFnGuard hcommGuard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommMemReg = MockHcommMemRegVerifyHbm;
    DlHcommApi::gHcommMemUnreg = MockHcommMemUnregAny;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0;
    manager.rankCount_ = 2UL;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);

    TransportMemoryRegion mr{};
    mr.addr = MOCK_LOCAL_ADDR;
    mr.size = MOCK_SIZE;
    mr.flags = REG_MR_FLAG_HBM;
    EXPECT_EQ(manager.RegisterMemoryRegion(mr), BM_OK);

    ASSERT_EQ(manager.localRegistrations_.size(), 1U);
    const auto &reg = manager.localRegistrations_[MOCK_LOCAL_ADDR];
    EXPECT_EQ(reg.mr.addr, MOCK_LOCAL_ADDR);
    EXPECT_EQ(reg.deviceVa, 0U);
}

// ============================================================================
// DeviceUrmaTransportManager tests — CorrectLocalRegAddressLocked single IO
// ============================================================================

// Verify single read IO uses DVA from ACL_DRAM local registration as staged dst address.
TEST(DeviceUrmaTransportManagerTest, RemoteIoConvertsAclDramLocalAddrToDva)
{
    g_kernelLaunchCallCount = 0;
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_ACL_DRAM, MOCK_DRAM_DVA);

    ASSERT_EQ(manager.ReadRemoteAsync(1UL, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    auto *ctx = &DeviceUrmaTransportManager::GetTlsContext();
    ASSERT_NE(ctx, nullptr);
    ASSERT_EQ(ctx->pendingTransfers.size(), 1U);
    const auto *staged = static_cast<const HcommBatchTransferDesc *>(ctx->launchBuffers.transferDescs);
    ASSERT_NE(staged, nullptr);
    EXPECT_EQ(staged[0].transType, HCOMM_TRANSFER_TYPE_READ);
    EXPECT_EQ(reinterpret_cast<uint64_t>(staged[0].transferInfo.read.dst), MOCK_DRAM_DVA);
    EXPECT_EQ(reinterpret_cast<uint64_t>(staged[0].transferInfo.read.src), MOCK_REMOTE_ADDR);
    EXPECT_EQ(staged[0].transferInfo.read.len, MOCK_SIZE);
    EXPECT_TRUE(ctx->pendingTransfers[0].inFlight);
    ASSERT_NE(ctx->pendingTransfers[0].notifyPoolIndex, UINT32_MAX);
    const auto *resource = manager.notifyPoolSlots_[ctx->pendingTransfers[0].notifyPoolIndex];
    ASSERT_NE(resource, nullptr);
    ASSERT_NE(g_lastKernelArgs.markerDescs, nullptr);
    EXPECT_EQ(g_lastKernelArgs.markerDescs[0].transferInfo.read.dst, reinterpret_cast<void *>(resource->notifyAddr));
    EXPECT_EQ(g_kernelLaunchCallCount, 1U);

    EXPECT_EQ(manager.Synchronize(1UL), BM_OK);
    EXPECT_EQ(g_kernelLaunchCallCount, 1U);
    fix.CleanupAndClose(manager);
}

// A valid corrected DVA start may launch even when the corrected end range wraps.
TEST(DeviceUrmaTransportManagerTest, RemoteIoAllowsDvaRangeEndWrapWhenStartIsValid)
{
    g_kernelLaunchCallCount = 0;
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    // deviceVa near max: corrected start is valid, but correctedAddr+MOCK_SIZE wraps.
    constexpr uint64_t NEAR_MAX = ~0ULL - 0x800ULL;
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, 0x2000U, REG_MR_FLAG_DRAM, NEAR_MAX);

    ASSERT_EQ(manager.ReadRemoteAsync(1, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    EXPECT_GE(g_kernelLaunchCallCount, 1U);
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    auto *ctx = &DeviceUrmaTransportManager::GetTlsContext();
    ASSERT_NE(ctx, nullptr);
    ASSERT_EQ(ctx->pendingTransfers.size(), 1U);
    EXPECT_TRUE(ctx->pendingTransfers[0].inFlight);
    EXPECT_EQ(manager.Synchronize(1), BM_OK);
    EXPECT_TRUE(ctx->pendingTransfers.empty());
    fix.CleanupAndClose(manager);
}

// Single write IO: local address (src for write) corrected to DVA.
TEST(DeviceUrmaTransportManagerTest, WriteRemoteConvertsDramLocalAddrToDva)
{
    g_kernelLaunchCallCount = 0;
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_DRAM, MOCK_DRAM_DVA);

    ASSERT_EQ(manager.WriteRemoteAsync(1UL, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    auto *ctx = &DeviceUrmaTransportManager::GetTlsContext();
    ASSERT_NE(ctx, nullptr);
    ASSERT_EQ(ctx->pendingTransfers.size(), 1U);
    const auto *staged = static_cast<const HcommBatchTransferDesc *>(ctx->launchBuffers.transferDescs);
    ASSERT_NE(staged, nullptr);
    EXPECT_EQ(staged[0].transType, HCOMM_TRANSFER_TYPE_WRITE);
    EXPECT_EQ(reinterpret_cast<uint64_t>(staged[0].transferInfo.write.dst), MOCK_REMOTE_ADDR);
    EXPECT_EQ(reinterpret_cast<uint64_t>(staged[0].transferInfo.write.src), MOCK_DRAM_DVA);
    EXPECT_EQ(staged[0].transferInfo.write.len, MOCK_SIZE);
    EXPECT_TRUE(ctx->pendingTransfers[0].inFlight);
    EXPECT_EQ(manager.Synchronize(1UL), BM_OK);
    fix.CleanupAndClose(manager);
}

// HBM local address with deviceVa==0 → keep original address unchanged.
TEST(DeviceUrmaTransportManagerTest, RemoteIoKeepsHbmLocalAddrUnchanged)
{
    g_kernelLaunchCallCount = 0;
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_HBM, 0);

    ASSERT_EQ(manager.ReadRemoteAsync(1UL, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    auto *ctx = &DeviceUrmaTransportManager::GetTlsContext();
    ASSERT_NE(ctx, nullptr);
    ASSERT_EQ(ctx->pendingTransfers.size(), 1U);
    const auto *staged = static_cast<const HcommBatchTransferDesc *>(ctx->launchBuffers.transferDescs);
    ASSERT_NE(staged, nullptr);
    EXPECT_EQ(staged[0].transType, HCOMM_TRANSFER_TYPE_READ);
    EXPECT_EQ(reinterpret_cast<uint64_t>(staged[0].transferInfo.read.dst), MOCK_LOCAL_ADDR);
    EXPECT_EQ(reinterpret_cast<uint64_t>(staged[0].transferInfo.read.src), MOCK_REMOTE_ADDR);
    EXPECT_EQ(manager.Synchronize(1UL), BM_OK);
    fix.CleanupAndClose(manager);
}

// DRAM registration with deviceVa==0 (TransformVa failed): keep original HVA.
TEST(DeviceUrmaTransportManagerTest, RemoteIoDramNoDvaKeepsHva)
{
    g_kernelLaunchCallCount = 0;
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_DRAM, 0);

    ASSERT_EQ(manager.ReadRemoteAsync(1UL, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    auto *ctx = &DeviceUrmaTransportManager::GetTlsContext();
    ASSERT_NE(ctx, nullptr);
    ASSERT_EQ(ctx->pendingTransfers.size(), 1U);
    const auto *staged = static_cast<const HcommBatchTransferDesc *>(ctx->launchBuffers.transferDescs);
    ASSERT_NE(staged, nullptr);
    EXPECT_EQ(staged[0].transType, HCOMM_TRANSFER_TYPE_READ);
    EXPECT_EQ(reinterpret_cast<uint64_t>(staged[0].transferInfo.read.dst), MOCK_LOCAL_ADDR);
    EXPECT_EQ(reinterpret_cast<uint64_t>(staged[0].transferInfo.read.src), MOCK_REMOTE_ADDR);
    EXPECT_EQ(manager.Synchronize(1UL), BM_OK);
    fix.CleanupAndClose(manager);
}

// Unregistered local address → RemoteIo returns BM_INVALID_PARAM.
TEST(DeviceUrmaTransportManagerTest, RemoteIoFailsForUnregisteredLocalAddr)
{
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    RtDevResFnGuard rtGuard;
    MockcppScope mockcpp;
    PrepareKernelJson();
    InstallOpenDeviceMocks();
    DlHcommApi::gHcommThreadAlloc = MockHcommThreadAlloc;
    DlHcommApi::gHcommChannelCreate = MockHcommChannelCreate;
    DlHcommApi::gHcommMemImport = MockHcommMemImport;
    DlHcommApi::gHcommMemUnimport = MockHcommMemUnimport;
    DlHcommApi::gHcommChannelDestroy = MockHcommChannelDestroy;
    DlHcommApi::gHcommThreadFree = MockHcommThreadFree;
    MOCKER_CPP(&ock::mf::AscendApiImpl::GetSocName, ock::mf::AscendSocType(*)(ock::mf::AscendApiImpl *))
        .stubs()
        .will(returnValue(ock::mf::AscendSocType::ASCEND_950));
    InstallPeer2NetEidMock();
    MOCKER(&ock::mf::HybmStreamManager::GetThreadAclStream).stubs().will(returnValue(MOCK_STREAM));

    DeviceUrmaTransportManager manager;
    TransportOptions openOptions{};
    openOptions.rankId = 0;
    openOptions.rankCount = 2UL;
    openOptions.protocol = HYBM_DOP_TYPE_DEVICE_URMA;
    ASSERT_EQ(manager.OpenDevice(openOptions), BM_OK);

    HybmTransPrepareOptions prepareOptions{};
    TransportRankPrepareInfo info{};
    auto peerDesc = MakeEndpointDesc();
    peerDesc.protocol = UrmaProtocol::UBC_CTP;
    peerDesc.type = COMM_ADDR_TYPE_IP_V6;
    info.privateData = MakePrivateData(peerDesc);
    info.memKeys = {MakeImportKeyWithFlag(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG)};
    prepareOptions.options.emplace(1UL, std::move(info));
    ASSERT_EQ(manager.Prepare(prepareOptions), BM_OK);

    // No local registration → CorrectLocalRegAddressLocked fails
    EXPECT_EQ(manager.ReadRemoteAsync(1UL, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_INVALID_PARAM);
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

class DeviceUrmaDescriptorTest : public testing::Test {
protected:
    void TearDown() override
    {
        manager.remoteRanks_.clear();
    }

    ock::mf::Result Flatten()
    {
        return manager.FlattenMultiRankDescriptorsLocked(descriptors, transferDescs, rankIds, starts, counts, threads,
                                                         channels);
    }

    DeviceUrmaTransportManager manager;
    DeviceUrmaTransportManager::RankTransferDescriptors descriptors;
    std::vector<HcommBatchTransferDesc> transferDescs;
    std::vector<uint32_t> rankIds;
    std::vector<uint32_t> starts;
    std::vector<uint32_t> counts;
    std::vector<HcommThreadHandle> threads;
    std::vector<HcommChannelHandle> channels;
};

TEST_F(DeviceUrmaDescriptorTest, SingleRankTransfersStorageAndPreservesMixedDescriptors)
{
    constexpr uint32_t REMOTE_RANK = 1U;
    auto &state = manager.remoteRanks_[REMOTE_RANK];
    state.thread = MOCK_THREAD;
    state.channel = MOCK_CHANNEL;
    descriptors[REMOTE_RANK] = {MakeTransferDescriptor(false), MakeTransferDescriptor(true)};
    const auto original = descriptors.at(REMOTE_RANK);
    const auto *originalData = descriptors.at(REMOTE_RANK).data();

    ASSERT_EQ(Flatten(), BM_OK);
    ASSERT_EQ(transferDescs.size(), original.size());
    EXPECT_EQ(transferDescs.data(), originalData);
    EXPECT_EQ(std::memcmp(transferDescs.data(), original.data(), original.size() * sizeof(original[0])), 0);
    EXPECT_EQ(rankIds, (std::vector<uint32_t>{REMOTE_RANK}));
    EXPECT_EQ(starts, (std::vector<uint32_t>{0U}));
    EXPECT_EQ(counts, (std::vector<uint32_t>{2U}));
    EXPECT_EQ(threads, (std::vector<HcommThreadHandle>{MOCK_THREAD}));
    EXPECT_EQ(channels, (std::vector<HcommChannelHandle>{MOCK_CHANNEL}));
}

TEST_F(DeviceUrmaDescriptorTest, MultipleRanksKeepStorageAndFlattenInRankOrder)
{
    constexpr uint32_t FIRST_RANK = 1U;
    constexpr uint32_t SECOND_RANK = 2U;
    for (uint32_t rank : {SECOND_RANK, FIRST_RANK}) {
        auto &state = manager.remoteRanks_[rank];
        state.thread = MOCK_THREAD;
        state.channel = MOCK_CHANNEL;
    }
    descriptors[SECOND_RANK] = {MakeTransferDescriptor(true, MOCK_LOCAL_ADDR + MOCK_SIZE)};
    descriptors[FIRST_RANK] = {MakeTransferDescriptor(false), MakeTransferDescriptor(true)};
    const auto first = descriptors.at(FIRST_RANK);
    const auto second = descriptors.at(SECOND_RANK);

    ASSERT_EQ(Flatten(), BM_OK);
    EXPECT_EQ(rankIds, (std::vector<uint32_t>{FIRST_RANK, SECOND_RANK}));
    EXPECT_EQ(starts, (std::vector<uint32_t>{0U, 2U}));
    EXPECT_EQ(counts, (std::vector<uint32_t>{2U, 1U}));
    ASSERT_EQ(transferDescs.size(), first.size() + second.size());
    EXPECT_EQ(std::memcmp(transferDescs.data(), first.data(), first.size() * sizeof(first[0])), 0);
    EXPECT_EQ(std::memcmp(transferDescs.data() + first.size(), second.data(), sizeof(second[0])), 0);
    EXPECT_EQ(descriptors.at(FIRST_RANK).size(), first.size());
    EXPECT_EQ(descriptors.at(SECOND_RANK).size(), second.size());
    EXPECT_EQ(threads, (std::vector<HcommThreadHandle>{MOCK_THREAD, MOCK_THREAD}));
    EXPECT_EQ(channels, (std::vector<HcommChannelHandle>{MOCK_CHANNEL, MOCK_CHANNEL}));
}

TEST_F(DeviceUrmaDescriptorTest, MissingChannelFailsBeforeMovingSingleRankStorage)
{
    constexpr uint32_t REMOTE_RANK = 1U;
    descriptors[REMOTE_RANK] = {MakeTransferDescriptor(false)};
    const auto *originalData = descriptors.at(REMOTE_RANK).data();

    EXPECT_EQ(Flatten(), BM_NOT_CONNECTED);
    EXPECT_TRUE(transferDescs.empty());
    EXPECT_EQ(descriptors.at(REMOTE_RANK).size(), 1U);
    EXPECT_EQ(descriptors.at(REMOTE_RANK).data(), originalData);
}

TEST_F(DeviceUrmaDescriptorTest, ZeroLengthGroupLeavesNoEmptyRank)
{
    constexpr uint32_t LOCAL_RANK = 0U;
    constexpr uint32_t REMOTE_RANK = 1U;
    manager.rankId_ = LOCAL_RANK;
    uint64_t size = 0U;
    hybm_batch_copy_params params{nullptr, nullptr, &size, 1U};
    std::vector<uint32_t> localIndices;
    transport::RankGroupMap unregisteredGroups;

    ASSERT_EQ(manager.ResolveMultiRankGroupLocked(params, HYBM_LOCAL_HOST_TO_GLOBAL_HOST, {LOCAL_RANK, REMOTE_RANK},
                                                  {0U}, descriptors, localIndices, unregisteredGroups),
              BM_OK);
    EXPECT_TRUE(descriptors.empty());
    EXPECT_TRUE(localIndices.empty());
    EXPECT_TRUE(unregisteredGroups.empty());
}

TEST(DeviceUrmaTransportManagerTest, RawMultiRankBatchReturnsFallbacksAndMergesDirections)
{
    ock::mf::test::StubIdentityVaMappings();
    constexpr uint32_t CONST_BATCH_SIZE = 4U;
    constexpr uint64_t OFFSET = 0x100U;
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_DRAM, MOCK_DRAM_DVA);
    g_waitAndResetCallCount = 0U;
    g_streamSyncCallCount = 0U;
    g_streamSyncFailAt = UINT32_MAX;
    AscendRtApi().pAclrtWaitAndResetNotify_ = MockAclrtWaitAndResetNotifyCounting;
    AscendRtApi().pAclrtSynchronizeStream_ = MockAclrtSynchronizeStreamAtCall;
    void *sources[CONST_BATCH_SIZE] = {reinterpret_cast<void *>(MOCK_LOCAL_ADDR),
                                       reinterpret_cast<void *>(MOCK_REMOTE_ADDR + OFFSET),
                                       reinterpret_cast<void *>(MOCK_LOCAL_ADDR + 2U * OFFSET),
                                       reinterpret_cast<void *>(MOCK_LOCAL_ADDR + MOCK_SIZE + OFFSET)};
    void *destinations[CONST_BATCH_SIZE] = {reinterpret_cast<void *>(MOCK_REMOTE_ADDR),
                                            reinterpret_cast<void *>(MOCK_LOCAL_ADDR + OFFSET),
                                            reinterpret_cast<void *>(MOCK_LOCAL_ADDR + 3U * OFFSET),
                                            reinterpret_cast<void *>(MOCK_REMOTE_ADDR + 2U * OFFSET)};
    uint64_t sizes[CONST_BATCH_SIZE] = {OFFSET, OFFSET, OFFSET, OFFSET};
    hybm_batch_copy_params params{sources, destinations, sizes, CONST_BATCH_SIZE};
    transport::RankGroupMap groupMap;
    groupMap[{0U, 1U}] = {0U, 3U};
    groupMap[{1U, 0U}] = {1U};
    groupMap[{0U, 0U}] = {2U};
    std::vector<uint32_t> localIndices;
    transport::RankGroupMap unregisteredGroups;
    std::set<uint32_t> batchRanks;

    ASSERT_EQ(manager.TransferRemoteBatchAsync(params, HYBM_GLOBAL_HOST_TO_GLOBAL_HOST, groupMap, localIndices,
                                               unregisteredGroups, batchRanks),
              BM_OK);
    EXPECT_EQ(localIndices, (std::vector<uint32_t>{2U}));
    EXPECT_EQ(unregisteredGroups.at({0U, 1U}), (std::vector<uint32_t>{3U}));
    EXPECT_EQ(batchRanks, (std::set<uint32_t>{1U}));
    ASSERT_EQ(g_lastKernelArgs.totalListNum, 2U);
    EXPECT_NE(g_lastKernelArgs.transferDescs[0].transType, g_lastKernelArgs.transferDescs[1].transType);
    ASSERT_NE(g_lastKernelArgs.markerDescs, nullptr);
    ASSERT_EQ(DeviceUrmaTransportManager::GetTlsContext().pendingTransfers.size(), 1U);
    const auto &pending = DeviceUrmaTransportManager::GetTlsContext().pendingTransfers.front();
    ASSERT_NE(pending.notifyPoolIndex, UINT32_MAX);
    const auto *resource = manager.notifyPoolSlots_[pending.notifyPoolIndex];
    EXPECT_EQ(g_lastKernelArgs.markerDescs[0].transferInfo.read.dst, reinterpret_cast<void *>(resource->notifyAddr));
    EXPECT_EQ(manager.Synchronize(1U), BM_OK);
    EXPECT_EQ(g_waitAndResetCallCount, 1U);
    EXPECT_EQ(g_streamSyncCallCount, 2U);
    fix.CleanupAndClose(manager);
}

TEST(DeviceUrmaTransportManagerTest, RawTwoRankBatchWaitsAllNotifiesWithOneFinalStreamSync)
{
    ock::mf::test::StubIdentityVaMappings();
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeers(manager, {1U, 2U});
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_DRAM, MOCK_LOCAL_ADDR);
    InstallDistinctSecondNotifyMocks();

    void *sources[] = {reinterpret_cast<void *>(MOCK_LOCAL_ADDR), reinterpret_cast<void *>(MOCK_LOCAL_ADDR + 0x100U)};
    void *destinations[] = {reinterpret_cast<void *>(MOCK_REMOTE_ADDR),
                            reinterpret_cast<void *>(MOCK_REMOTE_ADDR + 0x100U)};
    uint64_t sizes[] = {0x100U, 0x100U};
    hybm_batch_copy_params params{sources, destinations, sizes, 2U};
    transport::RankGroupMap groupMap{{{0U, 1U}, {0U}}, {{0U, 2U}, {1U}}};
    std::vector<uint32_t> localIndices;
    transport::RankGroupMap unregisteredGroups;
    std::set<uint32_t> batchRanks;

    ASSERT_EQ(manager.TransferRemoteBatchAsync(params, HYBM_LOCAL_HOST_TO_GLOBAL_HOST, groupMap, localIndices,
                                               unregisteredGroups, batchRanks),
              BM_OK);
    EXPECT_EQ(batchRanks, (std::set<uint32_t>{1U, 2U}));
    ASSERT_EQ(g_lastKernelArgs.rankNum, 2U);
    ASSERT_NE(g_lastKernelArgs.markerDescs, nullptr);
    EXPECT_NE(g_lastKernelArgs.markerDescs[0].transferInfo.read.dst,
              g_lastKernelArgs.markerDescs[1].transferInfo.read.dst);
    ASSERT_EQ(DeviceUrmaTransportManager::GetTlsContext().pendingTransfers.size(), 2U);
    for (size_t i = 0; i < 2U; ++i) {
        const auto &pending = DeviceUrmaTransportManager::GetTlsContext().pendingTransfers[i];
        EXPECT_EQ(pending.rankId, g_lastKernelArgs.rankIdList[i]);
        const auto *resource = manager.notifyPoolSlots_[pending.notifyPoolIndex];
        EXPECT_EQ(g_lastKernelArgs.markerDescs[i].transferInfo.read.dst,
                  reinterpret_cast<void *>(resource->notifyAddr));
    }

    EXPECT_EQ(manager.SynchronizeRanks(batchRanks), BM_OK);
    EXPECT_EQ(g_waitedNotifies.size(), 2U);
    EXPECT_EQ((std::set<void *>{g_waitedNotifies.begin(), g_waitedNotifies.end()}),
              (std::set<void *>{MOCK_NOTIFY, MOCK_SECOND_NOTIFY}));
    EXPECT_EQ(g_streamSyncCallCount, 2U);
    EXPECT_TRUE(DeviceUrmaTransportManager::GetTlsContext().pendingTransfers.empty());
    fix.CleanupAndClose(manager);
}

TEST(DeviceUrmaTransportManagerTest, RawTwoRankKernelFailureReleasesAllNotifiesWithoutPending)
{
    ock::mf::test::StubIdentityVaMappings();
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeers(manager, {1U, 2U});
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_DRAM, MOCK_LOCAL_ADDR);
    InstallDistinctSecondNotifyMocks();
    g_streamSyncFailAt = 1U;

    void *sources[] = {reinterpret_cast<void *>(MOCK_LOCAL_ADDR), reinterpret_cast<void *>(MOCK_LOCAL_ADDR + 0x100U)};
    void *destinations[] = {reinterpret_cast<void *>(MOCK_REMOTE_ADDR),
                            reinterpret_cast<void *>(MOCK_REMOTE_ADDR + 0x100U)};
    uint64_t sizes[] = {0x100U, 0x100U};
    hybm_batch_copy_params params{sources, destinations, sizes, 2U};
    transport::RankGroupMap groupMap{{{0U, 1U}, {0U}}, {{0U, 2U}, {1U}}};
    std::vector<uint32_t> localIndices;
    transport::RankGroupMap unregisteredGroups;
    std::set<uint32_t> batchRanks{99U};

    EXPECT_EQ(manager.TransferRemoteBatchAsync(params, HYBM_LOCAL_HOST_TO_GLOBAL_HOST, groupMap, localIndices,
                                               unregisteredGroups, batchRanks),
              BM_ERROR);
    EXPECT_TRUE(batchRanks.empty());
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    EXPECT_TRUE(DeviceUrmaTransportManager::GetTlsContext().pendingTransfers.empty());
    const uint32_t poolSize = manager.notifyPoolSize_.load(std::memory_order_acquire);
    EXPECT_EQ(poolSize, 2U);
    EXPECT_NE(manager.notifyPoolSlots_[0U], nullptr);
    EXPECT_NE(manager.notifyPoolSlots_[1U], nullptr);
    DeviceUrmaTransportManager::NotifyResource *firstResource = nullptr;
    DeviceUrmaTransportManager::NotifyResource *secondResource = nullptr;
    ASSERT_EQ(manager.AcquireNotifyResource(firstResource), BM_OK);
    ASSERT_EQ(manager.AcquireNotifyResource(secondResource), BM_OK);
    ASSERT_NE(firstResource, nullptr);
    ASSERT_NE(secondResource, nullptr);
    EXPECT_NE(firstResource, secondResource);
    EXPECT_EQ(manager.notifyPoolSize_.load(std::memory_order_acquire), poolSize);
    manager.ReleaseNotifyResource(*firstResource);
    manager.ReleaseNotifyResource(*secondResource);
    fix.CleanupAndClose(manager);
}

TEST(DeviceUrmaTransportManagerTest, RawMultiRankUnregisteredDoesNotRequireRemoteChannel)
{
    MockcppScope mockScope;
    VaManagerGuard vaGuard;
    HybmVaManager::GetInstance().ClearAll();
    ASSERT_EQ(HybmVaManager::GetInstance().AddVaInfo({MOCK_REMOTE_ADDR, 0ULL, 0ULL, MOCK_SIZE, HYBM_MEM_TYPE_HOST},
                                                     false, AddressOwnership::Imported),
              BM_OK);
    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0U;
    void *sources[] = {reinterpret_cast<void *>(MOCK_LOCAL_ADDR)};
    void *destinations[] = {reinterpret_cast<void *>(MOCK_REMOTE_ADDR)};
    uint64_t sizes[] = {MOCK_SIZE};
    hybm_batch_copy_params params{sources, destinations, sizes, 1U};
    transport::RankGroupMap groupMap;
    groupMap[{0U, 1U}] = {0U};
    std::vector<uint32_t> localIndices;
    transport::RankGroupMap unregisteredGroups;
    std::set<uint32_t> batchRanks;

    EXPECT_EQ(manager.TransferRemoteBatchAsync(params, HYBM_LOCAL_HOST_TO_GLOBAL_HOST, groupMap, localIndices,
                                               unregisteredGroups, batchRanks),
              BM_OK);
    EXPECT_EQ(unregisteredGroups.at({0U, 1U}), (std::vector<uint32_t>{0U}));
    EXPECT_TRUE(batchRanks.empty());
    manager.opened_ = false;
}

TEST(DeviceUrmaTransportManagerTest, MultiRankRejectsMissingGlobalRecordBeforeFallbackOrSubmission)
{
    VaManagerGuard vaGuard;
    HybmVaManager::GetInstance().ClearAll();
    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0U;
    void *sources[] = {reinterpret_cast<void *>(MOCK_LOCAL_ADDR)};
    void *destinations[] = {reinterpret_cast<void *>(MOCK_REMOTE_ADDR)};
    uint64_t sizes[] = {MOCK_SIZE};
    hybm_batch_copy_params params{sources, destinations, sizes, 1U};
    transport::RankGroupMap groupMap{{{0U, 1U}, {0U}}};
    std::vector<uint32_t> localIndices;
    transport::RankGroupMap unregisteredGroups;
    std::set<uint32_t> batchRanks;
    EXPECT_EQ(manager.TransferRemoteBatchAsync(params, HYBM_LOCAL_HOST_TO_GLOBAL_HOST, groupMap, localIndices,
                                               unregisteredGroups, batchRanks),
              BM_GVA_NOT_FOUND);
    EXPECT_TRUE(unregisteredGroups.empty());
    EXPECT_TRUE(batchRanks.empty());
    manager.opened_ = false;
}

TEST(DeviceUrmaTransportManagerTest, ConcurrentRemoveRanksUseRemoteRanksLock)
{
    constexpr uint32_t REMOVED_RANK_COUNT = 8U;
    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0U;
    manager.rankCount_ = REMOVED_RANK_COUNT + 1U;
    for (uint32_t rankId = 1U; rankId <= REMOVED_RANK_COUNT; ++rankId) {
        manager.remoteRanks_.try_emplace(rankId);
    }

    std::atomic<bool> start{false};
    std::vector<int32_t> results(REMOVED_RANK_COUNT, BM_ERROR);
    std::vector<std::thread> threads;
    threads.reserve(REMOVED_RANK_COUNT);
    for (uint32_t index = 0U; index < REMOVED_RANK_COUNT; ++index) {
        threads.emplace_back([&, index]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            results[index] = manager.RemoveRanks({index + 1U});
        });
    }

    start.store(true, std::memory_order_release);
    for (auto &thread : threads) {
        thread.join();
    }

    for (const auto result : results) {
        EXPECT_EQ(result, BM_OK);
    }
    EXPECT_TRUE(manager.remoteRanks_.empty());
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, ConcurrentRegisterAndQueryUseLocalRegistrationLock)
{
    DlHcommApiFnGuard guard;
    DlHcommApi::gHcommEndpointCreate = MockHcommEndpointCreate;
    DlHcommApi::gHcommEndpointDestroy = MockHcommEndpointDestroy;
    DlHcommApi::gHcommMemReg = MockHcommMemRegAny;
    DlHcommApi::gHcommMemUnreg = MockHcommMemUnregAny;

    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.rankId_ = 0U;
    manager.rankCount_ = 2U;
    manager.localEndpoint_.push_back(MOCK_ENDPOINT);
    ASSERT_NE(manager.localEndpoint_[0], nullptr);

    TransportMemoryRegion mr{};
    mr.addr = MOCK_LOCAL_ADDR;
    mr.size = MOCK_SIZE;
    mr.flags = REG_MR_FLAG_HBM;
    ASSERT_EQ(manager.RegisterMemoryRegion(mr), BM_OK);

    EXPECT_TRUE(RunConcurrentRegisterAndQuery(manager, mr));
    ASSERT_EQ(manager.localRegistrations_.size(), 1U);
    EXPECT_EQ(manager.localRegistrations_.at(mr.addr).refCount, 1U);
    EXPECT_EQ(manager.UnregisterMemoryRegion(mr.addr), BM_OK);
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, CloseCleansNotifyPoolWithoutWaitingForInflight)
{
    ock::mf::test::StubIdentityVaMappings();
    constexpr uint32_t CONST_REMOTE_RANK = 1U;
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_DRAM, 0U);
    ASSERT_EQ(manager.ReadRemoteAsync(CONST_REMOTE_RANK, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    auto &ctx = DeviceUrmaTransportManager::GetTlsContext();
    ASSERT_EQ(ctx.pendingTransfers.size(), 1U);
    ASSERT_TRUE(ctx.pendingTransfers.front().inFlight);
    void *launchBuffer = ctx.launchBuffers.base;
    ASSERT_NE(launchBuffer, nullptr);

    g_notifyDestroyCallCount = 0U;
    g_notifyUnregCallCount = 0U;
    g_waitAndResetCallCount = 0U;
    g_streamSyncCallCount = 0U;
    g_streamSyncFailAt = UINT32_MAX;
    g_aclrtFreeCallCount = 0U;
    g_aclrtFreeFailAt = UINT32_MAX;
    DlHcommApi::gHcommMemUnreg = MockHcommMemUnregTrackNotify;
    AscendRtApi().pAclrtDestroyNotify_ = MockAclrtDestroyNotifyCounted;
    AscendRtApi().pAclrtWaitAndResetNotify_ = MockAclrtWaitAndResetNotifyCounting;
    AscendRtApi().pAclrtSynchronizeStream_ = MockAclrtSynchronizeStreamAtCall;
    AscendRtApi().pAclrtFree_ = MockAclrtFreeAtCall;

    EXPECT_EQ(manager.CloseDevice(), BM_OK);
    EXPECT_FALSE(manager.opened_);
    EXPECT_EQ(manager.notifyPoolSize_.load(), 0U);
    EXPECT_EQ(manager.notifyPoolSlots_, nullptr);
    EXPECT_EQ(g_notifyDestroyCallCount, 1U);
    EXPECT_EQ(g_notifyUnregCallCount, 1U);
    EXPECT_EQ(g_waitAndResetCallCount, 0U);
    EXPECT_EQ(g_streamSyncCallCount, 0U);
    EXPECT_EQ(g_aclrtFreeCallCount, 1U); // Only the manager's transfer flag is freed.
    EXPECT_EQ(ctx.launchBuffers.base, launchBuffer);
    ASSERT_EQ(ctx.pendingTransfers.size(), 1U);
    EXPECT_TRUE(ctx.pendingTransfers.front().inFlight);
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
    EXPECT_EQ(g_notifyDestroyCallCount, 1U);
    EXPECT_EQ(g_notifyUnregCallCount, 1U);
}

bool RunConcurrentMultiRankIo(DeviceUrmaTransportManager &manager)
{
    constexpr uint32_t THREAD_COUNT = 4U;
    std::atomic<bool> start{false};
    std::vector<int32_t> results(THREAD_COUNT, BM_ERROR);
    std::vector<std::thread> threads;
    for (uint32_t index = 0U; index < THREAD_COUNT; ++index) {
        threads.emplace_back([&, index]() {
            TlsContextGuard tlsContextGuard;
            void *sources[] = {reinterpret_cast<void *>(MOCK_LOCAL_ADDR)};
            void *destinations[] = {reinterpret_cast<void *>(MOCK_REMOTE_ADDR)};
            uint64_t sizes[] = {MOCK_SIZE};
            hybm_batch_copy_params params{sources, destinations, sizes, 1U};
            transport::RankGroupMap groups{{{0U, 1U}, {0U}}};
            std::vector<uint32_t> localIndices;
            transport::RankGroupMap unregisteredGroups;
            std::set<uint32_t> batchRanks;
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            auto ret = manager.TransferRemoteBatchAsync(params, HYBM_LOCAL_HOST_TO_GLOBAL_HOST, groups, localIndices,
                                                        unregisteredGroups, batchRanks);
            if (ret != BM_OK || batchRanks != std::set<uint32_t>{1U}) {
                return;
            }
            ret = manager.SynchronizeRanks(batchRanks);
            const auto &ctx = DeviceUrmaTransportManager::GetTlsContext();
            if (ret == BM_OK && ctx.initialized && ctx.pendingTransfers.empty()) {
                results[index] = BM_OK;
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto &thread : threads) {
        thread.join();
    }
    return std::all_of(results.begin(), results.end(), [](int32_t result) { return result == BM_OK; });
}

TEST(DeviceUrmaTransportManagerTest, ConcurrentMultiRankIoUsesPerThreadContexts)
{
    VaManagerGuard vaGuard;
    HybmVaManager::GetInstance().ClearAll();
    ASSERT_EQ(HybmVaManager::GetInstance().AddVaInfo({MOCK_REMOTE_ADDR, 0ULL, 0ULL, MOCK_SIZE, HYBM_MEM_TYPE_HOST},
                                                     false, AddressOwnership::Imported),
              BM_OK);
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_DRAM, 0U);
    EXPECT_TRUE(RunConcurrentMultiRankIo(manager));
    EXPECT_FALSE(DeviceUrmaTransportManager::GetTlsContext().initialized);
    fix.CleanupAndClose(manager);
}

// ===================== DeviceUrmaEidReader tests =====================
// Using UT_ENABLED seam (urma_topo_helper.h) to inject
// mock hccn_tool and mock /etc/hccn.conf paths deterministically.

namespace {

static bool RemoveDirRecursive(const std::string &path)
{
    DIR *dir = opendir(path.c_str());
    if (dir == nullptr) {
        return false;
    }
    bool ok = true;
    struct dirent *entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        const std::string fullPath = path + "/" + entry->d_name;
        struct stat st;
        if (stat(fullPath.c_str(), &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                ok = RemoveDirRecursive(fullPath) && ok;
            } else {
                ok = (unlink(fullPath.c_str()) == 0) && ok;
            }
        }
    }
    closedir(dir);
    ok = (rmdir(path.c_str()) == 0) && ok;
    return ok;
}

class EidReaderTempDir {
public:
    EidReaderTempDir()
    {
        dir_ = testing::TempDir() + "eid_reader_" + std::to_string(getpid()) + "_" + std::to_string(rand());
        created_ = (mkdir(dir_.c_str(), 0755) == 0);
    }
    ~EidReaderTempDir()
    {
        if (created_) {
            RemoveDirRecursive(dir_);
        }
    }
    const std::string &path() const
    {
        return dir_;
    }
    bool IsCreated() const
    {
        return created_;
    }

private:
    std::string dir_;
    bool created_{false};
};

void CreateMockHccnTool(const std::string &dir, uint32_t phyDeviceId, const std::string &outputLine, int exitCode = 0)
{
    const std::string path = dir + "/hccn_tool";
    std::ofstream script(path);
    ASSERT_TRUE(script.is_open()) << "Failed to create mock hccn_tool: " << path;
    script << "#!/bin/bash\n";
    script << "if [ \"$*\" != \"-g -ip -i " << phyDeviceId << " -d bond" << phyDeviceId << "\" ]; then\n";
    script << "    exit 1\n";
    script << "fi\n";
    if (!outputLine.empty()) {
        script << "echo '" << outputLine << "'\n";
    }
    script << "exit " << exitCode << "\n";
    script.close();
    const int rc = chmod(path.c_str(), 0755);
    ASSERT_EQ(rc, 0) << "Failed to chmod mock hccn_tool: " << path;
}

void CreateHccnConf(const std::string &path, const std::vector<std::string> &lines)
{
    std::ofstream conf(path);
    ASSERT_TRUE(conf.is_open()) << "Failed to create hccn.conf: " << path;
    for (const auto &line : lines) {
        conf << line << "\n";
    }
    conf.close();
}

} // anonymous namespace

TEST(DeviceUrmaEidReaderTest, ValidToolWinsOverDifferentConfIp)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    CreateMockHccnTool(tmp.path(), 1, "ipaddr: 10.10.21.2");
    const std::string confPath = tmp.path() + "/hccn.conf";
    CreateHccnConf(confPath, {"address_1=10.10.21.99"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_EQ(ret, BM_OK);
    EXPECT_EQ(addrType, COMM_ADDR_TYPE_IP_V4);
    EXPECT_EQ(addrData[0], 10);
    EXPECT_EQ(addrData[1], 10);
    EXPECT_EQ(addrData[2], 21);
    EXPECT_EQ(addrData[3], 2);
}

TEST(DeviceUrmaEidReaderTest, NonZeroToolFallsBack)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    CreateMockHccnTool(tmp.path(), 1, "ipaddr: 10.10.21.2", 1);
    const std::string confPath = tmp.path() + "/hccn.conf";
    CreateHccnConf(confPath, {"address_1=10.10.21.55"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_EQ(ret, BM_OK);
    EXPECT_EQ(addrType, COMM_ADDR_TYPE_IP_V4);
    EXPECT_EQ(addrData[0], 10);
    EXPECT_EQ(addrData[1], 10);
    EXPECT_EQ(addrData[2], 21);
    EXPECT_EQ(addrData[3], 55);
}

TEST(DeviceUrmaEidReaderTest, MissingIpaddrFallsBack)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    CreateMockHccnTool(tmp.path(), 1, "other: value");
    const std::string confPath = tmp.path() + "/hccn.conf";
    CreateHccnConf(confPath, {"address_1=10.10.21.55"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_EQ(ret, BM_OK);
    EXPECT_EQ(addrType, COMM_ADDR_TYPE_IP_V4);
    EXPECT_EQ(addrData[0], 10);
    EXPECT_EQ(addrData[1], 10);
    EXPECT_EQ(addrData[2], 21);
    EXPECT_EQ(addrData[3], 55);
}

TEST(DeviceUrmaEidReaderTest, InvalidToolIpFallsBack)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    CreateMockHccnTool(tmp.path(), 1, "ipaddr: not_an_ip");
    const std::string confPath = tmp.path() + "/hccn.conf";
    CreateHccnConf(confPath, {"address_1=10.10.21.55"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_EQ(ret, BM_OK);
    EXPECT_EQ(addrType, COMM_ADDR_TYPE_IP_V4);
    EXPECT_EQ(addrData[0], 10);
    EXPECT_EQ(addrData[1], 10);
    EXPECT_EQ(addrData[2], 21);
    EXPECT_EQ(addrData[3], 55);
}

TEST(DeviceUrmaEidReaderTest, ValidOutputPlusNonZeroExitFallsBack)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    CreateMockHccnTool(tmp.path(), 1, "ipaddr: 10.10.21.2", 1);
    const std::string confPath = tmp.path() + "/hccn.conf";
    CreateHccnConf(confPath, {"address_1=10.10.21.55"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_EQ(ret, BM_OK);
    EXPECT_EQ(addrType, COMM_ADDR_TYPE_IP_V4);
    EXPECT_EQ(addrData[0], 10);
    EXPECT_EQ(addrData[1], 10);
    EXPECT_EQ(addrData[2], 21);
    EXPECT_EQ(addrData[3], 55);
}

TEST(DeviceUrmaEidReaderTest, ExactKeyArbitraryOrder)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    CreateMockHccnTool(tmp.path(), 1, "other: value");
    const std::string confPath = tmp.path() + "/hccn.conf";
    CreateHccnConf(confPath, {"address_10=10.10.21.10", "address_1=10.10.21.1", "address_2=10.10.21.2"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    // Must match address_1, NOT address_10
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_EQ(ret, BM_OK);
    EXPECT_EQ(addrType, COMM_ADDR_TYPE_IP_V4);
    EXPECT_EQ(addrData[0], 10);
    EXPECT_EQ(addrData[1], 10);
    EXPECT_EQ(addrData[2], 21);
    EXPECT_EQ(addrData[3], 1);
}

TEST(DeviceUrmaEidReaderTest, BothSourcesFail)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    // Tool not found (file does not exist at this path)
    const std::string confPath = tmp.path() + "/hccn.conf";
    // Config has key for wrong device (address_2, not address_1)
    CreateHccnConf(confPath, {"address_2=10.10.21.2"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_NE(ret, BM_OK);
}

TEST(DeviceUrmaEidReaderTest, NonexistentToolFallsBackToConfig)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    // Tool does not exist at this path -> fall back to config
    const std::string confPath = tmp.path() + "/hccn.conf";
    CreateHccnConf(confPath, {"address_1=10.10.21.55"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret =
        GetDeviceUBoEIpAddrFromSources(tmp.path() + "/nonexistent_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_EQ(ret, BM_OK);
    EXPECT_EQ(addrType, COMM_ADDR_TYPE_IP_V4);
    EXPECT_EQ(addrData[0], 10);
    EXPECT_EQ(addrData[1], 10);
    EXPECT_EQ(addrData[2], 21);
    EXPECT_EQ(addrData[3], 55);
}

TEST(DeviceUrmaEidReaderTest, ConfigTrimmedExactKey)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    CreateMockHccnTool(tmp.path(), 1, "other: value");
    const std::string confPath = tmp.path() + "/hccn.conf";
    CreateHccnConf(confPath, {"  address_1 = 10.10.21.55  "});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_EQ(ret, BM_OK);
    EXPECT_EQ(addrType, COMM_ADDR_TYPE_IP_V4);
    EXPECT_EQ(addrData[0], 10);
    EXPECT_EQ(addrData[1], 10);
    EXPECT_EQ(addrData[2], 21);
    EXPECT_EQ(addrData[3], 55);
}

TEST(DeviceUrmaEidReaderTest, ConfigIpv6Parse)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    CreateMockHccnTool(tmp.path(), 1, "other: value");
    const std::string confPath = tmp.path() + "/hccn.conf";
    CreateHccnConf(confPath, {"address_1=2001:db8::1"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_EQ(ret, BM_OK);
    EXPECT_EQ(addrType, COMM_ADDR_TYPE_IP_V6);
    // 2001:0db8::1 in network byte order
    EXPECT_EQ(addrData[0], 0x20);
    EXPECT_EQ(addrData[1], 0x01);
    EXPECT_EQ(addrData[2], 0x0D);
    EXPECT_EQ(addrData[3], 0xB8);
    EXPECT_EQ(addrData[14], 0x00);
    EXPECT_EQ(addrData[15], 0x01);
}

TEST(DeviceUrmaEidReaderTest, ToolReturns32HexIp)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    CreateMockHccnTool(tmp.path(), 1, "ipaddr: 20010db8000000000000000000000001");
    const std::string confPath = tmp.path() + "/hccn.conf";
    CreateHccnConf(confPath, {"address_1=10.10.21.99"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_EQ(ret, BM_OK);
    EXPECT_EQ(addrType, COMM_ADDR_TYPE_IP_V6);
    // 2001:0db8::1 in network byte order (32 hex: 20010db8000000000000000000000001)
    EXPECT_EQ(addrData[0], 0x20);
    EXPECT_EQ(addrData[1], 0x01);
    EXPECT_EQ(addrData[2], 0x0D);
    EXPECT_EQ(addrData[3], 0xB8);
    EXPECT_EQ(addrData[14], 0x00);
    EXPECT_EQ(addrData[15], 0x01);
}

TEST(DeviceUrmaEidReaderTest, InvalidSigned32CharRejected)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    // 32 chars but starts with '+' -> IsAllHex rejects it, falls back to config
    CreateMockHccnTool(tmp.path(), 1, "ipaddr: +0010db80000000000000000000000001");
    const std::string confPath = tmp.path() + "/hccn.conf";
    CreateHccnConf(confPath, {"address_1=10.10.21.55"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_EQ(ret, BM_OK);
    EXPECT_EQ(addrType, COMM_ADDR_TYPE_IP_V4);
    EXPECT_EQ(addrData[3], 55);
}

TEST(DeviceUrmaEidReaderTest, InvalidNonhex32CharRejected)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    // 32 chars with non-hex 'Z' -> IsAllHex rejects it, falls back to config
    CreateMockHccnTool(tmp.path(), 1, "ipaddr: ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ");
    const std::string confPath = tmp.path() + "/hccn.conf";
    CreateHccnConf(confPath, {"address_1=10.10.21.55"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_EQ(ret, BM_OK);
    EXPECT_EQ(addrType, COMM_ADDR_TYPE_IP_V4);
    EXPECT_EQ(addrData[3], 55);
}

TEST(DeviceUrmaEidReaderTest, InvalidToolIpAndInvalidConfigIpFails)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    // Tool returns invalid IP -> falls back to config
    CreateMockHccnTool(tmp.path(), 1, "ipaddr: not_an_ip");
    const std::string confPath = tmp.path() + "/hccn.conf";
    // Config has valid key but invalid IP value -> overall failure
    CreateHccnConf(confPath, {"address_1=bad_ip_value"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_NE(ret, BM_OK);
}

TEST(DeviceUrmaEidReaderTest, BothSourcesFailConfigMissing)
{
    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    CreateMockHccnTool(tmp.path(), 1, "ipaddr: invalid_ip_here");
    // Config does not exist at this path
    const std::string confPath = tmp.path() + "/nonexistent/hccn.conf";
    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_NE(ret, BM_OK);
}

TEST(DeviceUrmaEidReaderTest, ShellSafeToolPath)
{
    const std::string baseDir = testing::TempDir() + "eid_reader_space_" + std::to_string(getpid());
    const std::string toolDir = baseDir + "/sub dir";
    ASSERT_EQ(mkdir(baseDir.c_str(), 0755), 0) << "mkdir base";
    ASSERT_EQ(mkdir(toolDir.c_str(), 0755), 0) << "mkdir sub dir";
    CreateMockHccnTool(toolDir, 1, "ipaddr: 10.10.21.2");

    const std::string confPath = baseDir + "/hccn.conf";
    CreateHccnConf(confPath, {"address_1=10.10.21.99"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    const auto ret = GetDeviceUBoEIpAddrFromSources(toolDir + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_EQ(ret, BM_OK);
    EXPECT_EQ(addrType, COMM_ADDR_TYPE_IP_V4);
    EXPECT_EQ(addrData[0], 10);
    EXPECT_EQ(addrData[1], 10);
    EXPECT_EQ(addrData[2], 21);
    EXPECT_EQ(addrData[3], 2); // tool wins over config

    RemoveDirRecursive(baseDir);
}

TEST(DeviceUrmaEidReaderTest, LegacyEnvVarDoesNotAffectResult)
{
    // Legacy env var MF_DEVICE_URMA_EID_FILE is no longer read;
    // set it to a nonsense path to verify it has no effect.
    EnvVarGuard envGuard("MF_DEVICE_URMA_EID_FILE");
    setenv("MF_DEVICE_URMA_EID_FILE", "/nonexistent/eid_file", 1);

    EidReaderTempDir tmp;
    ASSERT_TRUE(tmp.IsCreated()) << "Failed to create temp dir: " << tmp.path();
    CreateMockHccnTool(tmp.path(), 1, "ipaddr: 10.10.21.2");
    const std::string confPath = tmp.path() + "/hccn.conf";
    CreateHccnConf(confPath, {"address_1=10.10.21.99"});

    CommAddrType addrType = COMM_ADDR_TYPE_RESERVED;
    std::array<uint8_t, URMA_ENDPOINT_RAW_LEN> addrData{};
    // Internal seam does not read env var; result purely from injected paths
    const auto ret = GetDeviceUBoEIpAddrFromSources(tmp.path() + "/hccn_tool", confPath, 1, 0, addrType, addrData);
    EXPECT_EQ(ret, BM_OK);
    EXPECT_EQ(addrType, COMM_ADDR_TYPE_IP_V4);
    EXPECT_EQ(addrData[0], 10);
    EXPECT_EQ(addrData[1], 10);
    EXPECT_EQ(addrData[2], 21);
    EXPECT_EQ(addrData[3], 2);
}

// ============================================================================
// DTS2026100704144: 对端 rank 退出 -> 标记故障 + 中止本线程 stream + 快速失败
// ============================================================================

TEST(DeviceUrmaTransportManagerTest, RemoveRanksMarksPeerFaultedAndAbortsRegisteredStreams)
{
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    InstallSingleRankHcommMocks();
    InstallFakeStreamApis();

    DeviceUrmaTransportManager manager;
    PrepareSinglePeerManually(manager);
    ASSERT_EQ(manager.Prepare(MakeSingleRankPrepareOptions(1U)), BM_OK);
    EXPECT_FALSE(manager.IsRankFaulted(1U));
    EXPECT_EQ(g_streamAbortCallCount, 0U);

    // 真实走一次 GetThreadAclStream，让注册表里有本线程的 stream 可供中止（必要时会销毁后重建）
    void *stream = HybmStreamManager::GetThreadAclStream();
    ASSERT_EQ(stream, MOCK_REGISTERED_STREAM);

    EXPECT_EQ(manager.RemoveRanks({1U}), BM_OK);
    EXPECT_TRUE(manager.IsRankFaulted(1U));
    EXPECT_TRUE(manager.remoteRanks_.empty());
    ASSERT_EQ(g_streamAbortCallCount, 1U);
    EXPECT_EQ(g_abortedStreams[0U], stream);

    CleanupRegisteredStream();
}

TEST(DeviceUrmaTransportManagerTest, RemoteIoSkipsFaultedRank)
{
    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.MarkRanksFaulted({7U});
    ASSERT_TRUE(manager.IsRankFaulted(7U));

    EXPECT_EQ(manager.WriteRemoteAsync(7U, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_NOT_CONNECTED);
    EXPECT_EQ(manager.ReadRemoteAsync(7U, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_NOT_CONNECTED);
    EXPECT_EQ(manager.WriteRemote(7U, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_NOT_CONNECTED);
}

TEST(DeviceUrmaTransportManagerTest, SynchronizeSkipsFaultedRank)
{
    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.MarkRanksFaulted({3U});

    EXPECT_EQ(manager.Synchronize(3U), BM_NOT_CONNECTED);
    EXPECT_EQ(manager.SynchronizeRanks({3U}), BM_NOT_CONNECTED);
}

TEST(DeviceUrmaTransportManagerTest, SynchronizeMapsStreamAbortToRecoverableTimeout)
{
    constexpr uint32_t CONST_REMOTE_RANK = 1U;
    DeviceTestFixture fix;
    fix.InstallAll();
    DeviceUrmaTransportManager manager;
    fix.OpenAndPreparePeer(manager);
    fix.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_DRAM, 0U);

    ASSERT_EQ(manager.ReadRemoteAsync(CONST_REMOTE_RANK, MOCK_LOCAL_ADDR, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    ASSERT_TRUE(DeviceUrmaTransportManager::GetTlsContext().initialized);

    // 模拟对端故障导致 stream 被 aclrtStreamAbort 中止：同步接口返回 ACL_ERROR_RT_STREAM_ABORT。
    // 该错误必须是可降级的普通错误（BM_TIMEOUT），不能把 107023 原样透传给上层。
    AscendRtApi().pAclrtSynchronizeStream_ = [](void *) { return ACL_ERROR_RT_STREAM_ABORT; };
    EXPECT_EQ(manager.Synchronize(CONST_REMOTE_RANK), BM_TIMEOUT);

    AscendRtApi().pAclrtSynchronizeStream_ = MockAclrtSynchronizeStream;
    fix.CleanupAndClose(manager);
}

TEST(DeviceUrmaTransportManagerTest, PrepareClearsFaultedRankMark)
{
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    InstallSingleRankHcommMocks();

    DeviceUrmaTransportManager manager;
    PrepareSinglePeerManually(manager);
    ASSERT_EQ(manager.Prepare(MakeSingleRankPrepareOptions(1U)), BM_OK);

    EXPECT_EQ(manager.RemoveRanks({1U}), BM_OK);
    ASSERT_TRUE(manager.IsRankFaulted(1U));

    // 对端重新 Prepare 视为恢复，否则重连后再也无法建立数据面
    EXPECT_EQ(manager.Prepare(MakeSingleRankPrepareOptions(1U)), BM_OK);
    EXPECT_FALSE(manager.IsRankFaulted(1U));
}

TEST(DeviceUrmaTransportManagerTest, CloseDeviceClearsFaultedRankMarks)
{
    DeviceUrmaTransportManager manager;
    manager.opened_ = true;
    manager.MarkRanksFaulted({4U, 5U});
    ASSERT_TRUE(manager.IsRankFaulted(4U));
    ASSERT_TRUE(manager.IsRankFaulted(5U));

    EXPECT_EQ(manager.CloseDevice(), BM_OK);
    EXPECT_FALSE(manager.IsRankFaulted(4U));
    EXPECT_FALSE(manager.IsRankFaulted(5U));
}

TEST(DeviceUrmaTransportManagerTest, ChannelNamesMatchPeersAndSeparateEngineInstances)
{
    DlHcommApiFnGuard guard;
    InstallSingleRankHcommMocks();
    auto leftDesc = MakeEndpointDesc();
    leftDesc.processId = 100U;
    leftDesc.instanceId = 10U;
    auto rightDesc = MakeEndpointDesc();
    rightDesc.processId = 101U;
    rightDesc.instanceId = 20U;
    auto prepareName = [](const UrmaEndpointDesc &local, const UrmaEndpointDesc &peer) {
        DeviceUrmaTransportManager manager;
        PrepareSinglePeerManually(manager);
        manager.localEndpointDesc_[0] = local;
        HybmTransPrepareOptions options{};
        options.options[1].privateData = MakePrivateData(peer);
        EXPECT_EQ(manager.Prepare(options), BM_OK);
        const auto name = manager.remoteRanks_[1].channelName;
        EXPECT_STREQ(manager.remoteRanks_[1].channelDesc.channelName, name.c_str());
        EXPECT_FALSE(name.empty());
        EXPECT_LT(name.size(), 192U);
        return name;
    };
    const auto name = prepareName(leftDesc, rightDesc);
    EXPECT_EQ(name, prepareName(rightDesc, leftDesc));
    ++rightDesc.instanceId;
    EXPECT_NE(name, prepareName(leftDesc, rightDesc));
    rightDesc.instanceId = 20U;
    ++rightDesc.processId;
    EXPECT_NE(name, prepareName(leftDesc, rightDesc));
}

TEST(DeviceUrmaTransportManagerTest, PrepareRejectsLegacyAnonymousChannelVersion)
{
    DlHcommApiFnGuard guard;
    InstallSingleRankHcommMocks();
    DeviceUrmaTransportManager manager;
    PrepareSinglePeerManually(manager);
    auto options = MakeSingleRankPrepareOptions(1U);
    const uint16_t legacyVersion = 1U;
    std::memcpy(options.options[1].privateData.key.ByteData() + sizeof(uint32_t), &legacyVersion,
                sizeof(legacyVersion));
    EXPECT_EQ(manager.Prepare(options), BM_INVALID_PARAM);
}

TEST(DeviceUrmaTransportManagerTest, StandaloneChannelRoleAndPortIgnoreRankOrder)
{
    DlHcommApiFnGuard guard;
    InstallSingleRankHcommMocks();
    constexpr uint16_t channelPort = 30483U;
    for (bool provider : {false, true}) {
        for (uint32_t localRank : {0U, 1U}) {
            DeviceUrmaTransportManager manager;
            PrepareSinglePeerManually(manager);
            manager.rankId_ = localRank;
            manager.EnableStandaloneLifecycle(provider);
            const auto peerRank = 1U - localRank;
            ASSERT_EQ(manager.Prepare(MakeSingleRankPrepareOptions(peerRank), channelPort), BM_OK);
            const auto &desc = manager.remoteRanks_.at(peerRank).channelDesc;
            EXPECT_EQ(desc.role, provider ? HCOMM_SOCKET_ROLE_SERVER : HCOMM_SOCKET_ROLE_CLIENT);
            EXPECT_EQ(desc.port, channelPort);
        }
    }
}

TEST(DeviceUrmaTransportManagerTest, FusedChannelKeepsRankBasedRoleAndDefaultPort)
{
    DlHcommApiFnGuard guard;
    InstallSingleRankHcommMocks();
    for (uint32_t localRank : {0U, 1U}) {
        DeviceUrmaTransportManager manager;
        PrepareSinglePeerManually(manager);
        manager.rankId_ = localRank;
        const auto peerRank = 1U - localRank;
        ASSERT_EQ(manager.Prepare(MakeSingleRankPrepareOptions(peerRank)), BM_OK);
        const auto &desc = manager.remoteRanks_.at(peerRank).channelDesc;
        EXPECT_EQ(desc.role, localRank > peerRank ? HCOMM_SOCKET_ROLE_CLIENT : HCOMM_SOCKET_ROLE_SERVER);
        EXPECT_EQ(desc.port, 0U);
    }
}

TEST(DeviceUrmaTransportManagerTest, StandaloneOfferExchangesDefaultOrExplicitChannelPort)
{
    for (uint16_t channelPort : {0U, 30483U, 65535U}) {
        int sockets[2]{};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), 0);
        UrmaProviderMessage offer;
        offer.type = UrmaProviderMessageType::OFFER;
        offer.channelPort = channelPort;
        offer.rank = 3U;
        offer.gvaBase = MOCK_REMOTE_ADDR;
        offer.poolSize = MOCK_SIZE;
        offer.privateData = MakePrivateData(MakeEndpointDesc());
        offer.memoryKey = MakeImportKey(MOCK_REMOTE_ADDR, MOCK_SIZE, MOCK_MEM_TAG);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        const auto sent = SendUrmaProviderMessage(sockets[0], offer, deadline);
        UrmaProviderMessage received;
        const auto ret = ReceiveUrmaProviderMessage(sockets[1], received, deadline);
        close(sockets[0]);
        close(sockets[1]);
        ASSERT_EQ(sent, BM_OK);
        EXPECT_EQ(ret, BM_OK);
        EXPECT_EQ(received.channelPort, channelPort);
        EXPECT_EQ(received.rank, offer.rank);
        EXPECT_EQ(received.gvaBase, offer.gvaBase);
        EXPECT_EQ(received.poolSize, offer.poolSize);
        EXPECT_EQ(received.privateData.key, offer.privateData.key);
        EXPECT_EQ(received.memoryKey, offer.memoryKey);
    }
}

TEST(DeviceUrmaTransportManagerTest, StandaloneSwapReuseDependsOnThisSubmission)
{
    DeviceTestFixture fixture;
    fixture.InstallAll();
    auto core = std::make_shared<DeviceUrmaTransportManager>();
    fixture.OpenAndPreparePeer(*core);
    core->EnableStandaloneLifecycle();
    fixture.AddLocalReg(*core, MOCK_LOCAL_ADDR, 2 * MOCK_SIZE, REG_MR_FLAG_DRAM, 0);

    auto proxy = std::make_shared<UrmaProxyTransportManager>();
    proxy->device_->manager_ = core;
    DataOpDeviceURMA op(0, proxy);
    op.urmaSwapSpaceSize_ = MOCK_SIZE;
    op.urmaSwapMemoryAllocator_ =
        std::make_shared<RbtreeRangePool>(reinterpret_cast<uint8_t *>(MOCK_LOCAL_ADDR), op.urmaSwapSpaceSize_);
    constexpr uint32_t peer = 1;
    ExtOptions options{};
    options.srcRankId = peer;
    options.destRankId = 0;
    const auto remote = reinterpret_cast<const void *>(MOCK_REMOTE_ADDR);
    uint8_t local = 0;
    ASSERT_EQ(core->ReadRemoteAsync(peer, MOCK_LOCAL_ADDR + MOCK_SIZE, MOCK_REMOTE_ADDR, sizeof(local)), BM_OK);
    for (int attempt = 0; attempt < 2; ++attempt) {
        EXPECT_EQ(op.SafeGet(remote, &local, sizeof(local), options, true), BM_NOT_CONNECTED);
        EXPECT_TRUE(op.urmaSwapMemoryAllocator_->CanAllocate(op.urmaSwapSpaceSize_));
    }

    int sockets[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), 0);
    auto link = std::make_shared<UrmaProxyTransportManager::Link>();
    link->fd = sockets[0];
    link->ready = true;
    proxy->links_[peer] = link;
    AscendRtApi().pAclrtSynchronizeStream_ = [](void *) { return BM_ERROR; };
    EXPECT_EQ(op.SafeGet(remote, &local, sizeof(local), options, true), BM_ERROR);
    EXPECT_FALSE(op.urmaSwapMemoryAllocator_->CanAllocate(op.urmaSwapSpaceSize_));
    EXPECT_EQ(core->CurrentThreadPendingCount(), 2U);

    AscendRtApi().pAclrtSynchronizeStream_ = MockAclrtSynchronizeStream;
    EXPECT_EQ(core->Synchronize(peer), BM_OK);
    EXPECT_EQ(proxy->RemoveRanks({peer}), BM_OK);
    close(sockets[1]);
    fixture.CleanupAndClose(*core);
}

TEST(DeviceUrmaTransportManagerTest, ProxyReopensAfterCloseWithoutOldProviderOptions)
{
    DeviceTestFixture fixture;
    fixture.InstallAll();
    MOCKER_CPP(&ock::mf::AscendApiImpl::GetCurrentContext, ock::mf::Result(*)(ock::mf::AscendApiImpl *, void **))
        .stubs()
        .will(returnValue(BM_OK));
    MOCKER_CPP(&ock::mf::AscendApiImpl::SetCurrentContext, ock::mf::Result(*)(ock::mf::AscendApiImpl *, void *))
        .stubs()
        .will(returnValue(BM_OK));
    MOCKER_CPP(&ock::mf::AscendApiImpl::SetDevice, ock::mf::Result(*)(ock::mf::AscendApiImpl *, int32_t, bool))
        .stubs()
        .will(returnValue(BM_OK));
    MOCKER(DlHcommApi::RefreshCurrentDevice).stubs().will(returnValue(BM_OK));
    UrmaProxyTransportManager manager;
    TransportOptions options{};
    options.rankCount = 2;
    options.protocol = HYBM_DOP_TYPE_HOST_SHM | HYBM_DOP_TYPE_DEVICE_URMA;
    ASSERT_EQ(manager.OpenDevice(options), BM_OK);
    HybmTransPrepareOptions peers;
    peers.options[1].isProvider = true;
    peers.options[1].providerControlUrl = "127.0.0.1:28000";
    ASSERT_EQ(manager.Prepare(peers), BM_OK);
    ASSERT_EQ(manager.CloseDevice(), BM_OK);
    ASSERT_EQ(manager.OpenDevice(options), BM_OK);
    EXPECT_EQ(manager.ConnectRank(1), BM_NOT_INITIALIZED);
    EXPECT_EQ(manager.CloseDevice(), BM_OK);
}

TEST(DeviceUrmaTransportManagerTest, OffloadPrepareConsumesHostEndpointMetadata)
{
    DlHcommApiFnGuard hcommGuard;
    AclFnGuard aclGuard;
    InstallSingleRankHcommMocks();
    ock::mf::transport::host::HostUrmaTransportManager host;
    host.opened_ = true;
    host.rankId_ = 0U;
    host.localListenPort_ = 54321U;
    host.localEndpointDesc_ = MakeEndpointDesc();
    host.localEndpointDesc_.processId = 123U;
    host.localEndpointDesc_.instanceId = 456U;
    DeviceUrmaTransportManager device;
    PrepareSinglePeerManually(device);
    device.rankId_ = 1U;
    device.options_.scene = HYBM_SCENE_OFFLOAD;
    auto options = MakeSingleRankPrepareOptions(0U);
    options.options.at(0U).privateData = host.GetPrivateData();

    ASSERT_EQ(device.Prepare(options), BM_OK);
    ASSERT_EQ(device.ConnectRank(0U), BM_OK);

    const auto &peer = device.remoteRanks_.at(0U);
    EXPECT_EQ(peer.remoteHostId, 0U);
    EXPECT_EQ(peer.channelDesc.remoteEndpoint.loc.locType, ENDPOINT_LOC_TYPE_HOST);
    EXPECT_EQ(peer.channelDesc.remoteEndpoint.loc.host.id, 0U);
    EXPECT_EQ(peer.channelDesc.role, HCOMM_SOCKET_ROLE_CLIENT);
    EXPECT_EQ(peer.channelDesc.port, host.localListenPort_);
    EXPECT_EQ(peer.remoteEndpointDesc.processId, 123U);
    EXPECT_EQ(peer.remoteEndpointDesc.instanceId, 456U);
    EXPECT_EQ(peer.channelName, UrmaChannelSessionName(host.localEndpointDesc_, device.localEndpointDesc_[0]));
    EXPECT_EQ(peer.thread, MOCK_THREAD);
    EXPECT_EQ(peer.channel, MOCK_CHANNEL);
}

TEST(DeviceUrmaTransportManagerTest, PrepareDeviceCopyBindsImportedPoolAndReusesResources)
{
    DeviceTestFixture fixture;
    fixture.InstallDeviceCopyMocks();
    DlHcommApi::gHcommMemImport = MockHcommMemImportTranslated;
    DeviceUrmaTransportManager manager;
    fixture.OpenAndPreparePeer(manager);
    constexpr uint64_t offset = 0x100U;
    constexpr uint64_t poolSize = 0x800U;
    g_aclrtMallocCallCount = 0U;
    AscendRtApi().pAclrtMalloc_ = MockAclrtMallocCounting;

    ASSERT_EQ(manager.PrepareDeviceCopy(1U, MOCK_REMOTE_ADDR + offset, poolSize), BM_OK);
    ASSERT_NE(manager.deviceCopy_, nullptr);
    EXPECT_EQ(manager.deviceCopy_->function, MOCK_WRITE_FUNC);
    const auto *deviceContext = manager.deviceCopy_->deviceContext;
    const auto &context = *deviceContext;
    EXPECT_EQ(context.rankId, 1U);
    EXPECT_EQ(context.thread, MOCK_THREAD);
    EXPECT_EQ(context.channel, MOCK_CHANNEL);
    EXPECT_EQ(context.poolBase, MOCK_REMOTE_ADDR + offset);
    EXPECT_EQ(context.poolSize, poolSize);
    EXPECT_EQ(context.importedBase, MOCK_IMPORTED_ADDR + offset);
    EXPECT_EQ(context.capacity, HCOMM_BATCH_TRANSFER_MAX_DESC_NUM);
    EXPECT_EQ(context.maxRecords, HYBM_DEVICE_COPY_MAX_RECORDS);
    EXPECT_NE(context.descriptors, nullptr);
    const auto contextBytes = (sizeof(context) + 63U) & ~size_t{63U};
    EXPECT_EQ(reinterpret_cast<uintptr_t>(context.descriptors) - reinterpret_cast<uintptr_t>(deviceContext),
              contextBytes);
    EXPECT_EQ(context.marker.transType, HCOMM_TRANSFER_TYPE_READ);
    EXPECT_EQ(context.marker.transferInfo.read.src, reinterpret_cast<void *>(MOCK_REMOTE_ADDR));
    EXPECT_EQ(context.marker.transferInfo.read.dst, reinterpret_cast<void *>(MOCK_NOTIFY_ADDR));
    EXPECT_EQ(context.marker.transferInfo.read.len, MOCK_NOTIFY_LEN);
    const auto allocations = g_aclrtMallocCallCount;
    EXPECT_GT(allocations, 0U);

    ASSERT_EQ(manager.PrepareDeviceCopy(1U, MOCK_REMOTE_ADDR + offset, poolSize), BM_OK);
    EXPECT_EQ(manager.deviceCopy_->deviceContext, deviceContext);
    EXPECT_EQ(g_aclrtMallocCallCount, allocations);
    fixture.CleanupAndClose(manager);
    EXPECT_EQ(manager.deviceCopy_, nullptr);
}

TEST(DeviceUrmaTransportManagerTest, DeviceCopyLaunchesOnceAndWaitsOnTheCallerStream)
{
    DeviceTestFixture fixture;
    fixture.InstallDeviceCopyMocks();
    DeviceUrmaTransportManager manager;
    fixture.OpenAndPreparePeer(manager);
    ASSERT_EQ(manager.PrepareDeviceCopy(1U, MOCK_REMOTE_ADDR, MOCK_SIZE), BM_OK);
    uint64_t sources[] = {MOCK_LOCAL_ADDR};
    uint64_t destinations[] = {MOCK_REMOTE_ADDR};
    uint32_t lengths[] = {64U};
    uint32_t count = 1U;
    hybm_device_copy_params params{sources, destinations, lengths, &count, 1U, MOCK_STREAM, {}};
    const auto *context = manager.deviceCopy_->deviceContext;
    g_kernelLaunchCallCount = 0U;
    g_waitAndResetCallCount = 0U;
    g_aclrtMallocCallCount = 0U;
    AscendRtApi().pAclrtMalloc_ = MockAclrtMallocCounting;
    AscendRtApi().pAclrtWaitAndResetNotify_ = [](void *notify, void *stream, uint32_t timeout) {
        EXPECT_EQ(g_kernelLaunchCallCount, g_waitAndResetCallCount + 1U);
        return MockAclrtWaitAndResetNotifyCounting(notify, stream, timeout);
    };

    for (uint32_t replay = 0; replay < 2U; ++replay) {
        ASSERT_EQ(manager.DeviceCopy(params), BM_OK);
        ASSERT_EQ(g_deviceCopyArgs.size(), replay + 1U);
        const auto &args = g_deviceCopyArgs[replay];
        EXPECT_EQ(args.context, context);
        EXPECT_EQ(args.srcPtrs, sources);
        EXPECT_EQ(args.dstPtrs, destinations);
        EXPECT_EQ(args.lengths, lengths);
        EXPECT_EQ(args.count, &count);
        EXPECT_EQ(g_kernelLaunchCallCount, replay + 1U);
        EXPECT_EQ(g_waitAndResetCallCount, g_kernelLaunchCallCount);
        EXPECT_EQ(g_aclrtMallocCallCount, 0U);
    }
    EXPECT_FALSE(manager.deviceCopy_->submissionFailed);
    fixture.CleanupAndClose(manager);
}

TEST(DeviceUrmaTransportManagerTest, SharedA5EngramGatherLaunchesWithBothShardsAndWaitsForEach)
{
    DeviceTestFixture fixture;
    fixture.InstallAll();
    DlHcommApi::gHcommMemImport = MockHcommMemImportTranslated;
    DeviceUrmaTransportManager manager;
    fixture.OpenAndPreparePeers(manager, {1U, 2U});
    InstallDistinctSecondNotifyMocks();
    AscendRtApi().pAclrtBinaryGetFunction_ = [](aclrtBinHandle handle, const char *name, aclrtFuncHandle *function) {
        if (std::strcmp(name, "HybmUrmaEntryGather") != 0) {
            return MockAclrtBinaryGetFunction(handle, name, function);
        }
        EXPECT_EQ(handle, MOCK_BIN_HANDLE);
        *function = MOCK_READ_FUNC;
        return BM_OK;
    };
    constexpr uint32_t entryBytes = 64U;
    constexpr uint32_t rowsPerPeer = 8U;
    constexpr uint64_t shardBytes = entryBytes * rowsPerPeer;
    const hybm_device_gather_peer peers[] = {{1U, 0U, MOCK_REMOTE_ADDR, shardBytes, {}},
                                             {2U, 0U, MOCK_REMOTE_ADDR + shardBytes, shardBytes, {}}};
    ASSERT_EQ(manager.PrepareDeviceGather({peers, 2U, entryBytes, rowsPerPeer}), BM_OK);

    fixture.AddLocalReg(manager, MOCK_LOCAL_ADDR, MOCK_SIZE, REG_MR_FLAG_HBM, 0);
    static HybmUrmaGatherArgs submitted;
    submitted = {};
    AscendRtApi().pAclrtKernelArgsInit_ = [](aclrtFuncHandle function, aclrtArgsHandle *args) {
        EXPECT_EQ(function, MOCK_READ_FUNC);
        EXPECT_TRUE(g_waitedNotifies.empty());
        return MockAclrtKernelArgsInit(function, args);
    };
    AscendRtApi().pAclrtKernelArgsAppend_ = [](aclrtArgsHandle handle, void *param, size_t size,
                                               aclrtParamHandle *paramHandle) {
        EXPECT_EQ(handle, MOCK_ARGS_HANDLE);
        EXPECT_EQ(size, sizeof(submitted));
        submitted = *static_cast<const HybmUrmaGatherArgs *>(param);
        *paramHandle = MOCK_PARAM_HANDLE;
        return BM_OK;
    };
    const int64_t ids[] = {2 * rowsPerPeer, rowsPerPeer + 1};
    const uint32_t count = 2U;
    const auto destination = MOCK_LOCAL_ADDR + entryBytes;
    g_kernelLaunchCallCount = 0;
    ASSERT_EQ(manager.DeviceGather({destination, ids, &count, MOCK_STREAM}), BM_OK);
    EXPECT_EQ(g_kernelLaunchCallCount, 1U);
    EXPECT_EQ(submitted.ids, ids);
    EXPECT_EQ(submitted.count, &count);
    EXPECT_EQ(submitted.destination, destination);
    EXPECT_EQ(submitted.destinationBytes, MOCK_SIZE - entryBytes);
    ASSERT_NE(submitted.context, nullptr);
    const auto &ctx = *submitted.context;
    EXPECT_EQ(ctx.entryBytes, entryBytes);
    EXPECT_EQ(ctx.rowsPerPeer, rowsPerPeer);
    ASSERT_EQ(ctx.batch.rank_num, 2U);
    for (uint32_t i = 0; i < ctx.batch.rank_num; ++i) {
        EXPECT_EQ(ctx.batch.rank_id_list[i], peers[i].rankId);
        EXPECT_EQ(ctx.importedBases[i], MOCK_IMPORTED_ADDR + i * shardBytes);
    }
    EXPECT_EQ(g_waitedNotifies, (std::vector<void *>{MOCK_NOTIFY, MOCK_SECOND_NOTIFY}));
    fixture.CleanupAndClose(manager);
    EXPECT_EQ(manager.gather_, nullptr);
}
