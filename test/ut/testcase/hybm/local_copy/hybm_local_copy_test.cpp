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
#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <limits>
#include <mockcpp/mockcpp.hpp>

#include "device_urma_transport_manager.h"
#include "dl_api.h"
#include "hybm_va_manager.h"
#include "vendor/vendor_api.h"

#define private   public
#define protected public
#include "hybm_local_copy_define.h"
#include "hybm_local_copy_urma_engine.h"
#include "hybm_local_copy_wrapper.h"
#undef private
#undef protected

using namespace ock::mf;

#define MOCKER_CPP(api, TT) MOCKCPP_NS::mockAPI(#api, reinterpret_cast<TT>(api))

namespace {
constexpr uint64_t kCopySize = 64ULL << 10U;
constexpr uint32_t kSingleCopyCount = 1U;
constexpr uint32_t kEngineBatchSize = 128U;
constexpr uint64_t kAddressOffset = 64ULL;
constexpr uint64_t kSmallCopySize = 8ULL;

struct TestRegion {
    uint8_t data[1ULL << 20U]{};
};

hybm_lcopy_config_t MakeConfig(void *buf, uint64_t size)
{
    hybm_lcopy_config_t config{};
    config.deviceId = 0U;
    config.link = HYBM_COPY_BY_URMA;
    config.hostAddr = buf;
    config.hostSize = size;
    return config;
}
} // namespace

TEST(EngineTest, BatchCopyRejectsNullArrays)
{
    static TestRegion region;
    HybmLocalCopyUrmaEngine engine(MakeConfig(region.data, sizeof(region.data)));
    void *dsts[kSingleCopyCount] = {region.data};
    const void *srcs[kSingleCopyCount] = {region.data};
    const uint64_t sizes[kSingleCopyCount] = {kSmallCopySize};
    EXPECT_EQ(engine.BatchCopy(nullptr, srcs, sizes, kSingleCopyCount, region.data), BM_INVALID_PARAM);
    EXPECT_EQ(engine.BatchCopy(dsts, nullptr, sizes, kSingleCopyCount, region.data), BM_INVALID_PARAM);
    EXPECT_EQ(engine.BatchCopy(dsts, srcs, nullptr, 1, region.data), BM_INVALID_PARAM);
}

TEST(EngineTest, BatchCopyRejectsOverMaxCount)
{
    static TestRegion region;
    HybmLocalCopyUrmaEngine engine(MakeConfig(region.data, sizeof(region.data)));
    void *dsts[kSingleCopyCount] = {region.data};
    const void *srcs[kSingleCopyCount] = {region.data};
    const uint64_t sizes[kSingleCopyCount] = {kSmallCopySize};
    EXPECT_EQ(engine.BatchCopy(dsts, srcs, sizes, HYBM_LCOPY_MAX_BATCH + 1U, region.data), BM_INVALID_PARAM);
}

namespace {
std::vector<uint8_t> g_metadataSnapshot;
const void *g_metadataSource = nullptr;
bool g_metadataPending = false;

class LocalCopyEngineTest : public testing::Test {
public:
    void SetUp() override
    {
        engine_ = std::make_unique<HybmLocalCopyUrmaEngine>(MakeConfig(region_.data, sizeof(region_.data)));
        constexpr uint64_t kMetadataBytes = 4096ULL;
        engine_->hostStaging_.resize(kMetadataBytes);
        deviceMetadata_.resize(kMetadataBytes);
        engine_->devStaging_ = deviceMetadata_.data();
        engine_->deviceTransport_ = std::make_shared<transport::device::DeviceUrmaTransportManager>();
        MOCKER_CPP(&AscendApiImpl::MemcpyAsync,
                   ock::mf::Result(*)(AscendApiImpl *, void *, size_t, const void *, size_t, uint32_t, void *))
            .stubs()
            .will(invoke(+[](AscendApiImpl *, void *dst, size_t, const void *src, size_t bytes, uint32_t, void *) {
                EXPECT_FALSE(g_metadataPending);
                g_metadataSource = src;
                g_metadataSnapshot.assign(static_cast<const uint8_t *>(src), static_cast<const uint8_t *>(src) + bytes);
                g_metadataPending = true;
                std::memcpy(dst, src, bytes);
                return BM_OK;
            }));
        MOCKER_CPP(&transport::device::DeviceUrmaTransportManager::DeviceCopy,
                   ock::mf::Result(*)(transport::device::DeviceUrmaTransportManager *, const hybm_device_copy_params &))
            .stubs()
            .will(returnValue(BM_OK));
    }

