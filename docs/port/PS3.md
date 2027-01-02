# A PS3 port: study

What stands between the port as it is and a native build for the
PlayStation 3, run as homebrew on a console with HEN or custom firmware.
Ratchet & Clank (PAL) is the game in question. Nothing here is built yet; the
study was made on 2026-11-06 from the port's sources and published accounts
of the 2012 Ratchet & Clank Collection.

## 1. Goal and order of work

1. **The original game, faithfully.** The PS2 game as it plays, with fewer
   bugs than the Ratchet & Clank Collection (section 4). No enhancements.
2. **A higher resolution.**
3. **The Executive Edition** on the PS3 build (section 5).
4. **Co-op multiplayer**, after the above.

The player's setup is the port's own (DESIGN.md, decided item 3): the PS3
program contains nothing from the disc; on first start it reads the player's
disc image from the console's hard drive, checks it and extracts its files.
Nothing is compiled on the console.

## 2. What stands in the way

| | The port today | The PS3 | Work |
|---|---|---|---|
| Byte order | little-endian everywhere: the console's data in game memory, the asset readers, the renderer's packet readers (`port/game/common/mod_scripts.cpp`: "little-endian, as the console and every host of the port") | the Cell's PPU is big-endian | the largest item (section 3); done for the headless game, the asset readers and the port's tests (section 6); the other games' host C and the renderer remain |
| Game memory | one 4 GB reservation whose offsets are the console's addresses, the uncached and accelerated ranges mapped as views of the same RAM (`port/runtime/memory.cpp`) | a 32-bit address space, 256 MB of main RAM, no reservation without backing | done (section 6): the regions packed into one 48 MB allocation, `G()` through a table of 256 offsets, the aliases onto the one RAM; the 256 MB expanded arena (mods) left out |
| Textures | converted to RGBA8, several times the console's 4- and 8-bit size | 256 MB of video RAM | measure a level's textures; keep palettised textures if needed |
| Renderer | OpenGL 4.1 core, OpenGL ES 3.2 or Vulkan; GLSL 4.10 | RSX, a GeForce 7-class GPU: Shader Model 3, no compute; homebrew draws through PSL1GHT's RSX library with Cg programs compiled ahead of time | a new backend and every shader written again; reversed depth checked against the RSX's depth formats |
| Toolchain | C++20, CMake, SDL3 | ps3toolchain's GCC 13.2 compiles C++20, but its libstdc++ has no threads and its newlib (1.20, 2012) no fenv and no C99 names in std (section 6); no SDL3 | the toolchain's libraries rebuilt for the port; pads, sound, files and the display on PSL1GHT's libraries |
| CPU | modern out-of-order cores | the PPU, in order, 3.2 GHz; six SPUs | unmeasured; the Collection shows the game's code fits the Cell |

## 3. Byte order

`G(a)` (`port/runtime/include/openrac/guest.h`) is a plain pointer into game
memory, and translated C reads and writes through it with the host's loads
and stores. Game memory holds the console's data in the console's order: the
executable's data, every level's data and the display lists the game builds.

Choices:

- **Keep game memory in the console's order and swap on access.** hostgen
  already rewrites every pointer use in the game's C, so it can emit
  byte-reversed loads and stores (the PPU has `lwbrx`/`stwbrx`). Byte
  accesses need nothing. What hostgen does not see needs finding by hand:
  the port's C++ reading game memory, `memcpy` into host structs, the
  128-bit copies (`qcopy`), the hand-written C for functions still in
  assembly, and every reader of extracted data.
- **Convert the data to the host's order at load.** This needs the type of
  every word of every data section and asset: not known for most of it
  (DECOMP_STATUS.md, section 3: none of the data is C).

The first is the workable one. The cheap test before committing to it:
build the game for a big-endian target (big-endian PowerPC Linux under QEMU,
or PSL1GHT under RPCS3) and run the boot and title loop with no renderer,
counting what breaks.

## 4. Lessons from the Ratchet & Clank Collection

Idol Minds' 2012 PS3 collection (720p, 60 fps) ran the games' own code on
the Cell, built with Sony's tools. Its known faults are in the layers a port
replaces:

| Fault | Where a port has the same risk | Guard |
|---|---|---|
| sounds out of step with the picture (the Heli-Pack glide) | the sound library replaced at its API | sound timing compared with PS2 recordings |
| loading times that change play: Drek Skip works on PS3 and not on PS2 | disc reads replaced by file reads | disc timing kept where the game's behaviour depends on it |
| another build's data: the PAL Platinum Kalebo III text, "Galactron" for Gadgetron | the wrong data on the right code | the extractor's check of the disc against `game.json` |
| the US debug menu left in, invisible but working | | |
| freezes and stutters (reviews) | | the regression runs (REGRESSION.md) on the PS3 build |

Sources: [TCRF: Ratchet & Clank Collection](https://www.tcrf.net/Ratchet_%26_Clank_Collection),
[TCRF: bugs](https://new.tcrf.net/Bugs:Ratchet_%26_Clank_Collection),
[speedrun.com thread on the PS3 versions](https://www.speedrun.com/post/6ei3x).

## 5. The Executive Edition on the port

The Executive Edition (`rac-editions`) is a patch to the PS2 executable and
a rebuilt disc image: its code runs in a mod segment of the retail program.
The port does not run patched executable bytes. The edition's code is C
written against the same decompilation, so on the port it comes in as the
game's C does, through hostgen and the port's mods (MODS.md). Features that
patch the PS2's picture, such as widescreen, become renderer settings.

The edition's PS2 image is built on a PS3 by a separate tool: a homebrew
build of the editions installer, whose core is a C library shared with the
desktop builder (`rac-editions/installer`).

## 6. The big-endian boot test (2026-11-09)

The test of section 3, run with [port/tools/bigendian](../../port/tools/bigendian/README.md):
the port built headless for 64-bit big-endian PowerPC Linux (with Clang
for this first run, GCC afterwards) and run under QEMU's user mode, beside
the same build for x86-64, both started straight into Veldin for 1800
frames.

| | x86-64 | big-endian PowerPC |
|---|---|---|
| The PAL game's translated C (1,090 files, 1.28 million lines), the runtime and the libraries | compile | compile, unchanged |
| The asset readers (`assets/bytes.h` and the 56 files on it) | compile | refused by the readers' own guard, a `static_assert` that the host is little-endian; built as they are under `OPENRAC_BIG_ENDIAN_TRIAL`, to see the run |
| Link | 57.8 MB | 62.8 MB, ELF64 MSB |
| The run | the card warning passed at frame 100, the movies skipped, the title, Veldin loaded; the hero at (132.09, 115.48, 31.43) at frame 1800, in 30 s | the executable loaded and the display set up as on x86-64; then the game's first disc read reached `lib/cdvd.c` as 2,717,908,992 sectors at 490,209,280 (`0xA2000000` and `0x1D380000`: 162 sectors at 14,365, byte-reversed), failed, and was asked for again until the run was stopped |

So the compiler is not the obstacle, and the first break is the one
section 3 names: the host's libraries read the game's arguments out of
game memory with plain loads (`G()` and `GREF` in `guest.h` are pointers),
while the game's own translated C, which wrote them, would read them back
the same way and agree with itself. Nothing in the translated code broke
before that point; what breaks after it is not measured yet, as the read
is the first thing the boot waits on.

The headless game had no way through the boot's memory card warning
(`check_memory_card` in bmain.c loops until a button is pressed; the
scripted press, `OPENRAC_PRESS`, was read by the window's input only), so
the no-window build now takes the plain `FRAME:MASK:FRAMES` entries too.

Toolchains: the editions builder's ps3dev image carries GCC 7.2 (C++17,
not the port's C++20); ps3toolchain's current nightly (2026-10-11) builds
GCC 13.2, which has it.

### Byte order, done the first way

The same day, game memory was given the console's order on a big-endian
host as section 3 chooses, and the test run again with GCC in place of
Clang:

- **The translated C** declares the game's structures under GCC's
  `#pragma scalar_storage_order little-endian` (`OPENRAC_GUEST_ORDER`,
  which hostgen emits at the top of every unit), and `GREF` is a field of
  such a structure, so every load and store through it swaps bytes. No
  change to hostgen's lowering was needed: a game pointer is already an
  address, and every access through one already goes through `GREF` or a
  structure cast of `G()`. Clang has no such pragma, so the big-endian
  build is GCC's, as the PS3's would be, and for the Cell's PPU
  (`-mcpu=cell`: GCC 14's generic PowerPC target stops with an internal
  error on a byte-swapped `volatile` 64-bit load, the game's hardware
  registers). The game's `long double` is lowered to `double`, the 8 bytes
  it is on the console (GCC has no reversed storage order for a 16-byte
  float, and the x86 build read 16 bytes from an 8-byte argument).
- **The hand-written C** (the libraries in `game/common/lib`, the game's
  host C in `game/rac1/host`) copied words in and out of game memory with
  `memcpy` and host pointers: about sixty sites now read and write through
  `GREF`, `openrac_guest_read_words` and `openrac_guest_write_words`
  (`guest.h`). Taking the address of a swapped scalar is an error, so three
  sites that kept a host pointer into game memory keep the address instead.
  The two image structures of `graph.c` and the card directory entry of
  `mc.c` are declared under the pragma.
- **The runtime and the C++ program** read the game's code words through
  `word_at` (`runtime/guest.cpp`), a level piece's header and the sound
  engine's command words through `openrac_le32`.
- **The asset readers** read a number in the console's order whatever the
  host's (`ByteView::read`, `ByteWriter::put`); a record of several fields
  was still copied as its bytes are, under `OPENRAC_BIG_ENDIAN_TRIAL`
  (lifted the next day, below).

With that, the big-endian build (101 MB, GCC 14, `-mcpu=cell`) under QEMU
passes the card warning, skips the movies, loads both sound banks (10 and
236 sounds), loads Veldin, and ends frame 1800 with the hero at (132.09,
115.48, 31.43) heading 0.66, the same level relocation counts and the same
two reached functions without C as the x86-64 run: its log and its state
file are the baseline's, line for line, in 31 s. The
x86-64 build's own state is unchanged by the work, and its 143 tests pass.

### The asset readers' records (2026-11-10)

The readers copy a record (a level header, a moby class header, a
tie's or a tfrag's) as its bytes are and convert it whole through
`common/byte_order.h`: `from_little_endian()` swaps a number, an array
element by element and an aggregate record field by field, through
nesting, and is its own inverse, so a writer uses it too. C++20 has no
reflection, so a record's fields are found by testing which aggregate
initialisations compile (`field_count()`) and bound with a structured
binding of that many names, generated for 0 to 40 fields
(`byte_order_fields.h`, from `tools/gen_byte_order_fields.py`). A
record's arrays must be `std::array` (a C array member elides its braces
and is counted element by element). The guard in `assets/bytes.h` and
`OPENRAC_BIG_ENDIAN_TRIAL` are gone: `read<T>`, `read_array<T>` and
`put<T>` convert for any host.

Besides the readers' `read<T>` calls, about a dozen sites copied a number
or a record with `memcpy` in the host's order (the WAD size, the title
world's index, the overlay's, the save game's and the fonts' code words,
the gameplay and camera fixups, a shrub packet's quadword records, an
animation's quaternion lanes, a replaced sound's offset), as did the
tests' synthetic data writers; they convert now.

The readers' check on big-endian is the port's test suite under QEMU
(the headless build has no renderer, so `--check-levels` is not
available to it): every test that reads synthetic data through the
readers passes on big-endian PowerPC as on x86-64. The GCC build's boot
run is unchanged: the same state as x86-64 at frame 1800, line for line.
Of the 144 tests, 12 failed on big-endian at first, in two groups outside
the readers, both done the same day:

- **C++ and tests that read game memory through host pointers**
  (`runtime`, `ship_destination`, `mod_scripts`, `mod_boundary`,
  `graph_dma`, `hero_animation`, `effect_quad`, `world_menu`,
  `particle53`). The port's C++ has no `GREF` that swaps, so a C++ test
  reads and writes game memory through `openrac_guest_u32`, `_u16` and
  the word copies; a C test's own buffers go through `GREF`. Two readers
  of the hand-written C were still raw: the effect quad record
  (`effect_quad.c`, `lib/effect_texture.h`) and the pause menu's held
  camera copy (`world.c`); the runtime's relocation scanner had three raw
  word reads. A hand-written level file read a word's low byte as its
  first byte (`level_hero_animation.c`), which hostgen's lowering hid in
  the game and the test showed. The NTSC game's `water.c` took the
  address of a swapped byte and clears through `G()` now; the other games'
  host C has not been built for big-endian yet (rac2-ntsc's `render.c`
  reads its quad record raw, as rac1's did).
- **The lighting probes' packed irradiance** (`lighting_probes`,
  `lighting_probe_atlas`, `lighting_probe_decode`): the R11G11B10 words
  are stored little-endian by the writer and were read back in the host's
  order.

Two of the failures were QEMU's, not the port's. The mods' Luau scripts
run some ten times slower under it, past the game's 2 ms budget, so the
tests run with `OPENRAC_SCRIPT_BUDGET_MS=100`. And QEMU's PowerPC FPU has
no non-IEEE mode: `runtime`'s check that a denormal is zero to the EE
cannot pass under it. `openrac_ee_float_mode` sets FPSCR's NI bit on
PowerPC, which the Cell's PPU honours (denormal inputs and results are
flushed), to be confirmed on the console. With that one check excepted,
the big-endian build passes the suite, 143 of 144, and the boot run's
state is x86-64's.

### The toolchain (2026-11-10)

[port/tools/ps3](../../port/tools/ps3/README.md): a container with
ps3toolchain's 2026-10-11 nightly (GCC 13.2.0 for the PPU, where the
editions builder's image has 7.2), PSL1GHT and ps3libraries at pinned
commits, a CMake toolchain file (`ppu.cmake`, PSL1GHT's `ppu_rules`
flags, `__lv2ppu__` the platform test) and a `ps3` preset without the
games, the window and the enhanced rendering. The port's common library
and runtime took the console as a platform: no signals, unwinder, loader,
`mmap` or `/proc`, so the crash reporter captures no backtrace, no fault
handler is installed, the process statistics are zero, and game memory
is main RAM alone until section 2's layout.

The compiler compiles C++20; its libraries, as ps3toolchain ships them,
did not take the port's. GCC's thread model was `single` (libstdc++
built without gthreads, before PSL1GHT's pthread existed in
ps3toolchain's order), so there was no `std::thread`, `std::mutex` or
`std::condition_variable`; and newlib was 1.20.0 of 2012, without
`<fenv.h>` and with its C99 names hidden from `-std=c++20` and absent
from `std::`, which `<string>` and `<format>` reach, so no unit of the
port compiled.

So the toolchain's libraries are built for the port (the README's
"Route 1", `toolchain.sh`, the next day): newlib 4.6 from devkitPro's
fork with the console's pieces carried over from ps3toolchain's 2012
patch (its configuration, `__getreent` per thread, `dirent`, the
`__syscalls` table PSL1GHT's librt fills, newlib's retargetable locks
over lv2's mutexes), GCC 13.2 again on it with posix threads over
pthreads-embedded (whose headers get C++ linkage and whose struct
`pthread_t` gets the comparisons `std::thread::id` needs), one fix to
the compiler (its backend chose out-of-line register saves the target's
libgcc does not have), the system call glue built by hand, and PSL1GHT
again on the new C library. What PSL1GHT still expects of newlib 1.20
(`struct stat`'s layout, `fd_set`, `MAXPATHLEN`, the `_DEFUN` macros) is
kept for the console. With that, `ppu-g++` reports the posix thread
model, a C++20 program with threads and `std::format` links, and the
port's common library and runtime build and archive for the console
with the `ps3` preset: the first of the port's code compiled for the
PS3.

### The headless program on the console (2026-11-11)

The whole port but the window and the renderer, built for the PS3 with
the `ps3` preset and `OPENRAC_PORT_GAMES=ON`
([port/tools/ps3](../../port/tools/ps3/README.md)): the PAL game's
1,090 translated units, the mods and Luau, the asset readers, the sound
engine and `main.cpp`, linked against PSL1GHT into a 108 MB ELF. What
the console needed of the port is small and listed in the README: the
game's own libc defines four of newlib's names, Luau and the runtime's
loader of native mods each wanted a line, the stuck watch's signal has
no console, and a program there starts with no command line or
environment, so it reads both from a file beside it.

Run under RPCS3 (0.0.42) with the data on the host's disk through its
`/host_root` mount, the program boots, sets its session log up from the
PS3 side ("PlayStation 3 (PSL1GHT), 256 MB of memory"; "Cell Broadband
Engine PPU, 2 threads"), allocates main RAM and then stops at the
first write outside it, the one region it mapped (the `memset` that
clears the EE's register page, `0x10000000` past the allocation, which
the 4 GB reservation of the other platforms maps and the console
cannot): section 2's layout for 256 MB, which the next subsection has.
Three
things stood between the build and that point, none in the port's
code: PSL1GHT's `sprxlinker` runs after every link (the stub table's
import count is zero without it, so no system call resolves); RPCS3
itself crashes with more than two arguments after `--`, which the file
beside the program is for; and its `sys_fs_rmdir` throws for a path
that is not there, which newlib's `remove()` tries after a failed
unlink, so the console's newlib stops at the first. Its `unlink` on a
`/host_root` path fails too (it moves the file to the mount's root
first, which that mount has not), so the port's log rotation keeps its
old logs there; the game's data belongs under `/dev_hdd0` as on the
console, which a junction can give it.

### Game memory, packed (2026-11-13)

On the console game memory is one allocation of 48 MB: main RAM, then
the register pages, the scratchpad and the port's own region side by
side (`OPENRAC_PACKED_MEMORY`, `port/runtime/memory.cpp`). `G()` adds to
a game address the entry of a table that its top eight bits pick
(`openrac_guest_fold`, `guest.h`): 256 entries, one for each 16 MB of
game addresses. Main RAM's entries and those of its two uncached
aliases lead to the one copy of RAM, so the aliases work, which the
reservation gives only where the system can map pages twice. Every
entry with no region behind it leads into 256 MB of address space
reserved with nothing mapped (`sys_mmapper_allocate_address`), so a
stray access still stops the program at its address. Against the
reservation a memory access costs one more instruction and a load
that depends on the address; what that is on the PPU is unmeasured.
The 256 MB expanded arena has no room and is refused. Any host builds
this way with `-DOPENRAC_PACKED_MEMORY` in the compiler's flags, which
is how it was checked before the console: the big-endian GCC build
under QEMU, packed, passes the runtime's memory test and boots Veldin
to the same state at frame 1800 as the build with the reservation.

Under RPCS3 the headless program now goes through the boot: the
executable loaded, the movies skipped, both sound banks read from the
disc image, level 0's program relocated, "now playing level 0", and
Ratchet standing on Veldin at 132.09, 115.48, 31.43, where the Linux
builds have him. Two things beside memory stood in the way. The
variables of the arguments file were set in `main`, after code that
runs before it had read the environment, the one time the port reads
it: `common/env` reads the file itself now, before its first read.
And newlib's table of exit handlers stopped at 32, which a C++ program
fills with its statics' destructors, so the handler that writes the
end of a run was refused: the console's newlib grows the table.

That run stopped at frame 958, at the sound engine's first thread (the
reader of a music track), which the next subsection has.

### Threads on the console (2026-11-13)

`std::thread` threw "Enable multithreading to use std::thread".
libstdc++ reaches the thread library through weak references, which
pull nothing out of a static library, and takes the missing functions
to mean a program without threads: the console's programs link all of
`libpthread` (`ppu.cmake`). With that alone the program stopped before
`main`: libgcc's registration of the exception tables locks a mutex
from the start-up code, and pthreads-embedded creates a mutex on its
first lock with locks of its own that `pthread_init` makes, which
nothing had called, on a heap whose system calls PSL1GHT wires in a
constructor that had not run either. The toolchain's pthreads-embedded
is changed in two places (`pthread-emb-lv2.py`): it initialises itself
in a constructor that runs after PSL1GHT's and before every one of the
program's, and until then its mutex calls do nothing and succeed, the
program having one thread.

With it the headless run under RPCS3 goes the whole 1800 frames and
ends by itself, with the sound engine's reader threads started, and
its state at the last frame is that of the Linux builds to the last
digit: level 0, Veldin, the hero at 132.09, 115.48, 31.426617 turned
0.6627015. The headless game runs on the console's side of the
emulator; no real console has run it yet.

### The first picture (2026-11-13)

[rsx-probe](../../port/tools/ps3/rsx-probe/README.md) draws through
PSL1GHT's `librsx` under RPCS3: a cleared 1280x720 screen and one
triangle with a colour at each corner, read back from the RSX's memory
into a file. Two things it settles for the backend. The RSX's programs
need no Cg toolkit (NVIDIA's, proprietary, which PSL1GHT's `cgcomp`
loads to compile Cg): `cgcomp -a` assembles ARB vertex and fragment
program text by itself. And a console program can hand a script its
own picture, which is how the backend's pictures will be compared
with the other platforms'.

### The window on the console (2026-11-14)

The windowed program builds for the console (preset `ps3-window`) and
runs under RPCS3: the frontend, the debug interface, the sound engine
over SDL and the renderer, with the RSX behind the renderer's GL. It
draws nothing yet but the clear, and the port's own screenshots
(`OPENRAC_SHOT`) come out of it as PNGs. How it got there:

- **SDL3 itself, built for the console.** SDL reaches 45 files of the
  platform layer, the frontend and the debug interface; cutting it out
  of them would have forked the port. SDL 3.4 has no PS3 platform, and
  builds as a Unix without a desktop: pthreads, its dummy video
  driver, seven places of its source changed and a driver for the
  console's audio port added (`tools/ps3/sdl3-lv2.py`), and nine
  answers its configure got wrong
  given to it (`cmake/Dependencies.cmake`; the toolchain file's checks
  compile without linking). Every other source of the windowed program
  compiled for the console unchanged.
- **GL carried out with the RSX** ([renderer/rsx](../../port/renderer/rsx/README.md)):
  the window opens the RSX for `GlApi::Rsx` and hands the layer's
  loader to the renderer, as it does the Vulkan layer's. Every GL
  function is answered; the clear, the flip and the read-back are
  carried out.
- **Byte order in C++.** The first frame stopped in the mods' menu
  code, which reads the game's numbers through `GREF`: in C that swaps
  on a big-endian host, in C++ it did not, and a pointer read backwards
  sent a copy to nowhere. `GREF` in C++ is now an object that swaps on
  reading and assigning (`guest.h`, `openrac_guest_ref`), which
  corrected all 202 uses at once; seven places that bound a `T&` to one
  were respelled to compile both ways.
- **Two faults of the console's C library**, found by a small SDL
  program before the game met them: a program that had printed stopped
  in `free` on its way out (PSL1GHT gives the heap back before newlib
  closes its streams; the console's are flushed and not closed), and
  SDL's delay returned at once (lv2's `select` does not wait; the
  console sleeps with `usleep`).

Still wrong in that run: the frontend's log repeats "camera usable
again after N refused frame(s)", so something the frontend reads of
the camera is not yet in the host's order. The renderer's own readers
of the game's packets are the rest of section 3's work.

### The game's first picture (2026-11-14)

The windowed program under RPCS3 shows the game's own first screen, the
message that no memory card is inserted: the game's display list walked
by the frontend, decoded by the direct renderer, drawn by the RSX layer
with one vertex and one fragment program, copied to the screen and read
back by the port's own screenshot (`OPENRAC_SHOT`). The 2D path is the
only renderer with RSX programs so far; the world behind it is not
drawn. What it took, most of it found by a test program made for the
purpose:

- **The layer's drawing** ([renderer/rsx](../../port/renderer/rsx/README.md)):
  textures, buffers, vertex arrays, framebuffers, state, draws, copies
  and the read-back, and `programs/direct.vp` and `direct.fp` for
  `shaders/direct.vert` and `direct.frag`. The GLSL branches on its
  uniforms; the fragment program is one sum whose weights the layer
  works out for each draw.
- **[tools/ps3/rsxgl-test](../../port/tools/ps3/rsxgl-test/README.md)**:
  the layer checked by its pictures, 55 checks in the seconds RPCS3
  takes to start a 16 MB program, where the game takes eight minutes a
  run. librsx's faults and the assembler's below showed in the game
  only as a black picture or a program that stopped.
- **Three faults of the toolchain**, which the headless runs had not
  shown:
  - newlib's own do-nothing locks were linked in place of libsysbase's:
    the allocator and every stream ran unlocked under every thread. A
    hash table's chain held the number 9 once two threads allocated.
    The console's libc is built without them (`newlib-lv2.py`).
  - librsx called libgcm's callback for a full segment of the command
    buffer from assembly that told the compiler nothing of what a call
    changes. GCC 13 wrote the next commands over the jump at the
    segment's end, and the RSX lost its place after 32 KB of commands
    (`psl1ght-lv2.py`).
  - librsx's `rsxSetVertexProgramConstants` counts single numbers and
    converts each to an integer. The layer uses the block call.
- **Two of `cgcomp -a`**, the assembler: a fragment instruction reads
  one interpolated input (it takes several and keeps the last), and an
  instruction the chip has none for is left out without a word.
- **Byte order in the readers of the game's memory**: the frontend's
  walk of the display list, the direct renderer's and the texture
  decoder's readers, and the game-state reader behind the camera
  (`game/rac1/game_state.cpp`) copied the console's bytes into host
  numbers. They read through `common/byte_order.h` now
  (`read_little_endian`, `copy_little_endian`), and the refused cameras
  of the first windowed run are gone. The world's readers
  (`frontend/world.cpp`) are still to do.

### The world's first picture (2026-11-23)

The windowed program under RPCS3 draws the title world: the sky's
shells, the terrain and the ties of level 99, the game's logo over them
through the 2D path, about a thousand draws a frame. Its picture has not
been compared with another platform's. What it took:

- **The levels on the console.** `editor/extract.py port` writes the
  levels on the desktop; the console run reads them from the data
  folder (`port/pal/level_NN`).
- **cgltf on big-endian.** cgltf reads a glTF's little-endian numbers in
  the host's order (the GLB header's words with `memcpy`, a buffer's
  components through a cast pointer) and refused every `.glb` at its
  first word. On a big-endian target the port's CMake changes the
  fetched source to read them by their bytes
  (`port/tools/cgltf_little_endian.py`); a little-endian build fetches
  cgltf as it was.
- **More readers of the game's memory**: the frontend's particle and sky
  sprite records (`frontend/world.cpp`) and the scene's moby shadow, pose
  and hero shadow readers read through `common/byte_order.h`.
- **The layer**: element buffers and indexed draws, instanced draws (a
  draw an instance, the instance's numbers worked out by the layer),
  matrix and array uniforms, and RSX programs for the sky and for the
  level as stored ([renderer/rsx](../../port/renderer/rsx/README.md)).
  The layer's test had 69 checks then.

Between the scenes the game shows its own 2D screens (the level's name
on black), which the first windowed run had left unexplained.

Not drawn yet: the mobys (their skin is a float texture the vertex
program reads), the ties' own lighting (the same), effects, shadows, the
metal pass.

### The ties lit, the effect program, the desktop's picture (2026-11-25)

The ties and shrubs take their lit colours: the layer reads an instance's
colours from the light texture and hands them to the vertex program as
constants ([renderer/rsx](../../port/renderer/rsx/README.md)). The light
texture's colours are words with red in the low byte, uploaded as bytes:
on a big-endian host the scene turns each word round first
(`light_texel`, `scene/level_renderer_internal.h`). The effect renderer
has an RSX program. The layer's test has 117 checks.

The picture is compared with the desktop's: the port's OpenGL renderer
built for x86 runs under Mesa's software rasteriser with the same
arguments and writes the same frames. Frames of Veldin's opening without
effects in view differ in 0.2% of their pixels (more than 16 of 255 in a
channel); before the ties were lit, in about half.

Two faults of byte order in the port's own code came out of the
comparison (`OPENRAC_DEBUG=1` with `OPENRAC_FX_DUMP` logs the effect quads
of a tick on both builds):

- **The joint matrices the game asks for.** `openrac_game_moby_chain`
  copied the port's posed matrices into the game's scratchpad as the
  host has them. Whatever the game then built from a moby's joint (the
  ship's glass, the vendor's orb) had no rotation and a depth of about
  -1.1e28: effect quads with all four corners on one point. They are
  written in the console's byte order (`program/game_host.cpp`, and the
  mods' joint offsets beside it).
- **MobyProc's drawn flag.** `mark_drawn_mobys` read a moby's mode, its
  sphere and its draw distance through plain pointers, and the flag is
  the game's logic as much as its drawing. It reads them through the
  guest's byte order, as the shrub classes' set-up beside it now writes
  (`rac1/host/render_native.c`).

Smoke and fire were missing for a third reason, in the fragment program
they share with the 2D path (2026-11-26). PSL1GHT's assembler marks a
`MUL`, a `DP3`, a `DP4` or a `DIV` that reads an interpolated input as
not corrected for perspective, and the chip then hands the instruction
the input divided by the pixel's w. `direct.fp` multiplied its texture
coordinates so: in the 2D path w is 1 and nothing shows, and a quad in
the world read the texture's first texel at every pixel, a transparent
corner. The program reads its inputs with `MOV` alone
([renderer/rsx](../../port/renderer/rsx/README.md), "Programs"). The
console showed the same fault as RPCS3 (below).

How it was found, as the layer's test drew the same fire rightly: one
effect draw of the game's frame sent again with one thing changed at a
time and the pixel under it read back. A white texture drew, the
texture's own did not, and its texels in memory were right; a texture
whose colour is its own coordinates then showed a third of the way
across the quad as a third divided by the quad's w.

Not drawn yet: the shadows and the haze (no RSX program: one or two draws
a frame are left out).

### On the console itself (2026-11-25)

The layer's test and the game run on a console (a CECHA with custom
firmware, 1920x1080): the test passes its 121 checks, and the game
plays Veldin's opening to the 1,500 frames asked for, writes its
shots, its state (the hero at 132.09 115.48 31.43, as on x86) and its
log, and returns to the XMB. The picture was RPCS3's of the same build:
the level, the mobys posed and lit, and no smoke or fire. The build with
smoke and fire passes the layer's test there; its game run has not been
seen yet.

