#!/usr/bin/env bash
set -euo pipefail

# Universal build script for Android (NDK or on-device Termux clang) and Linux host.
API="${API:-29}"
OUT="${OUT:-build/palmguard}"
mkdir -p "$(dirname "$OUT")"

if [ -n "${ANDROID_NDK_HOME:-}" ]; then
    HOST_TAG=""
    for tag in linux-x86_64 darwin-x86_64 darwin-arm64 windows-x86_64; do
        if [ -d "$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/$tag/bin" ]; then
            HOST_TAG="$tag"
            break
        fi
    done
    if [ -z "$HOST_TAG" ]; then
        echo "ERROR: Could not locate NDK prebuilt toolchain under $ANDROID_NDK_HOME" >&2
        exit 1
    fi
    CC="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/$HOST_TAG/bin/aarch64-linux-android${API}-clang"
    "$CC" -O2 -Wall -Wextra -std=c11 -pie -o "$OUT" src/palmguard.c
else
    CC="${CC:-clang}"
    "$CC" -O2 -Wall -Wextra -std=c11 -o "$OUT" src/palmguard.c
fi

echo "Built $OUT"
