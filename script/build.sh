#!/bin/bash
# Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
# MemFabric_Hybrid is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.

if ! command -v dos2unix &> /dev/null; then
    dos2unix() { sed -i 's/\r$//' "$@"; }
fi

export BUILD_MODE=${1:-RELEASE}
BUILD_UT=${2:-OFF}
BUILD_OPEN_ABI=${3:-OFF}
BUILD_PYTHON=${4:-ON}
ENABLE_PTRACER=${5:-ON}
export XPU_TYPE=${6:-NPU} # 导出环境变量用于后续构建whl包
BUILD_TEST=${7:-OFF}
BUILD_HCOM=${8:-OFF}
BUILD_HCOM_WITH_RDMA=${9:-ON}
BUILD_HCOM_WITH_UB=${10:-OFF}
BUILD_ETCD_BACKEND=${11:-OFF}
BUILD_TOOL=${12:-cmake}
BUILD_ZBAL=${13:-OFF}
BUILD_PYTHON_WHL_TYPE=${14:-release}
BUILD_DATE=${15:-}

if [ -n "${BUILD_DATE}" ]; then
    if [ "${BUILD_PYTHON_WHL_TYPE}" != "daily" ]; then
        echo "Error: --build_date can only be used with --build_python_whl_type daily" >&2
        exit 1
    fi
    if [[ ! "${BUILD_DATE}" =~ ^[0-9]{8}$ ]] ||
        [ "$(date -d "${BUILD_DATE}" +%Y%m%d 2>/dev/null || true)" != "${BUILD_DATE}" ]; then
        echo "Error: invalid build date '${BUILD_DATE}', expected a valid date in YYYYMMDD format" >&2
        exit 1
    fi
fi

# 导出环境变量用于后续构建whl包
export MF_BUILD_HCOM=${8:-OFF}
export MF_BUILD_HCOM_WITH_RDMA=${9:-ON}
export MF_BUILD_HCOM_WITH_UB=${10:-OFF}
export BUILD_ETCD_BACKEND=${11:-OFF}
export BUILD_TOOL=${12:-cmake}


readonly SCRIPT_FULL_PATH=$(dirname $(readlink -f "$0"))
readonly PROJECT_FULL_PATH=$(dirname "$SCRIPT_FULL_PATH")
# Default to 60% of nproc (leave headroom per TTFHW constraint); user can override via env var.
# Unset OMP_NUM_THREADS to get the real CPU count (some images set OMP_NUM_THREADS=1 which caps nproc).
if [ -z "${MF_BUILD_JOBS:-}" ]; then
    NPROC_COUNT=$(env -u OMP_NUM_THREADS nproc 2>/dev/null) || NPROC_COUNT=2
    : "${NPROC_COUNT:=2}"
    MF_BUILD_JOBS=$(( NPROC_COUNT * 60 / 100 ))
    [ "$MF_BUILD_JOBS" -lt 1 ] && MF_BUILD_JOBS=1
fi
readonly MF_BUILD_JOBS="$MF_BUILD_JOBS"

