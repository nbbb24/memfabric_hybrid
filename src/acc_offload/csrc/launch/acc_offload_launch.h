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
#ifndef MEMFABRIC_HYBRID_ACC_OFFLOAD_LAUNCH_H
#define MEMFABRIC_HYBRID_ACC_OFFLOAD_LAUNCH_H

#include <atomic>
#include <mutex>
#include "acc_offload_define.h"
#include "acc_offload_operators_launch.h"

namespace ock {
namespace offload {

using AccOffloadSparseCopyFunc = void (*)(uint64_t *, uint64_t *, uint32_t *, uint32_t *, uint8_t);

using AccOffloadGroupPackCopyFunc = void (*)(uint64_t *, uint64_t *, uint32_t *, uint32_t *, int64_t *, int64_t *,
                                             uint8_t);

using AccOffloadKvExchangeFunc = void (*)(uint64_t *, uint8_t);

using AccOffloadAicpuLaunchFunc = void (*)(AccOffloadAicpuCallback, const AccOffloadAicpuParam &, uint8_t deviceId);

/* Uniform row-grid gather layout, resolved from the single table registration
 * at call time and baked into the launch (graph-capture stable). Lives here so
 * this header stays independent of the kernel-side csrc/operators directory;
 * the dlsym'd entry carries the fields as plain scalars instead. */
struct AccOffloadEntryGatherLayout {
    uint64_t poolGva;
    uint64_t slotStride;
    uint32_t entryBytes;
    uint32_t rowsPerSlot;
};

using AccOffloadEntryGatherFunc = void (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint32_t, uint32_t,
                                           uint8_t);

using AccOffloadSparseCopySubmit = int32_t (*)(void *, uint64_t *, uint64_t *, uint32_t *, uint32_t *, void *);
using AccOffloadTransportEntryGatherFunc = void (*)(AccOffloadSparseCopySubmit, void *, uint64_t, uint64_t, uint64_t,
                                                    uint32_t, uint64_t, uint64_t, uint32_t, uint32_t, uint8_t);

using AccOffloadAicpuGatherLaunchFunc = void (*)(AccOffloadAicpuGatherCallback, const AccOffloadAicpuGatherParam &,
                                                 uint8_t);

class AccOffloadLaunchApi {
public:
    static int32_t TryLoadLibrary();
    static void CleanupLibrary();
    static int32_t InitializeAicpu(uint16_t deviceId);

    static int32_t AccOffloadAicpuGatherLaunch(AccOffloadAicpuGatherCallback callback,
                                               const AccOffloadAicpuGatherParam &param, uint8_t deviceId)
    {
        if (pAccOffloadAicpuGatherLaunch == nullptr) {
            return OFFLOAD_UNLOAD;
        }

        pAccOffloadAicpuGatherLaunch(callback, param, deviceId);
        return OFFLOAD_OK;
    }

    static inline int32_t AccOffloadAicpuLaunch(AccOffloadAicpuCallback callback, const AccOffloadAicpuParam &param,
                                                uint8_t deviceId)
    {
        if (pAccOffloadAicpuLaunch == nullptr) {
            return OFFLOAD_UNLOAD;
        }

        pAccOffloadAicpuLaunch(callback, param, deviceId);
        return OFFLOAD_OK;
    }

    static inline int32_t AccOffloadSparseCopy(uint64_t *srcPtrs, uint64_t *dstPtrs, uint32_t *lenPtrs,
                                               uint32_t *sizePtr, uint8_t devIdx)
    {
        if (pAccOffloadSparseCopy == nullptr) {
            return OFFLOAD_UNLOAD;
        }

        pAccOffloadSparseCopy(srcPtrs, dstPtrs, lenPtrs, sizePtr, devIdx);
        return OFFLOAD_OK;
    }

    static inline int32_t AccOffloadGroupPackCopy(uint64_t *srcPtrs, uint64_t *dstPtrs, uint32_t *lenPtrs,
                                                  uint32_t *numLocalExpertPtr, int64_t *groupList,
                                                  int64_t *packedGroupList, uint8_t devIdx)
    {
        if (pAccOffloadGroupPackCopy == nullptr) {
            return OFFLOAD_UNLOAD;
        }

        pAccOffloadGroupPackCopy(srcPtrs, dstPtrs, lenPtrs, numLocalExpertPtr, groupList, packedGroupList, devIdx);
        return OFFLOAD_OK;
    }

    static inline int32_t AccOffloadKvExchange(uint64_t *metaPtr, uint8_t devIdx)
    {
        if (pAccOffloadKvExchange == nullptr) {
            return OFFLOAD_UNLOAD;
        }

        pAccOffloadKvExchange(metaPtr, devIdx);
        return OFFLOAD_OK;
    }

    static inline int32_t AccOffloadEntryGather(uint64_t dstPtr, uint64_t idsPtr, uint64_t countPtr,
                                                const AccOffloadEntryGatherLayout &layout, uint8_t devIdx)
    {
        if (pAccOffloadEntryGather == nullptr) {
            return OFFLOAD_UNLOAD;
        }

        pAccOffloadEntryGather(dstPtr, idsPtr, countPtr, layout.poolGva, layout.slotStride, layout.entryBytes,
                               layout.rowsPerSlot, devIdx);
        return OFFLOAD_OK;
    }

    static inline int32_t AccOffloadTransportEntryGather(AccOffloadSparseCopySubmit submit, void *entity, uint64_t dst,
                                                         uint64_t ids, uint64_t count, uint32_t capacity,
                                                         const AccOffloadEntryGatherLayout &layout, uint8_t device)
    {
        if (pAccOffloadTransportEntryGather == nullptr) {
            OFFLOAD_LOG_ERROR(
                "transport entry gather launch symbol is unavailable; rebuild the offload kernel package");
            return OFFLOAD_UNLOAD;
        }
        pAccOffloadTransportEntryGather(submit, entity, dst, ids, count, capacity, layout.poolGva, layout.slotStride,
                                        layout.entryBytes, layout.rowsPerSlot, device);
        return OFFLOAD_OK;
    }

private:
    static std::string GetSelfLibDir();
    static std::mutex gMutex;
    static bool gLoaded;
    static std::atomic<uint32_t> refs;
    static void *libHandle;
    static const char *gAccOffloadLibName;

    static AccOffloadSparseCopyFunc pAccOffloadSparseCopy;
    static AccOffloadAicpuLaunchFunc pAccOffloadAicpuLaunch;
    static AccOffloadAicpuGatherLaunchFunc pAccOffloadAicpuGatherLaunch;
    static AccOffloadGroupPackCopyFunc pAccOffloadGroupPackCopy;
    static AccOffloadKvExchangeFunc pAccOffloadKvExchange;
    static AccOffloadEntryGatherFunc pAccOffloadEntryGather;
    static AccOffloadTransportEntryGatherFunc pAccOffloadTransportEntryGather;
};

} // namespace offload
} // namespace ock

#endif // MEMFABRIC_HYBRID_ACC_OFFLOAD_LAUNCH_H
