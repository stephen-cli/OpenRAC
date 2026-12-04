#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 the OpenRAC contributors
#
# Builds the SPU probe in the toolchain's container (README.md): the SPU program, embedded in the
# PPU program as an array, then the ELF, in OUT (default port/build/spu-probe).
#   podman run --rm -v "$PWD:/src" openrac-ps3-dev sh /src/port/tools/ps3/spu-probe/build.sh
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-$HERE/../../../build/spu-probe}"
mkdir -p "$OUT"
cd "$OUT"
PATH="$PS3DEV/spu/bin:$PS3DEV/ppu/bin:$PS3DEV/bin:$PATH"
spu-gcc -O2 -Wall -Wextra -I"$HERE" -I"$PS3DEV/spu/include" "$HERE/spu.c" -o spu_probe.elf \
    -L"$PS3DEV/spu/lib" -lsputhread
spu-size spu_probe.elf
bin2s -a 64 spu_probe.elf | ppu-as -o spu_probe_elf.o
ppu-g++ -std=c++20 -O2 -mcpu=cell -ffp-contract=off -Wall -Wextra -I"$HERE" \
    -I"$PS3DEV/ppu/include" "$HERE/main.cpp" spu_probe_elf.o -o spu-probe.elf \
    -L"$PS3DEV/ppu/lib" -lrt -llv2 -lm
"$PS3DEV/bin/sprxlinker" spu-probe.elf
ls -l spu-probe.elf