What the console needed that RPCS3 had not asked for:

- **RSX memory read in its own alignment.** The first skinned draw
  stopped the program: the layer counts a draw's joints from the
  vertices' weights, four floats copied out of RSX memory, which the
  compiler made into two 8-byte loads at an address that is a
  multiple of 4 and not of 8. The layer now touches RSX memory through
  three functions that move a word at a time
  ([renderer/rsx](../../port/renderer/rsx/README.md), "On a
  console").
- **Where the arguments are.** The XMB starts an installed program
  with `/app_home` leading elsewhere: `openrac.args` is then read from
  the title's `USRDIR` (`common/env.h`, `console_file`).

Measured there: Veldin holds 204 MB of main memory with 8 MB left (196
and 16 under RPCS3). The 1,400 frames to the last shot took about two minutes
with a shot every 50; the sound mixer fell behind by up to a second
while the level loaded. While the game ran, and for some minutes after
its last shot, the console's FTP and web server (webMAN's) did not
answer: the next subsection has why.

### The end of a run, the waits, and sound (2026-11-27)

Two later runs of the game on the console stood still on their last
frame and did not come back to the XMB; the console had to be
switched off by hand. Under RPCS3 the same build stood still too, and
its log (every line the program prints, with the thread and the time,
and the system calls counted every ten seconds) showed three faults of
the toolchain, none of the game's:

- **pthreads-embedded waited without sleeping.** Every wait on a
  condition variable and every join asked and yielded in a loop: some
  150 million system calls a second from idle threads. They kept both
  hardware threads busy, which is why webMAN was silent, and a thread
  of lower priority than two waiting ones never ran: at the exit the
  main thread joined the sound mixer, the shot writer waited for work,
  and the mixer never got the time to see it was asked to stop. The
  waits sleep now.
- **Priorities went to lv2 the wrong way round.** The threads SDL
  makes time-critical (the sound device's, the mixer) were the least
  urgent of the program, which is the mixer that fell behind by a
  second above.
- **`exit` ran only the newest block of exit handlers.** The older
  ones, most statics' destructors and the report at the end of a run,
  were never called on the console; the shot writer's thread was not
  joined, and PSL1GHT gives the whole heap back after the handlers,
  under a thread that was still running.

The three are changed in `tools/ps3` (`pthread-emb-lv2.py`,
`newlib-lv2.py`; its README has them). The shot writer also holds one
waiting shot at most now, on every platform: a machine that draws
frames faster than it encodes them kept every frame's pixels (8 MB at
1920x1080) until memory ran out.

Sound: SDL's device on the console is the audio port, by a driver the
port adds to the SDL it builds (`tools/ps3/sdl3-lv2/SDL_lv2audio.c`).
Under RPCS3 the audio it dumps holds the boot's tone and the level's
sound for as long as the level runs, where the desktop's (SDL's disk
driver) has them, every block of 256 frames of the sounding seconds
filled; with the dummy device asked for by name no port is opened.
The driver first read the number of the block being played as 32
bits where the system keeps 64, and filled one block of the ring's
eight: noise on a console, and an eighth of the blocks in the dump,
which a loudness for each second had not shown.

On the console with all of it: the layer's test passes its 124 checks,
and Veldin's opening runs its 1500 frames, writes its shots (the fire,
the smoke and the mip chains as under RPCS3), reports "1500 frames"
and returns to the XMB, within three minutes of its start and with
webMAN answering throughout. Two pads were found on its ports, the
mixer reported no silence, and 15 MB of main memory were left with the
level drawn.

A person at the pad, the same day, from the title screen: Start and
New Game, the opening played through, then Veldin walked: the sticks,
the jumps, the wrench, crates broken and bolts taken, R3 for the HUD.
What it showed:

- **Speed.** Four to five frames a second in play. Nothing of the
  port has been measured or made faster for the console; a frame is
  some 3,500 draws, an instance each.
- **Memory.** By way of the title and New Game the level is drawn
  with 3 MB of main memory left (209 MB held; 15 MB left when the
  level is asked for by `--level`). The sound engine's next thread, a
  music track's reader, then finds none: under RPCS3 the program
  faults in the unwinder there, and on the console the game stood
  still when the pause menu was asked for, the sound going on.
- **Sound** was the noise of the one block in eight; the corrected
  driver has not been heard on a console yet.

What was done about the first two, the same day:

- **Memory: a music track is decoded as it plays.** The sound engine
  read a track of the disc whole and decoded it whole, tens of
  megabytes for a track of minutes, on every platform. It keeps the
  track as the disc has it now, a third and a half of that, and
  decodes the chunk the mixer is in (`assets::AdpcmStream`, the same
  samples as the whole decode: `tests/sound/adpcm.cpp`). By way of New
  Game under RPCS3 the level is drawn with 18 MB left where it was 3,
  the run goes on past the track that stopped it, and the pause menu
  opens and closes. The log's line of a level's memory also says how
  much of the heap is free inside it (the heap gives little back to
  the system): 49 MB of 158 there.
- **Speed: where a frame's time goes.** The game's per-frame dump
  (`--debug-dump`) and the layer's own line in the log (every 120
  frames: a draw's state, the instances' constants, the draw
  commands, the waits) on the console, in Veldin's opening: a frame
  took 211 ms, the game's own code 14 of them, and 120 to 170 went to
  reading each instance's matrix, tint and 64 light colours out of
  the RSX's memory, which the processor reads slowly, some 3,300
  times a frame. The layer keeps those bytes in the program's memory
  as well now (the buffers a draw reads values an instance from, and
  the light texture): a frame takes 89 ms there.
- **Speed: the rest was the RSX filling pixels.** The layer's line
  counts a wait for room in the command buffer with the instances'
  constants, so its 20 to 40 ms of constants and 10 to 57 ms of waits
  were one thing: the RSX behind. What it was behind on, by probes in
  the game and a benchmark of whole layers in the layer's test program
  (2026-11-27, 1440 by 1080): a frame with every draw cut to one pixel
  takes the layer 12.7 ms where it took 68.5; Veldin draws a pixel 4
  to 4.6 times, 7 to 10 in the crash's fire, all into one surface; a
  draw costs the RSX next to nothing (2,000 of a pixel each, 4.8 ms)
  and a change of texture nothing. Two limits stood one behind the
  other, so that lifting either alone showed nothing in the game: the
  fragment programs' length (36 instructions 2.27 ms a million pixels,
  three or seven 0.94) and surfaces in memory the RSX was told nothing
  of (a blended, depth-tested pixel of a short program 3.07 ms a
  million, 1.03 in a tiled region). With both lifted
  ([renderer/rsx](../../port/renderer/rsx/README.md), "Tiled surfaces"
  and "Fragment programs by their parts") the layer's part of Veldin's
  frame is 29.6 ms where it was 63, and 58.6 where it was 98 in the
  fire. Of no use there: fewer light colours a draw, the RSX's z-cull
  (the renderer's depth is reversed: its direction is GREATER), and
  the RSX's count of pixels passed, which reads nothing.

How a program gets there without a hand on the console (the test's
[README](../../port/tools/ps3/rsxgl-test/README.md) has the commands):
a package made with PSL1GHT's tools, sent over FTP, installed and
started through webMAN MOD's web commands, and its output read back
over FTP from files it writes, as a console has no terminal.

### Game memory mirrored, the tick's parts, the render thread (2026-11-29)

**Game memory, mirrored.** On a big-endian host each 16 bytes of game
addresses are stored reversed (`OPENRAC_MIRRORED_MEMORY`, `guest.h`):
a scalar of S bytes at game address A is a value in the host's own
byte order at `G((A ^ 15) - (S - 1))`, so the game's C reads and
writes it without a swap (`GREF`). What is not one scalar crosses by
`openrac_guest_export`, `openrac_guest_import`, `openrac_guest_copy`
and `openrac_guest_fill`, and the window's readers by
`common/guest_memory.h`; hostgen writes one form for every host, and a
little-endian host's memory is as it was. The reason was a benchmark
on the console: a float read out of byte-swapped memory takes 18.5 ns
against 3.2 (the compiler's `lwbrx`, a store and a load that waits for
it), an integer 2.2 ns against 1.0, a 4x4 matrix product 3,165 ns
against 441. In the game it gives less than that promised, Veldin's
opening on the console: the tick's median 12.67 ms where it was 13.94,
and the window's readers slower by the copies they now take (the
mobys' poses 11.0 ms where they were 9.6, the effects' read 3.9 where
it was 2.0). The program holds 589 `lwbrx` in all, so the swaps are
gone; they were some 1.3 ms of the tick. The big-endian build under
QEMU boots Veldin to the x86 build's state and passes 180 of 181 tests
(`runtime` fails on a denormal under QEMU). Left raw: a native mod's
base pointer (`mods.cpp`, not loaded on the console), the code
translated from assembly (`ee_ops.h`), `rac1::load_memory`'s file
pictures, and a savestate, which goes with its byte order.