    void TearDown() override
    {
        engine_.reset();
        GlobalMockObject::verify();
        GlobalMockObject::reset();
        g_metadataSnapshot.clear();
        g_metadataSource = nullptr;
        g_metadataPending = false;
    }

protected:
    TestRegion region_;
    std::unique_ptr<HybmLocalCopyUrmaEngine> engine_;
    std::vector<uint8_t> deviceMetadata_;
};
} // namespace

TEST_F(LocalCopyEngineTest, WaitsBeforeReusingMetadataAcrossStreams)
{
    void *firstStream = region_.data;
    void *secondStream = region_.data + kAddressOffset;
    void *dsts[] = {region_.data};
    const void *srcs[] = {region_.data};
    uint64_t sizes[] = {kSmallCopySize};
    MOCKER_CPP(&AscendApiImpl::SynchronizeStream, ock::mf::Result(*)(AscendApiImpl *, void *))
        .expects(exactly(2U))
        .will(invoke(+[](AscendApiImpl *, void *) {
            EXPECT_TRUE(g_metadataPending);
            EXPECT_EQ(std::memcmp(g_metadataSource, g_metadataSnapshot.data(), g_metadataSnapshot.size()), 0);
            g_metadataPending = false;
            return BM_OK;
        }));
    ASSERT_EQ(engine_->BatchCopy(dsts, srcs, sizes, 1U, firstStream), BM_OK);
    sizes[0] = kSmallCopySize * 2ULL;
    ASSERT_EQ(engine_->BatchCopy(dsts, srcs, sizes, 1U, secondStream), BM_OK);
    EXPECT_EQ(engine_->Synchronize(secondStream), BM_OK);
}

TEST_F(LocalCopyEngineTest, SynchronousBatchReleasesCompletedStream)
{
    engine_->hostBase_ = reinterpret_cast<uint64_t>(region_.data);
    engine_->exportBase_ = engine_->hostBase_;
    engine_->hostSize_ = sizeof(region_.data);
    HybmLocalCopyWrapper wrapper;
    wrapper.engine_ = std::move(engine_);
    std::vector<void *> dsts(kEngineBatchSize, region_.data);
    std::vector<const void *> srcs(kEngineBatchSize, region_.data);
    std::vector<uint64_t> sizes(kEngineBatchSize, kSmallCopySize);
    MOCKER_CPP(&AscendApiImpl::SynchronizeStream, ock::mf::Result(*)(AscendApiImpl *, void *))
        .expects(exactly(2U))
        .will(invoke(+[](AscendApiImpl *, void *) {
            g_metadataPending = false;
            return BM_OK;
        }));
    for (void *stream : {static_cast<void *>(region_.data), static_cast<void *>(region_.data + kAddressOffset)}) {
        EXPECT_EQ(wrapper.BatchCopy(dsts.data(), srcs.data(), sizes.data(), kEngineBatchSize, HYBM_COPY_HOST_TO_DEVICE,
                                    stream),
                  BM_OK);
    }
}

TEST_F(LocalCopyEngineTest, SynchronizingEarlierStreamPreservesOtherPendingBatch)
{
    void *previous = region_.data;
    void *active = region_.data + kAddressOffset;
    engine_->pending_ = true;
    engine_->pendingStream_ = active;
    MOCKER_CPP(&AscendApiImpl::SynchronizeStream, ock::mf::Result(*)(AscendApiImpl *, void *))
        .expects(once())
        .with(any(), eq(previous))
        .will(returnValue(BM_OK));
    EXPECT_EQ(engine_->Synchronize(previous), BM_OK);
    EXPECT_TRUE(engine_->pending_);
    EXPECT_EQ(engine_->pendingStream_, active);
}

TEST_F(LocalCopyEngineTest, FailedWaitPreservesPendingMetadata)
{
    void *dsts[] = {region_.data};
    const void *srcs[] = {region_.data};
    uint64_t sizes[] = {kSmallCopySize};
    MOCKER_CPP(&AscendApiImpl::SynchronizeStream, ock::mf::Result(*)(AscendApiImpl *, void *))
        .expects(once())
        .will(returnValue(BM_ERROR));
    ASSERT_EQ(engine_->BatchCopy(dsts, srcs, sizes, 1U, region_.data), BM_OK);
    sizes[0] = kSmallCopySize * 2ULL;
    EXPECT_EQ(engine_->BatchCopy(dsts, srcs, sizes, 1U, region_.data + kAddressOffset), BM_ERROR);
    EXPECT_EQ(std::memcmp(engine_->hostStaging_.data(), g_metadataSnapshot.data(), g_metadataSnapshot.size()), 0);
    EXPECT_TRUE(engine_->pending_);
}

