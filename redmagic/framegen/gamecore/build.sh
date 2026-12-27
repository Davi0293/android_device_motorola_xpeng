#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Build system_ext/lib64/libgppgamecore.so against NX819J system libraries with NDK r27c.
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-$DIR/libgppgamecore.so}"
CXX="${NDK_CXX:-/media/davixpeng/500/claude/prebuilts/android-ndk-r27c/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android35-clang++}"
SYSLIB="${NX819J_LIB64:-/home/davixpeng/Downloads/redmagic-port/unpacked/system/system/lib64}"

"$CXX" -std=c++20 -O2 -fPIC -shared -fno-rtti -fno-exceptions -fvisibility=hidden \
  -Wall -Wno-unused-parameter -Wno-unused-function \
  -I"$DIR" \
  -I"$DIR/zerofg/include" \
  -I"$DIR/zerofg/src" \
  -I"$DIR/zerofg/shaders/prebuilt/rc3" \
  "$DIR/gpp_gamecore.cpp" \
  "$DIR/vk_engine.cpp" \
  "$DIR/zerofg/df_flow.cc" \
  "$SYSLIB/libgui.so" \
  "$SYSLIB/libui.so" \
  "$SYSLIB/libutils.so" \
  -lvulkan -landroid -llog -ldl \
  -static-libstdc++ \
  -Wl,--exclude-libs,ALL \
  -Wl,-soname,libgppgamecore.so \
  -Wl,--allow-shlib-undefined \
  -o "$OUT"

ls -lh "$OUT"
