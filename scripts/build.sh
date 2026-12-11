#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds ikernel for Android arm64 into build/android.
set -e
cd "$(dirname "$0")/.."
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
GEN="Unix Makefiles"
command -v ninja >/dev/null 2>&1 && GEN=Ninja
cmake -S . -B build/android -G "$GEN" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-33 >/dev/null
cmake --build build/android -j"$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)"
