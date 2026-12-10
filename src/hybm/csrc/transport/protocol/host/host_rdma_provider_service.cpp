/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2026. All rights reserved.
 * MemFabric_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
*/
#include "host_rdma_provider_service.h"
#include "compose_transport_manager.h"
#include "hybm_logger.h"

using namespace ock::mf;
using namespace ock::mf::transport;
using namespace ock::mf::transport::host;

bool HostRdmaProviderService::Init(const device::ProviderServiceOptions &options)
{
    if (transportManager_.OpenDevice(options.transport) != BM_OK) {
        return false;
    }
    cleanupComplete_ = false;
    endpoint_ = ComposeTransportManager::FormatHostNic(transportManager_.GetNic());
    return true;
}

bool HostRdmaProviderService::RegisterMemory(void *hostAddr, uint64_t size, uint64_t gvaBase, uint32_t)
{
    TransportMemoryRegion mr;
    mr.addr = reinterpret_cast<uint64_t>(hostAddr);
    mr.size = size;
    mr.flags = REG_MR_FLAG_DRAM;
    if (transportManager_.RegisterMemoryRegion(mr) != BM_OK) {
        return false;
    }
    TransportMemoryKey hostKey;
    if (transportManager_.QueryMemoryKey(mr.addr, hostKey) != BM_OK) {
        return false;
    }
    transportManager_.UpdateMemoryKey(hostKey, reinterpret_cast<void *>(gvaBase));
    WriteHostMemoryKey(hostKey, poolKey_);
    return true;
}

bool HostRdmaProviderService::Start()
{
    return !poolKey_.Empty();
}

Result HostRdmaProviderService::ExportMemoryKey(TransportMemoryKey &key) const
{
    BM_ASSERT_LOG_AND_RETURN(!poolKey_.Empty(), "host RDMA pool key is unavailable, endpoint=" << endpoint_,
                             BM_NOT_INITIALIZED);
    key = poolKey_;
    return BM_OK;
}

void HostRdmaProviderService::Stop()
{
    if (!cleanupComplete_) {
        poolKey_ = {};
        cleanupComplete_ = transportManager_.CloseDevice() == BM_OK;
    }
}

bool HostRdmaProviderService::CleanupComplete()
{
    return cleanupComplete_;
}

const std::string &HostRdmaProviderService::GetControlUrl() const
{
    return endpoint_;
}

Result HostRdmaProviderService::RemoveRanks(const std::vector<uint32_t> &ranks)
{
    return transportManager_.RemoveRanks(ranks);
}

std::vector<uint32_t> HostRdmaProviderService::GetConnectedProtocols(uint32_t rankId)
{
    return transportManager_.GetConnectedProtocols(rankId);
}

std::vector<uint32_t> HostRdmaProviderService::GetPeerRanks()
{
    return transportManager_.GetPeerRanks();
}
