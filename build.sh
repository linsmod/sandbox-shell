#!/usr/bin/env bash
# Build everything: libriscv submodule + guest ELF + host binary.
# Run from WSL (or any Linux). Dependencies: cmake, g++, zig.
set -euo pipefail
cd "$(dirname "$0")"
BUILD="${BUILD:-build}"

if [ ! -d libriscv/.git ]; then
    echo "[submodule] initializing libriscv..."
    git submodule update --init --depth 1 libriscv
fi

echo "[libriscv] configuring..."
cmake -S libriscv/lib -B "$BUILD/libriscv" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DRISCV_BINARY_TRANSLATION=OFF -Wno-dev
echo "[libriscv] building..."
cmake --build "$BUILD/libriscv" -j"$(nproc)"

echo "[guest] building sandbox-shell.elf..."
./guest/build_guest.sh

echo "[host] building sandbox_shell..."
g++ -std=c++17 -O2 -I libriscv/lib -I "$BUILD/libriscv" -I host \
    host/smoke_test.cpp host/process.cpp \
    -o "$BUILD/sandbox_shell" "$BUILD/libriscv/libriscv.a" -lpthread

echo "Done. Run: $BUILD/sandbox_shell guest/sandbox-shell.elf"
