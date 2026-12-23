#!/bin/bash
# libdarwin-gl.dylib for iOS 18.7.8 out of the project's own src/eagl.c, over the Mesa that shim.sh prepared (out/libOSMesa.8.dylib.in)
set -euo pipefail
W=$HOME/hakios/gles U=$HOME/hakios/darwin/userland/userland O=$W/out18
source $HOME/hakios/ios18/ul.sh
mkdir -p $O/obj; cd $W
CC="$XNUDEPS/host/bin/xnu-clang -arch arm64e -isysroot $DARWIN_SDK -mios-version-min=16.0"
CF="-O2 -fvisibility=hidden -I$U/src -I$O/obj -Wall -Wno-deprecated-declarations -Wno-unused-function -Wno-format-truncation"
PS=$HOME/hakios/darwin/arch/arm64/tools/pacstrip
llvm-nm --defined-only -g out/libOSMesa.8.dylib.in | awk '$3 ~ /^_gl[A-Z]/ { print substr($3, 2) }' | sort -u > $O/obj/exported-gl.txt
python3 $U/mkeagl.py $U/src/eagl_slots.txt mesa/src/mapi/glapi/registry/gl.xml $O/obj/exported-gl.txt $U/src/eagl.c > $O/obj/eagl_gen.h
$CC $CF -c darwin_gl_setup.c -o $O/obj/setup.o
for f in eagl gl_bergamota ca18_hook; do $CC $CF -c $U/src/$f.c -o $O/obj/$f.o; done
$CC $CF -fno-objc-arc -c $U/src/ca18_context.m -o $O/obj/context.o
$CC -dynamiclib -install_name /darwin/lib/libdarwin-gl.dylib -o $O/libdarwin-gl.dylib.in $O/obj/{setup,context,eagl,gl_bergamota,ca18_hook}.o \
	-framework Foundation -framework CoreFoundation -framework IOKit -framework IOSurface -lobjc out/libOSMesa.8.dylib.in
"$PS" macho $O/libdarwin-gl.dylib.in $O/libdarwin-gl.dylib | tail -2
"$LDID" -S $O/libdarwin-gl.dylib
cp -f out/libOSMesa.8.dylib $O/
llvm-otool -L $O/libdarwin-gl.dylib | tail -n +2
ls -la $O/*.dylib
