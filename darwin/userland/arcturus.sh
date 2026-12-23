#!/bin/bash
# Arcturus Engine (arcturus-engine) for iOS 26/27, arm64e, into $OBJ (darwin/userland/env.sh): $OBJ/ArcturusEngine,
# the executable of ArcturusEngine.bundle, which root26-darwin.sh puts into /darwin/lib/ArcturusEngine.bundle
# (and symlinks DarwinMetal.bundle -> ArcturusEngine.bundle for flashed system volume compatibility).
#
# Built from graphics/arcturus/runtime/ArcturusEngineCA.m + runtime/ca_paths.c over out/ios/libarcturus-engine.a
# (make ios MESA=1) and Mesa's compiler archives (graphics/arcturus/tools/mk-mesa.sh). The core's tables are one chip's:
# the board's (BOARD, env.sh), or A618=1 for the Adreno 618's and A618= for the 635's.
set -e
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"
M=$IOS_REPO/graphics/arcturus
export IOS_ARCH=arm64e
case $BOARD in
	miatoll) A618=${A618-1} ;;
esac
CHIP=()
ENGINE=$M/out/ios/libarcturus-engine.a
if [ -n "${A618:-}" ]; then
	CHIP=(-DARCTURUS_ENGINE_A618)
	ENGINE=$M/out/ios-a618/libarcturus-engine.a
fi
mkdir -p "$OBJ"
"$M/tools/mk-mesa.sh" > "$OBJ/mk-mesa.log" 2>&1 || { tail -20 "$OBJ/mk-mesa.log" >&2; exit 1; }
make -s -C "$M" ios MESA=1 A618="${A618:-}" IOS_ARCH=$IOS_ARCH XNUDEPS="$XNUDEPS" SDK="$SDK" -j"$(nproc)"
TMPMK=$(mktemp /tmp/arcturus-mesa-libs.XXXXXX.mk)
trap 'rm -f "$TMPMK"' EXIT
printf 'include tools/compiler.mk\nprint:\n\t@echo $(ARCTURUS_ENGINE_IOS_MESA_LIBS)\n' > "$TMPMK"
MESA_LIBS=$(make -s -C "$M" -f "$TMPMK" IOS_ARCH=$IOS_ARCH XNUDEPS="$XNUDEPS" print)
# shellcheck disable=SC2086  # (DYN and MESA_LIBS are lists of words)
$DYN "${CHIP[@]}" -bundle -framework Foundation -framework IOKit -framework IOSurface -framework Metal -lobjc \
	-I"$M/include" -I"$M/runtime" -o "$OBJ/ArcturusEngine" "$M/runtime/ArcturusEngineCA.m" "$M/runtime/ca_paths.c" "$ENGINE" $MESA_LIBS -lc++
pac_strip "$OBJ/ArcturusEngine"
"$LDID" -S "$OBJ/ArcturusEngine"
SIZE=$(wc -c < "$OBJ/ArcturusEngine" | tr -d " ")    # (stat differs between a Mac's and GNU's, and either may come first)
echo "  ArcturusEngine: $(file -b "$OBJ/ArcturusEngine" | cut -c1-60), $SIZE bytes"
