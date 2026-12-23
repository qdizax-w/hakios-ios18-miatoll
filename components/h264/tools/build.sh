#!/bin/bash
# build.sh OUT: libdarwin-h264.dylib, a software H.264 encoder for VideoToolbox: OpenH264 (BSD-2-Clause) and this directory's src/
#   XNUDEPS, DARWIN_SDK, LDID as for the other plug-ins; OPENH264=DIR: its source, else 2.6.0 is fetched into XNUDEPS
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd) OUT=${1:?build.sh OUT}
VERSION=2.6.0 SHA=558544ad358283a7ab2930d69a9ceddf913f4a51ee9bf1bfb9e377322af81a69
if [ -z "${OPENH264:-}" ]; then
	OPENH264=$XNUDEPS/openh264-$VERSION
	if [ ! -d "$OPENH264" ]; then
		T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
		curl -fsSL -o "$T/o.tgz" "https://github.com/cisco/openh264/archive/refs/tags/v$VERSION.tar.gz"
		echo "$SHA  $T/o.tgz" | sha256sum -c --quiet
		tar -xzf "$T/o.tgz" -C "$T"; mv "$T/openh264-$VERSION" "$OPENH264"
	fi
fi
W=$OPENH264/codec O=$(mktemp -d); trap 'rm -rf "$O" "${T:-}"' EXIT
CC="$XNUDEPS/host/bin/xnu-clang -arch arm64e -isysroot $DARWIN_SDK -mios-version-min=16.0 -O3 -fvisibility=hidden"
INC="-I$W/api/wels -I$W/common/inc -I$W/common/arm64 -I$W/encoder/core/inc -I$W/encoder/plus/inc -I$W/processing/interface -I$W/processing/src/common -I$W/processing/src -I$HERE/src"
export CC INC O HERE
one() {
	N=$O/$(echo "$1" | tr / _).o
	case $1 in
	*.cpp) $CC -std=c++11 -fno-exceptions -fno-rtti -w -DHAVE_NEON_AARCH64 -DAPPLE_IOS -include "$HERE/src/h264_sem.h" $INC -x c++ -c "$1" -o "$N" ;;
	*.S)   $CC -w -DHAVE_NEON_AARCH64 -D__APPLE__ $INC -c "$1" -o "$N" ;;
	*)     $CC -Wall $INC -c "$1" -o "$N" ;;
	esac
}
export -f one
{ ls "$W"/common/src/*.cpp "$W"/encoder/core/src/*.cpp "$W"/encoder/plus/src/*.cpp; find "$W/processing/src" -name '*.cpp'
  ls "$W"/common/arm64/*.S "$W"/encoder/core/arm64/*.S "$W"/processing/src/arm64/*.S; ls "$HERE"/src/*.c; } | grep -v DllEntry |
	xargs -P "$(nproc)" -I{} bash -c 'set -e; one "$1"' _ {}
$CC --ld-path="$DARWIN_LD" -dynamiclib -install_name /darwin/lib/libdarwin-h264.dylib -framework CoreFoundation -framework CoreMedia -framework CoreVideo \
	-lc++ -o "$OUT.in" "$O"/*.o
"$HERE/../../arch/arm64/tools/pacstrip" macho "$OUT.in" "$OUT" | tail -1
rm -f "$OUT.in"; "$LDID" -Cadhoc -S "$OUT"; ls -la "$OUT"