TEST(EngineTest, OversizedLengthUsesAclWithoutTruncation)
{
    static TestRegion region;
    constexpr uint64_t kOversizedCopySize = static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) + 1ULL;
    constexpr uint64_t kMetadataBytes =
        kEngineBatchSize * (2U * sizeof(uint64_t) + sizeof(uint32_t)) + sizeof(uint32_t);
    auto engine = std::make_unique<HybmLocalCopyUrmaEngine>(MakeConfig(region.data, kOversizedCopySize));
    engine->hostBase_ = reinterpret_cast<uint64_t>(region.data);
    engine->exportBase_ = engine->hostBase_;
    engine->hostSize_ = kOversizedCopySize;
    engine->hostStaging_.resize(kMetadataBytes);
    std::vector<void *> dsts(kEngineBatchSize, region.data);
    std::vector<const void *> srcs(kEngineBatchSize, region.data);
    std::vector<uint64_t> sizes(kEngineBatchSize, kSmallCopySize);
    EXPECT_FALSE(engine->CanUseLocalCopyEngine(HYBM_COPY_DEVICE_TO_HOST, dsts.data(), srcs.data(), sizes.data(), 63U));
    ASSERT_TRUE(engine->CanUseLocalCopyEngine(HYBM_COPY_DEVICE_TO_HOST, dsts.data(), srcs.data(), sizes.data(), 64U));
    ASSERT_TRUE(engine->CanUseLocalCopyEngine(HYBM_COPY_DEVICE_TO_HOST, dsts.data(), srcs.data(), sizes.data(),
                                              kEngineBatchSize));
    sizes.back() = kOversizedCopySize;
    EXPECT_EQ(engine->BatchCopy(dsts.data(), srcs.data(), sizes.data(), kEngineBatchSize, region.data),
              BM_INVALID_PARAM);
    sizes.back() = kSmallCopySize;
    sizes.front() = kOversizedCopySize;
    engine->hostSize_ = sizeof(region.data);
    EXPECT_FALSE(engine->CanUseLocalCopyEngine(HYBM_COPY_DEVICE_TO_HOST, dsts.data(), srcs.data(), sizes.data(),
                                               kEngineBatchSize));
    HybmLocalCopyWrapper wrapper;
    wrapper.engine_ = std::move(engine);
    MOCKER_CPP(&AscendApiImpl::MemcpyAsync,
               ock::mf::Result(*)(AscendApiImpl *, void *, size_t, const void *, size_t, uint32_t, void *))
        .expects(exactly(kEngineBatchSize))
        .will(invoke(+[](AscendApiImpl *, void *, size_t capacity, const void *, size_t bytes, uint32_t, void *) {
            EXPECT_EQ(capacity, bytes);
            EXPECT_TRUE(bytes == kSmallCopySize || bytes == kOversizedCopySize);
            return BM_OK;
        }));
    EXPECT_EQ(wrapper.BatchCopyAsync(dsts.data(), srcs.data(), sizes.data(), kEngineBatchSize, HYBM_COPY_DEVICE_TO_HOST,
                                     region.data),
              BM_OK);
    GlobalMockObject::verify();
    GlobalMockObject::reset();
}

TEST(FacadeTest, UnsupportedPlatformSkipsUrmaInitialization)
{
    static TestRegion region;
    MOCKER_CPP(&AscendApiImpl::GetSocName, AscendSocType(*)(AscendApiImpl *))
        .expects(once())
        .will(returnValue(AscendSocType::ASCEND_910B));
    MOCKER_CPP(&HybmLocalCopyUrmaEngine::Init, ock::mf::Result(*)(HybmLocalCopyUrmaEngine *)).expects(never());
    HybmLocalCopyWrapper wrapper;
    EXPECT_EQ(wrapper.Init(MakeConfig(region.data, sizeof(region.data))), BM_OK);
    EXPECT_EQ(wrapper.engine_, nullptr);
    GlobalMockObject::verify();
    GlobalMockObject::reset();
}

TEST(FacadeTest, FailedUrmaInitializationFallsBackToAcl)
{
    static TestRegion region;
    MOCKER_CPP(&AscendApiImpl::GetSocName, AscendSocType(*)(AscendApiImpl *))
        .expects(once())
        .will(returnValue(AscendSocType::ASCEND_950));
    MOCKER_CPP(&HybmLocalCopyUrmaEngine::Init, ock::mf::Result(*)(HybmLocalCopyUrmaEngine *))
        .expects(once())
        .will(returnValue(BM_ERROR));
    HybmLocalCopyWrapper wrapper;
    EXPECT_EQ(wrapper.Init(MakeConfig(region.data, sizeof(region.data))), BM_OK);
    EXPECT_EQ(wrapper.engine_, nullptr);
    GlobalMockObject::verify();
    GlobalMockObject::reset();
}

