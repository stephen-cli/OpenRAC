# SPU probe

A program for the console that measures what work given to an SPU costs, beside the same work on
the PPU. The port's SPU design rests on its numbers (`docs/port/PS3.md`).

| File | What it is |
|---|---|
| `main.cpp` | the PPU program: starts one SPU thread, gives it work, times it, writes the report |
| `spu.c` | the SPU program: waits for work, does it, says so |
| `probe.h` | what the two share: the work's block, and the pose arithmetic both run from one source |
| `build.sh` | builds both in the toolchain's container; the SPU program is embedded in the PPU's |

## What it measures

- The way to an SPU and back with no work: the SPU woken by a signal (a system call), and the SPU
  reading the work's block in a loop (no system call).
- A read from main memory the SPU waits for: 16, 128 and 1,024 bytes at scattered addresses, and
  16 MB in 16 KB pieces.
- 4,096 mesh instances' vertex constants (`renderer/rsx/rsxgl_draw.cpp`'s
  `mesh_instance_constants`): scalar on the PPU, and on the SPU four floats at a time with its
  reads and writes.
- 150 mobys of 20 joints posed (the common case of
  `assets/geometry/moby_animation_host.cpp`'s `evaluate_keys_host`): the same C on both, and the
  SPU four floats at a time.
- How far the SPU's numbers are from the PPU's. The SPU's single-precision arithmetic rounds
  towards zero, so they differ in the last bits.

The PPU's times are of the PPU alone: in the game its two hardware threads share one core, and the
same code takes two to three times as long.

## Running it

    podman run --rm -v "$PWD:/src" openrac-ps3-dev sh /src/port/tools/ps3/spu-probe/build.sh

The report goes to the TTY and to `/dev_hdd0/tmp/openrac-spu-probe.txt`. Every wait in the program
ends after five seconds, and it leaves through `sysProcessExit`. Under RPCS3 it checks that the
program is right; RPCS3's times say nothing about the console's.
