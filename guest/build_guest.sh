#!/usr/bin/env bash
# Build the freestanding RISC-V guest (no libc) for the sandbox.
#
# zig resolution order:
#   1. $ZIG env var, if set
#   2. `zig` on PATH
#   3. Windows zig.exe (WinGet install) reachable from WSL
set -euo pipefail
cd "$(dirname "$0")"

ZIG="${ZIG:-}"
if [ -z "$ZIG" ]; then
    if command -v zig >/dev/null 2>&1; then
        ZIG="zig"
    elif [ -x "/mnt/c/Users/linswin/AppData/Local/Microsoft/WinGet/Packages/zig.zig_Microsoft.Winget.Source_8wekyb3d8bbwe/zig-x86_64-windows-0.16.0/zig.exe" ]; then
        ZIG="/mnt/c/Users/linswin/AppData/Local/Microsoft/WinGet/Packages/zig.zig_Microsoft.Winget.Source_8wekyb3d8bbwe/zig-x86_64-windows-0.16.0/zig.exe"
    else
        echo "zig not found. Install it (https://ziglang.org/download/) or set ZIG=/path/to/zig" >&2
        exit 1
    fi
fi

"$ZIG" cc -target riscv64-linux-musl -O2 -nostdlib -static -fno-stack-protector -fno-builtin \
    -o sandbox-shell.elf main.c
echo "OK: sandbox-shell.elf"