TEST(FacadeTest, InitWithAclLinkSkipsEngine)
{
    static TestRegion region;
    auto &wrapper = HybmLocalCopyWrapper::Instance();
    auto config = MakeConfig(region.data, sizeof(region.data));
    config.link = HYBM_COPY_DEFAULT;
    EXPECT_EQ(wrapper.Init(config), BM_OK);
    EXPECT_TRUE(wrapper.inited_);
    EXPECT_EQ(wrapper.engine_, nullptr);
}

TEST(FacadeTest, InitDegradesWhenUrmaConfigRejected)
{
    auto &wrapper = HybmLocalCopyWrapper::Instance();
    // 区间无效时引擎在 hybm_init 之前就拒绝，门面降级 ACL 且仍返回成功
    auto config = MakeConfig(nullptr, 0ULL);
    EXPECT_EQ(wrapper.Init(config), BM_OK);
    EXPECT_EQ(wrapper.engine_, nullptr);
    EXPECT_TRUE(wrapper.inited_);
}

TEST(FacadeTest, BatchCopyAsyncWithoutEngineFallsBackToAcl)
{
    static TestRegion region;
    auto &wrapper = HybmLocalCopyWrapper::Instance();
    auto config = MakeConfig(region.data, sizeof(region.data));
    config.link = HYBM_COPY_DEFAULT;
    (void)wrapper.Init(config);
    void *dsts[kSingleCopyCount] = {region.data + kAddressOffset};
    const void *srcs[kSingleCopyCount] = {region.data + kAddressOffset};
    const uint64_t sizes[kSingleCopyCount] = {kCopySize};
    // 无引擎时 D2H 必须回落 ACL，不能解引用空引擎（桩环境返回值随平台，不做断言）
    (void)wrapper.BatchCopyAsync(dsts, srcs, sizes, kSingleCopyCount, HYBM_COPY_DEVICE_TO_HOST, region.data);
}

TEST(FacadeTest, CopyAsyncSmoke)
{
    static TestRegion region;
    auto &wrapper = HybmLocalCopyWrapper::Instance();
    auto config = MakeConfig(region.data, sizeof(region.data));
    config.link = HYBM_COPY_DEFAULT;
    (void)wrapper.Init(config);
    // 桩环境 ACL 返回随平台，仅确认转发不崩溃
    (void)wrapper.CopyAsync(region.data + kAddressOffset, region.data + kAddressOffset, kCopySize,
                            HYBM_COPY_HOST_TO_DEVICE, region.data);
}

TEST(FacadeTest, RejectsNullStream)
{
    static TestRegion region;
    auto *src = region.data;
    auto *dst = region.data + kAddressOffset;
    void *dsts[]{dst};
    const void *srcs[]{src};
    const uint64_t sizes[]{kSmallCopySize};
    HybmLocalCopyWrapper wrapper;
    MOCKER_CPP(&AscendApiImpl::MemcpyAsync,
               ock::mf::Result(*)(AscendApiImpl *, void *, size_t, const void *, size_t, uint32_t, void *))
        .expects(never());
    MOCKER_CPP(&AscendApiImpl::SynchronizeStream, ock::mf::Result(*)(AscendApiImpl *, void *)).expects(never());
    EXPECT_EQ(wrapper.CopyAsync(dst, src, kSmallCopySize, HYBM_COPY_DEVICE_TO_DEVICE, nullptr), BM_INVALID_PARAM);
    EXPECT_EQ(wrapper.BatchCopy(dsts, srcs, sizes, kSingleCopyCount, HYBM_COPY_DEVICE_TO_DEVICE, nullptr),
              BM_INVALID_PARAM);
    EXPECT_EQ(wrapper.BatchCopyAsync(dsts, srcs, sizes, kSingleCopyCount, HYBM_COPY_DEVICE_TO_DEVICE, nullptr),
              BM_INVALID_PARAM);
    EXPECT_EQ(wrapper.Synchronize(nullptr), BM_INVALID_PARAM);
    GlobalMockObject::verify();
}

TEST(FacadeTest, SynchronizeSmoke)
{
    static TestRegion region;
    auto &wrapper = HybmLocalCopyWrapper::Instance();
    (void)wrapper.Synchronize(region.data);
}