if [ "${BUILD_UT}" == "ON" ]; then
  readonly MOCKCPP_PATH="$PROJECT_FULL_PATH/test/3rdparty/mockcpp"
  readonly TEST_3RD_PATCH_PATH="$PROJECT_FULL_PATH/test/3rdparty/patch"
  dos2unix "$MOCKCPP_PATH/include/mockcpp/JmpCode.h"
  dos2unix "$MOCKCPP_PATH/include/mockcpp/mockcpp.h"
  dos2unix "$MOCKCPP_PATH/src/JmpCode.cpp"
  dos2unix "$MOCKCPP_PATH/src/JmpCodeArch.h"
  dos2unix "$MOCKCPP_PATH/src/JmpCodeX64.h"
  dos2unix "$MOCKCPP_PATH/src/JmpCodeX86.h"
  dos2unix "$MOCKCPP_PATH/src/JmpOnlyApiHook.cpp"
  dos2unix "$MOCKCPP_PATH/src/UnixCodeModifier.cpp"
  dos2unix $TEST_3RD_PATCH_PATH/*.patch
fi

set -e
readonly ROOT_PATH=$(dirname $(readlink -f "$0"))
CURRENT_DIR=$(pwd)

copy_bazel_artifacts()
{
    echo "========= copy bazel artifacts to dist directory========="
    # copy from bazel-bin to output
    mkdir -p ${PROJ_DIR}/output/smem/lib64/
    cp -v "${PROJ_DIR}/bazel-bin/src/smem/csrc/libmf_smem.so" "${PROJ_DIR}/output/smem/lib64/"
    mkdir -p ${PROJ_DIR}/output/hybm/lib64/
    cp -v "${PROJ_DIR}/bazel-bin/src/hybm/csrc/libmf_hybm_core.so" "${PROJ_DIR}/output/hybm/lib64/"
    mkdir -p ${PROJ_DIR}/output/acc_offload/lib64/
    cp -v "${PROJ_DIR}/bazel-bin/src/acc_offload/csrc/libmf_acc_offload.so" "${PROJ_DIR}/output/acc_offload/lib64/"
    mkdir -p ${PROJ_DIR}/output/smem/include/host/
    cp -v "${PROJ_DIR}/src/smem/include/host/"*.h "${PROJ_DIR}/output/smem/include/host/"
    mkdir -p ${PROJ_DIR}/output/smem/include/device/
    cp -v "${PROJ_DIR}/src/smem/include/device/"*.h "${PROJ_DIR}/output/smem/include/device/"
    mkdir -p ${PROJ_DIR}/output/hybm/include/
    cp -v "${PROJ_DIR}/src/hybm/include/"*.h "${PROJ_DIR}/output/hybm/include/"
    mkdir -p ${PROJ_DIR}/output/acc_offload/include/host/
    cp -v "${PROJ_DIR}/src/acc_offload/include/host/"*.h "${PROJ_DIR}/output/acc_offload/include/host/"

    # copy from bazel-bin to build
    if [ "${BUILD_PYTHON}" == "ON" ]; then
        mkdir -p "${PROJ_DIR}"/build/src/smem/csrc/python_wrapper/mk_transfer_adapter/
        cp -v "${PROJ_DIR}"/bazel-bin/src/smem/csrc/python_wrapper/mk_transfer_adapter/_pymf_transfer.so "${PROJ_DIR}"/build/src/smem/csrc/python_wrapper/mk_transfer_adapter/
        mkdir -p "${PROJ_DIR}"/build/src/smem/csrc/python_wrapper/memfabric_hybrid/
        cp -v "${PROJ_DIR}"/bazel-bin/src/smem/csrc/python_wrapper/memfabric_hybrid/_pymf_hybrid.so "${PROJ_DIR}"/build/src/smem/csrc/python_wrapper/memfabric_hybrid/
        mkdir -p "${PROJ_DIR}"/build/src/acc_offload/csrc/python_wrapper/
        cp -v "${PROJ_DIR}"/bazel-bin/src/acc_offload/csrc/python_wrapper/_pymf_acc_offload.so "${PROJ_DIR}"/build/src/acc_offload/csrc/python_wrapper/
    fi

    if [ "${BUILD_HCOM}" == "ON" ]; then
        echo "========= copy hcom lib to output============"
        mkdir -p "${PROJ_DIR}"/output/3rdparty/hcom/lib/
        cp -v "${PROJ_DIR}"/bazel-bin/external/hcom/src/hcom/libhcom.so "${PROJ_DIR}"/output/3rdparty/hcom/lib/

        if [ -f "${PROJ_DIR}/bazel-bin/external/hcom/src/libboundscheck.so" ]; then
            if [ ! -d "$LIBBOUNDSCHECK_INSTALL_PATH" ]; then
                mkdir -p "$LIBBOUNDSCHECK_INSTALL_PATH"
            fi
            cp -v ${PROJ_DIR}/bazel-bin/external/hcom/src/libboundscheck.so "$LIBBOUNDSCHECK_INSTALL_PATH"
        fi
    fi

    if [ "${BUILD_ETCD_BACKEND}" == "ON" ]; then
        echo "========= copy etcd client lib to output============"
        mkdir -p ${PROJ_DIR}/output/etcd/lib64/
        cp -v "${PROJ_DIR}"/bazel-bin/src/util/etcd_client/etcd_store_backend/libetcd_client_v3.so ${PROJ_DIR}/output/etcd/lib64/
    fi
}

check_contains_path()
{
    local check_path="$1"
    local path_var="${LD_LIBRARY_PATH:-}"

    # empty LD_LIBRARY_PATH
    if [ -z "$path_var" ]; then
        return 0 # not contain
    fi

    # check every path parted by ':'
    IFS=':' read -ra paths <<< "$path_var"
    for path in "${paths[@]}"; do
        # remove '/'
        path="${path%/}"
        check_path="${check_path%/}"

        if [ "$path" = "$check_path" ]; then
            echo "========= contain $check_path============"
            return 1  # contain
        fi
    done
    echo "========= not contain $check_path============"
    return 0  # not contain
}

# Build the zbal wheel and stage its zbal/ package into the mf wheel staging dir, so one
# combined wheel ships both. BUILD_MODE maps 1:1: DEBUG -> --debug, otherwise --release.
build_zbal_wheel()
{
    local mode="--release"
    if [ "${BUILD_MODE}" == "DEBUG" ]; then
        mode="--debug"
    fi
    echo "========= build zbal wheel (mode: ${mode}) ============"
    # Disable zbal-side auditwheel repair; mf's bdist_wheel is the single repairer.
    IS_MANYLINUX=FALSE bash "${PROJ_DIR}/app/zbal/script/build.sh" "${mode}"
    local zbal_wheel
    zbal_wheel=$(ls "${PROJ_DIR}"/app/zbal/output/memfabric_zbal-*.whl 2>/dev/null | head -n 1)
    if [ -z "${zbal_wheel}" ]; then
        echo "[ERROR] zbal wheel not found in ${PROJ_DIR}/app/zbal/output after build (BUILD_MODE=${BUILD_MODE}, mode=${mode})" 1>&2
        exit 1
    fi

    local staging_dir="${PROJ_DIR}/src/smem/python/memfabric_hybrid"
    local extract_dir="${PROJ_DIR}/build/zbal_extract"
    rm -rf "${extract_dir}"
    python3 -m zipfile -e "${zbal_wheel}" "${extract_dir}"
    if [ ! -d "${extract_dir}/zbal" ]; then
        echo "[ERROR] zbal package not found in wheel ${zbal_wheel} after extraction" 1>&2
        exit 1
    fi
    rm -rf "${staging_dir}/zbal"
    cp -r "${extract_dir}/zbal" "${staging_dir}/zbal"
}

cd ${ROOT_PATH}/..
PROJ_DIR=$(pwd)
LIBBOUNDSCHECK_INSTALL_PATH="${PROJ_DIR}/build/_deps/hcom-src/dist/hcom_3rdparty/libboundscheck/lib/"

if [ "${BUILD_ZBAL}" == "ON" ]; then
    if [ "${XPU_TYPE}" != "NPU" ] || [ "${BUILD_PYTHON}" != "ON" ]; then
        echo "[ERROR] zbal build requires XPU_TYPE=NPU and BUILD_PYTHON=ON, got XPU_TYPE=${XPU_TYPE}, BUILD_PYTHON=${BUILD_PYTHON}" 1>&2
        exit 1
    fi
fi

if [ "${BUILD_PYTHON}" == "ON" ]; then
    readonly BACK_PATH_EVN=$PATH

    # 如果 PYTHON_HOME 不存在，则设置默认值
    if [ -z "$PYTHON_HOME" ]; then
        # 定义要检查的目录路径
        CHECK_DIR="/usr/local/python3.11"
        # 判断目录是否存在
        if [ -d "$CHECK_DIR" ]; then
            export PYTHON_HOME="$CHECK_DIR"
        else
            export PYTHON_HOME="/usr/local/"
        fi
        echo "Not set PYTHON_HOME, and use $PYTHON_HOME"
    fi

    export LD_LIBRARY_PATH=$PYTHON_HOME/lib:$LD_LIBRARY_PATH
    export PATH=$PYTHON_HOME/bin:$BACK_PATH_EVN
    export CMAKE_PREFIX_PATH=$PYTHON_HOME
    export LD_LIBRARY_PATH="${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/lib":$LD_LIBRARY_PATH # fix `auditwheel repair` failed
fi

if [ "${BUILD_TOOL}" == "cmake" ]; then
    rm -rf ./build ./output
    if command -v ninja &> /dev/null; then
        echo "========= build by ninja ============"
        export GENERATOR="Ninja"
        export MAKE_CMD=ninja
    else
        GENERATOR="Unix Makefiles"
        export MAKE_CMD=make
    fi
    mkdir build/
    cmake \
        -G "$GENERATOR"  \
        -DCMAKE_BUILD_TYPE="${BUILD_MODE}" \
        -DBUILD_UT="${BUILD_UT}" \
        -DBUILD_OPEN_ABI="${BUILD_OPEN_ABI}" \
        -DBUILD_PYTHON="${BUILD_PYTHON}" \
        -DENABLE_PTRACER="${ENABLE_PTRACER}" \
        -DXPU_TYPE="${XPU_TYPE}" \
        -DBUILD_TEST="${BUILD_TEST}" \
        -DBUILD_HCOM="${BUILD_HCOM}" \
        -DBUILD_WITH_RDMA="${BUILD_HCOM_WITH_RDMA}" \
        -DBUILD_WITH_UB="${BUILD_HCOM_WITH_UB}" \
        -DBUILD_ETCD_BACKEND="${BUILD_ETCD_BACKEND}" \
        -S . \
        -B build/
    ${MAKE_CMD} install -j"${MF_BUILD_JOBS}" -C build/
else
    BAZEL_ARGS=()

    if [ "${BUILD_MODE}" == "DEBUG" ]; then
        BAZEL_ARGS+=("--compilation_mode=dbg")
    else
        BAZEL_ARGS+=("--compilation_mode=opt")
    fi

    if [ "${BUILD_UT}" == "ON" ]; then
        BAZEL_ARGS+=("--copt=-DUT_ENABLED")
    fi

    if [ "${BUILD_OPEN_ABI}" == "OFF" ]; then
        BAZEL_ARGS+=("--copt=-D_GLIBCXX_USE_CXX11_ABI=0")
    fi

    if [ "${ENABLE_PTRACER}" == "ON" ]; then
        BAZEL_ARGS+=("--copt=-DENABLE_PTRACER")
    fi

    if [ "${XPU_TYPE}" == "NPU" ]; then
        BAZEL_ARGS+=("--copt=-DASCEND_NPU")
    elif [ "${XPU_TYPE}" == "GPU" ]; then
        BAZEL_ARGS+=("--copt=-DNVIDIA_GPU")
    else
        BAZEL_ARGS+=("--copt=-DNO_XPU")
    fi

    if [ "${BUILD_HCOM}" == "ON" ]; then
        BAZEL_ARGS+=("--define=build_with_hcom=1")

        if [ "${BUILD_HCOM_WITH_RDMA}" == "OFF" ]; then
            BAZEL_ARGS+=("--define=hcom_enable_rdma=0")
        fi
        if [ "${BUILD_HCOM_WITH_UB}" == "ON" ]; then
            BAZEL_ARGS+=("--define=hcom_enable_ub=1")
        fi
    fi

    if [ "${BUILD_ETCD_BACKEND}" == "OFF" ]; then
        BAZEL_ARGS+=("--build_tag_filters=-enable_etcd_client")
    fi

    BAZEL_ARGS+=("--explain=explain.log")
    BAZEL_ARGS+=("--verbose_explanations")

    rm -rf ./output
    rm -rf ./build

    echo "bazel clean --async"
    bazel clean --async

    echo "bazel build arguments: ${BAZEL_ARGS[@]}"
    bazel build //src/... "${BAZEL_ARGS[@]}"
    copy_bazel_artifacts
fi

# hcom
if [ "${BUILD_HCOM}" == "ON" ]; then

    echo "========= copy hcom lib ============"

    # Check if the source code compilation output directory of libboundscheck exists
    if [ ! -d "$LIBBOUNDSCHECK_INSTALL_PATH" ]; then
        mkdir -p "$LIBBOUNDSCHECK_INSTALL_PATH"
    fi

    # Check if libboundscheck.so exists in the compilation output directory; if not, copy it from the system library directories.
    if [ ! -f "$LIBBOUNDSCHECK_INSTALL_PATH/libboundscheck.so" ]; then
        if [ -f "/usr/lib64/libboundscheck.so" ]; then
            cp -v /usr/lib64/libboundscheck.so "$LIBBOUNDSCHECK_INSTALL_PATH"
        elif [ -f "/usr/lib/libboundscheck.so" ]; then
            cp -v /usr/lib/libboundscheck.so "$LIBBOUNDSCHECK_INSTALL_PATH"
        else
            echo "Error: libboundscheck.so not found"
        fi
    fi
fi

# libboundscheck.so 未设置 SONAME，依赖方按名字匹配其 DT_NEEDED 时无法命中已加载实例；
# 这里补一个与 DT_NEEDED 完全一致的 SONAME。
if [ "${BUILD_HCOM}" == "ON" ] && [ -f "${LIBBOUNDSCHECK_INSTALL_PATH}/libboundscheck.so" ]; then
    if command -v patchelf >/dev/null 2>&1; then
        if ! readelf -d "${LIBBOUNDSCHECK_INSTALL_PATH}/libboundscheck.so" | grep -q SONAME; then
            patchelf --set-soname libboundscheck.so "${LIBBOUNDSCHECK_INSTALL_PATH}/libboundscheck.so"
            echo "========= set SONAME for libboundscheck.so done ============"
        fi
    else
        echo "WARN: patchelf not found, skip setting SONAME for libboundscheck.so"
    fi
fi

VERSION="$(tr -d '[:space:]' < "${PROJ_DIR}/VERSION")"

if [ "${BUILD_PYTHON_WHL_TYPE}" == "daily" ]; then
    BUILD_DATE="${BUILD_DATE:-$(date +%Y%m%d)}"
    export MEMFABRIC_VERSION="${VERSION}".dev"${BUILD_DATE}"
elif [ "${BUILD_PYTHON_WHL_TYPE}" == "release" ]; then
    export MEMFABRIC_VERSION="${VERSION}"
else
    export MEMFABRIC_VERSION="${VERSION}+${BUILD_PYTHON_WHL_TYPE}"
fi
echo "VERSION IS ${VERSION}"
GIT_COMMIT=$(git -C "${PROJ_DIR}" rev-parse HEAD) || true
{
    echo "mf version info:"
    echo "mf version: ${MEMFABRIC_VERSION}"
    echo "git: ${GIT_COMMIT}"
    echo "build time: $(TZ=Asia/Shanghai date '+%Y-%m-%d %H:%M:%S %Z')"
} > "${PROJ_DIR}/output/VERSION"
export MEMFABRIC_VERSION_FILE="${PROJ_DIR}/output/VERSION"

if [ "${XPU_TYPE}" == "NPU" ]; then
    BUILD_MODE="${BUILD_MODE}" bash "${PROJ_DIR}/script/kernel/hybm/build.sh"
else
    echo "========= skip build HYBM AICPU: XPU_TYPE is ${XPU_TYPE} ============"
fi

if [ "${BUILD_PYTHON}" != "ON" ]; then
    echo "========= skip build python ============"
        cd ${CURRENT_DIR}
        exit 0
fi

# memfabric_hybrid
mkdir -p ${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/lib
# --- 动态库：lib/ ---
\cp -v "${PROJ_DIR}/output/smem/lib64/libmf_smem.so" "${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/lib/"
\cp -v "${PROJ_DIR}/output/hybm/lib64/libmf_hybm_core.so" "${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/lib/"
\cp -v "${PROJ_DIR}/output/acc_offload/lib64/libmf_acc_offload.so" "${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/lib/"
# --- 头文件：smem/include/host/ ---
mkdir -p ${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/include/smem/host
cp -v "${PROJ_DIR}/output/smem/include/host/"*.h "${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/include/smem/host/"
# --- 头文件：smem/include/device/ ---
mkdir -p ${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/include/smem/device
cp -v "${PROJ_DIR}/output/smem/include/device/"*.h "${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/include/smem/device/"
# --- 头文件：hybm/include/ ---
mkdir -p ${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/include/hybm
cp -v "${PROJ_DIR}/output/hybm/include/"*.h "${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/include/hybm/"

if [ "${BUILD_HCOM}" == "ON" ]; then
    echo "========= copy hcom lib to wheel pkg ============"
    cp -v "${PROJ_DIR}"/output/3rdparty/hcom/lib/libhcom.so "${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/lib"
    cp -v "${LIBBOUNDSCHECK_INSTALL_PATH}"/libboundscheck.so \
          "${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/lib"
fi

if [ "${BUILD_ETCD_BACKEND}" == "ON" ]; then
    echo "========= copy etcd client lib to wheel pkg============"
    cp -v ${PROJ_DIR}/output/etcd/lib64/libetcd_client_v3.so "${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/lib"
fi

cp "${PROJ_DIR}/output/VERSION" "${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/"

# Stage the prebuilt OPS payload as regular wheel package data. build.sh
# already stages and cleans other generated wheel assets in the same way.
WHEEL_KERNEL_DIR="${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/_kernel"
WHEEL_HYBM_DIR="${WHEEL_KERNEL_DIR}/hybm"
rm -rf "${WHEEL_KERNEL_DIR}"
OPS_OUTPUT_DIR="${PROJ_DIR}/output/hybm/aicpu_kernel"
OPS_ARTIFACTS=(cann-hybm-compat.tar.gz libcann_hybm_kernel.json cann_hybm_kernel_version install.sh)
OPS_READY=1
for artifact in "${OPS_ARTIFACTS[@]}"; do
    if [ ! -f "${OPS_OUTPUT_DIR}/${artifact}" ]; then
        OPS_READY=0
        break
    fi
done
if [ "${OPS_READY}" -eq 1 ]; then
    mkdir -p "${WHEEL_HYBM_DIR}"
    for artifact in "${OPS_ARTIFACTS[@]}"; do
        cp "${OPS_OUTPUT_DIR}/${artifact}" "${WHEEL_HYBM_DIR}/"
    done
    echo "========= stage HYBM OPS payload for wheel ============"
else
    echo "========= build wheel without HYBM OPS payload: CANN build was skipped ============"
fi

# 如果 PYTHON_HOME 不存在，则设置默认值
if [ -z "$PYTHON_HOME" ]; then
    # 定义要检查的目录路径
    CHECK_DIR="/usr/local/python3.11"
    # 判断目录是否存在
    if [ -d "$CHECK_DIR" ]; then
        export PYTHON_HOME="$CHECK_DIR"
    else
        export PYTHON_HOME="/usr/local/"
    fi
    echo "Not set PYTHON_HOME，and use $PYTHON_HOME"
fi

python_path_list=("/opt/buildtools/python-3.8.5" "/opt/buildtools/python-3.9.11" "/opt/buildtools/python-3.10.2" "/opt/buildtools/python-3.11.4")
for python_path in "${python_path_list[@]}"
do
    if [ -n "${multiple_python}" ]; then
        export PYTHON_HOME=${python_path}
        export CMAKE_PREFIX_PATH=$PYTHON_HOME
        export LD_LIBRARY_PATH=$PYTHON_HOME/lib
        export PATH=$PYTHON_HOME/bin:$BACK_PATH_EVN

        rm -rf build/
        mkdir -p build/
        if [ "${BUILD_TOOL}" == "cmake" ]; then
            cmake -G "$GENERATOR" -DCMAKE_BUILD_TYPE="${BUILD_MODE}" -DBUILD_OPEN_ABI="${BUILD_OPEN_ABI}" -S . -B build/
            ${MAKE_CMD} -j"${MF_BUILD_JOBS}" -C build
        else
            bazel clean --async
            bazel build //src/... "${BAZEL_ARGS[@]}"
            copy_bazel_artifacts
        fi
    fi

    # memfabric_hybrid
    rm -rf "${PROJ_DIR}"/src/smem/python/memfabric_hybrid/memfabric_hybrid/_pymf_hybrid*.so
    \cp -v "${PROJ_DIR}"/build/src/smem/csrc/python_wrapper/memfabric_hybrid/_pymf_hybrid*.so "${PROJ_DIR}"/src/smem/python/memfabric_hybrid/memfabric_hybrid/
    rm -rf "${PROJ_DIR}"/src/smem/python/memfabric_hybrid/memfabric_hybrid/_pymf_transfer*.so
    \cp -v "${PROJ_DIR}"/build/src/smem/csrc/python_wrapper/mk_transfer_adapter/_pymf_transfer*.so "${PROJ_DIR}"/src/smem/python/memfabric_hybrid/memfabric_hybrid/
    rm -rf "${PROJ_DIR}"/src/smem/python/memfabric_hybrid/memfabric_hybrid/_pymf_acc_offload*.so
    \cp -v "${PROJ_DIR}"/build/src/acc_offload/csrc/python_wrapper/_pymf_acc_offload*.so "${PROJ_DIR}"/src/smem/python/memfabric_hybrid/memfabric_hybrid/

    # zbal .so is cp3X-ABI specific: rebuild inside the loop for each python version.
    if [ "${BUILD_ZBAL}" == "ON" ]; then
        build_zbal_wheel
    fi

    cd "${PROJ_DIR}/src/smem/python/memfabric_hybrid"
    rm -rf build memfabric_hybrid.egg-info memfabric_hybrid_cpu.egg-info
    if check_contains_path "${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/lib"; then
        echo "========= not contain add to LD_LIBRARY_PATH ============"
        export LD_LIBRARY_PATH="${PROJ_DIR}/src/smem/python/memfabric_hybrid/memfabric_hybrid/lib":$LD_LIBRARY_PATH # fix `auditwheel repair` failed
    fi

    python3 setup.py bdist_wheel
    cd "${PROJ_DIR}"

    if [ -z "${multiple_python}" ];then
        break
    fi
done

# memfabric_hybrid
mkdir -p "${PROJ_DIR}/output/memfabric_hybrid/wheel"
cp "${PROJ_DIR}"/src/smem/python/memfabric_hybrid/dist/*.whl "${PROJ_DIR}/output/memfabric_hybrid/wheel"
rm -rf "${PROJ_DIR}"/src/smem/python/memfabric_hybrid/dist
rm -rf "${PROJ_DIR}"/src/smem/python/memfabric_hybrid/memfabric_hybrid/include
rm -rf "${PROJ_DIR}"/src/smem/python/memfabric_hybrid/memfabric_hybrid/lib
rm -rf "${PROJ_DIR}"/src/smem/python/memfabric_hybrid/memfabric_hybrid/script
rm -rf "${PROJ_DIR}"/src/smem/python/memfabric_hybrid/memfabric_hybrid/_kernel
rm -rf "${PROJ_DIR}"/src/smem/python/memfabric_hybrid/zbal \
    "${PROJ_DIR}"/app/zbal/build "${PROJ_DIR}"/app/zbal/output \
    "${PROJ_DIR}"/build/zbal_extract

cd ${CURRENT_DIR}
