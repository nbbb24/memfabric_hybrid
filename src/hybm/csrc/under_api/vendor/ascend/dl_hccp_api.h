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
#ifndef MF_HYBM_CORE_DL_HCCP_API_H
#define MF_HYBM_CORE_DL_HCCP_API_H

#include <cstring>
#include <vector>

#include "hybm_common_include.h"
#include "dl_hccp_def.h"

namespace ock {
namespace mf {

using raRdevGetHandleFunc = int (*)(uint32_t, void **);
using raRdevGetPortStatusFunc = int (*)(void *, HccpPortStatus *);

using raGetInterfaceVersionFunc = int (*)(uint32_t, uint32_t, uint32_t *);
using raInitFunc = int (*)(const HccpRaInitConfig *);
using raDeinitFunc = int (*)(HccpRaInitConfig *);
using raRdevDeinitFunc = int (*)(void *, unsigned int);
using raSocketInitFunc = int (*)(HccpNetworkMode, HccpRdev, void **);
using raSocketDeinitFunc = int (*)(void *);
using raRdevInitV2Func = int (*)(HccpRdevInitInfo, HccpRdev, void **);
using raSocketBatchConnectFunc = int (*)(HccpSocketConnectInfo[], uint32_t);
using raSocketBatchCloseFunc = int (*)(HccpSocketCloseInfo[], uint32_t);
using raSocketBatchAbortFunc = int (*)(HccpSocketConnectInfo[], uint32_t);
using raSocketListenStartFunc = int (*)(HccpSocketListenInfo[], uint32_t);
using raSocketListenStopFunc = int (*)(HccpSocketListenInfo[], uint32_t);
using raGetSocketsFunc = int (*)(uint32_t, HccpSocketInfo[], uint32_t, uint32_t *);
using raSocketSendFunc = int (*)(const void *, const void *, uint64_t, uint64_t *);
using raSocketRecvFunc = int (*)(const void *, void *, uint64_t, uint64_t *);
using raGetIfNumFunc = int (*)(const HccpRaGetIfAttr *, uint32_t *);
using raGetIfAddrsFunc = int (*)(const HccpRaGetIfAttr *, HccpInterfaceInfo[], uint32_t *);
using raSocketWhiteListAddFunc = int (*)(void *, const HccpSocketWhiteListInfo[], uint32_t num);
using raSocketWhiteListDelFunc = int (*)(void *, const HccpSocketWhiteListInfo[], uint32_t num);
using raQpCreateFunc = int (*)(void *, int, int, void **);
using raQpCreateWithAttrsFunc = int (*)(void *, struct HccpQpExtAttrs *, void **);
using raQpAiCreateFunc = int (*)(void *, const HccpQpExtAttrs *, HccpAiQpInfo *, void **);
using raQpDestroyFunc = int (*)(void *);
using raGetQpStatusFunc = int (*)(void *, int *);
using raGetQpAttrFunc = int (*)(void *, QpAttr *);
using raTypicalQpModifyFunc = int (*)(void *, TypicalQp *, TypicalQp *);
using raTypicalSendWrFunc = int (*)(void *, send_wr *, send_wr_rsp *);
using raQpConnectAsyncFunc = int (*)(void *, const void *);
using raRegisterMrFunc = int (*)(const void *, HccpMrInfo *, void **);
using raDeregisterMrFunc = int (*)(const void *, void *);
using raMrRegFunc = int (*)(void *, HccpMrInfo *);
using raMrDeregFunc = int (*)(void *, HccpMrInfo *);
using raSendWrFunc = int (*)(void *, send_wr *, send_wr_rsp *);
using raSendWrV2Func = int (*)(void *, send_wr_v2 *, send_wr_rsp *);
using tsdOpenFunc = uint32_t (*)(uint32_t, uint32_t);
using raPollCqFunc = int (*)(void *, bool, uint32_t, void *);
using raGetNotifyBaseAddrFunc = int (*)(void *, uint64_t *, uint64_t *);
using raGetNotifyMrInfoFunc = int (*)(void *, HccpMrInfo *);
using raSetQpAttrQosFunc = int (*)(void *, struct QosAttr *);

class DlHccpApi {
public:
    static Result LoadLibrary();
    static void CleanupLibrary();