namespace {
constexpr uint64_t kDeviceHalfSize = 1ULL << 20U;
constexpr uint64_t kDeviceHostSize = 2ULL * kDeviceHalfSize;

bool PrepareDeviceRuntime()
{
    auto api = VendorApi::Api();
    uint32_t deviceCount = 0U;
    if (api->GetDeviceCount(&deviceCount) != BM_OK || deviceCount == 0U) {
        return false;
    }
    return api->SetDevice(0U) == BM_OK && api->GetSocName() == AscendSocType::ASCEND_950;
}

// 设备侧用例：固定 host 区间（同一块 host 内存的前后两半）↔ HBM，双向各走一次引擎
struct DeviceBuffers {
    DeviceBuffers() = default;
    ~DeviceBuffers()
    {
        auto api = VendorApi::Api();
        if (stream != nullptr) {
            (void)api->DestroyStream(stream);
        }
        if (dev != nullptr) {
            (void)api->Free(dev);
        }
        if (host != nullptr) {
            HybmVaManager::GetInstance().RemoveOneVaInfo(reinterpret_cast<uint64_t>(host), HVM_HVA);
            (void)api->FreeHost(host);
        }
    }

    bool Allocate()
    {
        auto api = VendorApi::Api();
        return api->MallocHost(&host, kDeviceHostSize) == BM_OK && api->Malloc(&dev, kDeviceHalfSize, 0U) == BM_OK &&
               api->CreateStream(&stream) == BM_OK &&
               HybmVaManager::GetInstance().AddVaInfo(
                   {0ULL, 0ULL, reinterpret_cast<uint64_t>(host), kDeviceHostSize, HYBM_MEM_TYPE_HOST}) == BM_OK;
    }

    void *host{nullptr};
    void *dev{nullptr};
    void *stream{nullptr};
};
void CopyDeviceBatch(HybmLocalCopyWrapper &wrapper, void *host, void *device, void *stream, uint32_t direction)
{
    constexpr uint64_t kRecordBytes = kDeviceHalfSize / kEngineBatchSize;
    std::array<void *, kEngineBatchSize> dsts{};
    std::array<const void *, kEngineBatchSize> srcs{};
    std::array<uint64_t, kEngineBatchSize> sizes{};
    for (uint32_t i = 0U; i < kEngineBatchSize; ++i) {
        auto *hostPtr = static_cast<uint8_t *>(host) + i * kRecordBytes;
        auto *devicePtr = static_cast<uint8_t *>(device) + i * kRecordBytes;
        dsts[i] = direction == HYBM_COPY_HOST_TO_DEVICE ? devicePtr : hostPtr;
        srcs[i] = direction == HYBM_COPY_HOST_TO_DEVICE ? hostPtr : devicePtr;
        sizes[i] = kRecordBytes;
    }
    ASSERT_TRUE(wrapper.CanUseLocalCopyEngine(direction, dsts.data(), srcs.data(), sizes.data(), kEngineBatchSize));
    ASSERT_EQ(wrapper.BatchCopyAsync(dsts.data(), srcs.data(), sizes.data(), kEngineBatchSize, direction, stream),
              BM_OK);
    ASSERT_EQ(wrapper.Synchronize(stream), BM_OK);
}
} // namespace

TEST(LocalCopyDeviceTest, HostDeviceRoundTrip)
{
    if (!PrepareDeviceRuntime()) {
        GTEST_SKIP() << "no Ascend 950 device runtime, skip local copy device test";
    }
    ASSERT_EQ(DlApi::LoadExtendLibrary(DlApiExtendLibraryType::DL_EXT_LIB_DEVICE_URMA), BM_OK);
    DeviceBuffers buffers;
    ASSERT_TRUE(buffers.Allocate());

    auto *source = static_cast<uint8_t *>(buffers.host);
    auto *target = source + kDeviceHalfSize;
    for (uint64_t i = 0; i < kDeviceHalfSize; ++i) {
        source[i] = static_cast<uint8_t>((i * 7U + 3U) & 0xFFU);
    }
    std::memset(target, 0, kDeviceHalfSize);

    HybmLocalCopyWrapper wrapper;
    auto config = MakeConfig(buffers.host, kDeviceHostSize);
    ASSERT_EQ(wrapper.Init(config), BM_OK);

    CopyDeviceBatch(wrapper, source, buffers.dev, buffers.stream, HYBM_COPY_HOST_TO_DEVICE);
    CopyDeviceBatch(wrapper, target, buffers.dev, buffers.stream, HYBM_COPY_DEVICE_TO_HOST);

    EXPECT_EQ(std::memcmp(source, target, kDeviceHalfSize), 0);
}