**The tick's parts.** `stats::game_part_clock()` and
`stats::game_part(name, since)` (`common/stats.h`; `game_host.h` for
C) time a part of the game's own code from the host function it runs
under, and a tick's frame carries each part as a gauge `game: <name>`
in milliseconds. The clock is the processor's time base register on
PowerPC and costs nothing that shows in the tick; the system's clock
there took the tick's median from 13 ms to 16.5. PAL's parts are
`wrap` rows of its `libraries.tsv` (`rac1-pal/host/tick_parts.c`) and
the mobys' loop (`rac1/host/crash_state.c`). In play on Veldin, on the
console, of a tick of 12.2 ms: the update 9.4 (the mobys 4.1, the
camera 1.4, the sound 0.6, the particles 0.3) and the draw that fills
the display lists 3.5. Some 3 ms of the update is under no part; the
hero's update, a mod's hook point with three copies that no `wrap` row
can take, is not timed.

**The render thread.** The world is drawn on the console's second
hardware thread: the frontend's render worker (`render_worker.cpp`,
one job that owns its snapshot), which the Vulkan build had, now runs
with the RSX's layer too, the layer being called by one thread at a
time (`threaded_rendering`, `interpolation.cpp`;
`OPENRAC_RENDER_THREAD=0` draws on the window's thread). One fault
stood in the way, a hang at frame 183: pthreads-embedded now and then
loses a `std::condition_variable::wait_until`, which then outlives
both its deadline and its notify, so on the console the worker's
`ready_until` asks every 200 microseconds instead of waiting. Its
cause inside the library is not found, and any other timed wait on the
console is open to it. On the console, the 465 ticks of Veldin's
opening inside the level: 26.7 ticks a second with the thread, 18.2
without (18.3 before the change). Both end at frame 1500 with the
hero at 132.09, 115.48, 31.426617 turned 0.6627015; 25 shots of the
two runs with the same frame number are equal to the pixel, one of
them inside the level. Under RPCS3, against the build before, 27 pairs
are equal and the others differ in the smoke and the fire, whose
moment a frame catches differently.

**Play.** The first run at the pad on the console (Veldin, 4,000
ticks): 26 ticks a second over all, 47 to 57% of full speed between
the capture's own writes, each of which holds the game for a second
(`OPENRAC_PERF_CAPTURE`, every 900 frames). A frame's time there: the
world's drawing 34 ms (the ties 26, the terrain 13, the shrubs 10),
the scene's preparation 20 (the mobys' poses 13.5), the game's tick
12.

### The layer's draws: vertices read once, colours as streams (2026-12-01)

Veldin's opening inside the level is some 2,900 RSX draws a frame from
390 of GL's. On a console the layer's own log had 9.0 ms a frame before
a draw's vertices and 10.6 ms in the instances' constants. Timers put
into the draw path for one run split them: 7.0 ms reading light slots
and joints, 7.1 ms loading light colours (2,630 loads a frame), 3.0 ms
in an instance's nine constants, and under a millisecond each for the
surface, the vertex array, GL's state, the program and the texture.

- **Slots and joints.** How many light slots or joints a draw names was
  read from its vertices in RSX memory at its first draw, half a
  millisecond a material, and the terrain's again whenever its visible
  indices were made anew. Each buffer is now read once in one pass into
  a byte a vertex in main memory, and a draw's indices from a copy
  there. 9.0 ms became 3.0. Out of RSX memory the pass and the copy
  were a pause at a level's first drawn frame, 1.3 s on Veldin and
  2.1 s on Novalis, where the reads were spread before. The level's
  renderer now hands the layer its vertices and indices in main memory
  while the level loads (`glReadVertexArrayOPENRAC`): the pass is 0.1 s
  of the load, the indices are read in the renderer's own array and not
  copied, and the first frame has no pause.
- **Light colours.** A lit tie or shrub had up to 64 colours sent as
  constants for every one of its draws. Converting bytes through a
  table instead of through memory took 10.6 ms to 9.1: the cost is the
  2.7 MB of commands, not the arithmetic. Each lit instance now has its
  colours as a vertex attribute in RSX memory, made at its first draw
  ([renderer/rsx](../../port/renderer/rsx/README.md)), and a draw binds
  it. 5.1 to 5.6 ms a frame in the same stretch, the streams' making
  included, for 2.7 MB of RSX memory.
- **The RSX's allocator.** A stream of its own allocation each took the
  constants to 23 ms: `rsxMemalign` is some 0.6 ms a call with a few
  thousand pieces live. The streams share blocks.
- **A texture read in a vertex program**, which would need no stream:
  `cgcomp` assembles `TEX` in a vertex program to nothing, without a
  word.

The picture: two runs of one build differ in a few of 28 shots, by a
moby's pose at the tick of the shot and nothing of the scenery. Against
the build before, one run has 26 of 27 shots equal to the pixel, the
level's among them. With the colours' scale set wrong on purpose, 45%
of a level shot's pixels differ.

webMAN's package install answered 200 twice this day, installed nothing
and left the console silent for minutes. The built program is sent over
FTP onto the installed one instead, which has started every time.

Not done: an instance's nine constants (3 ms), the vertex array and
program told again at every draw (2 ms), and the first frame's pause.

### The mobys' glow, blended and metal passes (2026-11-24)

The rest of the mobys' passes are drawn: their glow faces, the blended
mobys (those fading, the added ones) and the metal packets' shine, by the
same pair of programs with other constants
([renderer/rsx](../../port/renderer/rsx/README.md)). No draw of the level
is left out for want of a pass. The layer's test has 94 checks. Not
compared with another platform's picture.

### The mobys posed and lit (2026-11-24)

The live mobys are skinned and lit: Ratchet stands posed on Veldin under
RPCS3. A vertex program of their own, `moby.vp`, takes an instance's
joint matrices and lights as constants, which the layer works out from
the palette texture and the instance
([renderer/rsx](../../port/renderer/rsx/README.md)). PSL1GHT's assembler
did not assemble a constant addressed through a register; the toolchain
builds it with that put right
([tools/ps3](../../port/tools/ps3/README.md)). The layer's test has 85
checks. Not compared with another platform's picture.

### A level within main memory (2026-11-24)

The windowed program under RPCS3 reaches level 0 and draws Veldin's
opening scenes: the terrain, the ties, the shrubs, the sky, and the mobys
(as stored at first, unposed), about three thousand draws a frame.
Its picture has not been compared with another platform's.

A program has 213 MB of main memory (`sys_memory_get_user_memory_size`,
which `stats::process_memory()` reads on the console). As the port kept
it, level 0 did not fit: the read ran out while the flight world was
still loaded. What changed:

| | Before | After |
|---|---|---|
| The RSX's host buffer (`rsxInit`) | 32 MB | 1 MB: the command buffer alone, buffers and textures being in the RSX's memory |
| The port's region of game memory | 16 MB | 3 MB, packed: the stack, the strings, the statics |
| A level read ahead during the flight | beside the level drawn | not where memory is a fixed share: read when it comes, after the last one is let go |
| A level's textures in the renderer's pool | kept for the rest of the run, every level visited (on every platform) | dropped when the level goes (`TexturePool::drop`) |
| The level's vertices, indices and texels on the CPU | kept beside the GPU's | let go after the upload where memory is a fixed share (`LevelData::release_uploaded`) |

Measured with level 0 drawn: 194 MB held by the process as the system
counts it, 18 MB left; the heap gives nothing back to the system, so
what a level let go is free inside it and not in that figure. The
largest holders are the program (28 MB loaded), game memory (35 MB) and
the level while it is read and uploaded (about 80 MB at the peak, the
texels twice: the level's and the pool's).

Left: an allocation that fails stops the program in newlib's `free`
instead of ending with an error. The peak of a level's load is cut in
"A level's load within main memory" (2026-12-02), and a draw an
instance in "The layer's draws" (2026-12-01).

### A level's load within main memory (2026-12-02)

What each level sends to the GPU, from `--check-levels` on a PC (it now
says so for every level): Veldin 15.0 MB of vertices, 2.3 MB of indices
and 19.1 MB of texels; Blarg Station, the largest, 29.3, 4.5 and 25.7 MB;
Novalis 24.8, 3.9 and 26.8 MB. Fifteen of the nineteen levels send 5 MB
or more beyond Veldin, whose load left 19 MB of main memory under RPCS3.

The heap's size and use read at each step of Veldin's load, under RPCS3:

| | The heap's peak | Main memory left, level drawn |
|---|---|---|
| Before | 156 MB | 19 MB |
| The pool's texels let go once on the GPU; a JSON value of 24 bytes | 146 MB | 29 to 47 MB |
| The vertices and indices given their room before they are read | 133 MB | 42 MB |
| The sky's panorama not read | 125 MB | 50 MB |
| A level's texels let go once read, read again for the upload | 107 MB (console) | 68 MB (console) |

- **The texture pool's texels.** The pool kept every texture's texels
  beside the GPU's for the life of the level, a second copy of the
  level's own (19 MB on Veldin). Where memory is a fixed share each of a
  level's textures goes to the GPU as it is added and its texels are let
  go (`TexturePool::release_texels`).
- **A JSON value.** A value carried a string, a vector and a map
  whatever it was, 80 bytes on the console; a level's placements are
  some 200,000 values, nearly all numbers (Kerwan's file is 9.6 MB of
  text). The three are behind a pointer only a string, an array or an
  object has, and an array gives back what it grew by.
- **The vertices and indices.** One vector each for the level, left to
  double: past 262,144 vertices (every level but four) the 19 MB block
  and the next of 38 MB were held at once while one was copied to the
  other, and what the last doubling left unused stayed (17 MB on
  Kerwan). The meshes a manifest names are counted first from their
  JSON chunks (`reserve_geometry`), exact for all 21 levels.
- **The sky's panorama**, 8 MB for the enhanced lighting and the baker,
  and as much again while it is decoded: not read where memory is a
  fixed share.
- **A level's texels.** The level held every image's texels from its
  read to the end of its upload, with its vertices. Where memory is a
  fixed share an image's texels are let go once its size, translucency
  and identity are taken, and each image is read again from its file as
  it goes to the GPU (`read_image`).