    static inline int RaSocketInit(HccpNetworkMode mode, const HccpRdev &rdev, void *&socketHandle)
    {
        if (gRaSocketInit == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaSocketInit(mode, rdev, &socketHandle);
    }

    static inline int RaInit(const HccpRaInitConfig &config)
    {
        if (gRaInit == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaInit(&config);
    }

    static inline int RaDeinit(HccpRaInitConfig &config)
    {
        return gRaDeinit == nullptr ? BM_UNDER_API_UNLOAD : gRaDeinit(&config);
    }

    static inline int RaRdevDeinit(void *handle, unsigned int notifyType)
    {
        return gRaRdevDeinit == nullptr ? BM_UNDER_API_UNLOAD : gRaRdevDeinit(handle, notifyType);
    }

    static inline int RaSocketDeinit(void *socketHandle)
    {
        if (gRaSocketDeinit == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaSocketDeinit(socketHandle);
    }

    static inline int RaRdevInitV2(const HccpRdevInitInfo &info, const HccpRdev &rdev, void *&rdmaHandle)
    {
        if (gRaRdevInitV2 == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaRdevInitV2(info, rdev, &rdmaHandle);
    }

    static bool HasRdevGetPortStatus()
    {
        return gRaRdevGetPortStatus != nullptr;
    }

    static inline int RaRdevGetPortStatus(void *handle, HccpPortStatus &status)
    {
        return gRaRdevGetPortStatus == nullptr ? BM_UNDER_API_UNLOAD : gRaRdevGetPortStatus(handle, &status);
    }

    static inline int RaRdevGetHandle(uint32_t deviceId, void *&rdmaHandle)
    {
        if (gRaRdevGetHandle == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaRdevGetHandle(deviceId, &rdmaHandle);
    }

    static inline int RaSocketBatchConnect(HccpSocketConnectInfo conn[], uint32_t num)
    {
        if (gRaSocketBatchConnect == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        if (GetSockConnLayout() == RaSockConnLayout::V1) {
            return RaSocketBatchConnectLegacy(conn, num);
        }
        return gRaSocketBatchConnect(conn, num);
    }

    static inline int RaSocketBatchClose(HccpSocketCloseInfo conn[], uint32_t num)
    {
        if (gRaSocketBatchClose == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaSocketBatchClose(conn, num);
    }

    static inline int RaSocketListenStart(HccpSocketListenInfo conn[], uint32_t num)
    {
        if (gRaSocketListenStart == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaSocketListenStart(conn, num);
    }

    static inline int RaSocketListenStop(HccpSocketListenInfo conn[], uint32_t num)
    {
        if (gRaSocketListenStop == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaSocketListenStop(conn, num);
    }

    static inline int RaGetSockets(uint32_t role, HccpSocketInfo conn[], uint32_t num, uint32_t &connectedNum)
    {
        if (gRaGetSockets == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaGetSockets(role, conn, num, &connectedNum);
    }

    static inline int RaGetIfNum(const HccpRaGetIfAttr &config, uint32_t &num)
    {
        if (gRaGetIfNum == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaGetIfNum(&config, &num);
    }

    static inline int RaGetIfAddrs(const HccpRaGetIfAttr &config, HccpInterfaceInfo infos[], uint32_t &num)
    {
        if (gRaGetIfAddrs == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaGetIfAddrs(&config, infos, &num);
    }

    static inline int RaSocketWhiteListAdd(void *socket, const HccpSocketWhiteListInfo list[], uint32_t num)
    {
        if (gRaSocketWhiteListAdd == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaSocketWhiteListAdd(socket, list, num);
    }

    static inline int RaSocketWhiteListDel(void *socket, const HccpSocketWhiteListInfo list[], uint32_t num)
    {
        if (gRaSocketWhiteListDel == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaSocketWhiteListDel(socket, list, num);
    }

    static inline int RaQpCreate(void *rdmaHandle, int flag, int qpMode, void *&qpHandle)
    {
        if (gRaQpCreate == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaQpCreate(rdmaHandle, flag, qpMode, &qpHandle);
    }

    static inline int RaQpCreateWithAttrs(void *rdmaHandle, struct HccpQpExtAttrs *extAttrs, void *&qpHandle)
    {
        if (gRaQpCreateWithAttrs == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaQpCreateWithAttrs(rdmaHandle, extAttrs, &qpHandle);
    }

    static inline int RaQpAiCreate(void *rdmaHandle, const HccpQpExtAttrs &attrs, HccpAiQpInfo &info, void *&qpHandle)
    {
        if (gRaQpAiCreate == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaQpAiCreate(rdmaHandle, &attrs, &info, &qpHandle);
    }

    static inline int RaQpDestroy(void *qpHandle)
    {
        if (gRaQpDestroy == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaQpDestroy(qpHandle);
    }

    static inline int RaGetQpStatus(void *qpHandle, int &status)
    {
        if (gRaGetQpStatus == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaGetQpStatus(qpHandle, &status);
    }

    static inline int RaGetQpAttr(void *qpHandle, QpAttr &attr)
    {
        if (gRaGetQpAttr == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaGetQpAttr(qpHandle, &attr);
    }

    static inline int RaTypicalQpModify(void *qpHandle, TypicalQp &local, TypicalQp &remote)
    {
        if (gRaTypicalQpModify == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaTypicalQpModify(qpHandle, &local, &remote);
    }

    static inline int RaTypicalSendWr(void *qpHandle, send_wr &wr, send_wr_rsp &rsp)
    {
        if (gRaTypicalSendWr == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaTypicalSendWr(qpHandle, &wr, &rsp);
    }

    static inline int RaQpConnectAsync(void *qp, const void *socketFd)
    {
        if (gRaQpConnectAsync == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaQpConnectAsync(qp, socketFd);
    }

    static inline int RaRegisterMR(const void *rdmaHandle, HccpMrInfo *info, void *&mrHandle)
    {
        if (gRaRegisterMR == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaRegisterMR(rdmaHandle, info, &mrHandle);
    }

    static inline int RaDeregisterMR(const void *rdmaHandle, void *mrHandle)
    {
        if (gRaDeregisterMR == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaDeregisterMR(rdmaHandle, mrHandle);
    }

    static inline int RaSendWr(void *qp_handle, struct send_wr *wr, struct send_wr_rsp *op_rsp)
    {
        if (gRaSendWr == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaSendWr(qp_handle, wr, op_rsp);
    }

    static inline int RaSendWrV2(void *qp_handle, struct send_wr_v2 *wr, struct send_wr_rsp *op_rsp)
    {
        if (gRaSendWrV2 == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaSendWrV2(qp_handle, wr, op_rsp);
    }

    static inline uint32_t TsdOpen(uint32_t deviceId, uint32_t rankSize)
    {
        if (gTsdOpen == nullptr) {
            return UINT32_MAX;
        }
        return gTsdOpen(deviceId, rankSize);
    }

    static inline int RaGetNotifyBaseAddr(void *rdmaHandle, uint64_t *va, uint64_t *size)
    {
        if (gRaGetNotifyBaseAddr == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaGetNotifyBaseAddr(rdmaHandle, va, size);
    }

    static inline int RaGetNotifyMrInfo(void *rdmaHandle, HccpMrInfo *info)
    {
        if (gRaGetNotifyMrInfo == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaGetNotifyMrInfo(rdmaHandle, info);
    }

    static inline int RaSetQpAttrQos(void *qpHandle, struct QosAttr *attr)
    {
        if (gRaSetQpAttrQos == nullptr) {
            return BM_UNDER_API_UNLOAD;
        }
        return gRaSetQpAttrQos(qpHandle, attr);
    }

    // CANN 包版本，>= 9.2.0 为 V2，其余（含获取失败）为 V1。
    static RaSockConnLayout GetSockConnLayout();

private:
    static void LoadProviderSymbols();
    static inline int RaSocketBatchConnectLegacy(HccpSocketConnectInfo conn[], uint32_t num)
    {
        BM_LOG_INFO("RaSocketBatchConnectLegacy start with num: " << num);
        std::vector<HccpSocketConnectInfoV1> legacy(num);
        for (uint32_t i = 0; i < num; i++) {
            legacy[i].handle = conn[i].handle;
            legacy[i].remoteIp = conn[i].remoteIp;
            legacy[i].port = conn[i].port;
            memcpy(legacy[i].tag, conn[i].tag, sizeof(legacy[i].tag));
        }
        return gRaSocketBatchConnect(reinterpret_cast<HccpSocketConnectInfo *>(legacy.data()), num);
    }

    static std::mutex gMutex;
    static bool gLoaded;
    static void *raHandle;
    static void *tsdHandle;
    static const char *gRaLibName;
    static const char *gTsdLibName;

    static raRdevGetHandleFunc gRaRdevGetHandle;
    static raRdevGetPortStatusFunc gRaRdevGetPortStatus;
    static raInitFunc gRaInit;
    static raDeinitFunc gRaDeinit;
    static raRdevDeinitFunc gRaRdevDeinit;
    static raSocketInitFunc gRaSocketInit;
    static raSocketDeinitFunc gRaSocketDeinit;
    static raRdevInitV2Func gRaRdevInitV2;
    static raSocketBatchConnectFunc gRaSocketBatchConnect;
    static raSocketBatchCloseFunc gRaSocketBatchClose;
    static raSocketListenStartFunc gRaSocketListenStart;
    static raSocketListenStopFunc gRaSocketListenStop;
    static raGetSocketsFunc gRaGetSockets;
    static raGetIfNumFunc gRaGetIfNum;
    static raGetIfAddrsFunc gRaGetIfAddrs;
    static raSocketWhiteListAddFunc gRaSocketWhiteListAdd;
    static raSocketWhiteListDelFunc gRaSocketWhiteListDel;
    static raQpCreateFunc gRaQpCreate;
    static raQpCreateWithAttrsFunc gRaQpCreateWithAttrs;
    static raQpAiCreateFunc gRaQpAiCreate;
    static raQpDestroyFunc gRaQpDestroy;
    static raGetQpStatusFunc gRaGetQpStatus;
    static raGetQpAttrFunc gRaGetQpAttr;
    static raTypicalQpModifyFunc gRaTypicalQpModify;
    static raTypicalSendWrFunc gRaTypicalSendWr;
    static raQpConnectAsyncFunc gRaQpConnectAsync;
    static raRegisterMrFunc gRaRegisterMR;
    static raDeregisterMrFunc gRaDeregisterMR;
    static raSendWrFunc gRaSendWr;
    static raSendWrV2Func gRaSendWrV2;
    static raGetNotifyBaseAddrFunc gRaGetNotifyBaseAddr;
    static raGetNotifyMrInfoFunc gRaGetNotifyMrInfo;
    static raSetQpAttrQosFunc gRaSetQpAttrQos;

    static tsdOpenFunc gTsdOpen;
};

} // namespace mf
} // namespace ock

#endif // MF_HYBM_CORE_DL_HCCP_API_H
