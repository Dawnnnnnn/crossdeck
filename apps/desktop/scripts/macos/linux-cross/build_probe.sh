#!/usr/bin/env bash
# Disposable probe, NOT an installer or a release build.
#
# Usage: build_probe.sh <x86_64|arm64> <output-directory>
# Inputs: OSXCROSS_TARGET_DIR, OSXCROSS_SDK_DIR and a directory containing
# nlohmann/include/nlohmann/json.hpp under the output directory.
set -euo pipefail

arch="${1:?arch is required (x86_64 or arm64)}"
out="${2:?probe output directory is required}"
root="$(cd "$(dirname "$0")/../../../../../.." && pwd)"

case "$arch" in
  x86_64) osx_arch=x86_64 ;;
  arm64) osx_arch=arm64 ;;
  *) echo "Unsupported architecture: $arch" >&2; exit 2 ;;
esac

: "${OSXCROSS_TARGET_DIR:?Set OSXCROSS_TARGET_DIR to the OSXCross target directory}"
: "${OSXCROSS_SDK_DIR:?Set OSXCROSS_SDK_DIR to the OSXCross extracted SDK directory}"
export OSXCROSS_DEFAULT_ARCH="$arch"
export OSXCROSS_DEFAULT_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-13.0}"

wrappers="$OSXCROSS_TARGET_DIR/bin"
conf="$("$wrappers/osxcross-conf")"
target_version="$(sed -n 's/^export OSXCROSS_TARGET="\(.*\)"$/\1/p' <<< "$conf")"
[[ -n "$target_version" ]] || { echo "Cannot determine OSXCross Darwin target" >&2; exit 1; }
triple="${osx_arch}-apple-${target_version}"
clangxx="$wrappers/${triple}-clang++"
[[ -x "$clangxx" ]] || { echo "Missing OSXCross $arch wrapper: $clangxx" >&2; exit 1; }
sdk="$OSXCROSS_SDK_DIR/MacOSX15.5.sdk"
[[ -d "$sdk" ]] || { echo "Missing extracted macOS SDK at $sdk" >&2; exit 1; }
[[ -f "$out/nlohmann/include/nlohmann/json.hpp" ]] || { echo "Missing pinned nlohmann/json.hpp" >&2; exit 1; }

mkdir -p "$out/objects"
echo "Using $clangxx ($("$clangxx" --version | head -n 1))"
echo "SDK: $sdk"

# Exercise Objective-C++ ARC and two Apple frameworks not available in the
# open-source OSXCross SDK. Architecture is taken from the wrapper's triple.
cat > "$out/metal.mm" <<'CPP'
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        (void)device;
    }
    return 0;
}
CPP
"$clangxx" -fobjc-arc -std=c++17 -O2 -mmacosx-version-min="$OSXCROSS_DEFAULT_DEPLOYMENT_TARGET" \
  "$out/metal.mm" -framework Foundation -framework Metal -o "$out/metal-probe"

# Exercise the real shared wire sources, including TargetConditionals and JSON.
for src in "$root"/libs/wire/src/*.cpp; do
  obj="$out/objects/$(basename "$src" .cpp).o"
  "$clangxx" -std=c++17 -O2 -DNDEBUG -mmacosx-version-min="$OSXCROSS_DEFAULT_DEPLOYMENT_TARGET" \
    -I"$root/libs/wire/include" -I"$out/nlohmann/include" -c "$src" -o "$obj"
done

# Exercise the real AudioServerPlugIn source bundled by the macOS package.
"$clangxx" -std=c++17 -O2 -fPIC -fvisibility=hidden \
  -mmacosx-version-min="$OSXCROSS_DEFAULT_DEPLOYMENT_TARGET" -c \
  "$root/apps/desktop/src/platform/macos/virtual_microphone/crossdesk_microphone.cpp" \
  -o "$out/objects/crossdesk_microphone.o"

# Structural checks only; the Linux host cannot execute these macOS binaries.
{
  echo "arch=$arch"
  echo "rust_target=$([[ "$arch" == arm64 ]] && echo aarch64-apple-darwin || echo x86_64-apple-darwin)"
  echo "sdk_version=$SDK_VERSION"
  echo "deployment_target=$OSXCROSS_DEFAULT_DEPLOYMENT_TARGET"
  echo "wrapper=$clangxx"
  sha256sum "$out/metal-probe" "$out/objects/"*.o
  file "$out/metal-probe" "$out/objects/"*.o
  llvm-objdump --macho --private-headers "$out/metal-probe" | grep -A4 'LC_BUILD_VERSION'
} > "$out/probe.txt"

for binary in "$out/metal-probe" "$out/objects/"*.o; do
  description="$(file -b "$binary")"
  [[ "$description" == *"Mach-O"* && "$description" == *"$arch"* ]] || {
    echo "Unexpected artifact format for $binary: $description" >&2
    exit 1
  }
done
cat "$out/probe.txt"
echo "PASS: $arch Mach-O artifacts were produced; runtime/package validation is still required on macOS."
