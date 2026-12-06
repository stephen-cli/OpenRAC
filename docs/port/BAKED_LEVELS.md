# Baked level files

A level folder of the port (`level_NN`, made by `editor/extract.py port`) holds glTF models, PNG
textures and JSON placements. Reading those takes a console many seconds
([PS3.md](PS3.md), "A level's load"), so where memory is a fixed share (the PS3) the game keeps
what it made of them in two files beside them, and reads those back on later loads:

| File | Holds | Code |
|---|---|---|
| `textures.baked` | every texture of the level, decoded | [texture_bake.h](../../port/scene/texture_bake.h) |
| `level.baked` | everything else `load_level` makes: geometry, models, materials, instances, lights, visibility | [level_bake.h](../../port/scene/level_bake.h) |

The game writes them on a level's first load. They are specified here so that another program can
write them too: a build tool that prepares a level's data ahead of play, on a PC or on the console,
gives the game these two files and the game never reads the glTF, PNG and JSON.

## 1. Conventions

- Every number is **big-endian**. `u8`, `u16`, `u32`, `u64` are unsigned, `i16`, `i32` two's
  complement, `f32` an IEEE 754 single.
- A **text** is a `u32` count of bytes and the bytes (UTF-8, no terminator), at most 4,096.
- A **list** is a `u32` count and that many items, one after another with nothing between.
- A **flag** is a `u8`, 0 or 1; **flags** are bits of one number, bit 0 the lowest.
- A **path** is a text: a texture file's path from the level's folder, with forward slashes
  (`textures/0123.png`). The files do not hold the folder's own path and are valid wherever the
  folder is.
- Both files end with the four bytes `DONE`. A file without them was cut short while it was
  written and is taken for no file.

The reader and writer of these conventions are [bake_wire.h](../../port/scene/bake_wire.h).

## 2. `textures.baked` (version 2)

```
u32   magic "ORTX"
u32   version = 2
...   each texture's data, one after another (section 2.1)
...   the index: one entry a texture (section 2.2), in the data's order
u64   where the index starts, in bytes from the file's start
u32   the number of entries
u32   "DONE"
```

### 2.1 A texture's data

Texels are RGBA, four bytes a texel in that order, rows from the top.

- **A palette** (the entry's `colours` is 1 to 256): `colours` × 4 bytes of RGBA colours, then a
  `u8` a texel, the number of its colour. For a texture of 256 colours or fewer, as most of the
  game's are.
- **RGBA** (`colours` is 0): width × height × 4 bytes.

### 2.2 An index entry

| Field | Type | |
|---|---|---|
| key | path | the texture's file |
| source_bytes | u64 | that file's size: an entry is its file's while the size is the same |
| width, height | i32, i32 | above 0 |
| translucent | flag | some texel's alpha is below 250 |
| colours | u16 | 0, or the palette's size |
| identity | text | the texture's material identity (`materials::texture_identity` of its size and texels: a SHA-256, in hex) |
| offset | u64 | where its data starts, in bytes from the file's start |
| bytes | u32 | its data's size |

A load that asks for a texture the index lacks reads that texture's PNG, and the file is removed
when the level is let go, for the next load to make again.

## 3. `level.baked` (version 2)

```
u32   magic "ORLV"
u32   version = 2
text  signature (section 3.1)
...   the level (section 3.2)
u32   "DONE"
```

### 3.1 The signature

What the file was made from, as text: the manifest's `version`, then the sizes in bytes of
`manifest.json`, the placements file, `textures.baked` and `pvs.bin` (0 when the level has none),
joined with `|`:

```
<version>|58617|9592107|5562317|1438720
```

The game works the same text out from the folder and reads the file only when the two agree. A
program that writes both files with nothing else in the folder gives the game a `manifest.json`
of the version and sizes it signed for.

### 3.2 The level

In this order. The records are in section 3.3.

| Field | Type | |
|---|---|---|
| game | text | the manifest's `game` (`rac1`) |
| level | i32 | the level's number |
| visibility grid | list of u8 | `pvs.bin`'s bytes; empty without one |
| bake surfaces | list of instance | |
| vertices | list of vertex | |
| indices | list of u32 | |
| models | list of model | |
| materials | list of material | |
| images | list of image | |
| unread textures | list of path | textures a material names whose file could not be read |
| layer count | u32 | 6 |
| instances | 6 × list of instance | sky, terrain, ties, shrubs, mobys, animated |
| moby classes | list of { i32 class, u32 model, flag stand-in } | by class number, rising |
| draw distances | 6 × list of f32 | a layer's, parallel to its instances, or empty |
| shrub billboards | list of i32 | |
| light colours | list of u32 | the ties' and shrubs' lit colours |
| shrub relight classes | list of 24 × 4 i16 | |
| shrub relight | list of { i32 class, 3 × i32 colour, i32 select } | |
| light sets | list of f32 | |
| background | 3 × f32 | |
| sky panorama | i32 width, i32 height, list of u8 | RGBA texels; empty in the game |
| bounds | 3 × f32 min, 3 × f32 max | |
| missing images | i32 | |
| variant image | i32 | |
| variant images | list of i32 | |

A level whose read has what the file does not hold (a mod's files or placements, a texture pack's
pictures, Going Commando's tie relighting data) is not baked and is read from its files.

### 3.3 Records

**Vertex**, 72 bytes: `3 × f32` position, `3 × f32` normal, `2 × f32` uv, `4 × f32` colour,
`4 × u8` joints, `4 × f32` weights, `f32` light slot.

**Primitive**, 40 bytes: `u32` first index, `u32` index count, `i32` material, `i32` shell,
`i32` terrain fragment, `i32` terrain chunk, `u16` occlusion, `u8` flags (bit 0 has glow
vertices, bit 1 enhanced only), `u8` 0, `u32` glow first, `u32` glow count, `i32` appearance
material.

**Instance**, 156 bytes: `u32` model, `16 × f32` matrix (column-major), `4 × f32` tint, `i32`
palette, `i32` lights, `4 × f32` moby light, `4 × f32` moby ambient, `i32` blend, `u32` flags
(bit 0 hero shadow caster, 1 bake static, 2 stand-in, 3 hero shadow anchor, 4 floats on water,
5 lighting only, 6 gameplay essential), `4 × f32` world sphere, `u16` occlusion, `u16` 0, `u64`
temporal id.

**Model**: text name; list of primitive; `3 × f32` min, `3 × f32` max; list of joint (text name,
`16 × f32` bind matrix, `i32` parent); `i32` joints.

**Material**: `i32` image; `u8` flags (bit 0 metal, 1 cutout, 2 blend, 3 clamp s, 4 clamp t,
5 authored emission, 6 bake uses the cutout, 7 emission from the vertex colour); flag average
emission for the bake; `4 × f32` colour; `3 × f32` emission; flag and `f32` bake intensity; flag
and `3 × f32` bake mesh colour; flag and `i32` source slot; `i32` emission image; `f32` emission
contrast; `f32` diffuse scale; text name. A flag before a value says whether the value is set.

**Image**: `i32` width, `i32` height; path; text identity (as the texture's index entry); `i32`
its entry in `textures.baked` (-1 none); `u8` flags (bit 0 its texels are read at the upload,
bit 1 translucent).

The fields mean what the members of `LevelData` and its records mean
([level.h](../../port/scene/level.h)), which says each one's use.

## 4. Versions

A change to a file's layout raises its version, and the game reads only its own: a file of another
is made again from the level's files. Version 1 of both was the console's memory as it lay and was
never written by anything but the game.
