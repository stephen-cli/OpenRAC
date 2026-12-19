# The PS3's limits

What code for the PS3 build must respect, in one place. Each line is a
limit or a fault that was measured or met on the console; how it was
found is in [PS3.md](PS3.md), [the RSX layer](../../port/renderer/rsx/README.md)
and [the toolchain](../../port/tools/ps3/README.md). Review a change
against this page before it is built.

## Main memory

- A program has 213 MB, not the hardware's 256.
- The heap gives nothing back to the system and fragments: what a level
  frees is free inside the heap only. A block of 4 MB or more is the
  system's and goes back when freed, and so is a block of 256 KB or
  more allocated by a thread inside a `LoadBlocks`
  (`common/load_blocks.h`, `common/lv2_new.cpp`): a level's load.
- What a load leaves is not what it came down to: the level's memory
  line in the log gives the least the system had left, and that is the
  figure a load is judged by.
- An allocation that fails stops the program with its picture up. The
  log's last line then names the block and what was left ("out of
  memory"); a throw of `std::bad_alloc` does not reach a handler.
- Two levels do not fit. Whatever a load holds beside the level counts:
  no second copy of a file, a stream or an output; a vector is reserved
  at its final size, never left to double; a file is read by the piece.
- A C++ library thread has 64 KB of stack. A thread that cannot be
  created for want of memory stops the program as an allocation does.
- No `mmap`, no signals, no unwinder, no dynamic loader: no backtrace and
  no fault handler.
- A performance capture holds some 20 MB more.

## Processor

- Two hardware threads on one core and one cache: work beside the game's
  thread takes up to 2.5 times what it takes alone.
- A float stored and read back as an integer, or the other way, stalls
  for some fifty cycles: no unions on float bits, no software floats on
  a hot path.
- The PPU runs in order: a chain of sums waits link by link.
- `stvlx` and `stvrx` are slow, and GCC 13.2 has dropped one of a pair:
  vector stores go to multiples of 16.
- The vector unit rounds to nearest; the game's arithmetic rounds toward
  zero. A sum whose last bit matters stays scalar.
- The system clock is costly on a hot path: the time base register.

## Game memory

- Big-endian host, little-endian game data, mirrored by 16 bytes: a
  scalar through `GREF`; anything else through `openrac_guest_export`,
  `_import`, `_copy`, `_fill` or `common/guest_memory.h`. Never a host
  pointer or `memcpy` into game memory.
- What the port writes for the game to read is in the console's order.
- Baked files are big-endian from any system.

## Threads

- A timed wait can be lost (`std::condition_variable::wait_until` has
  outlived its deadline and its notify): poll where it matters.
- lv2's `select` does not wait.
- A `stats::Scope` opened in the game's tick while the render thread has
  the frame open stops the program: `stats::game_part`.
- The RSX layer is called by one thread at a time.

## SPU

- Six SPUs, each with 256 KB for program and data; one writes the
  instances' command words.
- An SPU's floats differ from the vector unit's in their last bits:
  every draw of one thing goes the same way.
- A job costs 1.0 to 1.6 microseconds to queue. A job's output is joined
  within the picture it belongs to.

## RSX

- 256 MB of video memory. The processor reads it at some 80 ns a word:
  what the processor reads back has a copy in main memory.
- On the console an 8-byte load from RSX memory at an address that is not
  a multiple of 8 stops the program: `read_memory`, `write_memory`,
  `read_word`, `write_word`, never a pointer. RPCS3 does not show this.
- `rsxMemalign` and `rsxFree` cost over half a millisecond with a few
  thousand pieces live: blocks are shared and kept.
- No instancing; 468 vertex constants (145 joints); no texture in a
  vertex program.
- A buffer or a fragment program's constants that a queued draw reads
  are not written in place.
- A fragment program's length is its fill cost (36 instructions 2.27 ms
  a million pixels, seven 0.94).
- Z-cull: 0x300000 pixels over all depth buffers, direction
  `GCM_ZCULL_GREATER`, nothing culled until an invalidate and a whole
  clear.
- 15 tiled regions.

## Programs for the RSX (`cgcomp -a`)

- A fragment program reads an interpolated input with `MOV` into a
  register and nothing else (any other read is not perspective-correct).
- One interpolated input an instruction.
- An instruction the chip lacks is dropped without a word (`SUB`; `TEX`
  in a vertex program).

## Timing

- The flip is `GCM_FLIP_VSYNC` over three colour buffers; `present()`
  does not wait for the RSX.
- Nothing may add input lag: no picture between ticks, no job that ends
  after its picture.
- A game update the frame clock asks for runs at the next tick's start,
  not between a draw and the tick's read (`tick_parts.c`).

## Test runs

- Out of memory, a stuck RSX queue and a fault all look the same on the
  console: a still picture. The log's last lines and
  `port/build/travel_rpcs3.ps1` (RPCS3's log names a fault's address)
  tell them apart.
- RPCS3 passes where the console's memory runs out, and shows neither
  the console's costs nor its alignment fault.
- A run with `OPENRAC_SHOT` or a performance capture is no measure of
  pace.
- A program that does not end is ended by restarting the console.
