#!/usr/bin/env bash
set -euo pipefail

source "$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)/common.sh"

usage() {
    cat <<'EOF'
Usage: ./enhanced/scripts/build-appimage-ubuntu.sh [--bullet-threading on|off]

Build a portable OpenMW Enhanced AppImage in an Ubuntu 24.04 LTS container
(glibc 2.39), so it runs on Ubuntu 24.04 and newer distributions:
  .build/ubuntu2404/dist/OpenMW-Enhanced-x86_64.AppImage

The Arch build (build-appimage.sh) and its caches are not affected.

Options:
  --bullet-threading on|off  Image's multithreaded double-precision Bullet,
                             or a private unthreaded build. Default: on.
  -h, --help                 Show this help.

Environment:
  OPENMW_UBUNTU_CACHE_ROOT   Cache/output root (default: <repo>/.build/ubuntu2404)
  OPENMW_UBUNTU_IMAGE        Image tag (default: openmw-enhanced-appimage:ubuntu2404)
  OPENMW_UBUNTU_BASE_IMAGE   Base image (default: ubuntu:24.04)
  OPENMW_DOCKER_PULL=1       Refresh the base image before building
  OPENMW_MAX_GLIBC           GLIBC ceiling enforced after packaging (default 2.39)
  CMAKE_BUILD_TYPE, OPENMW_LTO_BUILD, OPENMW_USE_MIMALLOC,
  OPENMW_MIMALLOC_DIAGNOSTICS, OPENMW_BUILD_JOBS  as for build-appimage.sh
EOF
}

for arg in "$@"; do
    case "${arg}" in
        -h|--help)
            usage
            exit 0
            ;;
    esac
done

ROOT="$(enhanced_root)"
BULLET_THREADING="$(parse_bullet_threading "$@")"

if [[ "${IN_OPENMW_ENHANCED_CONTAINER:-0}" != "1" ]]; then
    CACHE_ROOT="${OPENMW_UBUNTU_CACHE_ROOT:-${ROOT}/.build/ubuntu2404}"
    IMAGE="${OPENMW_UBUNTU_IMAGE:-openmw-enhanced-appimage:ubuntu2404}"
    mkdir -p "${CACHE_ROOT}/cmake" "${CACHE_ROOT}/ccache" "${CACHE_ROOT}/downloads" "${CACHE_ROOT}/dist"
    CACHE_ROOT="$(cd -- "${CACHE_ROOT}" && pwd)"

    pull_args=()
    if [[ "${OPENMW_DOCKER_PULL:-0}" == 1 ]]; then
        pull_args+=(--pull)
    fi
    build_jobs_arg=()
    if [[ -n "${OPENMW_BUILD_JOBS:-}" ]]; then
        build_jobs_arg+=(--build-arg "DEPS_JOBS=${OPENMW_BUILD_JOBS}")
    fi
    # Context is enhanced/docker only; the Dockerfile copies nothing from it.
    docker build "${pull_args[@]}" "${build_jobs_arg[@]}" \
        --build-arg "UBUNTU_IMAGE=${OPENMW_UBUNTU_BASE_IMAGE:-ubuntu:24.04}" \
        -f "${ROOT}/enhanced/docker/Dockerfile.ubuntu2404" -t "${IMAGE}" "${ROOT}/enhanced/docker"

    volume_suffix="${OPENMW_DOCKER_VOLUME_SUFFIX:-:z}"
    docker_tty_args=()
    if [[ -t 1 ]]; then
        docker_tty_args+=(-t)
    fi

    exec docker run --rm "${docker_tty_args[@]}" \
        -e IN_OPENMW_ENHANCED_CONTAINER=1 \
        -e OPENMW_ENHANCED_TOOLCHAIN=ubuntu2404 \
        -e OPENMW_SOURCE_DIR="${OPENMW_SOURCE_DIR:-}" \
        -e OPENMW_BULLET_THREADING="${BULLET_THREADING}" \
        -e CMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE:-Release}" \
        -e OPENMW_LTO_BUILD="${OPENMW_LTO_BUILD:-ON}" \
        -e OPENMW_USE_MIMALLOC="${OPENMW_USE_MIMALLOC:-ON}" \
        -e OPENMW_MIMALLOC_DIAGNOSTICS="${OPENMW_MIMALLOC_DIAGNOSTICS:-OFF}" \
        -e OPENMW_BUILD_JOBS="${OPENMW_BUILD_JOBS:-}" \
        -e OPENMW_MAX_GLIBC="${OPENMW_MAX_GLIBC:-2.39}" \
        -e CCACHE_DIR=/ccache \
        -v "${ROOT}:/src${volume_suffix}" \
        -v "${CACHE_ROOT}/cmake:/build${volume_suffix}" \
        -v "${CACHE_ROOT}/ccache:/ccache${volume_suffix}" \
        -v "${CACHE_ROOT}/downloads:/downloads${volume_suffix}" \
        -v "${CACHE_ROOT}/dist:/dist${volume_suffix}" \
        -w /src \
        "${IMAGE}" \
        /src/enhanced/scripts/build-appimage-ubuntu.sh "$@"
fi

# Inside the container: OPENMW_ENHANCED_TOOLCHAIN=ubuntu2404 makes the shared
# helpers (common.sh, prepare-bullet.sh, package-appimage.sh) accept Ubuntu.
export OPENMW_ENHANCED_TOOLCHAIN=ubuntu2404
require_arch_container
SOURCE_DIR="$(find_openmw_source_dir "$ROOT")"
git config --global --add safe.directory "${SOURCE_DIR}"
BUILD_ROOT="${OPENMW_BUILD_ROOT:-/build}/appimage/${BULLET_THREADING}"
BUILD_DIR="${BUILD_ROOT}/build"
APPDIR="${BUILD_ROOT}/AppDir"
JOBS="$(cmake_jobs)"

bullet_args=()
if [[ "$BULLET_THREADING" == off ]]; then
    BULLET_PREFIX="$("${ROOT}/enhanced/scripts/prepare-bullet.sh")"
    bullet_args=(-DCMAKE_PREFIX_PATH="$BULLET_PREFIX" -DBULLET_ROOT="$BULLET_PREFIX" -DBULLET_STATIC=ON)
fi

rm -rf "${APPDIR}"
mkdir -p "${APPDIR}" "${CCACHE_DIR:-/ccache}"
rm -rf "${BUILD_DIR}/resources/vfs"

openmw_configure "${SOURCE_DIR}" "${BUILD_DIR}" "${bullet_args[@]}"

cmake --build "${BUILD_DIR}" --parallel "${JOBS}"
DESTDIR="${APPDIR}" cmake --install "${BUILD_DIR}"

"${ROOT}/enhanced/scripts/package-appimage.sh" "${APPDIR}"

# The AppImage contains exactly this AppDir; enforce the portability floor.
"${ROOT}/enhanced/scripts/check-appimage-glibc.sh" "${APPDIR}" "${OPENMW_MAX_GLIBC:-2.39}"