On a console, started in the level (`--level`): Veldin is drawn with
68 MB of main memory left (15 MB before), Novalis and Blarg Station are
read and drawn for the first time, Blarg Station with 33 MB left (7 MB
before the texels were let go). Veldin's shots are those of the build
before to the pixel, but for what moves by the frame (smoke, fire, a
glow's pulse), which differs between two runs of one build.

Every level started in turn on a console (2026-12-02 and 03), 1,500
ticks each: all nineteen are read and drawn with no error in the log
and 20 MB (Veldin's return, level 18) to 68 MB (Veldin) of main memory
left; Quartu has 24 to 30 MB, Kalebo III 25 MB, Hoven 27 MB, Blarg
Station and Rilgar 33 MB, Kerwan 34 MB. Quartu stopped answering after
its first frames in the level on one run of three; under RPCS3 the same
build runs its 1,500 ticks there. A console restarted through webMAN
waits at its choice of user, where nothing can be started.

Left: some 14 MB more in use after the menu's level is let go than
before it was read; Quartu's stop on a console, one run of three.

### The disc's settings and menus on a console (2026-12-03)

Goal 1 says no enhancements, and the console's program holds to it
(`settings::kRetailOnly`, [settings.h](../../port/game/common/settings.h)):

- **Settings.** Whatever the settings file holds, `settings::load` ends
  with `hold_to_retail`: the 4:3 picture, the original field of view,
  draw and active distances, a frame a tick, the original lighting,
  shadows and textures (no texture pack, no upscaling, no anisotropy),
  cutscenes skipped only as the disc allowed, the default controls, the
  in-game menu's button off. The game fixes (SETTINGS.md, section 8)
  stay the port's, whatever the file says: the wide-screen ones change
  nothing at 4:3, and the bigger moby pool keeps a level's busy effects
  from being dropped. Kept from the file: the game's own options
  (`game_` keys: its language), the volume and the log's detail. A file
  that asked for a 1920x1080 window with a 21:9 picture stopped the
  render thread at the first frame (2026-12-02); no file can now.
- **Menus.** The game's pages are the disc's: the port's rows are not
  put on the Video options page, the pause menu gets no Video page, and
  the main menu no Exit item and no item of a mod's. The PAL disc's own
  Video page (one row, the television's 50 or 60 Hz) is left out of the
  Options list, as on the US disc: the port runs every disc's 60 Hz mode.

Under RPCS3, with the file that stopped the render thread: the log's
settings line reads 4:3, anisotropy 1, a frame a tick; the main menu is
New Game, Load Game, Options (the build before: Exit below them), the
Options list Language and Sound (before: Video between them, with the
port's Display mode, Picture, Field of View and Render scale rows), and
Veldin is read and drawn. Not seen: the pause menu, which Start did not
bring up in the level in that run.

### The shrubs' tests in the Cell's own floats (2026-12-03)

The disc's draw distance has the port replay ShrubProc each tick
([shrub_proc.cpp](../../port/game/rac1/shrub_proc.cpp)): which shrubs
are drawn, at what alpha, which as billboards. The replay computes as
the PS2 does, in integers, and Veldin's 1,697 shrubs cost the console
about 4 ms a tick that way. RPCS3 does not show it (1.0 ms there), so
the console is where this is measured.

On the console the same tests, fades and list sizes are worked out in
the host's floating point (`ShrubArithmetic::Host`, the console's
`kShrubArithmetic`); every other host keeps the PS2's arithmetic
(`Console`). A shrub within a rounding of an edge may be judged a tick
apart from the PS2; nothing else differs. `shrub_proc_test` holds the
two against each other: of 216,649 instances 1 differs, and a far side
1% out gives 904 and fails.

The game's frame draw is timed part by part
([tick_parts.c](../../port/game/rac1-pal/host/tick_parts.c), the
`game: draw ...` gauges), and the port's own work inside its terrain
step as `game: world camera` and `game: shrub draws`. These are tick
part timers, not `stats::Scope`s: the terrain step runs inside the
game's tick while the render thread has the frame open, and a Scope
opened there stopped the console's program at the first level frame.

Veldin's opening on the console, ticks 1030 to 1495, the disc's settings:

| | PS2 arithmetic | host floats |
|---|---|---|
| The game's draw, ms a tick | 7.7 | 4.8 |
| Its terrain step | 4.95 | 2.02 |
| Shrub draws in it | not timed | 1.15 |

The console's pictures of seven ticks from 0 to 800 are the same in
every pixel as those of the PS2 arithmetic's build.

### The mobys' palettes and the particles' textures (2026-12-04)

Reading a tick for the renderer took the console 15.8 ms on Veldin, 8.0
of it posing the mobys and 5.8 the effects. Timed in parts
(`game: pose ...` and `game: effects ...`, tick part timers: the pose
runs on the game's thread beside the render thread's job when the tick
is not late, where a `stats::Scope` stops the program as it does inside
the game's tick):

- **Palettes.** A moby's joint palette was evaluated as the PS2 does it,
  in integers, some 240 operations a joint
  ([moby_animation.cpp](../../port/assets/geometry/moby_animation.cpp)).
  The console evaluates a pose in its own floats
  (`evaluate_keys_host`,
  [moby_animation_host.cpp](../../port/assets/geometry/moby_animation_host.cpp)):
  the same steps, and a skeleton whose joint comes before its parent is
  left to the PS2's evaluator. That holds for the palette that is drawn
  and for the pose matrices the game asks for during its update
  (`openrac_game_moby_chain`: some 14 an update on Kerwan, 0.1 ms each
  in integers). `geometry_moby_animation` holds the two against each
  other over random skeletons, keys, layers and modifiers: 0 of 2,941
  poses apart by more than 5 parts in 100,000 of a row, 59 declined; one
  term 0.1% out gives 2,913 apart and fails. A class's bind matrices and
  rest translations are read in runs, not a number at a time.
- **Particles.** Each visible particle's texture (its pixels and
  palette, 2,000 bytes) was copied out of mirrored memory a byte at a
  time and hashed to find its key, every frame. The frame's cache of
  keys by address pair (`ParticleTextureCache`), until now the Vulkan
  renderer's, is the console's too.

Veldin's opening on the console, ticks 1030 to 1495, each row with the
capture's own cost (about 6 ms a frame) in it:

| | before | palettes | and particles |
|---|---|---|---|
| Reading the tick, ms | 15.8 | 12.3 | 6.8 |
| Posing the mobys in it | 8.0 | 4.7 | 3.8 |
| The effects in it | 5.8 | 5.7 | 1.3 |

Ticks a second are not in these tables: one build's runs differ by more
than a round gains (the last build's four runs: 37.6, 30.1, 29.9 and
32.3; the builds before these rounds: 26.4 and 26.6). The parts' times
repeat to a few tenths of a millisecond.

Where a run's time goes after these rounds (the last of those runs, 465
ticks in 14.4 s): 358 ticks without a frame of their own at 20.9 ms
each, 15.9 ms of it the game's own code, and 108 ticks with one at
64 ms each: the game's 16.9 ms, reading the tick 8.5 ms, the capture's
own 8.7 ms, and the wait for the render thread, which draws for 16.6 ms
and waits 16.6 ms on the swap. So a world frame is drawn 7.5 times a
second, and the game's own code alone fills a 60 Hz tick.

The console's pictures of six ticks up to 800 are the same in every
pixel across the three builds. A picture of a moving scene is not
comparable between runs there: which tick a frame shows depends on the
run's timing (tick 1200, Ratchet turning the wrench, a moment apart).

### The ticks without a frame (2026-12-04)

A frame late by more than a tick is left out, up to three ticks in four
(`kMostSkipped`). So what a tick without a frame costs sets both the
game's speed and how often a frame comes. (The game's own frame skip was
taken to run here; it did not, until the next section.) Two things such
a tick did for a frame it never drew:

- **The shrubs' draws.** ShrubProc's replay ran where the game's world
  renderers ran, every tick, about 1.2 ms. Only its camera is read there
  now (`shrub_view`, 23 words: a menu drawn later in the tick sets its
  own), and the replay runs from it when a tick is posed for a frame
  (`shrub_draws`).
- **The mobys with the world's camera.** The camera the world was drawn
  with was read as a whole game state, the walk of the moby table with
  it, about 1.2 ms, though only a level's world under a menu takes the
  mobys from that read. The camera alone otherwise (`read_camera`).

`pace:` in a verbose log, each 300 ticks, costs nothing to speak of
where a performance capture costs 6 to 9 ms a tick: the ticks a second,
those with a frame of their own, and those that took no longer than a
tick lasts. Veldin's last 300 ticks on the console, without a capture:

| | ticks a second | with a frame | on time |
|---|---|---|---|
| before, two runs | 28.2, 34.8 | 8.5, 10.8 | 10.3, 20.4 |
| the shrubs, two runs | 39.4, 39.8 | 11.8, 12.0 | not counted |
| and the camera, three runs | 31.9, 40.5, 39.3 | 10.8, 12.6, 12.1 | 20.4, 27.4, 27.1 |

One build's runs still differ by as much as the rounds gain (the runs
wrote a picture every 100 ticks, and the writer's thread took one of the
processor's two: see the next section); what holds across them is that nearly every tick without a frame is now on time
(27.4 of 27.9 a second, 20.4 of 21.1) where one in two or three was. The
ticks with a frame, some 60 ms each, are what is left of a second.
`rsxgl:`'s line splits its wait into the RSX's (about 5 ms a frame on
Veldin) and the flip's (0.4 ms).

`shrub_proc` holds the replay from a kept camera against the game's code
as before (1 of 216,649 instances apart in the host's floats). The
console's pictures of eight ticks up to 800 are the same in every pixel
as the last round's.

### The game's frame clock, and a swap that does not wait (2026-12-05)

**Measuring.** A run that writes pictures (`OPENRAC_SHOT`) is no measure
of pace: the PNG writer's thread holds one of the PPU's two hardware
threads for seconds at a time, and the same build read 28 to 46 ticks a
second. Without pictures a build's 300-tick windows agree within 1%.
Pace is read from runs without `OPENRAC_SHOT`, pictures from runs with
`OPENRAC_UNCAPPED=1`, whose ticks are the same every time. `pace:` has
the game's updates a second too (`openrac_game_updates`): the game's
speed, 60 at full.

**Where a second went.** Three runs of one build that left out up to 3,
7 and 59 frames in a row fit one account within 2%: a tick without a
frame is 14.1 ms of the window thread, and a frame is 26 ms more of it.
Of those 26: reading the scene 9 (the mobys' poses 5.6), the instances'
uploads 3.6, and 5 asleep in the swap until the RSX had drawn. The
layer's own work a frame (11.9 ms, on the render thread) was not what
held the frame rate: two rounds on it (below) moved the pace by 1%.

**The swap does not wait.** `present()` waited for the RSX to run every
command before it queued the flip, on the window thread, 5 ms a frame.
The flip is a command like the draws, and the RSX waits for it itself
before the next frame's (`gcmSetWaitFlip`): `present()` now writes the
frame's count to a label, queues the flip and returns. What depended on
the wait asks `frame_done()` instead: a buffer is written in place only
when the RSX has drawn the frame that last read it, memory given up is
freed when its frame is drawn, a light stream's piece is used again
likewise. The render thread hands its commands over when its frame is
done (`Window::submit`), so the RSX draws while the game runs. 46.8 to
50.8 ticks a second, 13.1 to 13.8 frames.

**The frame clock.** The level's main loop reads EE timer 1 after a
tick's update and draw, and a tick that took over a field runs its
update once more: the game's own frame skip, a console's 30 frames a
second at full speed. The port had no timer: the register held the 0
the loop wrote, the update ran once a tick whatever the tick took
(counted: 50.6 updates in 50.6 ticks a second), and a late tick was a
slow game, 84% of its speed on Veldin. On the PS3 the register is given
after the draw how long ago the tick was due to begin
(`openrac_game_tick_late`, in the game's units for the port's tick;
`rac1-pal/host/tick_parts.c`; until 2026-12-14 the tick's work, see "The
frame clock by what the game is behind"). A tick that ran the update twice is two
fields on the schedule: the next is due two fields on, and it is late
for a frame to be left out only past them (`vsync.cpp`). The other
hosts are as they were: their ticks take a fraction of a field.

With it a frame is left out at most once in a row on the PS3
(`kMostSkipped`), which is every other tick and an even cadence; up to
three in a row came to 11 or 12 frames, uneven.

| Veldin, the console, no pictures written | ticks a second | frames | updates |
|---|---|---|---|
| the round before | 45.6 to 46.8 | 12.9 to 13.1 | as the ticks (78%) |
| the swap that does not wait | 49.8 to 51.8 | 13.4 to 14.0 | as the ticks (84%) |
| and the frame clock | 30.0 | 15.0 | 60.0 (100%) |

A tick with two updates is about 21 ms and a frame 21 more: 30 frames a
second at full speed wants the two under 33.3 ms together, 9 less.

**The layer's two rounds.** An instance's nine constants are worked out
by the vector unit, four numbers at a time, in the order that rounds as
the scalar sums did (a benchmark of 4,096 instances on the console: 0
apart; 0.57 ms against 2.75 ms alone). In the game the gain is a fifth
of that: the render thread shares the core with the game, and the same
code that takes 0.9 ms alone takes 2.4 ms beside it. Two things learnt
on the way: the PPU runs its instructions in order, so sums chained one
on the other each wait for the last (the products come first, then a
step of every sum at a time); and `stvlx`/`stvrx` are slow, and GCC
13.2 dropped one of a pair as dead, so the constants are staged at a
multiple of 16. GL's objects are found in a table by their names
(`Named`), not in hash maps: a draw's state 4.2 to 3.6 ms a frame.

The console's pictures of six ticks from 300 to 800 are the same in
every pixel as the committed build's, in an unpaced run; so are five of
RPCS3's.

### A heavy level: the game's own update (2026-12-05)

Veldin's opening is light. Kerwan's start, on the console, ran at 18 to 20 ticks, about 10 pictures
and 36 to 39 updates a second: some 63% of the game's speed. A capture there put the game's own
update at 36 ms a tick (two updates), 20 ms of it the mobys' updates, against 20 ms for the render
thread and 11 ms for the scene's read: in a heavy level the limit is the game's code, not the
renderer.

A timer around each moby's update, by class, found two functions with 85% of the mobys' time, and
both costs were the port's own:

| What | Where | Before | After |
|---|---|---|---|
| Kerwan's air traffic, some 242 ships | each update passes `rac1/host/wide_view.c`, which asked the window for its size (an SDL call, about 20 microseconds on the console) | 6.3 ms an update | about 1.9 ms |
| Kerwan's path enemies (class 574), five of them | each probes the ground: a collision query (`rac1/host/collision.c`), whose every float operation ran through the EE's arithmetic in software (`openrac/ps2float.h`) | 0.56 ms each | 0.20 ms each |

- **The window's size** is asked once a frame (`frontend::picture_wider`).
- **The collision kernels** compute in the host's floats on the PS3 (`RAC_COLL_HOST_FLOATS`),
  rounded toward zero as the rest of the game's arithmetic there is. A software operation passes
  its floats through integer registers and the stack, the processor's fifty-cycle stall each time,
  and a query has thousands. What differs from the console is the adder's cut of the smaller
  operand (a last place of a sum) and a number past the largest float. Other builds keep the
  units' arithmetic.

The same recorded Kerwan run (`OPENRAC_REPLAY`), before and after: 18 to 19.5 ticks, about 10
pictures and 36 to 39 updates a second; then 26 to 27 ticks, 14 to 17 pictures and 52 to 55 updates
(about 90% of the game's speed). The hero ends where he was recorded, to the bit.

How the two were found, for the next level that is slow: a timer by moby class in the update loop
(`rac1/host/crash_state.c`, `func_00213C78`); then one generated overlay file compiled with
`-finstrument-functions` (its `FLAGS` in the build tree's `build.ninja`) and two
`__cyg_profile_func_*` hooks that add up each function's time. Look at the port's own wrappers on
the game's hot paths (`libraries.tsv`'s `wrap`, `hook` and `host` rows) before the translated C.

A profile of the whole game on that benchmark (every object of the game's library compiled with
`-finstrument-functions`, hooks whose clock stops while a hook or a callee runs, so a function is
charged its own time alone) found the update spread thin, no function above an eighth of it. A
profile whose hooks add each function's time with its callees' overstates code made of many small
calls: it put collision at 58% of the update, and a timer around a query gave 0.04 ms each, some
1.3 ms of an 11.3 ms update. What the own-time profile led to, on the benchmark (the first 5.5
minutes of a recorded Kerwan run, 25.4 ticks and 49.7 updates a second before):

| What | Before | Ticks a second after |
|---|---|---|
| The pose matrices the game asks for (`openrac_game_moby_chain`), some 14 an update: in the host's floats as the drawn palettes are | 0.1 ms each | 26.5 |
| The liquid grid's animated texture (`rac1-pal/host/liquid_texture.c`): the palette's products tabled, the texels crossing game memory a run at a time, the conversions read back only after a run | 1.5 ms a tick | 27.1 |
| An executable global's address in a level (`OPENRAC_DATA`), some 19,000 an update: the answers kept where the translated code looks itself (`openrac_relocate_known`) | a call each | 27.4 |
| FastArcTan, its level copy and euler_to_matrix (`rac1-pal/host/fast_math.c`), some 570 calls an update: a float's sign and exponent from comparisons, not from its bits through a union in game memory; the same bits over 30,000 calls of each | 2.4 microseconds an arc tangent | 27.7 |

The texture's sums stay scalar: the compiler made vector instructions of them, the vector unit
rounds to nearest whatever the mode, and one texel byte in ten came out a step off the game's C.

Timers around the runtime's lookups (`runtime/guest.cpp`) and the tick's parts of a `--debug-dump`
file (the gauges `game: ...`) led to three more, on the same benchmark (34.3 pictures a second and
19.3 ms of game a tick before):

| What | Before | The game's ms a tick after |
|---|---|---|
| The moby transform update every moby gets (`func_0020ED48`, `rac1-pal/hand/game_moby_transform.c`): its numbers in locals by name, which stay the host's, where the candidate's local arrays are translated into game memory | 1.41 ms a tick | 17.4 |
| A level global's address in another level (`OPENRAC_LDATA`), some 9,000 an update, and the function at a code address (`GFN`), some 900: the answers kept where the translated code looks itself (`openrac_level_known`, `openrac_function_known`) | 70 ns and 440 ns each | 15.7 |

A translated function with a local array or record has a frame in game memory (`GFRAME`): every
element is a store and a load there. One that runs hundreds of times an update is worth writing
with its numbers by name.

### A level's load (2026-12-06)

The port reads a level in the files the other builds use (glTF models, PNG textures, JSON
placements), after the game has loaded its own data. On the console Kerwan's took 18 seconds with
the picture stopped and the landing's sound running on. The log has each step's time (`level N:
<step> (ms after the step before)`, `level read:` and `level upload:` lines, verbose):

| Step | Kerwan |
|---|---|
| The classes' models (366 glTF files) | 5.5 s |
| The textures, decoded from PNG one at a time and uploaded | 5.4 s |
| The visibility grid, the lights and the sky's pictures | 3.2 s |
| The placements' instances, the materials' identities | 1.8 s |
| placements.json parsed | 1.4 s |
| Vertex buffers and the rest | 0.5 s |

The files are read ahead during the flight (`preload_level`), as on the other systems, once the
flight's small world is the one held: two levels do not fit in the console's memory, and by then
the last one is let go. The read has a thread of its own with 1 MB of stack: a thread of the C++
library's gets 64 KB there, which the materials' file hash alone fills. The game's load waits for
the read by a flag the thread raises once the read's value is set, and takes the value only then: a
timed wait on the C++ library's future while the thread set its value stopped both threads for good
on the console (a level reached straight from the title, whose files were still being read when the
game asked for them). Kerwan's read then ends
before the game's own load does, and the stop after the loading screen is the upload's 6.5 s,
5.8 s of it the textures. 31 MB of main memory are left in the level, as before (33).

Of the textures' 5.2 s, 2.1 s were PNG decoding and 3 s the layer's own: `glTexImage2D` wrote a
level texel by texel, and `glGenerateMipmap` read it back from the RSX's memory (slow for the
processor), took new memory for the chain and wrote the level again. A texture whose owner says a
chain follows (`GL_TEXTURE_MAX_LEVEL` above 0 before its texels, `TexturePool::upload_gl`) now
gets the chain's memory at once (`store_chain`, `rsxgl_objects.cpp`): the level is written once
and the levels below are made from its texels in main memory, the same means. The textures then
take 1.5 s, 1.3 s of it decoding, and the stop after the loading screen is 2.1 s. RPCS3's pictures
of Kerwan are the same pixel for pixel.

A level's texels are let go between its read and its upload there (19 to 27 MB a level), so each
PNG was decoded twice a load. The first load of a level now writes them to `textures.baked` beside
the level's files (`scene/texture_bake.h`): each texture decoded, with its size, its translucency
and its material identity, a texture of 256 colours or fewer as a palette and a byte a texel
(Kerwan's 447 textures in 5.5 MB). Later loads decode nothing: the read takes what it needs from
the file's index, and the upload reads each texture's texels in turn. Kerwan's textures then take
0.4 s and the stop after its loading screen 1.0 s; its read on the other thread is 2.4 s shorter.
An entry is its source file's by path and size, and a load that misses a texture removes the file
for the next to make again. The file is written in place and is whole once its footer is: made
under another name and renamed by the read's thread, the game's thread stopped at its next file
read, twice of twice on the console and not in RPCS3.

The read itself is baked the same way (`scene/level_bake.h`): the first load writes what
`load_level` made of the level's files to `level.baked` (the vertices and indices, the models,
the materials, the images' sizes and their entries in `textures.baked`, the instances, the lights
and the visibility grid: 29 MB for Kerwan), and later loads read it back in place of the glTF and
JSON. Only the material overrides are worked out again, 1.6 s. Its header has a signature of
what it was made from (the manifest's version, the sizes of the manifest, the placements, the grid
and `textures.baked`); a file of another signature, or cut short, is made again, and a level with
a mod's files, a texture pack or another game's relighting data is read from its files as before.
Both files are the same bytes from any system that makes them, their numbers big-endian and their
texture paths from the level's folder ([BAKED_LEVELS.md](BAKED_LEVELS.md) has every field): what
a build tool writes ahead of play, the game reads. Files RPCS3 made on a PC, put in the console's
level folders, were read there as its own. Kerwan's read on the other
thread is 4.9 s, from 10.7, and 54 MB of main memory are left in the level, from 31: the JSON
trees and the parsers' buffers no longer break the heap up. RPCS3's pictures are the same pixel
for pixel, read from the files and from the bake.

| Kerwan, the console | Before | Now |
|---|---|---|
| The picture stopped after the loading screen | 18 s | 1.0 s |
| The level's read | 12 s on the game's thread | 4.9 s on another, during the flight |
| Main memory left in the level | 33 MB | 54 MB |

### A picture's share of the game's thread (2026-12-12)

Kerwan's benchmark stood at 27.8 ticks, 20.4 pictures and 54.4 updates a second. `pace:` now ends
with where the window thread's time went, a tick (`PaceSpan`, `frontend/state.h`): the game (what
is left), the next frame's mobys posed while the last frame is drawn, the wait for the render
thread, and the tick's read and handoff. It costs two clock reads a part, where a capture costs
milliseconds a tick.

| Kerwan, ms a tick | the game | posing ahead | waiting for the render thread | the read and handoff |
|---|---|---|---|---|
| before | 24.3 | 4.0 | 2.2 | 5.9 |
| now | 23.0 | 3.3 | 2.0 | 3.9 |

The render thread is hardly waited for: a picture is limited by the game's thread. A tick with a
picture took some 38 ms of it against the 33.3 ms two updates last, so the game fell a field
behind every three or four ticks and a frame was left out to catch up. What a picture cost that
thread beyond the game's own updates, and what was taken off it:

- **A pose's setup.** A moby's pose took 33 microseconds, and half of that was not arithmetic:
  the class's skeleton and rest translations read again a number at a time (6), the two keys
  parsed into new vectors (9), and the evaluator's records cleared for 112 joints when a moby
  has ten. The keys are parsed into frames kept from pose to pose (`PoseScratch`,
  `parse_frame` into a frame), the evaluator sets the joints it has, and a class is read once
  and used while the memory's bytes are the ones it was read from (`KeptClass`,
  `scene/moby_pose.cpp`): a compare of the bytes as they lie, so a class whose tables the game
  changed is read again.
- **Poses of what is not seen.** The game's draw distances pass some 160 of Kerwan's mobys a
  tick, and the scene's own test then leaves about 125 of them out of the picture, after their
  poses were worked out. A skinned moby whose sphere, twice as large, is outside the camera's
  four sides opened a little is now left out before its pose (`pose_mobys`, `View`), on a
  console alone, where the picture is the game's own 4:3 frame from the camera as the game left
  it. The scene tests the sphere's box against the same frustum, so nothing it would draw is
  left out: a build that ran the scene's test on every moby left out found none of 505,187 that
  the scene would have drawn.
- **The walk of the moby table.** Some 870 mobys are read each tick and the game's draw distance
  test run on about 780 of them, in the console's arithmetic in software. The test answers in the
  host's floats when a moby is beyond its distance or well within it by a margin many times
  what the two arithmetics can differ by (`moby_proc_distance`), and only a moby near a limit
  goes through the console's arithmetic. A moby is read into its place in the state's list
  (`read_live_moby_into`): built apart and copied there, its floats were stored and read
  straight back as words, the processor's fifty-cycle stall for each.

| Kerwan, the console | ticks a second | pictures | updates |
|---|---|---|---|
| before | 27.8 | 20.4 | 54.4 |
| a pose's setup | 28.4 | 22.2 | 55.5 |
| and only what is seen posed | 29.9 | 24.5 | 55.3 |
| and the walk | 31.4 | 26.6 | 56.9 |

RPCS3's 43 pictures of Kerwan are the same in every pixel as before the round.

**The recorded run is no proof of a round any more.** A recording has the pad by the game's
update, and the game takes the pad once a tick. While every tick was late and ran two updates,
a replay's ticks began where the recording's did. Now some ticks are on time and run one: a
change of the pad can come an update early or late, and the same build left the recorded path
at update 17,145 in one run and held it in the next. Nor is the replay unpaced
(`OPENRAC_UNCAPPED=1`, one update every tick): two runs of a build agree in every line, and a
build 9% faster ends a few bolts apart, the game's waits on sound falling on other ticks. This
round was checked in the code itself: a build that worked every pose out the committed way
beside the new one (the class read anew, the keys parsed anew, the committed evaluator) and
ran the console's arithmetic beside every quick draw distance answer found 0 of 520,000 poses,
0 of 1,045,420 keys and 0 of 7,681,602 quick answers apart over the benchmark. A recording
that keeps each tick's updates, for a replay to run the same, is still to be made.

How the costs were found: `-finstrument-functions` on the
renderer's, the scene's and the frontend's objects with hooks that charge a function its own
time, a table for the render thread and one for the window thread; then timers around the parts
of a pose.

### The sky's sprites between its shells (2026-12-12)

The title's stars lay over its two planets and its logo, on the console as in the x86 build:
the sky's sprites were drawn with the other effect quads, after the world, where only the
world's depth hides them, and a sky shell writes none. The game's own order is in its sky
routine (the title's: shells 0 and 1, `SkySpriteProc`, shells 2 and 3, the planets), and the
retail disc in PCSX2 shows the stars behind both planets. The colours are the game's: it gives
each star another tint every frame.

The window now keeps the order the game called them in: `sky_shell` notes the shells that came
after the tick's sprites (`sky_late_shells`), the sprites are quads of the sky's
(`EffectQuad::sky`), and three renderers of the sky's bucket draw the early shells, the sprites
(`EffectPart::Sky`) and the late shells (`LateSkyRenderer`). No shader is changed. RPCS3's
pictures of Kerwan are the same in every pixel; the title world's two have the stars behind the
planets, dimmer under the shell that covers them, as the disc has them. Not run yet: the x86
build, and a level whose sky has sprites.

### A picture shown whole (2026-12-12)

The console's flip was `GCM_FLIP_HSYNC`: the screen changed buffers at the next line, wherever
the beam was, and a picture that did not come every blank tore. The flip is `GCM_FLIP_VSYNC`
now, the only mode the layer has. Two things came with it, each measured on the Kerwan
benchmark (28.1 pictures a second before, tearing):

- With two buffers the RSX has to wait at each flip for the blank (`gcmSetWaitFlip`) before it
  may draw into the buffer the screen leaves, and a picture's time on the RSX is rounded up to
  whole blanks: 24.1 pictures a second. The screen has three buffers now and the RSX waits for
  none. `present` queues a frame's flip once the flip before it is shown, so the screen shows
  the last picture or the one before it and the frame being drawn has the third: 27.3 to 27.8.
- The command buffer was 512 KB, less than a frame's commands: the program waited in it for the
  RSX. It is 3 MB of a 4 MB region (3 MB more of main memory, of 54 MB left on Kerwan), and
  the writing of a frame's commands fell from 4.0 to 2.6 ms.

RPCS3's 44 pictures of Kerwan are the same in every pixel. Not seen yet: the television, where
tearing shows and a captured picture does not.

### The render thread's share (2026-12-12)

The pace line ends with what a job of the render thread took (`RenderWorker::take_worked`).
On Kerwan it is 19.3 ms on average, 11 to 14 in the light stretches and 26 to 33 in the heavy
ones, and those are the stretches where the picture rate falls to 15 to 22 a second: the game's
thread waits 3 to 5 ms a tick for it there. The layer's own part of such a job is 8 to 9 ms and
its wait for a flip none, so the RSX is not what holds it: about 20 ms is the renderers' own
work on the processor. That is the next thing to take apart.

Two things off it since, each with RPCS3's pictures of Kerwan the same in every pixel:

- A texture read in another layout than it was sent in (`reinterpret_at`, the animated textures,
  a third of the frames) was laid into a copy of GS memory and read back a nibble at a time. The
  map from the result's nibbles to the rectangle's is kept for each geometry now (0 of 200
  readings differ from the old way): 19.3 to 18.9 ms a job.
- The RSX's allocator (`rsxMemalign`, `rsxFree`) is slow on a console, and a frame asked it nine
  times. The layer keeps the blocks given back, by rounded size, for the next request
  (`allocate`, `give_back`: 16 MB at most, a block unused for 600 frames returned): 18.9 to
  16.6 ms a job, 27.7 to 29.2 pictures a second.
- A draw's light slots and an instance's colours were each found by a walk down a sorted map
  thousands of entries deep (2 of a draw's 7 us of state, measured a step at a time). The last
  answers are kept by their keys' sum (`g_slots_found`, `g_streams_found`): 17.6 to 16.8 ms a
  job over the benchmark, 29.1 to 29.5 pictures a second.
- A tie's or a shrub's instance is written whole into the command buffer
  (`instances_in_place`): its commands laid out in lines of 16 bytes, the vector unit's sums
  stored where the RSX reads them, the draw's words copied from a pattern made once a draw;
  nine in ten of a picture's draws go that way. Its colours are answered from one line of a
  table while the light streams are as they were (`Instances::colours_of`). 16.8 to 16.0 ms a
  job. An instance is still 0.7 us, most of it the wait for its record in memory (timed a step
  at a time: finding the colours, the first to read the record, 0.48; the sums 0.23; the
  draw's words 0.05): the processor's two threads share one cache with the game.

- An SPU writes those instances (`port/renderer/rsx/README.md`, the command buffer's pieces).
  With the system's 32 KB pieces the layer waited for it sixty times a frame, five jobs at a
  time, and nothing was won (16.1 ms). With the layer's own pieces it waits twice a frame:
  15.8 ms a job, the instances' part of a frame 1.56 to 1.09 ms. A job is 1.0 to 1.6 us to
  queue; what is left of that part is the mobys' instances, which the layer writes.

- The scene's camera test read each instance's whole record (120 bytes) for the 2D layer's
  mark, which no tie or shrub has: 4,500 ties a heavy picture, a wait for memory each. A group
  knows whether any of its instances has the mark (`Group::overlay_instances`), and the loops
  read the bounds and the PVS words alone: 0.33 to 0.16 us an instance, 15.8 to 14.8 ms a job
  over the benchmark, 28.7 to 29.6 pictures a second.

- A static layer is set again whenever one of its instances passes its draw distance
  (`choose_scenery`): on Kerwan in three frames of four, and every group of its 2,700 ties was
  filled, bounded and culled anew. A group set again with the instances it holds is kept as it
  is (`build_groups`): 1.46 to 0.82 ms a picture for the layers' instances in the heavy
  stretch, 14.7 to 14.2 ms a job over the benchmark, 30.1 pictures a second.

- Setting the layer again still copied every resident tie (`resident_scenery`), made each into
  its attributes and compared every group's instances byte for byte: 10 to 13 ms of the render
  job for Kerwan's 5,000 ties in 150 groups, of which one or two had changed, on several frames
  running as the hero walks (the render thread's 25-27 ms stalls). The ties are listed by
  their numbers in the level's own list (`build_scenery_groups`, each tie's group key worked out
  once at load), a group of the numbers it held is kept without a comparison, and only a group
  made again is filled from them: 10-13 to about 2 ms, render jobs over 25 ms in the benchmark
  30 to none, over 20 ms 48 to 7. A check that made every group the old way beside it found
  them the same over the benchmark, and caught a list left one tie in nine short at every
  setting.

- Each setting still forgot every record of the layer's draws, as a record was numbered by its
  group's place among the groups, which a setting changes: the next four frames or so made some
  160 records again, 1-2 ms more each. A scenery group's records are numbered by its key's
  number in the level (`record_place`, the pass tables given each group's), so a setting drops
  only the records of the groups it made again. Frames shown on time over the Kerwan benchmark
  92.2-92.6 to 94.5-94.8 %, 57.6 to 58.6-58.8 ticks a second (the earlier commit built and run
  beside it the same day; the console ran 0.2 ms a job slower than in the morning's runs). A
  record replays only on the vertex array and buffers it was made with, so a record at the wrong
  place is made again rather than drawn; the pictures over the run show every tie.

- A static layer's translucent pass drew every instance the PVS leaves (680 ties in Kerwan's
  heavy stretch) where its opaque passes draw the camera's (130): 550 instances a frame the
  camera does not see, each a draw to the RSX. The pass takes the camera's list: 1,930 to 950
  draws a frame over the benchmark, 14.2 to 13.6 ms a job, 30.1 to 31.9 pictures a second.

Tried and taken out: telling the RSX a vertex array, a texture or a draw's constants only when
they change. The pictures were the same and the job no shorter (17.9 ms): the words written to
the command buffer are not what a draw's state costs. Nor is working them out: what a vertex
array's attributes are to the RSX, kept between draws while its buffers stay where they are,
left the job as long (14.6 ms against 14.7). A scenery draw is 10 us in the layer in a dozen
steps of 0.2 to 3 us (timed a step at a time: the queue for the SPU 2.8, the vertex array 1.6,
the light slots 1.3, the constants 1.2, the instances' values 0.9, the texture 0.6), a moby's
13.5 (its instances 5.9, its joints 1.7).

What a heavy picture of Kerwan costs the render thread (a capture of 20 s, 23.5 ms a job): ties
10.6 (their visibility 2.2, solid 4.1, cutout 1.1, translucent 3.1), mobys 3.8, terrain 2.5,
effects 1.6, the 2D layer 1.5, the hero's shadow 1.5, shrubs 0.9. No one step holds it: a draw
is 7 us of state and an instance 1.3 us, of some 450 draws and 2,500 to 3,900 instances.

### Main memory in play, and a tick's lists (2026-12-14)

The Kerwan benchmark run on through the vendor (13,600 frames) ends with 20 to 25 MB of the
console's memory left: the heap is 136 MB after the load and 152 to 157 MB at the end, 25 MB of
it free in pieces, and the vendor's opening takes 6 to 8 MB. A performance capture earlier in
the run takes some 20 MB more, and the program then runs out at the vendor: with no handler for
a fault on the console it stops with its picture up and logs nothing more.

A tick allocates and frees several large blocks, counted by their caller: the game's mobys
read into a list (160 KB), the display list copied twice (0.3 to 3.5 MB each), a layer's
resident scenery (180 KB), the terrain's visible indices (280 KB), the mobys' palettes. The two
display list copies, the mobys' lists and their palettes grew from nothing by doubling, a copy
each time: they start with the room the last tick's took (the tick's read and handoff 3.5 to
3.2 ms).

Tried and taken out: an `operator new` that kept freed blocks of 64 KB to 4 MB in size classes
for the next request of their class. The heap stayed as large as the load left it through ten
thousand frames, but the 12 MB kept were what it had grown by without: 21 MB left at the end
either way.

A level's load is what the heap grows by most. Its vertices, indices and positions are held for
seconds, tens of megabytes, before the RSX has them, and the heap keeps what it grew to. Reached
by a flight (`OPENRAC_TRAVEL`, docs/port/DEBUGGING.md), Novalis had those blocks no longer fit
the room Veldin left in pieces: the heap was 161 MB with 71 MB of it free and the system had 10
MB left, and in a played run none, the load stopped with a black picture. A block of 4 MB or
more is the system's own now (`common/lv2_new.cpp`: `operator new` asks `sysMemoryAllocate` for
whole megabytes and `operator delete` gives them back), under that the heap's as before, a
tick's lists among them. The level's line in the log counts them.

| Main memory left, the console | Heap's blocks only | Large blocks the system's |
|---|---|---|
| Veldin from the title | 62 MB | 82 MB |
| Novalis, by a flight from Veldin | 10 MB | 67 MB |
| Novalis's heap there | 161 MB, 71 free | 98 MB, 14 free |

### The frame clock by what the game is behind (2026-12-14)

The game's thread is what holds Kerwan at 30 pictures a second, not the render thread: with a
picture drawn only every fourth tick the two updates of a tick took what they take (27 ms), so
the two threads of the one core do not slow each other to speak of. Sixty updates take that
thread 690 to 780 ms of a second, and a picture costs it the game's own draw and the port's
read, posing and handoff (6.5 ms).

The frame clock was fed a tick's work, and the game ran its update once more whenever that was
over a field: a tick of 18 ms made every tick a double one, 30 pictures a second with a wait in
each, and a millisecond saved showed only once a whole tick fit a field. The clock is fed how
long ago the tick was due to begin (`openrac_game_tick_late`): a tick a little over a field
runs one update, what it is late by carries on, and the update runs twice when the game is a
field behind. The window leaves a frame out only past that field (`vsync`). Kerwan's
benchmark: 30.9 to 32.8 pictures a second at the same 58.4 updates, stretches that stood at 30
now at 35 to 50; where two updates, a draw and a picture take over two fields nothing is
gained (20 to 25, frames left out as before). Pictures then come one or two updates apart.

### The sound's mix, a third thread on the one core (2026-12-19)

The sound's output mixes on a thread of its own, and on the console that thread shares the
PPU's two hardware threads with the game's and the render thread. Timers around the mix on
Kerwan's benchmark (some 15 voices playing, one music stream, no reverb): the 48 voices took
2.1 s of every 10 s of sound, the stream 0.29 s, and the game's thread waited half a
millisecond a picture for the sound's lock, which the mix holds for a whole request.

The voices were mixed a sample at a time, each voice called for every sample with its numbers
read from memory and stored again. They are mixed a stretch at a time (`VoiceMixer::mix`,
`Voice::add_to`: the frames up to the sound library's next tick, in which no register
changes): a voice plays the stretch with its position and envelope in registers, the
envelope's shifts are worked out when its phase changes (a shift by a register is microcode on
the PPU), and the interpolation's four samples lie side by side. The arithmetic is the same:
the old and the new mixer gave the same samples for 2,000,000 voice stretches on the console,
and for random samples and register writes on a desktop (5,000,000 frames, reverb, held and
stopped voices and every stretch length among them).

A voice costs 80 ms of every 10 s after it (131 before), and the render thread's job 13.5 ms
(15.05 before) at 44 pictures a second (43.3). What is left is the PPU's pace for such a loop
with the other two threads busy: a voice's sample is some hundred instructions and takes 170
nanoseconds of the thread's time.

The voices that play sounds in memory are played by an SPU (`audio/cell`): the mixer hands it a
stretch's voices as they are (`VoiceCore`, 144 bytes a voice with where its sound is), the SPU
plays them with the same code (`audio/voice_core.h`, compiled by both compilers), fetching a
voice's sound eight frames at a time as the voice comes to them, and hands back the four sums
and the voices. Streams, the reverb and the master volume stay the mixer's. The mixer waits for
the job within the mix, so nothing is heard later; an SPU that does not answer in a quarter of a
second is ended and the mixer plays its voices itself. What the SPU transfers lies at multiples
of 16 in buffers of the worker's own: a transfer from an address that is not stops the SPU and
the program with it (the first try froze in Kerwan's load so).

The SPU's sums and voices were the PPU's for 110,000 stretches of the benchmark, and one bit
of a sum changed on purpose was reported in every stretch. A voice's sample takes the SPU 83
nanoseconds, in scalar code: a job of 13 voices and 120 frames 0.13 ms, 5% of the mixer's
thread's time spent waiting where the voices took 14%. Kerwan: 44.4 pictures a second (43.9),
the render thread's job 13.1 ms (13.5), the game's 14.2 (14.4). Left for later: the wait as a
sleep and not a loop, the SPU's loop in its vector instructions, the music's stream on the SPU.

### Mobys' palettes on an SPU (2026-12-24)

A moby's joint palette, the matrices its keyframes, its joint modifiers and the game's layers
make, is posed by an SPU (`scene/cell`): the game's thread fills a task a moby (its address, the
keys it plays, where its matrices go) and goes on with the tick's other work, the SPU reads what
the evaluator reads out of game memory (the class, the skeleton, the keyframes' records, a line
cache for the scattered numbers), poses with the same code as the desktop
(`assets/geometry/moby_pose_core.h`, compiled by both compilers) and puts the matrices into the
tick's palette room. The tick waits for the job after the lights, where the palettes are first
read, so the picture is the same tick's. A moby the evaluator cannot pose without the game's
code (a parent after its child, too many keys) comes back as such and the PPU poses it, as do a
moby with the port's extra joint modifiers, every moby while the layer records are on, and every
moby when the SPU does not answer in a tenth of a second (the worker is then ended).

The SPU's palettes are not the PPU's to the bit: the SPU rounds single floats towards zero and
has no denormals, and over 1,500 ticks of Kerwan's benchmark the largest difference of any
matrix element was 0.002 of its size. The captions' pictures are the same as before, and the
benchmark's pictures 200, 900, 1100 and 1400 the same to the pixel. The SPU's job takes 0.3 to
0.9 ms a tick and the tick waits up to 0.13 ms for it, with no moby left to the PPU. Kerwan:
posing 2.02 ms of the game's thread (2.51), 57.4 and 57.8 pictures a second (56.8 and 57.2).

### Collision's tests inlined (2026-12-25)

Kerwan's collision queries take about 1.6 ms a tick, a line from the sound's and the hero's
checks most of it (some 40 microseconds each: the grid's walk, about 1.5 of the world's cells and
the near mobys' meshes). The tests made once a triangle, face or primitive
(`rac1/host/collision.c`, `PER_TRIANGLE`) are inlined where they are called: out of line their
vectors passed in integer registers and reached the float registers through the stack. The
arithmetic is the same (`-ffp-contract=off`). Over Kerwan's benchmark the queries took 801 and 821
ms a ten seconds (953 and 957), a line 52.8 microseconds (58.7); the captions' pictures and the
benchmark's 200, 1200 and 1400 are the same to the pixel. A cache of the world's decoded vertices
was tried too: exact, but a cell's decode is some 2 microseconds and the cache saved nothing.
The line's, sphere's and capsule's triangle tests divide only once a triangle has passed their
sign tests (a division moves both numbers through memory, `openrac_fdiv`); the results are the
same, and Kerwan's benchmark measured no difference past the console's noise (game's thread 11.65
and 11.23 ms, 11.19 and 11.48 before).

### The shrubs' draws on an SPU (2026-12-25)

The palettes' SPU is the scene's SPU now (`scene/cell/worker.h`, `queue.h`): it takes a job of
each kind, the mobys' palettes and the shrubs' draws. ShrubProc's walk in the host's floats
(`game/rac1/shrub_proc_core.h`) is one code for the two processors: the camera, once the game's
world renderers have it (`GameProfile::shrub_view`), starts the walk on the SPU, which reads the
classes and instances out of game memory and writes a record of each instance drawn; the end of
the tick takes the records (`shrub_draws`). A walk asked of another level or camera, an SPU that
does not answer and a walk with more records than the level has instances are the PPU's. Every sum
is a double, rounded to nearest on both processors, the billboards' corners too (they were sums of
single floats).

A check run compared every SPU walk of Kerwan's benchmark with the PPU's, 10,800 of them: the
instances drawn and their alphas the same in every walk, a billboard's corner at most a last place
of a float apart (the square root of the SPU's library); with the SPU's eye moved a metre, every
walk apart. The SPU walks in 0.9 ms (Veldin 1.7) and the
tick does not wait for it. The captions' pictures are the same; the benchmark's 200 and 1400 are
3 and 2 pixels apart (the corners). Kerwan: the game's thread 11.3 and 11.9 ms a tick (12.1 and
12.4), the scene's read 1.8 ms (2.1), 58.1 and 58.6 pictures a second (57.1 and 57.5).

### The liquid texture's blend on an SPU (2026-12-25)

Of the draw's 1.5 ms a Kerwan tick (timed part by part), one part reads only game memory and
writes only what the DMA lists read: the liquid texture's blend of two index images through a
palette (`func_L02_00250C78`, 0.29 ms). The scene's SPU takes it now (`scene/cell/blend_job.h`):
the game gives the blend to `openrac_game_palette_blend`, the SPU blends behind the shrubs' walk,
and the tick's vertical blank (`program::vsync`) puts its texels in game memory before the scene
is read, as does a next blend; a table outside memory and an SPU that does not answer leave the
blend to the PPU (`host/liquid_texture.c`). The sums are single floats on both processors, rounded
toward zero (the game thread's EE mode), four channels at a time on the SPU.

A check run blended on both processors at each of Kerwan's 10,800 joins: no byte apart; with the
SPU's weight moved one place in its last byte, 9,019 joins apart. The SPU blends in 0.03 ms and
the tick waits 0.02 ms for it (0.32 and 0.15 blending one channel at a time). The captions'
pictures are the same. Kerwan: the game's thread 11.7 and 11.2 ms a tick (11.9 and 11.4), 58.1
and 58.2 pictures a second (58.0 and 58.5), within the runs' spread.

### A stream's header on its reader's thread (2026-12-26)

Of Kerwan's late ticks, the longest (52 to 304 ms) were the start of a music or speech stream: the
game's thread read the stream's 48-byte VAG header from the disc image before the reader's thread
read the body, and that read waited behind the disc's other reads (8 to 363 ms, the file's close up
to 108 more). The reader's thread reads the header now, before the body (`read_track`, with the
audio mods' check for a file in its place), and says so (`Track::told`); starting a stream takes
0.7 to 1 ms of the game's thread. The game asks how much a stream has left through a callback
(`snd_GetVAGStreamTimeRemaining_CB`, from `music_UpdateStream`), and the IOP's answer came after the
call had returned: asked before the header is read, the question is answered at a later command
flush, in the order asked (`lib/snd.c`), with the header's length, which RAC1's crossfade measures
its fade against. `openrac_stream_remaining_ms` itself still waits for the header (R&C2's batch).

With every header held back 400 ms (a test build), four questions came before their headers, each
was answered at a flush once the header was in (6,007 and 7,112 ms, the headers' lengths), and no
answer waited. Kerwan: 57.8 pictures and 58.2 updates a second (57.3 and 57.5 before); the
captions' pictures are the same.

### Stream-safe disc reads in the background (2026-12-26)

A Gadgetron vendor stood the game still for a noticeable moment before its opening animation. The
vendor reads its models from the disc as it opens (`snd_StreamSafeCdRead`, 350 KB on Kerwan, into
the music reader's state, `cd_read_state`) and waits for the read's end across frames
(`cd_read_active`), as the IOP read while the game went on. The port read at once, on the game's
thread: 123 ms for a first opening (8 ms once the system had the sectors cached), more with streams
reading the disc too; decompressing them took 13 ms. R&C1's stream-safe reads run in the background
now (`lib/disc_reads.cpp`, switched on in `rac1/host/boot.c`): a thread reads into host memory, and
the game's thread writes the bytes into game memory at the first command flush or
`snd_StreamSafeCdSync` after the read's end, where the read's callback is owed as before. `sceCdRead`
waits for such a read first, so the disc's file has one user at a time. The other games read at
once still: their host code was not checked for reads that end later.

Four vendor openings on Kerwan, none with a long tick (324 ms before on the first). The opening on
Veldin runs a few frames later than before, its scenes waiting for their reads: the caption and
world shots are the same pictures at other moments. Kerwan: 55.8 pictures a second (56.0 before,
within the spread of runs).

### The console's saved data (2026-12-27)

On the console the game saves into the system's saved data, as a PS3 game does, with no memory card
(`game/common/program/native_saves.cpp`, R&C1's side in `rac1/host/native_saves.c`). New Game, Load
Game, the pause menu's Save and Challenge Mode's start open the system's list where the game opened
its card's dialog on the way to a card page (`Freeze_Enter`); the card pages never show. What the
list chose is done in the menus' frame (`Pause_Update` at the title, the level's `PauseMenu_Update`
in a level) with the game's own functions: a save is `memcard_MakeWholeSave`'s bytes, written as the
saved data's `SAVE.BIN` (the card file's layout, so a save copied off the console is still a card
file); a load gives the file to `memcard_RestoreGame` and starts its level as the Load page did; a
new game is the game's start, saved, then played. The game's autosave (`memcard_Save`) writes the
whole save into the saved data in use, in the background, and is never turned off: the card's
checks, whose failures turned it off on a PS2, do not run. The game's saving notice keeps its first
sentence; its second is the game's own less the Memory Card (PS2), in the game's five languages.

While the list is up the menus' panels are not drawn, so the list stands over the picture behind
them, the title's scene or the level under the pause menu, not over the menu it came from (each
panel's word of whether it is up is off for the menus' draw, `rac1_native_saves_draw_panels`).
Backing out of the list leaves the menu as it was (Tools of Destruction and A Crack in Time do the
same). A new game with no room on the drive gets the system's message, then "Play without saving?":
Yes plays on with no saved data, No goes back. Quit Game forgets the saved data in use, so no later
autosave writes into it (the HD Collection's quit exploit). `--no-card` plays without saves.
`OPENRAC_SAVE_PICK` scripts the lists (`docs/port/DEBUGGING.md`).

Each save writes the saved data's icon (`ICON0.PNG`, 320 x 176) from the picture the card pages
showed beside its slot: the planet of its level, read from the player's disc as the pages read it
(the table of contents' planets table, a WAD-compressed PIF whose 306 x 108 the pages draw). The
icon is that picture filling the icon's height, its left and right sides cut to the icon's width;
an autosave on reaching a planet gives the saved data that planet's picture. Checked under RPCS3 (the
Novalis autosave's icon against one made apart from the port from the same disc, and a Veldin save's
from the pause menu) and on the console (New Game's Veldin icon, the same bytes as RPCS3's).

Checked under RPCS3 and on the console: a load from the title, the pause menu's Save over a save
after the system's overwrite question, New Game into new saved data, New Game then Quit Game then
New Game (the first save not written again), the no-space question both ways (nothing made on
Yes), and the arrival autosave on Novalis with the notice. A program that ends with a list still
up stays until the list is closed; only test runs that end on a frame count have met it.

### The menus' buttons (2026-12-27)

On the console the menus take the system's Enter Button Assignment, as the system's own menus do
(`game/common/program/console_buttons.cpp`, R&C1's side in `rac1/host/menu_buttons.c`): the confirm
button selects and the other face button goes back. Triangle, retail's back, does nothing in the
menus but at a vendor, which it still closes. The game's menus read Cross and Triangle, so while
their frames run (the title's and the pause menu's, a freeze dialog's, a vendor's) the menus' three
pressed words are given to them in those terms and put back after; gameplay reads the pad as it
came. Where retail put an action on a face button it moves: a question's Yes and No to the confirm
and back buttons, the map's Play Infobot to Square, the Goodies' next and previous (the movies, the
Sketchbook, the Epilogue) to the d-pad's Right and Left (the left stick too, which the game turns
into the d-pad), the hoverboard race's pause dialog and a minigame's Quit? to confirm and back. The
end of the game's choice and the cheat codes keep retail's buttons. The prompts show the buttons:
each prompt's glyph is changed where the game looks its text up, the Epilogue's page boxes print
the d-pad's arms, and the arms (the Executive Edition's codes 0x1B and 0x1D, pentagons pointing at
the pad's centre as the game's own d-pad prompts are) are drawn into the three menu fonts before
each is first sent to the GS. Elsewhere than the console the menus keep retail's buttons.

Checked under RPCS3 with each assignment: the Help, Goodies, Options and Load Game pages, Quit
Game's question both ways, the map (Square plays the Infobot, Triangle does nothing), the movie
lists, the Sketchbook and Epilogue paging on Right and Left, and their prompts; and Novalis's
vendor (opened with Triangle, closed with the back button and with Triangle, its store worked with
the confirm button), with Cross still jumping in play.

### A replay's pace, and the wait for a tick's time (2026-12-31)

A replay makes up the updates its recording made up (`frontend/record.cpp`), so that the game runs
the recording's updates however late its own ticks are. Its ticks a second are therefore the
recording's wherever the build keeps up: every window of the Rilgar docks replay read the same
ticks and updates a second in every build of a week (44.9 and 43.1, 41.0 and 59.9, 32.3 and 60.0),
and a tick faster by a millisecond waited a millisecond longer for its time. `pace:` told that
wait as the game's: it now tells it apart (`PacePart::Due`, `frontend::tick_waited` from
`program::vsync`), and a replay's measure is the work of a tick (the game, the posing, the read),
not its ticks. `OPENRAC_REPLAY_OWN_CLOCK` makes a replay take the made-up updates its own clock
asks for, as play does: its ticks a second are then the build's own, on a path that leaves the
recording's as the two clocks part (the docks' replay from update 2,550, the hero 8.5 units off by
3,870). So measured, the docks' 7,400 updates run at 54 pictures a second where the replay's
recorded rhythm reads 47, Kerwan's benchmark at 58.

### A tick's display list on an SPU of its own (2026-12-31)

The game sends a tick's display list at the head of the next tick, as the console's loop does
(the vertical blank, then the send and the buffers' swap), and the tick's frame shows it at that
tick's end: the list is final a whole update before it is drawn. Its walk
(`frontend/display_list_core.h`) is a job of the list SPU from the moment of the send
(`scene/cell/list_worker.h`, `list_job.h`, `list_program.cpp`, a program and an SPU thread of its
own beside the scene's). The SPU reads the chain and its data out of game memory and writes what
the frame's walk kept, in the form the frame keeps it: the 2D path and the strips' vertices into
one of two sets of rooms, which the game's thread never reads (the render thread draws from them;
the set a tick's pictures are drawn from is held while the next job writes the other), and for the
game's thread an outcome (where the world's marks are, the generation the first native-quad marker
names) and a log of the strips, the quad marks, the marked mobys and the images the strips take.
The PPU walks a list the SPU did not (one that sends data from the scratchpad, as the page menus'
do, one shown without having been sent, the coverage notes' and the dump's, an SPU that does not
answer). The images a list refers to are read as they were when it was sent, as the console's DMA
reads them: the liquid texture's blend of a tick (the scene's SPU) is put in game memory with no
walk at work, at the vertical blank after the list that shows it was sent.

`OPENRAC_LIST_CHECK` has the PPU walk each list too, as it is sent, and the tick that shows it
compare the two: 7,200 lists of the docks' replay, the vendor's 700 KB lists among them, none
apart. With the SPU's walk moved one bit in turn in the 2D path, a strip's vertex, a strip's
TEX0, the generation and a mark's place, the check named each (the docks' lists carry no quad
marks and no marked mobys: those two were not put to it). `OPENRAC_LIST_SPU_OFF` is the reference,
the PPU's walk as before. One build, the SPU on and off: the tick's read and handoff 2.03 ms
against 2.95 on the docks and 1.27 against 1.78 on Kerwan, the game's thread otherwise the same
within the runs' spread, the paths the same (the docks' on its recording, Kerwan's off it from
7,515 as before). The SPU walks a list of play in 0.5 to 0.8 ms and the vendor's in 2 to 3, and
the tick waits for it only there (0.1 to 0.6 ms a tick). By the run's own clock the docks read
54.5 pictures a second with it and 53.8 without.

### The moby table's scans ask for their rows ahead (2027-01-01)

Two scans read every moby of the level each update: the run list
(`rac1/host/moby_pool.c`, `func_0020E6B8`) and MobyProc's drawn test
(`rac1/host/render_native.c`, `mark_drawn_mobys`). Rilgar's 1,600 mobys of 0x100 bytes are most
of the second-level cache, the update between two scans fills it with other things, and the
console's processor fetches nothing ahead by itself: a scan waited for each moby's row longer than
it worked on it. Each now asks for the row four mobys on (`RAC1_MOBY_ROW_AHEAD`, `rac1.h`), as
the frame's own read of the table does (`rac1/game_state.cpp`). Timed in one build that took the
old and the new way in turn, call by call, on the docks: a run list 337 microseconds against 180
(425 against 223 where the level holds most), the drawn test of the whole table 382 against 181.
The run list's notes of what it did with each slot (`rac1_moby_run`) are cleared as far as the
last list wrote them, not all 32,768 each update.

### The level's mobys read on the list SPU (2027-01-01)

The frame reads the level's moby table at each vertical blank (`rac1/game_state.cpp`,
`read_game_state`): a record of each live moby as the renderers place it and one of what the
game's moby renderer tests first of it, a millisecond of the game's thread on Rilgar's 1,660 rows.
The list SPU makes the same records as a second kind of job (`scene/cell/list_job.h`, `MobysJob`),
asked for when the game's moby renderer is called (`frontend::mobys_ahead`): that is after the
tick's last update and two or three milliseconds of the game's own drawing before the blank. The
tick's read takes the records (`read_game_state_ahead`), copies them into its lists and reads
itself the few mobys the SPU left.

- **The same numbers.** The game's thread rounds toward zero, as the console does
  (`runtime/ee.cpp`), and the SPU makes each product of a rotation row and the scale from the two
  fractions in whole numbers, cut short, four at a time. A moby with a number that is not finite or
  lies below the normal ones, one without usable rows and a nanotech cluster (its centre is read
  from its own variables) are left to the PPU: two to eight a tick on the docks.
- **When the read is not taken.** An update since it was asked for, another table, a list the SPU
  is still walking when the mobys are drawn (a menu sends its list just before), a run with
  `OPENRAC_WRITE`, `OPENRAC_ROUND_NEAREST` or `OPENRAC_DENORMALS`: the PPU reads as before.
- **Checked** with `OPENRAC_MOBYS_CHECK`, which makes the PPU's read too and compares every field
  of every record: 6,000 reads of the docks replay and 10,800 of the Kerwan benchmark, none
  differing. The compare is as fine as a float's last bit: with the products rounded to the
  nearest float it named one moby of a menu's forty, the only one turned at an angle, in 361 of
  600 reads.
- **Measured** in one build on the docks replay, against `OPENRAC_MOBYS_SPU_OFF`: the tick's
  preparation 1.93 ms to 1.02, the wait for the tick's time 6.07 ms to 7.04. On Kerwan, against
  the build before: the preparation 1.70 ms to 0.96, the wait 3.78 ms to 4.59. The SPU works
  0.49 ms a table on the docks, 0.44 on Kerwan, and is not waited for.

### A tick that made up an update is two fields of the frame clock (2027-01-01)

A replay by the build's own clock (`OPENRAC_REPLAY_OWN_CLOCK=1`) is what shows a build's real
pace: a recorded run makes up the updates its recording did, so time saved there becomes
waiting for the tick's time. On Rilgar's docks the moby read's 0.9 ms came out as 54.5 to 54.6
pictures a second. A trace of each tick (1,200 ticks of the heavy stretch) gave the reason:
34 double ticks, in 11 runs of two to four. A double tick, its two updates and its draw, takes
23 to 25 ms there; the clock held it to one field (`feed_frame_clock`,
`rac1-pal/host/tick_parts.c`), so it owed another update each time, and after a run of three
the game stood 22 ms waiting for its clock: three pictures lost where one was owed.

A tick that ran an owed update is two fields of the game's clock (`vsync` moves the next
tick's time on by both), and is behind only past both. The docks by their own clock, one build
with the old rule behind a switch: 55.8 to 56.5 ticks a second, 255 double ticks to 176 over
6,600 ticks; the package against the one before: 54.6 to 55.2 pictures a second. The updates
a run still loses there (2 to 3 a second) are stops of over 100 ms, after which the clock starts
again from now: the level's arrival, and every 600th tick of a verbose run, where its reports
are written (100 to 300 ms). Recorded replays keep their paths (docks none off to 7,400; Kerwan from
7,515 as before) and their pace.

### The 2D layer's decode on the render thread (2027-01-01)

By its own clock the docks' game thread waits 3.2 ms a tick for the render thread: the render
job is as much what a heavy tick takes as the game is. Of the job, the 2D layer's decode
(`GifInterpreter`, `renderer/direct/direct.cpp`) was 1.1 ms, 2.5 ms in one tick of twenty. A
profile of it on the docks replay (timers by the timebase, a line every 600 jobs) gave, a job
in play, 1,251 us: 441 working out a draw's state (33 states, one for every quad of the 2D
layer), 370 in the game's image transfers (96 KB a tick, the HUD's pages), 164 converting
vertices (165 of them), 97 in sprites.

