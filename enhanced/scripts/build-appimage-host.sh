#!/usr/bin/env bash
# Build the AppImage directly on the host, without Docker, against a local
# dependency prefix (OpenMW's OSG fork, double-precision Bullet, OpenMW's
# recastnavigation fork, linuxdeploy) built by build-host-deps.sh.
#
# The AppImage requires the host's glibc (or newer); use
# build-appimage-ubuntu.sh for portable builds.
#
# Environment: OPENMW_HOST_ROOT (default <repo>/.build/native), plus the
# CMAKE_BUILD_TYPE / OPENMW_LTO_BUILD / OPENMW_BUILD_JOBS variables of
# build-appimage.sh. CC/CXX default to gcc/g++.
set -euo pipefail
source "$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)/common.sh"
export OPENMW_ENHANCED_HOST_BUILD=1
ROOT="$(enhanced_root)"
HOST="${OPENMW_HOST_ROOT:-${ROOT}/.build/native}"
PREFIX="${HOST}/prefix"
BUILD_DIR="${HOST}/build"
APPDIR="${HOST}/AppDir"
export DIST_DIR="${HOST}/dist"
export CC="${CC:-/usr/bin/gcc}" CXX="${CXX:-/usr/bin/g++}"
export CCACHE_DIR="${CCACHE_DIR:-${HOST}/ccache}"
export PATH="${HOST}/linuxdeploy:${PATH}"
export LD_LIBRARY_PATH="${PREFIX}/lib${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
export LINUXDEPLOY="${HOST}/linuxdeploy/linuxdeploy-x86_64.AppImage"
export QMAKE="${QMAKE:-/usr/bin/qmake6}"
[[ -x "${LINUXDEPLOY}" && -f "${PREFIX}/.osg" && -f "${PREFIX}/.bullet" && -f "${PREFIX}/.recast" ]] || {
    echo "Missing host dependencies in ${HOST}; run enhanced/scripts/build-host-deps.sh first." >&2
    exit 1
}
mkdir -p "${DIST_DIR}" "${CCACHE_DIR}"
openmw_configure "${ROOT}" "${BUILD_DIR}" -DCMAKE_PREFIX_PATH="${PREFIX}" \
    -DOpenGL_GL_PREFERENCE=LEGACY -DBUILD_COMPONENTS_TESTS="${OPENMW_HOST_TESTS:-OFF}"
cmake --build "${BUILD_DIR}" --parallel "$(cmake_jobs)"
rm -rf "${APPDIR}"
DESTDIR="${APPDIR}" cmake --install "${BUILD_DIR}"
BUILD_DIR="${BUILD_DIR}" bash "${ROOT}/enhanced/scripts/package-appimage.sh" "${APPDIR}"
