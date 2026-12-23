#!/bin/bash
# Mesa 25.0.7 (OSMesa with OpenGL ES contexts, softpipe + freedreno) for iOS arm64e, on this Linux PC.
set -euo pipefail
W=$HOME/hakios/gles; cd "$W"
export XNUDEPS=$HOME/hakios/xnudeps THEOS=$HOME/hakios/xnudeps/theos XNU_CLANG_DIR=/usr/bin
SDK=$HOME/hakios/ios18/sdks/s/iPhoneOS16.5.sdk
CC=$XNUDEPS/host/bin/xnu-clang
export PATH=$W/venv/bin:$PATH
cat > cross.ini <<INI
[binaries]
c = ['$CC', '-arch', 'arm64e', '-isysroot', '$SDK', '-D_DARWIN_C_SOURCE']
cpp = ['$CC++', '-arch', 'arm64e', '-isysroot', '$SDK', '-D_DARWIN_C_SOURCE', '-fuse-cxa-atexit']
objc = ['$CC', '-arch', 'arm64e', '-isysroot', '$SDK', '-D_DARWIN_C_SOURCE']
ar = 'llvm-ar'
ranlib = 'llvm-ranlib'
strip = 'llvm-strip'
pkg-config = 'false'

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64e'
endian = 'little'

[properties]
needs_exe_wrapper = true
INI
[ -f build/build.ninja ] || meson setup build mesa --cross-file cross.ini --wrap-mode=nofallback \
	--prefix=/darwin --libdir=lib --buildtype=release -Db_ndebug=true \
	-Dplatforms= -Dgallium-drivers=softpipe,freedreno -Dfreedreno-kmds=msm -Dvulkan-drivers= -Dglx=disabled \
	-Degl=disabled -Dgbm=disabled -Dosmesa=true -Dllvm=disabled -Dshared-glapi=enabled -Dgles1=enabled \
	-Dgles2=enabled -Dopengl=true -Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dshader-cache=enabled \
	-Dshader-cache-max-size=128M -Dvalgrind=disabled -Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= -Dtools= \
	-Dgallium-vdpau=disabled -Dgallium-va=disabled -Dgallium-xa=disabled -Dlmsensors=disabled -Dbuild-tests=false
ninja -j4 -C build src/gallium/targets/osmesa/libOSMesa.8.dylib