- **A glyph's distance field found by the page's contents, not by a sample of them.**
  `TexturePool::distance_field` runs for every glyph drawn, and told a handle's contents by
  256 texels spread over the page: 256 waits for memory, 36 us a glyph. A pool entry has a
  number for its contents (`Entry::contents`, new whenever texels are put in it), and the
  field is found by handle and number. The contents' hash is kept by them too: while a page's
  field was still being made, every glyph hashed the whole page again (1.5 ms a job for the
  600 jobs around the docks' arrival). A draw's state outside the texture lookup: 301 us a job
  to 76; around the arrival 1,774 to 126.
- **A repeated transfer compared with its memory asked for ahead** (`same_bytes`,
  `renderer/textures/texture_pool.cpp`): 370 us a job to 212. What is left is memory itself:
  both copies of a page are in no cache, and two lines of them arrive in 0.3 us. Where the
  game sends 380 to 690 KB a tick (the pause menu on the docks, which sends the frame it
  opened over) the transfers take 1.2 to 2.5 ms a job; a hash taken by the list's SPU, which
  copies those bytes already, would leave the render thread none of them to read.
- **What a vertex's conversion takes from the registers worked out once a state**
  (`GifInterpreter::vertex_map`): the offset and scale of its buffer, the target's size, the
  depth's range, and which kind of texel it has, each of which every vertex found again with
  its searches of the off-screen targets and the frame's copies. 0.99 us a vertex to 0.68;
  what is left is the vertex's own numbers through memory into the float registers.

The decode in play: 1,251 us a job to 776 (other windows 1,255 to 899, 892 to 570, 822 to
556), around the arrival 2,815 to 945. Checked in the same builds against the code before, on
the whole docks replay: 1.79 million vertices converted both ways, 199,000 fields found both
ways, 280,000 transfers compared both ways (16,000 of them changed), none differing. The
replays keep their paths; the render thread's job is 10.07 ms to 9.15 on the docks and 6.55 to
6.32 on Kerwan, the game's own time on the docks 10.00 ms a tick to 9.79.

### An image transfer told by a hash from the list SPU (2027-01-01)

A census of the 2D path's image transfers on the docks replay (every 600 render jobs: how many,
how many bytes, and what became of them) gave, a job in play, 18 transfers of 81 KB, 16 of them
(63 KB) the bytes the texture pool held, and 2 to 6 (20 KB) new. In the pause menu the game
sends the frame it opened over back into the frame with every list, 32 transfers of 16 KB on
top of those: each was copied, hashed to see whether its pixels were ones the port had answered
the game's read-back with, and compared with the pool's copy, 1.3 to 2.7 ms of the render
thread a job.

