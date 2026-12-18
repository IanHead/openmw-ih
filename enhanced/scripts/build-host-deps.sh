#!/usr/bin/env bash
# Host (no Docker) dependency prefix for build-appimage-host.sh, mirroring the
# pins in enhanced/docker/Dockerfile.ubuntu2404.
set -euo pipefail
# Pin the system toolchain: a compiler wrapper earlier on PATH (zig, clang with
# libc++) would produce libraries ABI-incompatible with the GCC-built engine.
export CC="${CC:-/usr/bin/gcc}" CXX="${CXX:-/usr/bin/g++}"
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
N="${OPENMW_HOST_ROOT:-${ROOT}/.build/native}"
P=$N/prefix; S=$N/src; mkdir -p $P $S
J="${OPENMW_BUILD_JOBS:-$(nproc)}"
cd $S
if [ ! -f $P/.osg ]; then
  curl -fsSL https://github.com/OpenMW/osg/archive/e568aace1e62de021df9955c62429cbe55516fd3.zip -o osg.zip
  rm -rf osg osg-e568*; unzip -q osg.zip && mv osg-e568* osg
  cmake -S osg -B osg/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$P -DLIB_POSTFIX= \
    -DBUILD_OSG_APPLICATIONS=OFF -DBUILD_OSG_EXAMPLES=OFF -DBUILD_DOCUMENTATION=OFF \
    -DBUILD_OSG_DEPRECATED_SERIALIZERS=ON -DDYNAMIC_OPENSCENEGRAPH=ON -DDYNAMIC_OPENTHREADS=ON \
    -DOPENGL_PROFILE=GL2 -DOSG_USE_FLOAT_MATRIX=OFF -DOSG_USE_FLOAT_PLANE=OFF -DOSG_USE_FLOAT_QUAT=OFF \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DCMAKE_DISABLE_FIND_PACKAGE_GDAL=ON -DCMAKE_DISABLE_FIND_PACKAGE_GTA=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_CURL=ON -DCMAKE_DISABLE_FIND_PACKAGE_Jasper=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_OpenEXR=ON -DCMAKE_DISABLE_FIND_PACKAGE_GStreamer=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_SDL=ON -DCMAKE_DISABLE_FIND_PACKAGE_SDL2=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_FFmpeg=ON -DCMAKE_DISABLE_FIND_PACKAGE_Poppler-glib=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_RSVG=ON -DCMAKE_DISABLE_FIND_PACKAGE_GtkGl=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_Inventor=ON -DCMAKE_DISABLE_FIND_PACKAGE_LibLAS=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_FBX=ON -DCMAKE_DISABLE_FIND_PACKAGE_Asio=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_ZeroConf=ON -DCMAKE_DISABLE_FIND_PACKAGE_DCMTK=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_OpenCascade=ON -DCMAKE_DISABLE_FIND_PACKAGE_LIBVNCSERVER=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_TIFF=ON -DOpenGL_GL_PREFERENCE=LEGACY -DCMAKE_LIBRARY_PATH=/usr/lib/x86_64-linux-gnu -DOPENGL_gl_LIBRARY=/usr/lib/x86_64-linux-gnu/libGL.so
  cmake --build osg/build -j$J && cmake --install osg/build && touch $P/.osg
fi
if [ ! -f $P/.bullet ]; then
  curl -fsSL https://github.com/bulletphysics/bullet3/archive/refs/tags/3.25.tar.gz -o bullet.tgz
  rm -rf bullet; mkdir bullet; tar xzf bullet.tgz --strip-components=1 -C bullet
  cmake -S bullet -B bullet/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$P -DLIB_SUFFIX= \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DBUILD_SHARED_LIBS=ON -DINSTALL_LIBS=ON -DUSE_DOUBLE_PRECISION=ON -DBULLET2_MULTITHREADING=ON \
    -DBUILD_BULLET2_DEMOS=OFF -DBUILD_BULLET3=OFF -DBUILD_CPU_DEMOS=OFF -DBUILD_EXTRAS=OFF \
    -DBUILD_OPENGL3_DEMOS=OFF -DBUILD_UNIT_TESTS=OFF -DBUILD_PYBULLET=OFF -DUSE_GLUT=OFF -DUSE_GRAPHICAL_BENCHMARK=OFF
  cmake --build bullet/build -j$J && cmake --install bullet/build && touch $P/.bullet
fi
if [ ! -f $P/.recast ]; then
  curl -fsSL https://github.com/OpenMW/recastnavigation/archive/03259f3287ff8330f0d66fcd98d022edddffaa97.zip -o recast.zip
  rm -rf recast recastnavigation-*; unzip -q recast.zip && mv recastnavigation-* recast
  cmake -S recast -B recast/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$P -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DBUILD_SHARED_LIBS=ON -DRECASTNAVIGATION_DEMO=OFF -DRECASTNAVIGATION_TESTS=OFF -DRECASTNAVIGATION_EXAMPLES=OFF
  cmake --build recast/build -j$J && cmake --install recast/build && touch $P/.recast
fi
mkdir -p $N/linuxdeploy
cd $N/linuxdeploy
[ -f linuxdeploy-x86_64.AppImage ] || curl -fsSL https://github.com/linuxdeploy/linuxdeploy/releases/download/1-alpha-20251107-1/linuxdeploy-x86_64.AppImage -o linuxdeploy-x86_64.AppImage
[ -f linuxdeploy-plugin-qt-x86_64.AppImage ] || curl -fsSL https://github.com/linuxdeploy/linuxdeploy-plugin-qt/releases/download/continuous/linuxdeploy-plugin-qt-x86_64.AppImage -o linuxdeploy-plugin-qt-x86_64.AppImage
chmod +x *.AppImage
echo DEPS_DONE
