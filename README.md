# sandbox_shell

A RISC-V sandboxed shell built on [libriscv](https://github.com/libriscv/libriscv). The guest is a freestanding RISC-V program (no libc) that implements a minimal POSIX-like shell with pipes; the host is a C++ harness that serves filesystem + socket syscalls and runs the guest through libriscv's machine API.

This project was originally developed inside a local libriscv checkout (untracked, never upstreamed), then extracted into a standalone repository with `libriscv` vendored as a **git submodule**.

## Layout

```
sandbox_shell/
├── libriscv/        # submodule → https://github.com/libriscv/libriscv (master)
├── host/            # C++ host: process.cpp/hpp, vfs.hpp, smoke_test.cpp
├── guest/           # freestanding RISC-V guest: main.c, common.h, build_guest.sh
├── build.sh         # one-shot build: libriscv + guest + host
└── README.md
```

## Build (Linux / WSL)

Dependencies: `cmake`, `g++`, and `zig` (for the guest cross-compiler, see https://ziglang.org/download/).

```bash
./build.sh
```

This will:

1. Init the `libriscv` submodule if missing.
2. Configure + build libriscv into `build/libriscv/` (target `riscv`, static lib).
3. Cross-compile the guest with `zig cc -target riscv64-linux-musl` → `guest/sandbox-shell.elf`.
4. Compile the host binary → `build/sandbox_shell`.

## Run

```bash
./build/sandbox_shell guest/sandbox-shell.elf
```

`smoke_test.cpp` runs a predefined command list (including pipes) against the guest when started with the ELF as its argument.

## Updating the libriscv submodule

```bash
git submodule update --init --depth 1 libriscv   # shallow, first time
git -C libriscv fetch origin && git -C libriscv checkout origin/master
```

## Known caveat: fork + bulk writes on master

The default libriscv build (`RISCV_FLAT_RW_ARENA=ON` + `RISCV_VIRTUAL_PAGING=ON`) has a view split: `read/write<T>` and guest loads go through the flat arena, while `memcpy`/`copy_to_guest`/`memset` go through the page table. After a CoW fork the first bulk write privatizes a page and never reaches the arena — see [libriscv PR #431](https://github.com/libriscv/libriscv/pull/431) / [issue #430](https://github.com/libriscv/libriscv/issues/430).

Note: upstream's position (issue #430) is that CoW forking fundamentally cannot share a non-empty flat arena (guest execution writes straight through the arena), so forking is only sound with virtual paging / an empty arena. This project currently avoids `copy_to_guest` for that reason.

If you do need CoW forks on a build with an arena, pin the submodule to the fix branch instead:

```bash
git -C libriscv remote add fork https://github.com/linsmod/libriscv.git
git -C libriscv fetch fork fix/fork-copy-bulk-writes-arena
git -C libriscv checkout FETCH_HEAD
```
