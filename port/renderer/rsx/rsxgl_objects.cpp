// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// GL's objects as the layer keeps them (rsxgl_internal.h): textures and renderbuffers in the RSX's
// memory, buffers, vertex arrays, samplers, framebuffers, shaders and programs with their uniforms.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <map>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "common/log.h"
#include "renderer/rsx/rsxgl_internal.h"

namespace openrac::rsxgl {

using namespace openrac::gl;

namespace {

// ---- The RSX's memory ----
//
// The RSX's own memory (gcmGetConfiguration's local memory), handed out here and not by librsx:
// its allocator keeps its lists inside that memory, which the program reads slowly, and asked
// for a block when none is left it does not come back (a console stood still in a level's load
// with the memory full). The lists here are the program's own: free stretches by their offset,
// the blocks out by theirs. A block is the first stretch from the bottom that holds it.
struct LocalMemory {
    unsigned char* base = nullptr;
    std::map<u32, u32> free;           // offset -> bytes, no two touching
    std::unordered_map<u32, u32> out;  // offset -> bytes
    u32 free_bytes = 0;
};

LocalMemory g_local;

LocalMemory& local_memory() {
    if (g_local.base == nullptr) {
        gcmConfiguration config;
        gcmGetConfiguration(&config);
        g_local.base = static_cast<unsigned char*>(config.localAddress);
        g_local.free_bytes = static_cast<u32>(config.localSize) & ~63u;
        g_local.free[0] = g_local.free_bytes;
    }
    return g_local;
}

// A block of this size or more is long-lived and large (a level's vertices, a surface): those
// are placed from the top of the memory down and the rest from the bottom up, so that the small
// blocks that come and go do not leave the large ones without a stretch that holds them.
constexpr u32 kFromTheTop = 1u << 20;

// The stretch `from` to `end` with the block `at` taken out of it.
void* take_from(LocalMemory& local, std::map<u32, u32>::iterator stretch, u32 at, u32 bytes) {
    const u32 from = stretch->first;
    const u32 end = from + stretch->second;
    local.free.erase(stretch);
    if (at != from) {
        local.free[from] = at - from;
    }
    if (at + bytes != end) {
        local.free[at + bytes] = end - (at + bytes);
    }
    local.out[at] = bytes;
    local.free_bytes -= bytes;
    return local.base + at;
}

// `bytes` of it at a multiple of `alignment` (a power of two, 64 at the least); null when no
// stretch holds them.
void* take_local(u32 alignment, u32 bytes) {
    LocalMemory& local = local_memory();
    bytes = (bytes + 63) & ~63u;
    if (bytes >= kFromTheTop) {
        for (auto stretch = local.free.end(); stretch != local.free.begin();) {
            --stretch;
            const u32 from = stretch->first;
            const u32 end = from + stretch->second;
            if (end - from < bytes) {
                continue;
            }
            const u32 at = (end - bytes) & ~(alignment - 1);
            if (at >= from) {
                return take_from(local, stretch, at, bytes);
            }
        }
        return nullptr;
    }
    for (auto stretch = local.free.begin(); stretch != local.free.end(); ++stretch) {
        const u32 from = stretch->first;
        const u32 end = from + stretch->second;
        const u32 at = (from + alignment - 1) & ~(alignment - 1);
        if (at >= from && at <= end && end - at >= bytes) {
            return take_from(local, stretch, at, bytes);
        }
    }
    return nullptr;
}

void give_local(void* address) {
    LocalMemory& local = local_memory();
    u32 at = static_cast<u32>(static_cast<unsigned char*>(address) - local.base);
    const auto block = local.out.find(at);
    if (block == local.out.end()) {
        return;
    }
    u32 bytes = block->second;
    local.out.erase(block);
    local.free_bytes += bytes;
    // Joined to the free stretches it touches.
    const auto after = local.free.find(at + bytes);
    if (after != local.free.end()) {
        bytes += after->second;
        local.free.erase(after);
    }
    const auto next = local.free.lower_bound(at);
    if (next != local.free.begin()) {
        const auto before = std::prev(next);
        if (before->first + before->second == at) {
            at = before->first;
            bytes += before->second;
            local.free.erase(before);
        }
    }
    local.free[at] = bytes;
}

// The RSX's allocator takes a tenth of a millisecond a call on a console, and a frame asks nine
// times (its buffers' new stores, the copies' vertices). Blocks given back are kept by size and
// handed out again: sizes are rounded up to a few a power of two, so that a buffer a little
// longer or shorter than last frame's finds one.
constexpr u32 kLargestKept = 2u << 20;  // a block over this goes back to the allocator
constexpr u32 kMostKept = 16u << 20;    // of all the blocks kept
constexpr u32 kKeptFrames = 600;        // a block not asked for in this many frames goes back

struct KeptBlock {
    void* address = nullptr;
    u32 size = 0;
    u32 frame = 0;  // State::frame when it was given back
};

std::vector<KeptBlock> g_kept;
u32 g_kept_bytes = 0;
std::unordered_map<void*, u32> g_block_sizes;  // of every block allocate has out
std::uint64_t g_out_bytes = 0;                 // their sum

u32 block_size(u32 bytes) {
    if (bytes <= 4096) {
        return std::max<u32>((bytes + 63) & ~63u, 64);
    }
    const u32 step = std::bit_floor(bytes) / 4;
    return (bytes + step - 1) & ~(step - 1);
}

void drop_kept(u32 older_than) {
    std::erase_if(g_kept, [&](const KeptBlock& block) {
        if (block.frame >= older_than) {
            return false;
        }
        g_kept_bytes -= block.size;
        give_local(block.address);
        return true;
    });
}

}  // namespace

namespace {

constexpr u32 kLevelBlock = 8u << 20;

// What GL gave up since the last frame the RSX drew is still held (retire): a level loaded
// straight after a level has the last one's buffers and textures there, and the two do not fit
// (Veldin's end, the one place the game has no flight between). The RSX is let finish what is
// queued, and all of it goes back.
void release_retired() {
    wait_idle();
    for (const State::Retired& given_up : g.retired) {
        u32 offset = 0;
        rsxAddressToOffset(given_up.memory, &offset);
        unbind_surface(offset);
        give_back(given_up.memory);
    }
    g.retired.clear();
    drop_kept(~0u);
}

}  // namespace

Memory allocate(u32 bytes) {
    Memory memory;
    const u32 size = block_size(bytes);
    const auto kept = std::find_if(g_kept.rbegin(), g_kept.rend(), [&](const KeptBlock& block) {
        return block.size == size;
    });
    if (kept != g_kept.rend()) {
        memory.address = kept->address;
        g_kept_bytes -= size;
        g_kept.erase(std::next(kept).base());
    } else {
        // A level's own buffers: what the last level gave up goes back first, so that they are
        // placed in its room and not around it.
        if (size >= kLevelBlock && !g.retired.empty()) {
            release_retired();
        }
        memory.address = take_local(64, size);
        if (memory.address == nullptr && !g_kept.empty()) {
            drop_kept(~0u);
            memory.address = take_local(64, size);
        }
        if (memory.address == nullptr && !g.retired.empty()) {
            release_retired();
            memory.address = take_local(64, size);
        }
    }
    if (memory.address == nullptr) {
        log::error(
            "rsxgl: no RSX memory for {} bytes ({} MB in {} blocks held, {} MB free in {} "
            "stretches)",
            bytes,
            g_out_bytes >> 20,
            g_block_sizes.size(),
            g_local.free_bytes >> 20,
            g_local.free.size()
        );
        return memory;
    }
    g_out_bytes += size;
    g_block_sizes[memory.address] = size;
    rsxAddressToOffset(memory.address, &memory.offset);
    return memory;
}

void give_back(void* address) {
    drop_kept(g.frame > kKeptFrames ? g.frame - kKeptFrames : 0);
    const auto found = g_block_sizes.find(address);
    if (found == g_block_sizes.end()) {
        give_local(address);  // a surface's region
        return;
    }
    const u32 size = found->second;
    g_block_sizes.erase(found);
    g_out_bytes -= size;
    if (size > kLargestKept || g_kept_bytes + size > kMostKept) {
        give_local(address);
        return;
    }
    g_kept.push_back({address, size, g.frame});
    g_kept_bytes += size;
}

namespace {

constexpr u32 kRegionAlignment = 0x10000;  // a tiled region's offset and size: 64 KB whole
constexpr u32 kRegions = 15;

// The rows a tiled region is laid out in at a time: a surface's memory holds its last band whole.
constexpr u32 kBandRows = 64;

u32 region_size(u32 pitch, u32 rows) {
    const u32 banded = (rows + kBandRows - 1) & ~(kBandRows - 1);
    return (pitch * banded + kRegionAlignment - 1) & ~(kRegionAlignment - 1);
}

struct Region {
    u32 offset = 0;
    u32 pitch = 0;
    u32 size = 0;
    u32 used = 0;  // State::frame when a surface was last set to it
    bool bound = false;
};

Region g_regions[kRegions];

// A depth buffer's stretch of the cull memory, `pixels` from `start`; no pixels, no binding.
struct Culled {
    u32 offset = 0;
    u32 start = 0;
    u32 pixels = 0;
    u32 used = 0;       // State::frame when its depth was last cleared
    bool live = false;  // the cull memory follows the depth buffer
};

Culled g_culled[8];

}  // namespace

u32 surface_pitch(u32 width) {
    constexpr u32 kShortest = 0x200;  // the RSX's shortest tiled pitch
    return width * 4 >= kShortest ? gcmGetTiledPitchSize(width * 4) : 0;
}

Memory allocate_surface(u32 pitch, u32 rows) {
    Memory memory;
    memory.address = take_local(kRegionAlignment, region_size(pitch, rows));
    if (memory.address == nullptr) {
        log::error("rsxgl: no RSX memory for a surface of {} rows of {} bytes", rows, pitch);
        return memory;
    }
    rsxAddressToOffset(memory.address, &memory.offset);
    return memory;
}

void bind_surface(u32 offset, u32 pitch, u32 rows) {
    const u32 size = region_size(pitch, rows);
    Region* free_one = nullptr;
    Region* oldest = &g_regions[0];
    for (Region& region : g_regions) {
        if (region.bound && region.offset == offset && region.pitch == pitch
            && region.size == size) {
            region.used = g.frame;
            return;
        }
        if (!region.bound && free_one == nullptr) {
            free_one = &region;
        }
        if (region.used < oldest->used) {
            oldest = &region;
        }
    }
    Region* into = free_one != nullptr ? free_one : oldest;
    const auto index = static_cast<u8>(into - g_regions);
    if (into->bound) {
        // Draws into the surface that gives way may be queued still.
        wait_idle();
        gcmUnbindTile(index);
    }
    const bool bound =
        gcmSetTileInfo(index, GCM_LOCATION_RSX, offset, size, pitch, GCM_COMPMODE_DISABLED, 0, 0)
            == 0
        && gcmBindTile(index) == 0;
    if (!bound) {
        static bool told = false;
        if (!told) {
            told = true;
            log::warn(
                "rsxgl: the RSX took no tiled region at {:#x} ({} bytes, pitch {}): the surface "
                "is drawn into as plain memory, slowly",
                offset,
                size,
                pitch
            );
        }
    }
    *into = Region{offset, pitch, size, g.frame, bound};
}

void unbind_surface(u32 offset) {
    for (Region& region : g_regions) {
        if (region.bound && region.offset == offset) {
            gcmUnbindTile(static_cast<u8>(&region - g_regions));
            region = Region{};
        }
    }
    for (Culled& culled : g_culled) {
        if (culled.pixels != 0 && culled.offset == offset) {
            gcmUnbindZcull(static_cast<u8>(&culled - g_culled));
            culled = Culled{};
        }
    }
}

bool cull_live(u32 offset) {
    return std::ranges::any_of(g_culled, [offset](const Culled& culled) {
        return culled.pixels != 0 && culled.offset == offset && culled.live;
    });
}

void spoil_cull(u32 offset) {
    for (Culled& culled : g_culled) {
        if (culled.pixels != 0 && culled.offset == offset) {
            culled.live = false;
        }
    }
}

namespace {

constexpr u32 kCullStart = 0x1000;  // a binding's start in the cull memory: 4096 pixels whole

// The first stretch of `pixels` of the cull memory that no binding holds.
u32 cull_room(u32 pixels) {
    u32 start = 0;
    for (bool moved = true; moved;) {
        moved = false;
        for (const Culled& culled : g_culled) {
            if (culled.pixels != 0 && start < culled.start + culled.pixels
                && culled.start < start + pixels) {
                start = (culled.start + culled.pixels + kCullStart - 1) & ~(kCullStart - 1);
                moved = true;
            }
        }
    }
    return start;
}

}  // namespace

bool claim_cull(u32 offset, u32 width, u32 rows) {
    constexpr u32 kBlock = 64;  // the cull memory's blocks of pixels, a side
    constexpr u32 kPixels = 0x300000;
    for (Culled& culled : g_culled) {
        if (culled.pixels != 0 && culled.offset == offset) {
            culled.used = g.frame;
            culled.live = true;
            return true;
        }
    }
    const u32 pixels =
        (width + kBlock - 1) / kBlock * kBlock * ((rows + kBlock - 1) / kBlock) * kBlock;
    if (pixels > kPixels || (offset & (kCullStart - 1)) != 0) {
        return false;
    }
    if (cull_room(pixels) + pixels > kPixels) {
        // The depth buffers no longer cleared give way, and the screen's to an image's: scenes are
        // drawn into images, and the screen is where they are shown.
        for (Culled& culled : g_culled) {
            if (culled.pixels != 0
                && (culled.used + 1 < g.frame
                    || (culled.offset == g.depth.offset && offset != g.depth.offset))) {
                wait_idle();
                gcmUnbindZcull(static_cast<u8>(&culled - g_culled));
                culled = Culled{};
            }
        }
    }
    Culled* into = nullptr;
    for (Culled& culled : g_culled) {
        if (culled.pixels == 0 && into == nullptr) {
            into = &culled;
        }
    }
    const u32 start = cull_room(pixels);
    bool bound = into != nullptr && start + pixels <= kPixels;
    if (bound) {
        // Draws queued are not to meet the binding half made.
        wait_idle();
        bound = gcmBindZcull(
                    static_cast<u8>(into - g_culled),
                    offset,
                    (width + kBlock - 1) / kBlock * kBlock,
                    (rows + kBlock - 1) / kBlock * kBlock,
                    start,
                    GCM_ZCULL_Z24S8,
                    GCM_SURFACE_CENTER_1,
                    GCM_ZCULL_GREATER,
                    GCM_ZCULL_MSB,
                    GCM_SCULL_SFUNC_ALWAYS,
                    0,
                    0xff
                )
                == 0;
    }
    if (!bound) {
        static bool told = false;
        if (!told) {
            told = true;
            log::info(
                "rsxgl: no z-cull for the depth buffer at {:#x} ({} by {}): its hidden pixels "
                "cost what the seen ones do",
                offset,
                width,
                rows
            );
        }
        return false;
    }
    log::info("rsxgl: z-cull for the depth buffer at {:#x}, {} by {}", offset, width, rows);
    *into = Culled{offset, start, pixels, g.frame, true};
    return true;
}

namespace {

bool at_word(const volatile unsigned char* place) {
    return (reinterpret_cast<std::uintptr_t>(place) & 3) == 0;
}

}  // namespace

void read_memory(void* to, const void* rsx, std::size_t bytes) {
    auto* out = static_cast<unsigned char*>(to);
    const auto* in = static_cast<const volatile unsigned char*>(rsx);
    for (; bytes != 0 && !at_word(in); --bytes) {
        *out++ = *in++;
    }
    for (; bytes >= 4; bytes -= 4, in += 4, out += 4) {
        const u32 word = *reinterpret_cast<const volatile u32*>(in);
        std::memcpy(out, &word, 4);
    }
    for (; bytes != 0; --bytes) {
        *out++ = *in++;
    }
}

void write_memory(void* rsx, const void* from, std::size_t bytes) {
    auto* out = static_cast<volatile unsigned char*>(rsx);
    const auto* in = static_cast<const unsigned char*>(from);
    for (; bytes != 0 && !at_word(out); --bytes) {
        *out++ = *in++;
    }
    for (; bytes >= 4; bytes -= 4, in += 4, out += 4) {
        u32 word = 0;
        std::memcpy(&word, in, 4);
        *reinterpret_cast<volatile u32*>(out) = word;
    }
    for (; bytes != 0; --bytes) {
        *out++ = *in++;
    }
}

void fill_memory(void* rsx, unsigned char value, std::size_t bytes) {
    auto* out = static_cast<volatile unsigned char*>(rsx);
    for (; bytes != 0 && !at_word(out); --bytes) {
        *out++ = value;
    }
    const u32 word = value * 0x01010101u;
    for (; bytes >= 4; bytes -= 4, out += 4) {
        *reinterpret_cast<volatile u32*>(out) = word;
    }
    for (; bytes != 0; --bytes) {
        *out++ = value;
    }
}

void tell_vertices() {
    if (g.vertices_written) {
        rsxInvalidateVertexCache(g.context);
        g.vertices_written = false;
    }
}

void tell_texels() {
    if (g.texels_written) {
        rsxInvalidateTextureCache(g.context, GCM_INVALIDATE_TEXTURE);
        g.texels_written = false;
    }
}

void retire(Memory& memory) {
    if (memory.address != nullptr) {
        g.retired.push_back({memory.address, g.frame});
    }
    memory = Memory{};
}

Image* image(GLuint name) {
    const auto found = g.images.find(name);
    return found != g.images.end() && found->second.memory.address != nullptr ? &found->second
                                                                              : nullptr;
}

void before_write(u32 used) {
    if (used == g.sync) {
        wait_idle();
    }
}

namespace {

// ---- Names ----

void generate(GLsizei count, GLuint* names) {
    for (GLsizei i = 0; i < count; ++i) {
        names[i] = g.next_name++;
    }
}

// ---- Textures and renderbuffers ----

bool is_depth_format(GLenum format) {
    return format == GL_DEPTH24_STENCIL8 || format == GL_DEPTH32F_STENCIL8
           || format == GL_DEPTH_COMPONENT24 || format == GL_DEPTH_COMPONENT32F;
}

// Colour the layer holds: eight bits a channel. A float format is held so too until the RSX's
// float surfaces are used.
bool is_colour_format(GLenum format) {
    return format == GL_RGBA8 || format == GL_RGBA || format == GL_RGBA16F;
}

// Memory for one level of that size, kept when it is what the image has. `surface`: it is
// to be drawn into, and laid out for a tiled region where the RSX has a pitch for its rows.
void store(Image& into, GLsizei width, GLsizei height, bool depth, bool surface) {
    const auto wide = static_cast<u32>(std::max(width, 0));
    const auto high = static_cast<u32>(std::max(height, 0));
    const u32 tiled = surface ? surface_pitch(wide) : 0;
    std::vector<float>().swap(into.floats);
    std::vector<u32>().swap(into.kept);
    light_texture_gone(into);
    if (into.memory.address != nullptr && into.width == wide && into.height == high
        && into.depth == depth && into.levels == 1 && into.surface == (tiled != 0)) {
        before_write(into.used);
        return;
    }
    retire(into.memory);
    into.width = wide;
    into.height = high;
    into.pitch = tiled != 0 ? tiled : wide * 4;
    into.levels = 1;
    into.depth = depth;
    into.surface = tiled != 0;
    if (wide == 0 || high == 0) {
        return;
    }
    into.memory = into.surface ? allocate_surface(into.pitch, high) : allocate(high * into.pitch);
    if (into.memory.address != nullptr) {
        fill_memory(into.memory.address, 0, static_cast<std::size_t>(high) * into.pitch);
        g.texels_written = true;
    }
    g.target_stale = true;
}

}  // namespace

GLuint own_framebuffer(u32 width, u32 height, GLuint& colour) {
    static GLuint framebuffer = 0;
    static GLuint image_name = 0;
    if (framebuffer == 0) {
        image_name = g.next_name++;
        framebuffer = g.next_name++;
        g.framebuffers[framebuffer].colour = image_name;
    }
    Image& into = g.images[image_name];
    if (into.memory.address == nullptr || into.width != width || into.height != height) {
        store(into, static_cast<GLsizei>(width), static_cast<GLsizei>(height), false, true);
    }
    colour = image_name;
    return into.memory.address != nullptr ? framebuffer : 0;
}

namespace {

// GL's RGBA bytes into the RSX's A8R8G8B8, a rectangle of an image: a texel is a word, its
// alpha the highest byte.
void write_rgba(Image& into, u32 x, u32 y, u32 wide, u32 high, const void* pixels) {
    g.texels_written = true;
    const auto* from = static_cast<const unsigned char*>(pixels);
    for (u32 row = 0; row < high; ++row) {
        auto* to = static_cast<unsigned char*>(into.memory.address)
                   + static_cast<std::size_t>(y + row) * into.pitch
                   + static_cast<std::size_t>(x) * 4;
        for (u32 column = 0; column < wide; ++column, from += 4, to += 4) {
            write_word(
                to,
                static_cast<u32>(from[3]) << 24 | static_cast<u32>(from[0]) << 16
                    | static_cast<u32>(from[1]) << 8 | static_cast<u32>(from[2])
            );
        }
    }
    if (into.kept.size() != static_cast<std::size_t>(into.width) * into.height) {
        return;
    }
    from = static_cast<const unsigned char*>(pixels);
    for (u32 row = 0; row < high; ++row) {
        u32* kept = into.kept.data() + static_cast<std::size_t>(y + row) * into.width + x;
        for (u32 column = 0; column < wide; ++column, from += 4) {
            kept[column] = static_cast<u32>(from[3]) << 24 | static_cast<u32>(from[0]) << 16
                           | static_cast<u32>(from[1]) << 8 | static_cast<u32>(from[2]);
        }
    }
    if (high != 0 && wide != 0) {
        light_texels_written(into, y * into.width + x, (y + high - 1) * into.width + x + wide);
    }
}

void bind_texture(GLenum target, GLuint texture) {
    if (target == GL_TEXTURE_2D && g.unit < kTextureUnits) {
        g.texture[g.unit] = texture;
    }
}

void active_texture(GLenum texture) {
    g.unit = texture - GL_TEXTURE0;
}

// The texture bound to the active unit, made on its first use.
Image* bound_texture(GLenum target) {
    if (target != GL_TEXTURE_2D || g.unit >= kTextureUnits || g.texture[g.unit] == 0) {
        return nullptr;
    }
    return &g.images[g.texture[g.unit]];
}

// A side of the level below one of `side` texels.
u32 halved(u32 side) {
    return std::max(side / 2, 1u);
}

// The levels of a chain from a first level of that size, and the rows they take together.
u32 chain_levels(u32 wide, u32 high, u32& rows) {
    u32 levels = 1;
    rows = high;
    while (wide > 1 || high > 1) {
        wide = halved(wide);
        high = halved(high);
        rows += high;
        ++levels;
    }
    return levels;
}

// Memory for a whole chain and its first level from GL's RGBA bytes, in one pass: the level's
// texels (A8R8G8B8 words) stay in g.staged for generate_mipmap, which then neither reads the
// RSX's memory back (slow for the processor) nor moves the level to a chain's memory. False
// when there is no memory for it, the image as it was.
bool store_chain(Image& into, u32 wide, u32 high, const void* pixels) {
    u32 rows = 0;
    const u32 levels = chain_levels(wide, high, rows);
    const u32 pitch = wide * 4;
    const Memory chain = allocate(rows * pitch);
    if (chain.address == nullptr) {
        return false;
    }
    std::vector<float>().swap(into.floats);
    std::vector<u32>().swap(into.kept);
    light_texture_gone(into);
    retire(into.memory);
    into.memory = chain;
    into.width = wide;
    into.height = high;
    into.pitch = pitch;
    into.levels = levels;
    into.depth = false;
    into.surface = false;
    g.target_stale = true;

    g.staged.resize(static_cast<std::size_t>(wide) * high);
    const auto* from = static_cast<const unsigned char*>(pixels);
    for (u32& texel : g.staged) {
        texel = static_cast<u32>(from[3]) << 24 | static_cast<u32>(from[0]) << 16
                | static_cast<u32>(from[1]) << 8 | static_cast<u32>(from[2]);
        from += 4;
    }
    write_memory(chain.address, g.staged.data(), g.staged.size() * 4);
    g.texels_written = true;
    g.staged_for = &into;
    g.staged_written = into.written + 1;
    return true;
}

void tex_image(
    GLenum target,
    GLint level,
    GLint internal_format,
    GLsizei width,
    GLsizei height,
    GLint,
    GLenum format,
    GLenum type,
    const void* pixels
) {
    Image* into = bound_texture(target);
    if (into == nullptr || level != 0) {
        return;  // the first level: the others are glGenerateMipmap's
    }
    const auto internal = static_cast<GLenum>(internal_format);
    // A texture of floats is the layer's own to read (Image::floats).
    if (internal == GL_RGBA32F) {
        retire(into->memory);
        into->width = static_cast<u32>(std::max(width, 0));
        into->height = static_cast<u32>(std::max(height, 0));
        into->floats.assign(static_cast<std::size_t>(into->width) * into->height * 4, 0.0f);
        if (pixels != nullptr && format == GL_RGBA && type == GL_FLOAT) {
            std::memcpy(into->floats.data(), pixels, into->floats.size() * sizeof(float));
        }
        ++into->written;
        return;
    }
    if (!is_depth_format(internal) && !is_colour_format(internal)) {
        static bool told = false;
        if (!told) {
            told = true;
            log::info("rsxgl: texture format {:#x} has no memory yet", internal);
        }
        retire(into->memory);
        return;
    }
    // Texels for a texture that is to have a chain: the chain's memory at once, its first level
    // written there and kept in g.staged for glGenerateMipmap to make the others from.
    if (into->chain_wanted && pixels != nullptr && internal != GL_RGBA16F && format == GL_RGBA
        && type == GL_UNSIGNED_BYTE && !is_depth_format(internal) && width > 0 && height > 0
        && (width > 1 || height > 1)
        && store_chain(*into, static_cast<u32>(width), static_cast<u32>(height), pixels)) {
        ++into->written;
        return;
    }
    // A texture given no texels is one to draw into or to copy into: a framebuffer's.
    store(*into, width, height, is_depth_format(internal), pixels == nullptr);
    if (pixels != nullptr && into->memory.address != nullptr && format == GL_RGBA
        && type == GL_UNSIGNED_BYTE) {
        write_rgba(*into, 0, 0, into->width, into->height, pixels);
    }
    ++into->written;
}

void tex_sub_image(
    GLenum target,
    GLint level,
    GLint x,
    GLint y,
    GLsizei width,
    GLsizei height,
    GLenum format,
    GLenum type,
    const void* pixels
) {
    Image* into = bound_texture(target);
    if (into == nullptr || level != 0 || pixels == nullptr || format != GL_RGBA || x < 0 || y < 0
        || width < 0 || height < 0 || static_cast<u32>(x + width) > into->width
        || static_cast<u32>(y + height) > into->height) {
        return;
    }
    if (!into->floats.empty()) {
        if (type != GL_FLOAT) {
            return;
        }
        const auto* from = static_cast<const float*>(pixels);
        const std::size_t run = static_cast<std::size_t>(width) * 4;
        for (GLsizei row = 0; row < height; ++row, from += run) {
            const std::size_t at =
                (static_cast<std::size_t>(y + row) * into->width + static_cast<std::size_t>(x)) * 4;
            std::memcpy(into->floats.data() + at, from, run * sizeof(float));
        }
        ++into->written;
        return;
    }
    if (into->memory.address == nullptr || type != GL_UNSIGNED_BYTE) {
        return;
    }
    before_write(into->used);
    ++into->written;
    write_rgba(
        *into,
        static_cast<u32>(x),
        static_cast<u32>(y),
        static_cast<u32>(width),
        static_cast<u32>(height),
        pixels
    );
}

// The mean of four texels, channel by channel, rounded to nearest: two channels at a time, each
// with eight bits of room above it for the sum.
u32 mean(u32 a, u32 b, u32 c, u32 d) {
    constexpr u32 kPair = 0x00FF00FFu;
    constexpr u32 kHalf = 0x00020002u;
    const u32 low = ((a & kPair) + (b & kPair) + (c & kPair) + (d & kPair) + kHalf) >> 2 & kPair;
    const u32 high =
        ((a >> 8 & kPair) + (b >> 8 & kPair) + (c >> 8 & kPair) + (d >> 8 & kPair) + kHalf) >> 2
        & kPair;
    return high << 8 | low;
}

// The bound texture's chain from its first level: each texel the mean of the four above it.
// The chain takes new memory, the first level copied into it.
void generate_mipmap(GLenum target) {
    Image* of = bound_texture(target);
    if (of == nullptr || of->memory.address == nullptr || of->depth
        || (of->width == 1 && of->height == 1)) {
        return;
    }
    u32 rows = 0;
    const u32 levels = chain_levels(of->width, of->height, rows);
    before_write(of->used);
    const auto row_at = [of](const Memory& memory, u32 row) {
        return static_cast<unsigned char*>(memory.address)
               + static_cast<std::size_t>(row) * of->pitch;
    };
    u32 wide = of->width;
    u32 high = of->height;
    std::vector<u32> above;
    // The first level's texels: tex_image's own when it has just written them (store_chain),
    // else read back from the RSX's memory.
    if (g.staged_for == of && g.staged_written == of->written
        && g.staged.size() == static_cast<std::size_t>(wide) * high) {
        above.swap(g.staged);
    } else {
        above.resize(static_cast<std::size_t>(wide) * high);
        for (u32 row = 0; row < high; ++row) {
            read_memory(
                &above[static_cast<std::size_t>(row) * wide], row_at(of->memory, row), wide * 4
            );
        }
    }
    g.staged_for = nullptr;
    std::vector<u32>().swap(g.staged);
    if (of->levels != levels) {
        const Memory chain = allocate(rows * of->pitch);
        if (chain.address == nullptr) {
            return;
        }
        fill_memory(chain.address, 0, static_cast<std::size_t>(rows) * of->pitch);
        for (u32 row = 0; row < high; ++row) {
            write_memory(
                row_at(chain, row), &above[static_cast<std::size_t>(row) * wide], wide * 4
            );
        }
        retire(of->memory);
        of->memory = chain;
        of->levels = levels;
        of->surface = false;  // a chain's memory is not laid out for a tiled region
        g.target_stale = true;
    }
    std::vector<u32> below;
    for (u32 first_row = high; wide > 1 || high > 1; above.swap(below)) {
        const u32 wide_above = wide;
        const u32 high_above = high;
        wide = halved(wide);
        high = halved(high);
        below.resize(static_cast<std::size_t>(wide) * high);
        for (u32 row = 0; row < high; ++row) {
            // A side of one texel has one above it, taken twice.
            const u32* upper = &above[static_cast<std::size_t>(row * 2) * wide_above];
            const u32* lower =
                &above
                    [static_cast<std::size_t>(std::min(row * 2 + 1, high_above - 1)) * wide_above];
            u32* out = &below[static_cast<std::size_t>(row) * wide];
            for (u32 column = 0; column < wide; ++column) {
                const u32 left = column * 2;
                const u32 right = std::min(left + 1, wide_above - 1);
                out[column] = mean(upper[left], upper[right], lower[left], lower[right]);
            }
            write_memory(row_at(of->memory, first_row + row), out, wide * 4);
        }
        first_row += high;
    }
    g.texels_written = true;
    ++of->written;
}

void set_parameter(GLenum& min, GLenum& mag, GLenum& s, GLenum& t, GLenum name, GLint value) {
    const auto to = static_cast<GLenum>(value);
    switch (name) {
        case GL_TEXTURE_MIN_FILTER:
            min = to;
            break;
        case GL_TEXTURE_MAG_FILTER:
            mag = to;
            break;
        case GL_TEXTURE_WRAP_S:
            s = to;
            break;
        case GL_TEXTURE_WRAP_T:
            t = to;
            break;
        default:
            break;
    }
}

void tex_parameter(GLenum target, GLenum name, GLint value) {
    if (Image* of = bound_texture(target)) {
        // The highest level its owner will give it: above 0 before its texels come, a chain is
        // to be made of them (tex_image).
        if (name == GL_TEXTURE_MAX_LEVEL) {
            of->chain_wanted = value > 0;
        }
        set_parameter(of->min_filter, of->mag_filter, of->wrap_s, of->wrap_t, name, value);
    }
}

void sampler_parameter(GLuint sampler, GLenum name, GLint value) {
    Sampler& of = g.samplers[sampler];
    set_parameter(of.min_filter, of.mag_filter, of.wrap_s, of.wrap_t, name, value);
}

void bind_sampler(GLuint unit, GLuint sampler) {
    if (unit < kTextureUnits) {
        g.sampler[unit] = sampler;
    }
}

void delete_images(GLsizei count, const GLuint* names) {
    for (GLsizei i = 0; i < count; ++i) {
        const auto found = g.images.find(names[i]);
        if (found == g.images.end()) {
            continue;
        }
        light_texture_gone(found->second);
        retire(found->second.memory);
        if (g.staged_for == &found->second) {
            g.staged_for = nullptr;
        }
        g.images.erase(found);
        for (GLuint& bound : g.texture) {
            if (bound == names[i]) {
                bound = 0;
            }
        }
        g.target_stale = true;
    }
}

void delete_samplers(GLsizei count, const GLuint* names) {
    for (GLsizei i = 0; i < count; ++i) {
        g.samplers.erase(names[i]);
    }
}

void bind_renderbuffer(GLenum, GLuint renderbuffer) {
    g.renderbuffer = renderbuffer;
}

void renderbuffer_storage(GLenum, GLenum format, GLsizei width, GLsizei height) {
    if (g.renderbuffer != 0) {
        store(g.images[g.renderbuffer], width, height, is_depth_format(format), true);
    }
}

// One sample a pixel: the RSX's multisampled surfaces are not used yet.
void renderbuffer_storage_multisample(
    GLenum target, GLsizei, GLenum format, GLsizei width, GLsizei height
) {
    renderbuffer_storage(target, format, width, height);
}

// ---- Buffers and vertex arrays ----

void bind_buffer(GLenum target, GLuint buffer) {
    if (target == GL_ARRAY_BUFFER) {
        g.array_buffer = buffer;
    } else if (target == GL_ELEMENT_ARRAY_BUFFER && g.vertex_array != 0) {
        VertexArray& array = g.vertex_arrays[g.vertex_array];
        if (array.elements != buffer) {
            array.changed ^= state_number(0x100, array.elements) ^ state_number(0x100, buffer);
            if (array.in_pass) {
                pass_sources_changed();
            }
        }
        array.elements = buffer;
    }
}

// The buffer bound to `target`, or 0.
GLuint bound_buffer(GLenum target) {
    if (target == GL_ARRAY_BUFFER) {
        return g.array_buffer;
    }
    if (target == GL_ELEMENT_ARRAY_BUFFER) {
        const auto found = g.vertex_arrays.find(g.vertex_array);
        return found != g.vertex_arrays.end() ? found->second.elements : 0;
    }
    return 0;
}

// A buffer a draw read in a frame the RSX has not drawn to its end is not written in place: the
// RSX reads a draw's vertices later, and the draw may still be queued. It takes new memory without
// waiting for the RSX, and the old is given back when that frame is drawn (present).
void new_store(Buffer& buffer, u32 bytes, bool keep) {
    Memory old = buffer.memory;
    buffer.memory = bytes != 0 ? allocate(bytes) : Memory{};
    if (keep && old.address != nullptr && buffer.memory.address != nullptr) {
        // Both are the RSX's: through the program's own memory, a piece at a time.
        unsigned char piece[1024];
        const u32 kept = std::min(bytes, buffer.size);
        for (u32 at = 0; at < kept; at += sizeof piece) {
            const std::size_t run = std::min<std::size_t>(sizeof piece, kept - at);
            read_memory(piece, static_cast<const unsigned char*>(old.address) + at, run);
            write_memory(static_cast<unsigned char*>(buffer.memory.address) + at, piece, run);
        }
        g.vertices_written = true;
    }
    retire(old);
    buffer.size = bytes;
    buffer.drawn = 0;
}

void buffer_data(GLenum target, GLsizeiptr size, const void* data, GLenum) {
    const GLuint name = bound_buffer(target);
    if (name == 0 || size < 0) {
        return;
    }
    Buffer& into = g.buffers[name];
    if ((!into.kept.empty() && into.spu_reads) || into.lent != nullptr) {
        join_instances();  // a queued draw may read its instances there
    }
    into.lent = nullptr;
    const auto bytes = static_cast<u32>(size);
    if (into.in_pass) {
        pass_sources_changed();
    }
    if (into.memory.address == nullptr || into.size != bytes || !frame_done(into.drawn)
        || into.in_pass) {
        new_store(into, bytes, false);
    }
    ++into.written;
    if (data != nullptr && into.memory.address != nullptr) {
        write_memory(into.memory.address, data, bytes);
        g.vertices_written = true;
    }
    if (!into.kept.empty()) {
        into.kept.resize(into.memory.address != nullptr ? bytes : 0);
        if (data != nullptr && !into.kept.empty()) {
            std::memcpy(into.kept.data(), data, bytes);
        }
    }
}

void buffer_sub_data(GLenum target, GLintptr offset, GLsizeiptr size, const void* data) {
    const GLuint name = bound_buffer(target);
    if (name == 0 || offset < 0 || size < 0) {
        return;
    }
    Buffer& into = g.buffers[name];
    if (into.memory.address == nullptr || static_cast<u32>(offset + size) > into.size) {
        return;
    }
    if ((!into.kept.empty() && into.spu_reads) || into.lent != nullptr) {
        join_instances();
    }
    into.lent = nullptr;
    if (into.in_pass) {
        pass_sources_changed();
    }
    if (!frame_done(into.drawn) || into.in_pass) {
        new_store(into, into.size, true);
        if (into.memory.address == nullptr) {
            return;
        }
    }
    ++into.written;
    write_memory(
        static_cast<unsigned char*>(into.memory.address) + offset, data, static_cast<u32>(size)
    );
    g.vertices_written = true;
    if (into.kept.size() == into.size) {
        std::memcpy(into.kept.data() + offset, data, static_cast<std::size_t>(size));
    }
}

void delete_buffers(GLsizei count, const GLuint* names) {
    join_instances();
    for (GLsizei i = 0; i < count; ++i) {
        const auto found = g.buffers.find(names[i]);
        if (found != g.buffers.end()) {
            if (found->second.in_pass) {
                records_ended();
            }
            retire(found->second.memory);
            g.buffers.erase(found);
        }
        if (g.array_buffer == names[i]) {
            g.array_buffer = 0;
        }
    }
}

void bind_vertex_array(GLuint vertex_array) {
    g.vertex_array = vertex_array;
}

void enable_attribute(GLuint index) {
    if (index < kAttributes && g.vertex_array != 0) {
        VertexArray& array = g.vertex_arrays[g.vertex_array];
        if (!array.attributes[index].enabled) {
            array.changed ^= state_number(0x200 + index, 0) ^ state_number(0x200 + index, 1);
            if (array.in_pass) {
                pass_sources_changed();
            }
        }
        array.attributes[index].enabled = true;
    }
}

void attribute_pointer(
    GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void* pointer
) {
    if (index >= kAttributes || g.vertex_array == 0) {
        return;
    }
    VertexArray& array = g.vertex_arrays[g.vertex_array];
    Attribute& attribute = array.attributes[index];
    const auto place = static_cast<u32>(reinterpret_cast<std::uintptr_t>(pointer));
    const bool as_it_was = attribute.size == size && attribute.type == type
                           && attribute.normalized == (normalized != GL_FALSE)
                           && attribute.stride == stride && attribute.pointer == place
                           && attribute.buffer == g.array_buffer;
    if (!as_it_was) {
        const auto of = [index](const Attribute& a) {
            u32 h = state_number(0x400 + index, static_cast<u32>(a.size));
            h = state_number(h, a.type);
            h = state_number(h, a.normalized ? 1 : 0);
            h = state_number(h, static_cast<u32>(a.stride));
            h = state_number(h, a.pointer);
            return state_number(h, a.buffer);
        };
        Attribute now = attribute;
        now.size = size;
        now.type = type;
        now.normalized = normalized != GL_FALSE;
        now.stride = stride;
        now.pointer = place;
        now.buffer = g.array_buffer;
        array.changed ^= of(attribute) ^ of(now);
        if (array.in_pass) {
            pass_sources_changed();
        }
    }
    attribute.size = size;
    attribute.type = type;
    attribute.normalized = normalized != GL_FALSE;
    attribute.stride = stride;
    attribute.pointer = place;
    attribute.buffer = g.array_buffer;
}

// An integer attribute: bytes, which the RSX hands a program as numbers.
void attribute_integer_pointer(
    GLuint index, GLint size, GLenum type, GLsizei stride, const void* pointer
) {
    attribute_pointer(index, size, type, GL_FALSE, stride, pointer);
}

void attribute_divisor(GLuint index, GLuint divisor) {
    if (index < kAttributes && g.vertex_array != 0) {
        VertexArray& array = g.vertex_arrays[g.vertex_array];
        if (array.attributes[index].divisor != divisor) {
            array.changed ^= state_number(0x300 + index, array.attributes[index].divisor)
                             ^ state_number(0x300 + index, divisor);
            if (array.in_pass) {
                pass_sources_changed();
            }
        }
        array.attributes[index].divisor = divisor;
    }
}

void delete_vertex_arrays(GLsizei count, const GLuint* names) {
    for (GLsizei i = 0; i < count; ++i) {
        const auto found = g.vertex_arrays.find(names[i]);
        if (found != g.vertex_arrays.end() && found->second.in_pass) {
            records_ended();
        }
        g.vertex_arrays.erase(names[i]);
        if (g.vertex_array == names[i]) {
            g.vertex_array = 0;
        }
    }
}

// ---- Framebuffers ----

void bind_framebuffer(GLenum target, GLuint framebuffer) {
    if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER) {
        if (g.draw_framebuffer != framebuffer) {
            g.target_stale = true;
        }
        g.draw_framebuffer = framebuffer;
    }
    if (target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER) {
        g.read_framebuffer = framebuffer;
    }
}

// The framebuffer a target names: GL_FRAMEBUFFER is the one drawn into.
Framebuffer* bound_framebuffer(GLenum target) {
    const GLuint name = target == GL_READ_FRAMEBUFFER ? g.read_framebuffer : g.draw_framebuffer;
    return name != 0 ? &g.framebuffers[name] : nullptr;
}

void attach(GLenum target, GLenum attachment, GLuint name) {
    Framebuffer* to = bound_framebuffer(target);
    if (to == nullptr) {
        return;
    }
    if (attachment == GL_COLOR_ATTACHMENT0) {
        to->colour = name;
    } else if (attachment == GL_DEPTH_ATTACHMENT || attachment == GL_DEPTH_STENCIL_ATTACHMENT) {
        to->depth = name;
    }
    g.target_stale = true;
}

void framebuffer_texture(GLenum target, GLenum attachment, GLenum, GLuint texture, GLint) {
    attach(target, attachment, texture);
}

void framebuffer_texture_multisample(
    GLenum target, GLenum attachment, GLenum, GLuint texture, GLint, GLsizei
) {
    attach(target, attachment, texture);
}

void framebuffer_renderbuffer(GLenum target, GLenum attachment, GLenum, GLuint renderbuffer) {
    attach(target, attachment, renderbuffer);
}

GLenum framebuffer_status(GLenum) {
    return GL_FRAMEBUFFER_COMPLETE;
}

void delete_framebuffers(GLsizei count, const GLuint* names) {
    for (GLsizei i = 0; i < count; ++i) {
        g.framebuffers.erase(names[i]);
        if (g.draw_framebuffer == names[i]) {
            g.draw_framebuffer = 0;
            g.target_stale = true;
        }
        if (g.read_framebuffer == names[i]) {
            g.read_framebuffer = 0;
        }
    }
}

// ---- Shaders and programs ----

// The direct program's uniforms, in DirectUniform's order.
constexpr std::string_view kDirectUniforms[] = {
    "pixel_offset",
    "textured",
    "tcc",
    "tfx",
    "tex_alpha_scale",
    "fog_enable",
    "fog_colour",
    "alpha_test",
    "alpha_ref",
    "alpha_keep_failing",
    "source_scale",
    "source_fix",
};

static_assert(std::size(kDirectUniforms) == effect::kViewProjection);

constexpr Uniform kEffectUniforms[] = {
    {"view_projection", effect::kViewProjection, 4},
    {"view", effect::kView, 4},
    {"fog_line", effect::kFogLine, 1},
};

constexpr Uniform kSkyUniforms[] = {
    {"view_projection", sky::kViewProjection, 4},
    {"shell", sky::kShell, 4},
    {"sky_tint", sky::kTint, 1},
    {"tex_T0", sky::kTint + 1, 1},
};

constexpr Uniform kMeshUniforms[] = {
    {"view_projection", mesh::kViewProjection, 4},
    {"view", mesh::kView, 4},
    {"fog_params", mesh::kFogParams, 1},
    {"fog_colour", mesh::kFogColour, 1},
    {"material_colour", mesh::kMaterialColour, 1},
    {"cutout", mesh::kCutout, 1},
    {"lighting", mesh::kLighting, 1},
    {"glow_pass", mesh::kGlowPass, 1},
    {"translucent_pass", mesh::kTranslucentPass, 1},
    {"effect_pass", mesh::kEffectPass, 1},
    {"metal_pass", mesh::kMetalPass, 1},
    {"skinning", mesh::kSkinning, 1},
    {"light_sets", mesh::kLightSets, 64},
    {"moby_point_lights", mesh::kMobyPointLights, 64},
    {"glow_split", mesh::kGlowSplit, 1},
    {"effect_reference", mesh::kEffectReference, 1},
    {"effect_additive", mesh::kEffectAdditive, 1},
    {"clip_zero_to_one", mesh::kClipZeroToOne, 1},
};

// A kind of program: the lines in the GLSL of its two stages that name it, its uniforms (the
// direct program's are kDirectUniforms, a slot each, and the effect program has them too) and how
// many slots they take.
struct Kind {
    ProgramKind kind;
    std::string_view vertex_mark;
    std::string_view fragment_mark;
    std::span<const Uniform> uniforms;
    u32 slots;
};

constexpr Kind kKinds[] = {
    {ProgramKind::Direct,
     "rsx-program: direct",
     "rsx-program: direct",
     {},
     std::size(kDirectUniforms)},
    {ProgramKind::Effect,
     "rsx-program: effect",
     "rsx-program: direct",
     kEffectUniforms,
     effect::kSlots},
    {ProgramKind::Sky, "rsx-program: sky", "rsx-program: sky", kSkyUniforms, sky::kSlots},
    {ProgramKind::Mesh, "rsx-program: mesh", "rsx-program: mesh", kMeshUniforms, mesh::kSlots},
};

const Kind* kind_of(ProgramKind kind) {
    for (const Kind& known : kKinds) {
        if (known.kind == kind) {
            return &known;
        }
    }
    return nullptr;
}

GLuint create_shader(GLenum type) {
    const GLuint name = g.next_name++;
    g.shaders[name].type = type;
    return name;
}

void shader_source(
    GLuint shader, GLsizei count, const GLchar* const* strings, const GLint* lengths
) {
    std::string& source = g.shaders[shader].source;
    source.clear();
    for (GLsizei i = 0; i < count; ++i) {
        if (lengths != nullptr && lengths[i] >= 0) {
            source.append(strings[i], static_cast<std::size_t>(lengths[i]));
        } else {
            source.append(strings[i]);
        }
    }
}

void delete_shader(GLuint shader) {
    g.shaders.erase(shader);
}

GLuint create_program() {
    const GLuint name = g.next_name++;
    g.programs[name] = Program{};
    return name;
}

void attach_shader(GLuint program, GLuint shader) {
    const auto found = g.shaders.find(shader);
    if (found == g.shaders.end()) {
        return;
    }
    Program& to = g.programs[program];
    (found->second.type == GL_VERTEX_SHADER ? to.vertex : to.fragment) = shader;
}

// Nothing is compiled: the program is the RSX's one its sources name, or none.
void link_program(GLuint program) {
    Program& linked = g.programs[program];
    const auto vertex = g.shaders.find(linked.vertex);
    const auto fragment = g.shaders.find(linked.fragment);
    linked.kind = ProgramKind::None;
    linked.uniforms.clear();
    ++linked.changed;
    if (vertex == g.shaders.end() || fragment == g.shaders.end()) {
        return;
    }
    for (const Kind& known : kKinds) {
        if (vertex->second.source.find(known.vertex_mark) != std::string::npos
            && fragment->second.source.find(known.fragment_mark) != std::string::npos) {
            linked.kind = known.kind;
            linked.uniforms.assign(known.slots, {});
            return;
        }
    }
}

void delete_program(GLuint program) {
    g.programs.erase(program);
    if (g.program == program) {
        g.program = 0;
    }
}

void use_program(GLuint program) {
    g.program = program;
}

// A shader compiled and a program linked report success and an empty log.
void get_status(GLuint, GLenum name, GLint* value) {
    *value = name == GL_COMPILE_STATUS || name == GL_LINK_STATUS ? GL_TRUE : 0;
}

GLint uniform_location(GLuint program, const GLchar* name) {
    const auto found = g.programs.find(program);
    if (found == g.programs.end()) {
        return -1;
    }
    const std::string_view wanted(name);
    if (found->second.kind == ProgramKind::Direct || found->second.kind == ProgramKind::Effect) {
        for (std::size_t i = 0; i < std::size(kDirectUniforms); ++i) {
            if (kDirectUniforms[i] == wanted) {
                return static_cast<GLint>(i);
            }
        }
    }
    if (const Kind* kind = kind_of(found->second.kind)) {
        for (const Uniform& uniform : kind->uniforms) {
            if (uniform.name == wanted) {
                return static_cast<GLint>(uniform.slot);
            }
        }
    }
    return -1;
}

// `slots` slots of the bound program's uniforms from `location` take `values`, when it has so
// many. Values that are there already leave the program's count of changes alone.
void set_uniforms(GLint location, const GLfloat* values, std::size_t slots) {
    const auto found = g.programs.find(g.program);
    if (found == g.programs.end() || location < 0
        || static_cast<std::size_t>(location) + slots > found->second.uniforms.size()) {
        return;
    }
    auto* const slot = found->second.uniforms.data() + location;
    const std::size_t bytes = sizeof(GLfloat) * 4 * slots;
    if (std::memcmp(slot, values, bytes) != 0) {
        std::memcpy(slot, values, bytes);
        ++found->second.changed;
    }
}

void set_uniform(GLint location, GLfloat x, GLfloat y, GLfloat z, GLfloat w) {
    const GLfloat values[4] = {x, y, z, w};
    set_uniforms(location, values, 1);
}

void uniform_4fv(GLint location, GLsizei count, const GLfloat* value) {
    if (count <= 0) {
        return;
    }
    set_uniforms(location, value, static_cast<std::size_t>(count));
}

// A matrix's four columns, as GL has them, in four slots.
void uniform_matrix_4fv(GLint location, GLsizei count, GLboolean, const GLfloat* value) {
    uniform_4fv(location, 4 * count, value);
}

void uniform_1i(GLint location, GLint x) {
    set_uniform(location, static_cast<GLfloat>(x), 0.0f, 0.0f, 0.0f);
}

void uniform_1f(GLint location, GLfloat x) {
    set_uniform(location, x, 0.0f, 0.0f, 0.0f);
}

void uniform_2f(GLint location, GLfloat x, GLfloat y) {
    set_uniform(location, x, y, 0.0f, 0.0f);
}

void uniform_3f(GLint location, GLfloat x, GLfloat y, GLfloat z) {
    set_uniform(location, x, y, z, 0.0f);
}

void uniform_4f(GLint location, GLfloat x, GLfloat y, GLfloat z, GLfloat w) {
    set_uniform(location, x, y, z, w);
}

}  // namespace

