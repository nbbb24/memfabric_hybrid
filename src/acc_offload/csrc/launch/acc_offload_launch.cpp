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

#include <dlfcn.h>
#include <cstring>
#include "mf_file_util.h"
#include "acc_offload_launch.h"

namespace ock {
namespace offload {

bool AccOffloadLaunchApi::gLoaded = false;
std::atomic<uint32_t> AccOffloadLaunchApi::refs{0};
std::mutex AccOffloadLaunchApi::gMutex;
void *AccOffloadLaunchApi::libHandle = nullptr;
const char *AccOffloadLaunchApi::gAccOffloadLibName = "libmf_hybm_accoffload.so";

AccOffloadSparseCopyFunc AccOffloadLaunchApi::pAccOffloadSparseCopy = nullptr;

AccOffloadAicpuGatherLaunchFunc AccOffloadLaunchApi::pAccOffloadAicpuGatherLaunch = nullptr;
AccOffloadAicpuLaunchFunc AccOffloadLaunchApi::pAccOffloadAicpuLaunch = nullptr;

AccOffloadGroupPackCopyFunc AccOffloadLaunchApi::pAccOffloadGroupPackCopy = nullptr;

AccOffloadKvExchangeFunc AccOffloadLaunchApi::pAccOffloadKvExchange = nullptr;

AccOffloadEntryGatherFunc AccOffloadLaunchApi::pAccOffloadEntryGather = nullptr;
AccOffloadTransportEntryGatherFunc AccOffloadLaunchApi::pAccOffloadTransportEntryGather = nullptr;

std::string AccOffloadLaunchApi::GetSelfLibDir()
{
    Dl_info info;
    if (dladdr(static_cast<const void *>(&AccOffloadLaunchApi::gAccOffloadLibName), &info) == 0) {
        OFFLOAD_LOG_ERROR("dladdr failed to locate self library, libName: " << gAccOffloadLibName);
        return "";
    }

    const char *fname = info.dli_fname;
    if (fname == nullptr || fname[0] == '\0') {
        OFFLOAD_LOG_ERROR("dladdr returned empty file name, libName: " << gAccOffloadLibName);
        return "";
    }

    const char *lastSlash = strrchr(fname, '/');
    if (lastSlash == nullptr) {
        OFFLOAD_LOG_ERROR("self library path contains no directory separator, fname: " << fname);
        return "";
    }

    if (lastSlash == fname) {
        return "/";
    }

    return std::string(fname, lastSlash - fname);
}

int32_t AccOffloadLaunchApi::TryLoadLibrary()
{
    std::unique_lock<std::mutex> guard(gMutex);
    if (gLoaded) {
        ++refs;
        return OFFLOAD_OK;
    }

    std::string libDir = GetSelfLibDir();
    if (libDir.empty()) {
        OFFLOAD_LOG_WARN("failed to locate self library directory.");
        return OFFLOAD_ERROR;
    }

    std::string realPath;
    if (!ock::mf::FileUtil::LibraryRealPath(libDir, std::string(gAccOffloadLibName), realPath)) {
        OFFLOAD_LOG_WARN(libDir << " get lib path failed");
        return OFFLOAD_ERROR;
    }

    libHandle = dlopen(realPath.c_str(), RTLD_NOW | RTLD_NODELETE);
    if (libHandle == nullptr) {
        OFFLOAD_LOG_WARN("Failed to open library [" << realPath << "], error: " << dlerror());
        return OFFLOAD_FUNCTION_FAILED;
    }

    DL_LOAD_SYM_OPTIONAL(pAccOffloadSparseCopy, AccOffloadSparseCopyFunc, libHandle, "AccOffloadSparseCopy");

    DL_LOAD_SYM_OPTIONAL(pAccOffloadAicpuLaunch, AccOffloadAicpuLaunchFunc, libHandle, "AccOffloadAicpuLaunch");

    DL_LOAD_SYM_OPTIONAL(pAccOffloadGroupPackCopy, AccOffloadGroupPackCopyFunc, libHandle, "AccOffloadGroupPackCopy");

    DL_LOAD_SYM_OPTIONAL(pAccOffloadKvExchange, AccOffloadKvExchangeFunc, libHandle, "AccOffloadKvExchange");

    DL_LOAD_SYM_OPTIONAL(pAccOffloadEntryGather, AccOffloadEntryGatherFunc, libHandle, "AccOffloadEntryGather");
    DL_LOAD_SYM_OPTIONAL(pAccOffloadTransportEntryGather, AccOffloadTransportEntryGatherFunc, libHandle,
                         "AccOffloadTransportEntryGather");

    DL_LOAD_SYM_OPTIONAL(pAccOffloadAicpuGatherLaunch, AccOffloadAicpuGatherLaunchFunc, libHandle,
                         "AccOffloadAicpuGatherLaunch");
    gLoaded = true;
    refs = 1;
    return OFFLOAD_OK;
}

int32_t AccOffloadLaunchApi::InitializeAicpu(uint16_t deviceId)
{
    std::lock_guard<std::mutex> guard(gMutex);
    using InitializeFunc = int32_t (*)();
    auto initialize = reinterpret_cast<InitializeFunc>(dlsym(libHandle, "AccOffloadInitializeAicpu"));
    if (initialize == nullptr) {
        OFFLOAD_LOG_ERROR("A3 AICPU initialization symbol is unavailable, deviceId="
                          << deviceId << "; rebuild the offload kernel package with mfcli kernel install");
        return OFFLOAD_UNLOAD;
    }
    auto ret = initialize();
    if (ret != OFFLOAD_OK) {
        OFFLOAD_LOG_ERROR("initialize A3 custom AICPU failed, deviceId=" << deviceId << " ret=" << ret);
    }
    return ret;
}

void AccOffloadLaunchApi::CleanupLibrary()
{
    std::lock_guard<std::mutex> guard(gMutex);
    if (!gLoaded) {
        return;
    }
    if (--refs != 0) {
        return;
    }

    pAccOffloadSparseCopy = nullptr;

    pAccOffloadAicpuLaunch = nullptr;

    pAccOffloadAicpuGatherLaunch = nullptr;

    pAccOffloadGroupPackCopy = nullptr;

    pAccOffloadKvExchange = nullptr;

    pAccOffloadEntryGather = nullptr;
    pAccOffloadTransportEntryGather = nullptr;

    if (libHandle != nullptr) {
        dlclose(libHandle);
        libHandle = nullptr;
    }

    gLoaded = false;
}

} // namespace offload
} // namespace ock
