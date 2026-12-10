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
#ifndef MF_HOST_RDMA_PROVIDER_SERVICE_H
#define MF_HOST_RDMA_PROVIDER_SERVICE_H

#include "standalone_host_rdma_transport_manager.h"
#include "provider_service.h"

namespace ock::mf::transport::host {
class HostRdmaProviderService : public device::ProviderService {
public:
    bool Init(const device::ProviderServiceOptions &options) override;
    bool RegisterMemory(void *hostAddr, uint64_t size, uint64_t gvaBase, uint32_t providerRank) override;
    bool Start() override;
    Result ExportMemoryKey(TransportMemoryKey &key) const override;
    void Stop() override;
    bool CleanupComplete() override;
    const std::string &GetControlUrl() const override;
    Result RemoveRanks(const std::vector<uint32_t> &ranks) override;
    std::vector<uint32_t> GetConnectedProtocols(uint32_t rankId) override;
    std::vector<uint32_t> GetPeerRanks() override;

private:
    StandaloneHostRdmaTransportManager transportManager_;
    std::string endpoint_;
    bool cleanupComplete_{true};
    TransportMemoryKey poolKey_;
};
} // namespace ock::mf::transport::host
#endif