const Entry kObjectFunctions[] = {
    OPENRAC_RSXGL_ENTRY(glGenTextures, generate),
    OPENRAC_RSXGL_ENTRY(glGenSamplers, generate),
    OPENRAC_RSXGL_ENTRY(glGenBuffers, generate),
    OPENRAC_RSXGL_ENTRY(glGenVertexArrays, generate),
    OPENRAC_RSXGL_ENTRY(glGenFramebuffers, generate),
    OPENRAC_RSXGL_ENTRY(glGenRenderbuffers, generate),
    OPENRAC_RSXGL_ENTRY(glBindTexture, bind_texture),
    OPENRAC_RSXGL_ENTRY(glActiveTexture, active_texture),
    OPENRAC_RSXGL_ENTRY(glTexImage2D, tex_image),
    OPENRAC_RSXGL_ENTRY(glTexSubImage2D, tex_sub_image),
    OPENRAC_RSXGL_ENTRY(glGenerateMipmap, generate_mipmap),
    OPENRAC_RSXGL_ENTRY(glTexParameteri, tex_parameter),
    OPENRAC_RSXGL_ENTRY(glSamplerParameteri, sampler_parameter),
    OPENRAC_RSXGL_ENTRY(glBindSampler, bind_sampler),
    OPENRAC_RSXGL_ENTRY(glDeleteTextures, delete_images),
    OPENRAC_RSXGL_ENTRY(glDeleteRenderbuffers, delete_images),
    OPENRAC_RSXGL_ENTRY(glDeleteSamplers, delete_samplers),
    OPENRAC_RSXGL_ENTRY(glBindRenderbuffer, bind_renderbuffer),
    OPENRAC_RSXGL_ENTRY(glRenderbufferStorage, renderbuffer_storage),
    OPENRAC_RSXGL_ENTRY(glRenderbufferStorageMultisample, renderbuffer_storage_multisample),
    OPENRAC_RSXGL_ENTRY(glRenderbufferStorageMultisampleEXT, renderbuffer_storage_multisample),
    OPENRAC_RSXGL_ENTRY(glBindBuffer, bind_buffer),
    OPENRAC_RSXGL_ENTRY(glBufferData, buffer_data),
    OPENRAC_RSXGL_ENTRY(glBufferSubData, buffer_sub_data),
    OPENRAC_RSXGL_ENTRY(glDeleteBuffers, delete_buffers),
    OPENRAC_RSXGL_ENTRY(glBindVertexArray, bind_vertex_array),
    OPENRAC_RSXGL_ENTRY(glEnableVertexAttribArray, enable_attribute),
    OPENRAC_RSXGL_ENTRY(glVertexAttribPointer, attribute_pointer),
    OPENRAC_RSXGL_ENTRY(glVertexAttribIPointer, attribute_integer_pointer),
    OPENRAC_RSXGL_ENTRY(glVertexAttribDivisor, attribute_divisor),
    OPENRAC_RSXGL_ENTRY(glDeleteVertexArrays, delete_vertex_arrays),
    OPENRAC_RSXGL_ENTRY(glBindFramebuffer, bind_framebuffer),
    OPENRAC_RSXGL_ENTRY(glFramebufferTexture2D, framebuffer_texture),
    OPENRAC_RSXGL_ENTRY(glFramebufferTexture2DMultisampleEXT, framebuffer_texture_multisample),
    OPENRAC_RSXGL_ENTRY(glFramebufferRenderbuffer, framebuffer_renderbuffer),
    OPENRAC_RSXGL_ENTRY(glCheckFramebufferStatus, framebuffer_status),
    OPENRAC_RSXGL_ENTRY(glDeleteFramebuffers, delete_framebuffers),
    OPENRAC_RSXGL_ENTRY(glCreateShader, create_shader),
    OPENRAC_RSXGL_ENTRY(glShaderSource, shader_source),
    OPENRAC_RSXGL_ENTRY(glDeleteShader, delete_shader),
    OPENRAC_RSXGL_ENTRY(glCreateProgram, create_program),
    OPENRAC_RSXGL_ENTRY(glAttachShader, attach_shader),
    OPENRAC_RSXGL_ENTRY(glLinkProgram, link_program),
    OPENRAC_RSXGL_ENTRY(glDeleteProgram, delete_program),
    OPENRAC_RSXGL_ENTRY(glUseProgram, use_program),
    OPENRAC_RSXGL_ENTRY(glGetShaderiv, get_status),
    OPENRAC_RSXGL_ENTRY(glGetProgramiv, get_status),
    OPENRAC_RSXGL_ENTRY(glGetUniformLocation, uniform_location),
    OPENRAC_RSXGL_ENTRY(glUniform1i, uniform_1i),
    OPENRAC_RSXGL_ENTRY(glUniform1f, uniform_1f),
    OPENRAC_RSXGL_ENTRY(glUniform2f, uniform_2f),
    OPENRAC_RSXGL_ENTRY(glUniform3f, uniform_3f),
    OPENRAC_RSXGL_ENTRY(glUniform4f, uniform_4f),
    OPENRAC_RSXGL_ENTRY(glUniform4fv, uniform_4fv),
    OPENRAC_RSXGL_ENTRY(glUniformMatrix4fv, uniform_matrix_4fv),
};
const std::size_t kObjectFunctionCount = std::size(kObjectFunctions);

}  // namespace openrac::rsxgl
