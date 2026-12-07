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
#ifndef MEMFABRIC_HYBRID_HYBM_LOCAL_COPY_DEFINE_H
#define MEMFABRIC_HYBRID_HYBM_LOCAL_COPY_DEFINE_H

#include <cstdint>

#include "hybm_define.h"
#include "hybm_types.h"

namespace ock {
namespace mf {

typedef enum { HYBM_COPY_DEFAULT = 0, HYBM_COPY_BY_URMA } hybm_copy_link_t;

typedef enum {
    HYBM_COPY_HOST_TO_HOST = 0,
    HYBM_COPY_HOST_TO_DEVICE = 1,
    HYBM_COPY_DEVICE_TO_HOST = 2,
    HYBM_COPY_DEVICE_TO_DEVICE = 3,
} hybm_lcopy_direction_t;

constexpr uint32_t HYBM_LCOPY_MIN_BATCH = 64U;
#define HYBM_LCOPY_MAX_BATCH 65536U

typedef struct {
    uint32_t deviceId;
    hybm_copy_link_t link;
    void *hostAddr;
    uint64_t hostSize;
    uint32_t flags;
} hybm_lcopy_config_t;

} // namespace mf
} // namespace ock

#endif // MEMFABRIC_HYBRID_HYBM_LOCAL_COPY_DEFINE_H
