#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Lenovo Yoga Slim 7x (X1E80100) 增强版 X1EAudio.driver（内嵌 RNNoise 降噪麦）
# 一键宿主机单测 + arm64e/arm64 通用交叉编译 + 薄 arm64e 备选包 + 签名与门禁校验脚本。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
RN_DIR="$ROOT/third_party/rnnoise"
OUT_DIR="$ROOT/out"
TEST_DIR="$OUT_DIR/host-tests"
FAT_BUNDLE="$OUT_DIR/X1EAudio.driver"
THIN_BUNDLE="$OUT_DIR/thin-arm64e/X1EAudio.driver"

CC="${CC:-xcrun clang}"
RN_SRCS=(denoise rnn rnn_data pitch kiss_fft celt_lpc)
RFLAGS=(-std=c11 -O2 -w -DNDEBUG -I "$RN_DIR/include" -I "$RN_DIR/src")
OURS=(-std=c11 -O2 -Wall -Wextra -Werror -I "$ROOT" -I "$RN_DIR/include")

rm -rf "$OUT_DIR"
mkdir -p "$TEST_DIR" "$OUT_DIR/obj-fat" "$OUT_DIR/obj-thin"

echo "==> [1/5] 编译并运行宿主机 DSP V2.1 声学引擎单测 (ASan + UBSan)"
$CC "${OURS[@]}" -fsanitize=address,undefined -fno-omit-frame-pointer \
  "$ROOT/tests/test_audio_dsp.c" \
  "$ROOT/X1EAudioDsp.c" \
  -lm \
  -o "$TEST_DIR/test_audio_dsp"
"$TEST_DIR/test_audio_dsp"

echo "==> [2/5] 编译并运行宿主机 RNNoise、多客户端并发与跨深睡单测 (ASan + UBSan)"
for f in "${RN_SRCS[@]}"; do
  $CC "${RFLAGS[@]}" -c "$RN_DIR/src/$f.c" -o "$TEST_DIR/rn-$f.o"
done
$CC "${OURS[@]}" -fsanitize=address,undefined -fno-omit-frame-pointer -Wno-null-dereference -DX1E_MICNS_TEST_IO \
  "$ROOT/tests/x1e_micns_host.c" \
  "$ROOT/X1EAudioPlugIn.c" \
  "$ROOT/X1EAudioDsp.c" \
  "$ROOT/X1EMicNsCore.c" \
  "$TEST_DIR"/rn-*.o \
  -framework CoreAudio -framework CoreFoundation -framework IOKit -lm \
  -o "$TEST_DIR/x1e_micns_host"
"$TEST_DIR/x1e_micns_host"

build_bundle() {
  local mode="$1"      # fat | thin-arm64e
  local bundle="$2"
  local objdir="$3"
  shift 3
  local arch_flags=("$@")

  mkdir -p "$objdir" "$bundle/Contents/MacOS"
  for f in "${RN_SRCS[@]}"; do
    $CC "${arch_flags[@]}" -mmacosx-version-min=14.0 "${RFLAGS[@]}" \
      -c "$RN_DIR/src/$f.c" -o "$objdir/rn-$f.o"
  done
  $CC "${arch_flags[@]}" -mmacosx-version-min=14.0 "${OURS[@]}" \
    -c "$ROOT/X1EAudioDsp.c" -o "$objdir/X1EAudioDsp.o"
  $CC "${arch_flags[@]}" -mmacosx-version-min=14.0 "${OURS[@]}" \
    -c "$ROOT/X1EMicNsCore.c" -o "$objdir/X1EMicNsCore.o"
  $CC "${arch_flags[@]}" -mmacosx-version-min=14.0 "${OURS[@]}" \
    -c "$ROOT/X1EAudioPlugIn.c" -o "$objdir/X1EAudioPlugIn.o"

  cp "$ROOT/Info.plist" "$bundle/Contents/Info.plist"
  $CC "${arch_flags[@]}" -mmacosx-version-min=14.0 -bundle \
    "$objdir/X1EAudioPlugIn.o" "$objdir/X1EAudioDsp.o" "$objdir/X1EMicNsCore.o" "$objdir"/rn-*.o \
    -framework CoreAudio -framework CoreFoundation -framework IOKit -lm \
    -Wl,-exported_symbol,_X1EAudio_Create \
    -o "$bundle/Contents/MacOS/X1EAudio"

  plutil -lint "$bundle/Contents/Info.plist" >/dev/null
  codesign --force --sign - --timestamp=none "$bundle"
  codesign --verify --strict --verbose=2 "$bundle"
  echo "  [$mode] lipo: $(lipo -archs "$bundle/Contents/MacOS/X1EAudio")"
  nm -g "$bundle/Contents/MacOS/X1EAudio" | grep -q ' T _X1EAudio_Create$'
  nm -u "$bundle/Contents/MacOS/X1EAudio" | grep -q '_IOServiceOpen'
}

echo "==> [3/5] 交叉编译通用胖包 X1EAudio.driver (arm64e + arm64，默认热部署)"
build_bundle "fat" "$FAT_BUNDLE" "$OUT_DIR/obj-fat" -arch arm64e -arch arm64

echo "==> [4/5] 交叉编译薄 arm64e 备选包 (若关闭 AMFI 绕过时用于 TrustCache)"
build_bundle "thin-arm64e" "$THIN_BUNDLE" "$OUT_DIR/obj-thin" -arch arm64e

echo "==> [5/5] 提取校验信息"
FAT_SIZE=$(stat -f %z "$FAT_BUNDLE/Contents/MacOS/X1EAudio")
THIN_SIZE=$(stat -f %z "$THIN_BUNDLE/Contents/MacOS/X1EAudio")
THIN_CDHASH=$(codesign -dvvv "$THIN_BUNDLE" 2>&1 | sed -n 's/^CDHash=\([0-9a-f]*\)$/\1/p' | head -n 1)

echo "完成！"
echo "  通用包 (默认): $FAT_BUNDLE (${FAT_SIZE} bytes)"
echo "  薄 arm64e 包 : $THIN_BUNDLE (${THIN_SIZE} bytes, CDHash=${THIN_CDHASH})"
