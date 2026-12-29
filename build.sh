#!/bin/sh
# Run on macOS with Xcode Command Line Tools installed.
set -e
cd "$(dirname "$0")"
[ -d MacKernelSDK ] || git clone --depth 1 https://github.com/acidanthera/MacKernelSDK.git
SDK="$(xcrun --show-sdk-path)"
OUT=RT3290Scan.kext/Contents
mkdir -p "$OUT/MacOS"
cp Info.plist "$OUT/"
xcrun clang++ -arch x86_64 -isysroot "$SDK" -mkernel -nostdinc \
  -I"$PWD/MacKernelSDK/Headers" \
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
  -fno-rtti -fno-exceptions -fno-builtin \
  -nostdlib -Wl,-kext -lkmodc++ -lkmod -lcc_kext \
  RT3290Scan.cpp -o "$OUT/MacOS/RT3290Scan"
echo "Built RT3290Scan.kext"