The list SPU copies every image's bytes into the 2D path already, and now hashes them as it
does (`renderer/direct/image_hash.h`: 128 bits, four 32-bit words multiplied a block of 16
bytes, which is one SPU register). A whole image's hash goes to the list's log with where its
first byte lies in the path (`kRecordImage`, `scene/cell/list_job.h`),
and the frame hands the table to the 2D layer with the path (`FrameInput::image_hashes`). In
`GifInterpreter::image_data` a transfer whose first bytes are at a table entry takes that hash;
when the pool holds a transfer at that place with that hash, the bytes are passed over without
being read. One into the frame is drawn all the same: from the frame's snapshot when its hash
is one of those the read-back was answered with (the snapshot's list is of these hashes now, on
every platform), or from the texture of its own that the pool holds by the same hash. The
program is 215 KB of the SPU's 256 KB.

Checked with `OPENRAC_IMAGE_HASH_CHECK` on the whole docks replay, where every transfer is
read, hashed on the render thread and compared with the pool's bytes: 180,000 transfers with a
hash, none of them wrong, 151,241 told as held, none of them wrongly (428 held and not told:
those whose stored copy had come without a hash). Pictures of the pause menu every 150 frames
with the hashes on and off differ only where the menu moves (the two runs do not show the same
ticks); the frame behind it is the same pixel for pixel. The replays keep their paths. The
render thread's job against the build before, by the docks replay's windows of 300 ticks: 7.5
ms to 6.9, 10.2 to 6.3, 8.7 to 6.1, 9.0 to 7.9 and 6.9 to 5.7 in the pause menu's windows, and
0.1 ms less in play. `OPENRAC_IMAGE_HASH_OFF` is the comparison by bytes.

