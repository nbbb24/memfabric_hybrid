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
#ifndef MF_HYBRID_SMEM_HYBM_HELPER_H
#define MF_HYBRID_SMEM_HYBM_HELPER_H

#include <arpa/inet.h>

#include <cstdint>
#include <cstring>
#include <string>

#include "hybm_def.h"
#include "smem_bm_def.h"

namespace ock {
namespace smem {
class SmemHybmHelper {
public:
    // IPv4 occupies the first word; IPv6 fills all four. Stored in network byte order.
    static inline bool FillIpAddr(const std::string &ip, uint32_t address[4]) noexcept
    {
        std::memset(address, 0, sizeof(uint32_t) * 4U);
        struct in_addr ipv4 {};
        if (inet_pton(AF_INET, ip.c_str(), &ipv4) == 1) {
            address[0] = ipv4.s_addr;
            return true;
        }
        struct in6_addr ipv6 {};
        if (inet_pton(AF_INET6, ip.c_str(), &ipv6) == 1) {
            std::memcpy(address, &ipv6, sizeof(ipv6));
            return true;
        }
        return false;
    }

    // TEST-only：在真实 localIp 上加上节点组号；0 表示真实机器组（身份不变），
    // 同组得到相同身份，不同组得到不同身份，用于模拟部分 rank 同机、部分 rank 跨机。
    static inline void ApplyTestStandaloneNodeGroup(uint32_t group, uint32_t localIp[4]) noexcept
    {
        localIp[0] = htonl(ntohl(localIp[0]) + group);
    }

    static inline hybm_mem_type TransHybmMemType(uint64_t localDRAMSize, uint64_t localHBMSize)
    {
        uint32_t resultMemType = 0;
        if (localDRAMSize > 0) {
            resultMemType |= HYBM_MEM_TYPE_HOST;
        }
        if (localHBMSize > 0) {
            resultMemType |= HYBM_MEM_TYPE_DEVICE;
        }

        return static_cast<hybm_mem_type>(resultMemType);
    }

    static inline hybm_data_op_type TransHybmDataOpType(smem_bm_data_op_type smemBmDataOpType)
    {
        uint32_t resultOpType = 0;
        if (smemBmDataOpType & SMEMB_DATA_OP_SDMA) {
            resultOpType |= HYBM_DOP_TYPE_SDMA;
        }

        if (smemBmDataOpType & SMEMB_DATA_OP_DEVICE_RDMA) {
            resultOpType |= HYBM_DOP_TYPE_DEVICE_RDMA;
        }

        if (smemBmDataOpType & SMEMB_DATA_OP_DEVICE_URMA) {
            resultOpType |= HYBM_DOP_TYPE_DEVICE_URMA;
        }

        if (smemBmDataOpType & SMEMB_DATA_OP_HOST_RDMA) {
            resultOpType |= HYBM_DOP_TYPE_HOST_RDMA;
        }

        if (smemBmDataOpType & SMEMB_DATA_OP_HOST_URMA) {
            resultOpType |= HYBM_DOP_TYPE_HOST_URMA;
        }

        if (smemBmDataOpType & SMEMB_DATA_OP_HOST_TCP) {
            resultOpType |= HYBM_DOP_TYPE_HOST_TCP;
        }

        if (smemBmDataOpType & SMEMB_DATA_OP_HOST_SHM) {
            resultOpType |= HYBM_DOP_TYPE_HOST_SHM;
        }

        return static_cast<hybm_data_op_type>(resultOpType);
    }

    static inline uint64_t TransHybmFlags(uint32_t smemBmFlags)
    {
        return smemBmFlags & ~static_cast<uint64_t>(SMEM_BM_FLAG_PROXY | SMEM_BM_FLAG_PROVIDER);
    }
};
} // namespace smem
} // namespace ock

#endif // MF_HYBRID_SMEM_HYBM_HELPER_H
