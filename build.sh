#!/bin/bash
# Builds Mod2Logic.app and the mod2logic command-line tool into build/.
# Needs Xcode or the Command Line Tools (clang, swiftc) and the submodules:
#   git submodule update --init
set -euo pipefail
cd "$(dirname "$0")"
ROOT="$PWD"
SRC="$ROOT/src"
OMPT="$ROOT/third_party/openmpt"
OUT="$ROOT/build"
ARCH="${ARCH:-arm64}"
MINOS=12.0
JOBS="$(sysctl -n hw.ncpu)"
mkdir -p "$OUT/obj" "$OUT/playerpro" "$OUT/openmpt" "$OUT/include"
export ROOT OUT ARCH MINOS

if [ ! -f "$ROOT/third_party/PlayerPRO/MADDriver.source/MainDriver.c" ] || [ ! -f "$OMPT/soundlib/Sndfile.cpp" ]; then
  echo "Submodules missing: run  git submodule update --init"; exit 1
fi
# PlayerPRO engine, with patches/ applied to a copy
PP="$OUT/playerpro-src"
rm -rf "$PP"; cp -R "$ROOT/third_party/PlayerPRO/MADDriver.source" "$PP"
for p in "$ROOT"/patches/playerpro-*.patch; do patch -s -d "$PP" -p1 < "$p"; done

echo "== PlayerPRO engine"
ln -sfn "$PP" "$OUT/include/PlayerPROCore"     # sources include <PlayerPROCore/...>
PP_FLAGS=(-O2 -arch "$ARCH" -mmacosx-version-min=$MINOS -w -DBUILDINGPPRO -DEMBEDPLUGS=1
          -I"$PP" -I"$PP/Import-Export" -I"$OUT/include")
PP_SRC=(DelayOutPut.c Effects.c MainDriver.c FileUtils.c Interrupt.c MADDriver.c OutPut8.c realft.c
        TickRemover.c SndUtils.c stub-VSTPlugIn.c MIDI-Hardware-Stub.c OSX-CoreAudio.c iOS-PlugImport.c)
for f in "${PP_SRC[@]}"; do clang "${PP_FLAGS[@]}" -c "$PP/$f" -o "$OUT/playerpro/${f%.*}.o"; done
for f in CocoaFuncs.m MADDebugStr.m; do clang "${PP_FLAGS[@]}" -fobjc-arc -c "$PP/$f" -o "$OUT/playerpro/${f%.*}.o"; done
for f in 669/669 AMF/AMF DMF/DMF IT/IT MADfg/MADfg MADH/MADH MADI/MADI MED/MED MOD/Mod MTM/MTM Okta/Okta \
         S3M/S3M ULT/ULT UMX/UMX XM/XM; do
  clang "${PP_FLAGS[@]}" -c "$PP/Import-Export/$f.c" -o "$OUT/playerpro/imp_$(basename "$f").o"
done
rm -f "$OUT/libplayerpro.a"; ar rcs "$OUT/libplayerpro.a" "$OUT"/playerpro/*.o

echo "== OpenMPT engine (cached after the first build)"
OMPT_DEFS="-DLIBOPENMPT_BUILD -DMPT_WITH_MINIZ -DMPT_WITH_MINIMP3 -DMPT_WITH_STBVORBIS -DSTB_VORBIS_NO_PULLDATA_API -DSTB_VORBIS_NO_STDIO"
OMPT_INC="-I$OMPT -I$OMPT/common -I$OMPT/include -I$OMPT/src"
export OMPT_DEFS OMPT_INC
compile_one() {
  f="$1"; o="$OUT/openmpt/$(echo "$f" | tr '/' '_').o"
  if [ -f "$o" ] && [ "$o" -nt "$ROOT/$f" ]; then return 0; fi
  case "$f" in
    *.c) clang   -O2 -arch "$ARCH" -mmacosx-version-min=$MINOS -w $OMPT_DEFS $OMPT_INC -c "$ROOT/$f" -o "$o" ;;
    *)   clang++ -std=c++20 -O2 -arch "$ARCH" -mmacosx-version-min=$MINOS -w $OMPT_DEFS $OMPT_INC -c "$ROOT/$f" -o "$o" ;;
  esac || { echo "FAILED: $f"; return 1; }
}
export -f compile_one
xargs -P "$JOBS" -I{} bash -c 'compile_one "$@"' _ {} < "$SRC/openmpt-sources.txt"
rm -f "$OUT/libopenmpt.a"; ar rcs "$OUT/libopenmpt.a" "$OUT"/openmpt/*.o

echo "== converter"
CFLAGS=(-O2 -arch "$ARCH" -mmacosx-version-min=$MINOS -Wall -Wno-multichar -Wno-four-char-constants
        -I"$PP" -I"$OUT/include" -I"$SRC")
for f in Converter Loader Writer LogicX Exs cli; do clang "${CFLAGS[@]}" -c "$SRC/$f.c" -o "$OUT/obj/$f.o"; done
clang++ -std=c++20 -O2 -arch "$ARCH" -mmacosx-version-min=$MINOS -Wno-multichar $OMPT_DEFS $OMPT_INC -I"$SRC" \
  -c "$SRC/OpenMPTConverter.cpp" -o "$OUT/obj/OpenMPTConverter.o"
CORE=("$OUT"/obj/Converter.o "$OUT"/obj/Loader.o "$OUT"/obj/Writer.o "$OUT"/obj/LogicX.o "$OUT"/obj/Exs.o
      "$OUT"/obj/OpenMPTConverter.o "$OUT/libplayerpro.a" "$OUT/libopenmpt.a")
FW=(-framework CoreFoundation -framework Foundation -framework AudioToolbox -framework AudioUnit -framework CoreAudio -lc++)

echo "== mod2logic"
clang++ -arch "$ARCH" -mmacosx-version-min=$MINOS "$OUT/obj/cli.o" "${CORE[@]}" "${FW[@]}" -o "$OUT/mod2logic"

echo "== Mod2Logic.app"
APP="$OUT/Mod2Logic.app"
rm -rf "$APP"; mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
swiftc -O -target "$ARCH-apple-macos$MINOS" -import-objc-header "$SRC/BridgingHeader.h" -I "$SRC" \
  "$SRC/main.swift" "${CORE[@]}" "${FW[@]}" -framework AppKit -o "$APP/Contents/MacOS/Mod2Logic"
cp "$SRC/Info.plist" "$APP/Contents/Info.plist"
cp -R "$ROOT/template/Mod2Logic Template.logicx" "$APP/Contents/Resources/"
cp "$OMPT/LICENSE" "$APP/Contents/Resources/OpenMPT-LICENSE.txt"
printf 'APPL????' > "$APP/Contents/PkgInfo"
codesign --force --sign - "$APP" >/dev/null
codesign --force --sign - "$OUT/mod2logic" >/dev/null

echo
echo "Built $APP and $OUT/mod2logic"