Two windows before the menu (60 ticks a second, no updates) are no measure of a change: from
one run to the next of the same build the game thread and the render thread either run at the
same time (the job 5.6 to 6.0 ms, the game thread waiting 7.7 ms a tick for it) or in turn
(the job 4.4 ms), and the replay's mean moves 0.2 ms with them.

### The effects' quads on the render thread (2027-01-01)

A profile of the effects' draws on the docks replay (`EffectRenderer::render` and
`draw_prepared`, timers by the timebase, a line every 600 frames with quads) gave 1.0 to 1.4
ms of the render thread a frame, 2.0 to 3.6 ms where 300 to 500 quads are drawn. A frame in
play: the quads' vertices 150 us (0.8 us a quad), the strips' 110, the buffer's upload 90;
the strips' textures put in the pool 90 (50 KB, nearly all of it what the pool holds), their
textures resolved 100 and bound 40; the quads' uploads gathered 70, their states 35 and draws
50 (2.7 us a state, 5.4 us a draw; 120 of each in the heavy frames), the loop over them 90.

- **A quad's vertices written in place** (`EffectRenderer::render`): room for every quad is
  made first and each vertex's numbers are moved as words. Pushed on the vector, a vertex
  went through the float registers and the stack, a store and a load of the same bytes each
  time.
- **A pair of uploads looked at once** (`draw_prepared`): the quads name their texture's two
  uploads by their place in the frame's list, a field of quads the same pair. The list of
  those to send (the last at each block) is made from the last quad back, and a pair seen is
  passed over; every quad's pair went through a set of blocks before.
- **A strip's or quad's texture the pool holds is not copied** on the PS3: the pool is asked
  whether it holds the bytes (`TexturePool::upload_cached`, as the Vulkan backend does)
  before a copy of them is made for it.

Checked in the same build against the code before on the whole docks replay: 17.0 million
quad vertices, none differing; 12,000 lists of uploads, none differing. The replays keep their
paths. The render thread's job by the docks replay's windows after the menu: 7.7 ms to 7.2, 8.6
to 8.3, 10.2 to 9.8, 10.9 to 10.5, 6.7 to 6.4, 10.2 to 9.7, 9.4 to 8.9, 6.6 to 6.2, 14.1 to
13.1 and 5.6 to 5.2. On Kerwan a window's job follows how the two threads fall (3.9 ms where
the game thread idles 6 ms of a tick, 5.2 where it idles none), and windows alike in that are
as they were.

### A particle's quad made once, where it is kept (2027-01-01)

Timers by the timebase around `particle_quads` on the docks replay, a line every 600 ticks:
0.13 to 0.76 ms of the game thread a tick for 56 to 577 particles, in even parts. The records'
floats and depth are a quarter, the corners a fifth, the textures a tenth to a fifth (11 us
for each one looked up, one to six a tick), the sort an eighth, and the rest the copies of
each quad. A capture's "effects read" is not this figure: a capture arms the effects' dump,
which lists the particles as text every tick.

- **A record's floats in the host's order before any is used** (`particle_floats`): the nine
  numbers of every record are turned round and stored as whole numbers in one loop, and read
  as floats in the next. Turned round and used straight away, a float waits for its own store,
  some 50 cycles, thirteen times a particle.
- **The quads made in their order, in the tick's list**: what is sorted is each drawn
  particle's depth, place, texture and fade; a quad is then written once, into the list the
  renderer is handed. It was made on the stack, copied to a list and copied from it in order,
  some 200 bytes each time.
- **The tick's list keeps its room** (`keep_effects`): the list the game's quads are gathered
  in and the kept one change places. Moved, the gathering one began every tick with no room
  and grew by copying its quads to a new place some eight times.

Checked in the same build against the code before at every tick of the docks replay:
1,227,687 quads, none differing but in the corners of 189,344 flat ones, one last place
apart. The compiler makes the code before's flat corners with VMX (`vmaddfp`), which rounds
to nearest and multiplies and adds in one step whatever the thread's rounding is, and the game
thread's is toward zero; the new corners are the float unit's, as the other kinds' always
were. A build that moves one corner by 0.001 every hundredth tick was told (24 quads). Run
first in a tick: 0.41 ms against 0.73 for 575 particles, 0.20 against 0.28 for 247. Of the
PAL game's objects, the compiler's VMX does float arithmetic here and in `pose_mobys` alone
(`collision.c`'s and `ui2d.c`'s are conversions between whole numbers and floats, exact for
what they hold): nothing of the game's own arithmetic is rounded by it.

### An idle group taken by its key (2027-01-01)

Timers in the steps of the mobys' passes (`draw_layer`: a step's set-up, the groups'
replays, the groups drawn into their records) on the docks replay: 0.1 to 0.4 ms of the
render thread a frame where few mobys are seen, 1.4 to 2.4 ms where 40 to 55 groups are. The
seven steps' set-up is 0.1 ms of it and a group's replay 14 to 21 us; the rest, 0.5 to 1.0
ms, was five to nine groups a frame drawn into their records again. (A capture's figure for
the passes is about twice the plain timers'.) The backend's refusals of a replay, counted by
their cause, were all one: the vertex array bound was not the record's.

`make_groups` gives each list of a frame's instances a group the layer had, with its vertex
array and its buffer. It took the first idle group of the list's model. A model drawn in two
groups, some of its mobys fading at their draw distance, had the two change places with the
order of the lists: neither was as it was (its instances sent and its bounds made again), and
each was drawn with the other's vertex array, which ends the backend's records of both. A
list now takes the idle group last built of its key (the model, the blend and the flags), and
without one, another of its model that no list to come has the key of.

With the same timers: the refusals for the vertex array 3,300 to 5,600 in 600 frames before
and 0 to 10 after; the groups drawn into their records 5.5 to 9.4 a frame and under 0.1; the
mobys' passes in the docks' heavy windows 1.55 ms to 1.16, 2.44 to 1.56, 1.85 to 1.17, 1.78
to 1.18, 1.53 to 0.97 and 1.37 to 0.91. What the passes still cost is the replays: 45 to 63
groups a frame, a moby's instances loaded one at a time by the PPU where a tie's are written
by the SPU.

The render thread's job with both changes, by windows alike in how the two threads fall. The
docks replay: 9.0 ms to 8.3, 6.7 to 6.2, 8.0 to 7.3, 7.3 to 6.6, 8.5 to 7.5, 10.2 to 8.9, 9.2
to 8.0, 6.5 to 5.7 and 5.4 to 4.8; its heaviest window is as it was (13.8, 14.0), and the
game thread's read of the tick is 0.2 ms less (1.9 to 1.7, 2.3 to 2.0). Kerwan: 7.3 to 6.5,
5.8 to 5.3, 5.3 to 4.7, 5.7 to 5.2, 5.8 to 5.0, 5.2 to 4.8, 4.9 to 4.2, 7.9 to 6.5 and 7.8 to
6.2, its mean 6.28 to 5.49. Kerwan keeps its path (5 warnings from 7515, as before). The
docks replay leaves its recorded path by 1.4 units at tick 5760 in three runs of four at full
speed, the same four warnings each time, and in none of four with the check on, which is
0.4 ms a tick slower. The builds before did not leave it. Neither change writes anything the
game reads; what in the game follows the clock there is not found.

### A moby's joints written where the command buffer has come to (2027-01-01)

Timers inside a moby instance's load (`Instances::load`) on the docks replay, a heavy frame of
233 loads: the mesh program's nine constants 0.04 ms to work out and 0.04 to write, the moby
program's nine 0.08 and 0.05, and the joints 0.27 ms, 41 to 50% of a load's cost. A frame
there has 56 to 77 loads of joints, 1,300 to 1,640 joints in all: `load_joints` turned each
matrix about into an array on the stack, and librsx copied the array a word at a time.

`joints_in_place` writes the rows where the command buffer has come to: a row's four words
are the matrix's four columns at it, copied from the palette as they are, with the two words
librsx puts before a block of up to eight constants. Those first words are read out of
librsx once, for each size of block (`BlockWords`, as `InstanceWords` does for an instance's
blocks), with a check that librsx lays seventeen constants out as two blocks of eight and one
of one; where it does not, the joints go through librsx as before.

Checked in the same build on the docks replay: the words of every load written both ways into
memory of their own and compared, 390,000 loads, none differing; with one row's last two
words changed over on purpose, the check named 8,500 to 17,600 loads in 600 frames. Timed in
turn, 600 frames each way: 0.126 to 0.177 us a joint through librsx, 0.072 to 0.079 written
in place; the joints of a heavy frame 0.21 to 0.28 ms before and 0.11 to 0.16 after. Two
things found on the way. A first reading had the new writer the slower: the check's switch
was a static with a run-time value inside the row loop, which the compiler guards with an
`isync` at every pass (the PPU's pipeline emptied three times a joint). And claiming the
command buffer's lines ahead of the writer with `dcbz`, to spare their read from memory, made
it slower (0.08 to 0.10 us a joint): not done.

With the change alone in a build (and the log's writer, below): the render thread's job on
the docks replay, by windows alike in how the two threads fall, 7.8 ms to 7.4, 8.2 to 7.9,
7.6 to 7.5 and 9.6 to 9.5, the others as they were; Kerwan's as it was (5.57 and 5.56). Both
replays keep their paths as before (the docks' four warnings from 5760, Kerwan's from 7515).

### The log's lines written by a thread of their own (2027-01-01)

Where the docks fall below 60 ticks a second on the console's own clock, the mean tick often
has time to spare: 7 ms of waiting for its time in a window of 54.7 ticks a second. The
ticks lost there are single long ones, which a window's means do not show. A timer on every
tick that ran late (over its period and a millisecond), with the tick's parts: of the time
lost in two minutes of play, twice as much went to some 20 stalls of 60 to 300 ms on the
game's thread as to the stretches where the two threads are loaded all the time.

Timers on what the game's thread may wait for named them. Seven of 24 stalls over 45 ms were
a line of the log: a line went to the terminal and to the session's file, flushed, on the
thread that logged it, and the console's write now and then stands still, 37 to 575 ms
measured, on the game's thread and on the render thread alike. A person's game logs at the
same level as the benchmark's (`OPENRAC_LOG=verbose` in the arguments), so these were stalls
of play. The game's disc reads and the sound library's were none of them.

On the console the lines now go to a thread of their own (`Writer`, `common/log.cpp`), in
their order; the thread that logs queues the line and goes on. The file is closed and a fatal
error reported only after the lines queued are written; the last lines before a fault are in
the crash report whether they reached the file or not. At the program's exit the thread
writes what is queued and ends, and is joined: left there, the console's program did not end
(the title stayed after the last line of every run), and a line logged after that is written
by the thread that logs it. Other platforms write as before. In a run with the writer timed,
its writes stood still 15 times for 35 to 258 ms and no tick had any of it, and the stalls
over 45 ms in play went from 24 to 11.

Against the build before, both without the state dump named below. The docks on the
console's own clock, in play: 57.5 ticks a second to 58.8, those on time 54.5 to 56.8, ticks
of over a quarter of a second 11 to 8. The replays, whose ticks a second are the recording's:
such ticks 20 to 18 on the docks and 13 to 9 on Kerwan, the paths as before, and each run
ends with its last line in the file.

Two causes of the rest are the measurement's own and gone from it: the benchmark's arguments
had `OPENRAC_STATE_DUMP`, which is written every 600 frames as well as at the end (100 to 700
ms each time, in every benchmark before this one); and a game that waits several blanks for a
disc read of its own, as on the PS2. Two are open: a menu's opening reads the picture back
out of the RSX's memory a word at a time (`sceGsExecStoreImage`, `read_pixels_sampled`:
0.12 s), and once, some 17 s after the docks' start, the render thread takes a job 0.94 s
after it was queued. A first try at the former, the RSX copying the rows asked for into the
passes' ring (`rsxSetTransferData`, its memory to main memory) for the pixels to be read
there, froze the console whole at the first menu opened, four runs of four: not in.

### The render thread at the game thread's priority, one field helper at a time (2027-01-02)

The late render job left open above is a matter of thread priorities. The console's system
counts them from 0, the highest, to 3071; it gives each of the processor's two threads to the
ready thread of the highest priority and shares out no time between threads of one priority.
The program's first thread, the game's, has 1001. A thread the C++ library starts has 3071:
the render thread had it, and so has every helper (the mixer and the device's callback, which
ask SDL for a time-critical thread, have 0).

The helpers that count are the glyph pages' distance fields (`TexturePool::distance_field`):
three pages of 256 by 128 on the docks, one when the level starts and two some five seconds
on, 1.3 to 1.4 s of the processor each, two at a time. While one works, the game's thread and
the render thread take turns at the other processor thread, and a tick is the two one after
the other (53 to 59 ticks late of the 300 after the level's start, 23 of them with two
updates); while two work, the render thread waits for its turn behind both: the job queued at
frame 2005 to 2017 is taken 0.91 to 0.96 s later, in each of seven runs.

The render thread now takes the priority of the thread that made it
(`common/thread_priority.h`, `RenderWorker`): the producer waits for every job, so the worker
is as urgent as it is. With that alone the freeze went and another came: a field's thread,
now kept from the processor while the two others work, is stopped wherever it is, and one
stopped inside the heap waited for its turn behind the other field's thread, with the game's
thread waiting for the heap behind it. A timer on every heap call showed them (an allocation
of 2 MB that took 1.0 and 1.4 s, a release of 98 ms), and twelve runs of thirteen had a stall
of 0.1 to 0.26 s on the game's thread when the first page of the two was done, most with 26 to
130 ms of silence from the mixer. The fields are
therefore made one at a time (`kMostPendingFields`): a helper stopped inside the heap is then
next in line for the processor thread that the waiting thread leaves. Three runs of three
with both changes had neither the freeze nor the stall nor the silence; the last page's field
is there some two seconds later than it was (the glyphs are drawn from the page as it is until
then).

The same build with the priority left as the library gives it (a switch in the measuring
build) froze for 0.9 s in four runs of four. The render jobs of the docks' heavy stretches are
as long as they were at either priority (14 to 16 ms at the 90th percentile): the change
takes away the stall, not load.

Against the build before. The docks on the console's own clock: no tick of over a quarter of a
second after the level's start (one of 0.94 s before), 57.6 ticks a second on time in the
window after it (33.7), and over the run 58.3 pictures a second (57.8) with the render job at
7.7 ms (8.2). The replays, whose ticks a second are the recording's: the render job 7.76 ms to
7.42 on the docks and 5.56 to 5.33 on Kerwan, ticks of over a quarter of a second 18 to 14 and
9 to 10, the docks' path with no warning (4 before, from tick 5760) and Kerwan's as before (6
from 7515), and each run ends.

Open: a field is 1.3 s of the processor for a page of 256 by 128 (15 ms on a desktop), and on
the console's own clock the sound device stops asking for sound once to four times a run and
is opened again ("the device stopped asking for sound"), with either priority.

### The sound device no longer opened again for a request newer than the watch's clock (2027-01-02)

"The device stopped asking for sound and was opened again", up to eight times in a run of
three minutes, was the watch's own arithmetic and no silence. `AudioOutput::watch` reads the
clock and then the time of the device's last request; the device's thread has the highest
priority on the console and runs in between, so now and then the request is a millisecond
newer than the clock read, and the unsigned difference of the two was a silence without end.
With the gaps between the device's requests timed, none was over 200 ms in
three runs, and each of the four decisions to open the device again had that difference. A
reopening closes the port for 20 to 26 ms, a gap in the sound each time, and doubles the wait
before the next.

The watch now counts a request newer than its clock read as sound (`platform/audio.cpp`), on
every platform: the same order of events is possible wherever the device's thread runs between
the two reads, and only rarer where the watch's thread is not put aside for it.

Against the build before: no reopening in the warm-up, the docks' replay, Kerwan's and the
docks on the console's own clock (2, 6 and 3 in the last three before), the render job 7.42 ms
to 7.39 and 5.33 to 5.36, the paths as before, and each run ends.

### The game's read of its frame answered with numbers (2027-01-02)

A menu's opening stood still for 0.14 to 0.2 s, three times in two minutes of the docks: the
pause and vendor menus read the frame back as they open (`sceGsExecStoreImage`), and the answer
was the frame's pixels at the chip's size, read out of the RSX's memory a word at a time.
Timed in parts (`store_image`, 960 by 720 to 512 by 416): 114 to 116 ms the read, 14 ms the
strips' copies into the game's memory, 4 ms their hashes.

The game does one thing with those pixels: the menu keeps them and sends them back into the
frame with every list. The port tells such a transfer by its hash and draws the frame it kept
at full size instead (`FrameSnapshot`), so the bytes serve as a name and nothing is drawn from
them; counted over three menus, 36,000 transfers into the frame were every one drawn from the
snapshot. On the console the game is therefore answered with numbers that count on from one
answer to the next, no two answers alike, and the RSX's memory is not read
(`glReadPixelsSampledOPENRAC` and the layer's `read_pixels_sampled` are gone). The other
platforms, where the read costs little, answer with the pixels as before, and
`OPENRAC_DUMP_SNAPSHOT` is theirs alone.

Pictures of the docks' replay every 150 frames, against the build before: behind the menus
the same frame stands in both (the pause menu's picture differs in 0.15 % of its pixels, as
two runs of one build do); with the answers' hashes left out of the snapshot's list in a
measuring build, the menus stand on bands of blue, 26 to 50 % of the pixels different.

Against the build before, on the console's own clock: the two windows of five seconds in
which the docks' first menus open have 59.3 and 59.5 ticks a second (57.6 and 58.0). The
replays' render job and game part are as they were (7.39 and 7.44 ms, 5.36 and 5.41 on
Kerwan), the paths as before, and each run ends.

### A draw tells the RSX what differs from the draw before (2027-01-02)

The render job of the docks' heaviest windows, timed in parts on the console's own clock
(the job 8 to 10.6 ms, 12 to 17 in the thirty longest): the effects renderer takes 1.4 to
3.1 ms of it (2.4 to 8.5), nearly all in its quads' draws. A job has 60 to 220 of them (100 to
730) for 470 to 930 quads (670 to 1,780), a draw for every change of texture or blend. Inside
the layer such a draw took 5.5 us, no step of it much longer than the others: 1.0 the vertex
array's attributes, 1.0 GL's state, 1.05 the program's constants worked out and 0.7 their
thirteen rows sent, 0.46 the texture, and the rest the target, the draw's words and the marks.

The layer keeps what it last told the RSX and a draw tells it what differs
([renderer/rsx](../../port/renderer/rsx/README.md), "What the RSX was last told"): an
attribute's vertex array, a unit's texture and sampling, the rows of the direct, effect and
sky programs' constants, and the blend apart from the rest of GL's state. A draw of the
program that loaded constants last, with no uniform of it changed since, works no constants
out. Words that reach the RSX another way (a record's, an instance's in place, a pass's by
the SPU) forget what they may have changed.

Counted in the longest jobs: 640 of 670 binds of an attribute told nothing; of 210 textures
46 were the unit's already; 92 draws held their constants and 119 loaded them, 175 rows in
all where every load sent thirteen; the blend alone was told for 106 draws, the whole state
for 44 and nothing for 96. An effect draw inside the layer takes 4.7 us.

Pictures of the docks' replay, in a measuring build that can keep nothing (every draw tells
all, as before) or forget nothing: fifteen pictures with the change are the same in every
pixel as the fifteen with nothing kept; with nothing forgotten thirteen of fifteen differ
(up to 19 % of the pixels: dull explosions, a flame missing, a dim number on the HUD). The
pictures are taken at the replay's counts of updates since play began: the tick at which play
begins differs from run to run with the load's time, and two runs' pictures of one tick are
not of one moment.

