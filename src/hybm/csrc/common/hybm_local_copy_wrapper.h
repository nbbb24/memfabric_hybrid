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
#ifndef MF_HYBM_LOCAL_COPY_WRAPPER_H
#define MF_HYBM_LOCAL_COPY_WRAPPER_H

#include <cstdint>
#include <memory>
#include <mutex>

#include "hybm_local_copy_define.h"
#include "hybm_local_copy_engine.h"

namespace ock {
namespace mf {
class HybmLocalCopyWrapper {
public:
    HybmLocalCopyWrapper() = default;
    static HybmLocalCopyWrapper &Instance();
    ~HybmLocalCopyWrapper();
    HybmLocalCopyWrapper(const HybmLocalCopyWrapper &) = delete;
    HybmLocalCopyWrapper &operator=(const HybmLocalCopyWrapper &) = delete;

    Result Init(const hybm_lcopy_config_t &config);
    Result Copy(void *dst, const void *src, uint64_t size, uint32_t direction);
    Result CopyAsync(void *dst, const void *src, uint64_t size, uint32_t direction, void *stream);
    Result BatchCopy(void **dsts, const void **srcs, const uint64_t *sizes, uint32_t count, uint32_t direction,
                     void *stream);
    Result BatchCopyAsync(void **dsts, const void **srcs, const uint64_t *sizes, uint32_t count, uint32_t direction,
                          void *stream) const;
    bool HasUrmaEngine() const
    {
        return engine_ != nullptr;
    }
    static Result Synchronize(void *stream);

private:
    Result InitEngine(const hybm_lcopy_config_t &config);
    bool CanUseLocalCopyEngine(uint32_t direction, void **dsts, const void **srcs, const uint64_t *sizes,
                               uint32_t count) const;
    Result BatchCopyByVendor(void **dsts, const void **srcs, const uint64_t *sizes, uint32_t count, uint32_t direction,
                             void *stream) const;
    Result BatchCopyAsyncByVendor(void **dsts, const void **srcs, const uint64_t *sizes, uint32_t count,
                                  uint32_t direction, void *stream) const;

    hybm_lcopy_config_t config_{};
    std::unique_ptr<HybmLocalCopyEngine> engine_;
    bool inited_{false};
    std::mutex mutex_;
};

} // namespace mf
} // namespace ock

#endif // MF_HYBM_LOCAL_COPY_WRAPPER_H
