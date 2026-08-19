#!/usr/bin/env bash
# Build the freestanding RISC-V guest. Requires zig (https://ziglang.org/download/).
set -euo pipefail
cd "$(dirname "$0")"
if ! command -v zig >/dev/null 2>&1; then
    echo "zig not found. Install from https://ziglang.org/download/" >&2
    exit 1
fi
zig cc -target riscv64-linux-musl -O2 main.c -o sandbox-shell.elf
echo "OK: sandbox-shell.elf"