Against the build before, the layer's time at a draw's state is 0.61 ms a frame in the
docks' replay (0.70), 0.67 on the console's own clock (0.72) and 0.56 on Kerwan (0.57). The
render job as a whole is within what two runs differ by (7.47 and 7.44 ms, 5.47 and 5.41 on
Kerwan; 7.84 both on the own clock), Kerwan's path as before, the docks' replay with the four
warnings from frame 5760 that some runs of earlier builds have, and each run ends. What is
left of a quad batch, about 12.7 us of which the layer's draw is 4.7, is the work around the
commands on both sides of the GL call: the next step is a list of batches handed to the
layer in one call.

### The effects' quads handed to the layer as a list of batches (2027-01-02)

A run of quads of one GS state is a draw, and a fight on the docks has 250 to 500 of them in
its longest jobs, about 10 us each: on GL's side a texture bound and its filter set, the blend
and five uniforms set, and in the layer a draw from the start (its target and vertex array
looked up, its vertices counted, every constant worked out).

On the console the effect renderer hands the quads' draws to the layer as a list
(`glDrawArrayBatchesOPENRAC`, `gl::DrawBatchOPENRAC`): each batch names its vertices, its
texture and sampling, its blend and the values of the five uniforms, so nothing is set a
draw at a time. The layer draws the first as any draw and tells the RSX of each one after it
the texture, blend and constants that differ
([renderer/rsx](../../port/renderer/rsx/README.md), "Batches of one vertex array"). A quad
with a list's TEST or a Z write, or one that samples an off-screen target, is drawn as
before, the list so far first, so the order of the draws is the quads'. The other platforms
have no such function and draw as before.

Three steps were the PPE waiting to read back what it had just written, found by timers a
step (405 batches of 1,217 quads in 2.4 ms, as first written): a batch's blend and uniforms
made up again to be compared with GL's, 1.1 us a batch; the constants worked out and loaded,
1.2 us a changed batch; and a quad's state made up to be compared with the last one's, 0.4 us
a quad. A batch is now compared with the batch before it where the two lie, the constants of
a set of the uniforms' values are kept for the call (a picture's batches go back and forth
between three sets), and a quad of the last one's state joins its batch by its own fields.

Pictures of the docks' replay at the replay's counts of updates, in a measuring build that
can draw the old way: fifteen with the list are the same byte for byte as fifteen without,
in both versions measured; with every batch given the first one's blend and uniforms nine of
fifteen differ (up to 40 % of the pixels).

On the console's own clock a batch takes 5 us (10 as a draw; 6.2 as first written): the
quads of the longest jobs 1.0 to 1.6 ms a job where they were 2.4 to 4.6. Against the build
before: the render job 7.10 ms in the docks' replay (7.47), 5.35 on Kerwan (5.47) and 7.45
on the own clock (7.84), where the docks run at 59.3 pictures a second (58.0); the paths as
before, and each run ends. Of a batch's 5 us, 1 is a changed batch's constants and fragment
program, 0.5 its texture, 0.9 its making in the effect renderer (the texture found, the
blend translated), and a quad's test of which part draws it 0.2 us a quad: a call of the
RSX's library is 0.15 to 0.2 us whatever it writes, and a batch makes about ten.

### The mobys grouped again with less read back (2027-01-02)

The mobys are grouped again whenever one comes or goes: in a fight on the docks in 60 to
100 % of the render jobs, 0.8 to 1.6 ms each for 120 to 260 instances (timers a step, on the
console's own clock). Three steps of it were shortened, each to the same result:

- an instance's bounds (`LevelScene::instance_bounds`, 2.5 us): the matrix was copied and the
  bounds kept where they are returned, so the PPE read back, a corner after a corner, what
  it had just written. Every number is now a local of its own and the bounds are written
  once, with the same sums in the same order;
- the idle group a list takes: each list looked through the idle groups (55 to 110 of them
  in a fight) working each one's key out of five fields. The keys are worked out once a
  call and kept in step with the groups;
- the lists: an instance's attributes are written where they are kept, not made and copied
  in, and the key of the instance before is not looked up again.

The lists are still copied into their groups: swapped in, every list would grow to the
longest one.

A measuring build made the bounds both ways and compared them bit for bit: 387,303 bounds
of one replay of the docks (the level's scenery as it is set, and every regroup), none
different; with one in sixteen a bit out, 6,094 of 97,497 are counted. Its pictures at the
replay's counts of updates are the same byte for byte as the build before's as far as the
two runs are the same game (eleven, to 3,300 updates): the replay has a third course, the
bolts on the HUD 5,755 at 4,500 updates where the two known ones have 5,833 and 5,781.

The regroup takes 0.52 ms a job on the docks' own clock where it took 0.61, and 0.78 in the
30 longest jobs of a window where it took 0.99 (the bounds 0.22 for 0.30, the idle groups
0.04 for 0.11). Against the build before: the render job 6.52 ms in the docks' replay
(7.10, with the game's ticks shorter too: another course), 5.23 on Kerwan (5.35) and 7.15
on the own clock (7.45); the paths as before, and each run ends. The effect renderer's test
of which quads are opaque asks the cheap questions first as well (0.23 to 0.19 us a quad).

The own clock's 59.3 pictures a second of the section above was one run's: three windows
where the game updates 33 to 40 times a second (after the replay leaves its path) ran at
59 to 60 in that run and run at 53 to 54 in every other one, before and after it, this
build's too (58.5 over the run), with 8 ms of a tick spent waiting for a render thread whose
job is 5 ms. Outside those windows this build has 59.5 pictures a second and that one 59.1.
Those windows are the next section's.

### A short fragment program for the effects' quads (2027-01-02)

The three slow windows of the docks' own clock are the RSX's, not the PPE's. Measured with
a label the RSX writes at each target and each renderer's first draw, read every 100 us by
a thread of its own (`rsxSetWriteBackendLabel`; the RSX's time stamps froze the game at
its first frame), and with handlers at the vertical blank and the flip:

- in ordinary play the RSX ends a frame 1 to 2 ms after the PPE hands it over, and every
  flip is shown at the next blank (16.684 ms apart: 59.94 a second against the tick
  clock's 60.00);
- in the slow windows a crate or a fireball bursts close to the camera, and the effect
  renderer's quads take the RSX 6 to 14 ms a frame on top of the scene's 10, 32.6 at the
  most. The flip misses its blank, the next tick is late, and the game's own frame skip
  then updates twice a tick for 30 to 90 frames;
- the quads' pixels, counted on the PPE from their corners: 5 to 6.5 million a frame in
  such a burst (eight or nine times the picture of 960 by 720), 10 to 17 million in a run
  that the late frames had put on another course, at 1.26 to 1.45 ms a million whatever
  the count. 94 % of them are of one kind, MODULATE with the texture's alpha under a
  source-over blend, and the rest the same under the additive blend;
- the tick clock held to the blank's grid (at three offsets) left the windows as they were.

Those draws now have `modulate.fp`, seven instructions where `direct.fp` has nineteen for
them (ten for twenty-three under the additive blend): `renderer/rsx/README.md`, "Fragment
programs by their parts". With it the RSX takes 0.75 ms a million of the quads' pixels,
and the flight in, whose stars and exhaust are such quads over the whole picture, 3.7 ms
of the RSX a frame where it took 14.7.

A measuring build had both programs and a switch. Pictures at the replay's counts of
updates, 29 of them to 2,900 updates, each run's at the same counts: two runs with the
short program are the same byte for byte; with `direct.fp` 28 are the same and one has two
pixels one level apart; with the short program at half its colour 28 of the 29 differ, in
up to a quarter of their pixels.

Against the build before, each run ending and the paths as before: the docks on their own
clock 59.2 pictures a second (58.5), the three windows 57.8, 57.8 and 55.9 (54.2, 53.1 and
54.0); Kerwan 59.3 (59.1); the docks' replay as it was. The late frames fed themselves:
with `direct.fp` the replay on its own clock goes on to the course with 10 million pixels
of quads a frame, and with the short program it stays where they are 2.5 million.

What is left in those windows: where the last of them runs, the scene itself takes the RSX
12.5 to 13.4 ms a frame (the ties 5.5 to 6.1, the mobys 2.9 to 4.9) and ends 6 to 8 ms
after the PPE hands it over, so 3 ms of quads are a blank missed. And a burst of 10 million
pixels is still 7.5 ms: fewer pixels is what is left for it, which is the next section.

### The effects' quads at a smaller size (2027-01-03)

A run of the effects' batches that covers the picture three times over or more is drawn into
a target of half the picture's width and height, a quarter of its pixels, and laid over the
picture once (`renderer/rsx/README.md`, "The effects' quads at a smaller size"). The other
batches and the frames without such a run are drawn as they were.

The smaller target has no depth buffer of its size, so the fragment program tests depth: it
samples the scene's depth buffer through a texture unit that compares. A measuring build
did that at the picture's own size first, each comparison against the depth test in 14
pictures at the same counts of updates. LEQUAL is the depth test's: 5 pictures the same byte
for byte and the rest within 312 pixels, which were the sky's far stars (beyond the far
plane, where the depth clamp holds them and the vertex program now does) and 1 to 4 pixels
at edges. GEQUAL and GREATER are its opposite (2 to 14 % of the pixels differ), and ALWAYS
and NEVER are what they are called.

A second measuring build had the smaller target and switches. 29 pictures a run to 2,900
updates, each run's at the same counts:

- every run of batches that may be drawn smaller drawn so, against none: what stands in
  front of a burst has an edge soft within one pixel, and smoke in many layers differs by 1
  to 4 levels (in the picture that differs most, 16 % of its pixels, all but 2,400 of them
  by that much). Side by side the pictures look the same;
- the depth buffer sampled nearest instead of linearly: steps of two pixels along those
  edges, so it is sampled linearly;
- the smaller target not laid over: up to 26 % of the pixels differ;
- with the limit of three pictures' pixels, 189 to 371 of 600 of the effects' calls in the
  fights have a run drawn smaller, of 6 to 7.7 million pixels.

The same build on its own clock, the docks, two runs each way: without the smaller target
59.1 and 59.3 pictures a second, the three windows of the bursts 57.5, 58.2, 56.1 and 57.5,
58.2, 55.9; with it 59.5 and 59.6, the windows 59.7, 59.1, 59.0 and 59.6, 59.2, 58.8. Every
run that may be drawn smaller drawn so is no faster (59.5; 59.7, 58.9, 58.6), so the limit
stays at three.

Laying the smaller target over writes colour and leaves the picture's alpha as it was, where
each batch would have written its own. The effects' blends are the game's own GS blends, and
one of them can read that alpha, so the layer keeps what comes before such a blend at the
picture's size (the README's section). On the docks no draw after the effects reads it: 0
frames in every window. With the rule forced in a third build, a read in every frame: no run
is drawn smaller and the windows are 58.3, 57.7 and 55.9 again; and with added batches
counted as such blends, 28 of the 29 pictures are the same byte for byte as without the
smaller target. That build's pictures with nothing forced are the second build's, 29 of 29.

The effect renderer works out the pixels of each quad for this, from its first three
corners. By the length of the quad's normal that was a square root a quad; it is the normal
along the camera's direction, which is the quad as the camera sees it. Over the docks'
replay the render job read 6.24 to 6.39 ms in seven runs of one build with either of them or
neither (the first 14 windows in play, before the replay's courses part; two runs of one
setting differ by 0.14), against 6.23 for the build before: what the PPE does more for the
smaller target is within what two runs differ by.

Against the build before, each run ending and the paths as before: the docks on their own
clock 59.5 pictures a second (59.2), the three windows 59.7, 59.1 and 59.0 (57.8, 57.8 and
55.9); Kerwan 59.3 (59.3), its render job 5.22 ms (5.20); the docks' replay's render
job 6.26 ms over those 14 windows (6.23).

What is left: the window where the scene itself takes the RSX 13 ms still falls to 56 or 57
pictures a second in some runs (the ties' pixels are next), and all of this is two
recordings, the docks and Kerwan's course. Other levels, the weapons the recordings do not
fire and the layer's checks under RPCS3 have not been run with it.

### Every level standing at its start, and Gaspar's lava (2027-01-03)

Each of the nineteen levels was started on the console and left standing where it starts for
4,200 frames. None froze and none ran out of memory. Fifteen hold 59.9 to 60 pictures a
second once loaded; the opening scenes of Veldin and Batalia fall below that while they
play (Batalia's last windows 49 and 55), and the least memory free is 26 to 30 MB on five
levels. Four levels (2, 4, 8, 16) say once as they start that a pass of the SPU's had no
room for the colours of 1,157 to 1,936 lit instances, more than the 1,024 the layer lets
pass in silence; for how long and how visibly is not measured. Gaspar stood apart: 45.2
pictures a second, 16.9 ms a job of the render thread, 14.2 ms a tick of the game's.

Its lava is 163 strips a frame, 12,612 vertices once they are triangles, and it took 6.5 ms
of the job. Three things, each found by a timer in a measuring build:

- Every strip takes the image at its texture's blocks, and the 163 take the same one. The
  walk copied the image for each take (16 KB, on the game's thread), and the effect renderer
  put each copy in the texture pool before its strip: a compare of its bytes with the pool's,
  the draw cut and the state set again, 163 times. Now the strips of a list that take the
  same images name the same uploads (`TakenImages`, `game/common/frontend/frame.cpp`; the
  PPU's walk and the reader of the list SPU's log alike), and the renderer leaves alone the
  images it has put in the pool in that call and nothing has covered since
  (`renderer/effects/effects_draw.cpp`). The pool's order of uploads only tells apart two
  over the same blocks, so nothing else changes. `OPENRAC_VK_EFFECT_UPLOAD_REUSE_OFF` puts
  every strip's images in the pool as before. The strip loop went from 4.8 ms to 2.2 to
  2.8 ms.
- The strips' triangles are written in place, as the quads' already were, instead of pushed
  on the vector a vertex at a time: 1.27 ms to 0.66 ms. What is left is memory more than
  arithmetic: 300 KB written, then copied to the RSX's buffer (0.7 ms more).
- The lava's strips alternate between two blends, 147 changes of state a frame that differ
  in nothing else. Such a change now sets the blend alone, without the texture asked of the
  pool and the material, fog and depth mask set again: 0.1 to 0.4 ms, by runs that differ
  as much between themselves.

Gaspar with the three, in three runs: 54.5, 55.5 and 55.2 pictures a second (45.2), 13.5 to
14.0 ms a job (16.9), 12.4 to 12.9 ms a tick of the game's (14.2). Pokitaru, whose sea is
strips too, with the first alone: 6.7 ms a job (7.3) and 6.1 ms a tick (6.8). The recordings
are not slower: the docks' job 6.19 ms over the 14 comparable windows (6.26), Kerwan's
5.03 ms (5.22), the docks on their own clock 59.5 pictures a second as before.

How it was checked. A level started standing is not the same run twice (the hero's idle
animation, passing ships and the sky's phase differ at equal counts of updates), so pictures
prove nothing there. A measuring build checked instead, each time one of the three was
taken, what it relies on: the triangles written in place against the pushed ones, the
images left alone against the pool's bytes, the blend set alone against the texture the
pool gives and the sampler state applied. On Gaspar: 9.76 million vertices, 111,205 images
and 99,953 blends, none bad; on the docks' recording 4.24 million vertices and 7,038
images, none bad. The PPU's walk and the SPU's gave the same lists (2,400 compared on
Gaspar and on Pokitaru, none differing). On the docks' recording, 14 pictures at the same
counts of updates with all three off and on: byte for byte the same, in a second run of
each. The first run after a package is installed differs from every later one in 4 of the
14 (a help text's fade, a few pixels of a glint), its own repeat included.

What is left on Gaspar: the two times a frame the pool is asked for a texture after an
upload take 0.3 ms each (a conversion, by its cost; not looked into), the lava's 149 draws
and blends 0.9 ms, and the 300 KB of triangles are still written and copied; the mobys take
3.2 ms a frame but 8.5 ms in the slowest twentieth; and the game's thread is the longer of
the two now, 12.4 to 12.9 ms a tick and 3 ms more posing and handing over.

One of the three Gaspar runs did not end: it drew its 4,200 frames and hung as the program
closed, after the renderer gave back the lit instances' colours and before the exit
handlers ran. The other two and the four recordings' runs of the same build ended. None of
this change runs there; the cause is not known.

## 7. Next steps

The renderer backend, now that the game runs headless on the console.
What it has to carry, measured in the tree: the renderer speaks OpenGL
through 106 functions (`renderer/gl/gl.h`), which the Vulkan build already
answers with a layer of its own (`renderer/vulkan`, GL carried out with
Vulkan); the classic picture is 23 GLSL 4.10 shaders, about 1,060
lines (`renderer/shaders`, `scene/shaders`); the enhanced renderer's 39
more, with compute, are beyond a GeForce 7 and stay off the console.
The proposal, in the order that gives a picture soonest:

1. **The window on the console**: done (section 6), with SDL built
   for the console instead of taken out, and the pad: SDL has no
   joystick driver there, so PSL1GHT's `io/pad` is read into SDL's
   virtual gamepads (`platform/lv2_events.h`), and the bindings, the
   players' ports and rumble are every platform's. Under RPCS3
   (2026-11-26) a pad on port 1 is found, and Start, the directions
   and the left stick move the main menu; with no pad on the port
   nothing is found and nothing moves. Not seen yet: the pad on a
   console, rumble, the triggers' pressures, and the XMB's request to
   quit, which the same file turns into SDL's quit event. Sound goes
   to the console's audio port by a driver added to SDL (section 6,
   2026-11-27). Before anything else of the game can be tried at the
   pad: main memory by way of New Game, and the speed of a frame on
   the console (the same section).
2. **GL carried out with the RSX**, a layer beside the Vulkan one for
   the functions the classic renderer calls: what the 2D path, the sky
   and the stored level and the mobys call is done (section 6), and mip
   chains (2026-11-26, under RPCS3;
   [renderer/rsx](../../port/renderer/rsx/README.md), "Mip chains"). Left: the
   ties' lights, stencil, depth copies, uniform blocks, as
   the world's renderers come to need them.
   A draw an instance is timed and cut in section 6 (2026-12-01).
3. **The shaders written again** as RSX programs, kept beside their
   GLSL and found by a line in it instead of compiled at run time: the
   direct renderer's pair is done, less its distance-field text. Its
   picture has not been compared with another platform's yet. The sky
   and the level as stored are done too (terrain, ties, shrubs), the
   instancing on the CPU, and the mobys in all their passes, skinned and
   lit. Next the ties' lights, then shadows.
4. Every level within the console's main memory (section 6: Veldin
   has 68 MB left on a console, the least of the nineteen levels 20 MB), an allocation's
   failure ending with an error, textures within 256 MB of video memory (section 2), and the
   extracted levels through the readers on big-endian
   (`--check-levels`).
