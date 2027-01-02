// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// One tick of the windowed game, a slice of frontend/state.h: frame() and its steps, in the order
// it runs them. It reads the window's events, uses the world the game draws, reads the game's state
// and its camera, follows a scripted run (OPENRAC_TRACE, OPENRAC_CONTROL_FRAMES), logs and dumps
// what the switches ask for, poses the live mobys, lights the scene, keeps the tick (Kept) with
// its 2D path (direct_packets, the display list's direct GIF data), its effects and its quads, and
// draws the tick's own frame or leaves it to between (frontend/interpolation.cpp draws the kept
// tick). The game addresses it reads are rac1's until each game's profile answers them.
//
// Only the thread that opened the window runs it, once a tick, as with the state it reads
// (state.h).

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <SDL3/SDL.h>

#include "common/byte_order.h"
#include "common/env.h"
#include "common/guest_memory.h"
#include "common/log.h"
#include "common/parallel.h"
#include "common/prefetch.h"
#include "common/profiler.h"
#include "common/stats.h"
#include "debug_menu.h"
#include "debug_overlay.h"
#ifdef OPENRAC_LIGHT_AUTHORING
#include "enhanced/lighting/object_lights.h"
#endif
#include "frontend.h"
#include "game/common/frontend/display_list_core.h"
#include "game/common/frontend/draw_coverage.h"
#include "game/common/frontend/effects_dump.h"
#include "game/common/frontend/hero_shadows.h"
#include "game/common/frontend/menu_layers.h"
#include "game/common/frontend/scenery_capture.h"
#include "game/common/frontend/state.h"
#include "game/common/frontend/water_interactions.h"
#include "game/common/moby_proc.h"
#include "mod_menu.h"
#include "mod_ui.h"
#include "mods.h"
#include "openrac/game_host.h"
#include "openrac/guest.h"
#include "options_menu.h"
#include "platform/performance_hint.h"
#include "platform/pump.h"
#include "renderer/direct/direct.h"
#include "renderer/effects/shadows.h"
#include "renderer/renderer.h"
#include "renderer/world/fog.h"
#include "scene/hero_shadow.h"
#include "scene/level_renderer.h"
#include "scene/moby_pose.h"
#include "scene/moby_shadow.h"
#ifdef __lv2ppu__
#include "scene/cell/list_worker.h"
#include "scene/cell/worker.h"
#endif

namespace openrac::frontend {

namespace {

// Bound consecutive omitted pictures so a heavily loaded game still presents regularly.
// On the PS3 a tick with its picture is about two fields' work, and the game's own frame skip
// keeps its speed (rac1-pal/host/tick_parts.c, the frame clock): one picture left out between two
// shown is an even 15 a second there, where a run of three left out came to 11 or 12, uneven.
#ifdef __lv2ppu__
constexpr int kMostSkipped = 1;
#else
constexpr int kMostSkipped = 3;
#endif

// A range of frames, both ends included.
struct FrameRange {
    std::uint64_t first = 0;
    std::uint64_t last = 0;

    // Returns whether `frame` is in the range.
    [[nodiscard]] bool holds(std::uint64_t frame) const { return frame >= first && frame <= last; }
};

// Returns the range `var` names, N or N-M, read as std::strtoull reads each end; nothing when it is
// unset. For OPENRAC_DUMP_DRAWS and OPENRAC_FRAME_LOG.
std::optional<FrameRange> env_frames(env::Var var) {
    const std::optional<std::string> text = env_string(var);
    if (!text) {
        return std::nullopt;
    }

    // N alone is the range of one frame.
    char* end = nullptr;
    FrameRange range;
    range.first = std::strtoull(text->c_str(), &end, 10);
    range.last = *end == '-' ? std::strtoull(end + 1, nullptr, 10) : range.first;
    return range;
}

std::uint32_t word_at(std::span<const std::uint8_t> ram, std::uint32_t at) {
    std::uint32_t w = 0;
    at = openrac_guest_ram_address_for_size(at, static_cast<std::uint32_t>(ram.size()));
    if (at + 4 <= ram.size()) {
        w = guest_memory::read<std::uint32_t>(ram, at);
    }
    return w;
}

// The byte of the game's memory at `at`.
std::uint8_t byte_at(std::span<const std::uint8_t> ram, std::uint32_t at) {
    return guest_memory::read<std::uint8_t>(ram, at);
}

/*
 * The GIF data a frame's display list sends straight to the GS (VIF DIRECT): the 2D path (HUD,
 * menus, text, fades), and the effect strips the list's packets unpack. The walk is
 * display_list_core.h's, here over game memory as the PPU reads it.
 */
// An effect quad's marker in the DIRECT data (openrac_game_effect_quad_marker) and the first
// context's TEST and ZBUF in effect there; zbuf_seen when the list had set ZBUF by then.
struct QuadMark {
    std::uint32_t marker;
    std::uint64_t test, zbuf;
    bool zbuf_seen;
};

static_assert(display_list::kWorldMarker == renderer::GifInterpreter::kWorldMarker);
static_assert(display_list::kMobyMarker == renderer::GifInterpreter::kMobyMarker);
static_assert(display_list::kEffectQuadMarker == OPENRAC_EFFECT_QUAD_MARKER);
static_assert(display_list::kPreviousParentMarker == OPENRAC_PREVIOUS_EFFECT_PARENT_MARKER);
static_assert(display_list::kWorldMobysMarker == OPENRAC_WORLD_MOBYS_MARKER);
static_assert(display_list::kWorldShrubsMarker == OPENRAC_WORLD_SHRUBS_MARKER);
static_assert(display_list::kUiQuadMarker == renderer::GifInterpreter::kUiQuadMarker);
static_assert(sizeof(display_list::Vertex) == sizeof(renderer::EffectVertex));

// Game memory as the walk reads it: the scratchpad's runs through the guest's export.
struct ListMemory {
    std::span<const std::uint8_t> ram;

    std::uint32_t size() const { return static_cast<std::uint32_t>(ram.size()); }

    std::uint32_t word(std::uint32_t offset) const {
        return guest_memory::read<std::uint32_t>(ram, offset);
    }

    void read(std::uint8_t* to, std::uint32_t address, std::uint32_t bytes) const {
        if (address >= display_list::kScratchpad) {
            openrac_guest_export(to, address, bytes);
        } else {
            guest_memory::read_bytes(to, ram, address, bytes);
        }
    }
};

// The images the strips of a walk take, each run of them kept once: a strip that takes the images
// an earlier strip of the list took is given that strip's uploads, not copies of them. Gaspar's
// lava is 163 strips of one texture: a copy of it a strip here, and a compare of it a strip in the
// texture pool.
struct TakenImages {
    // A strip's images, by their numbers in the walk, and the first of their uploads.
    struct Run {
        std::array<std::uint32_t, display_list::kStripImages> images{};
        std::uint32_t count = 0;
        int first = -1;
    };

    Run taking;  // the next strip's
    std::vector<Run> runs;

    bool full() const { return taking.count == taking.images.size(); }

    void take(std::uint32_t image) { taking.images[taking.count++] = image; }

    // The first upload of the strip that ends here (-1: it takes no image). `add(image)` appends
    // an image's upload and returns its place.
    template <typename Add>
    int strip(Add&& add) {
        const Run taken = std::exchange(taking, {});
        if (taken.count == 0) {
            return -1;
        }
        for (const Run& run : runs) {
            if (run.count == taken.count && run.images == taken.images) {
                return run.first;
            }
        }
        runs.push_back(taken);
        Run& run = runs.back();
        for (std::uint32_t i = 0; i < run.count; ++i) {
            const int at = add(run.images[i]);
            run.first = i == 0 ? at : run.first;
        }
        return run.first;
    }
};

// An effect strip of the walk as the effect renderer draws it: its first vertex, its images
// (FrameInput::effect_uploads[uploads..uploads + count)) and the fog slope made of its bits.
renderer::EffectStrip effect_strip(
    const display_list::Strip& s, std::uint32_t first, int uploads, bool fog_off
) {
    renderer::EffectStrip strip;
    strip.first = first;
    strip.count = s.count;
    strip.tex0 = s.tex0;
    strip.tex1 = s.tex1;
    strip.clamp = s.clamp;
    strip.alpha = s.alpha;
    strip.test = s.test;
    strip.z_masked = s.z_masked != 0;
    strip.z_written = s.z_written != 0;
    strip.blend_disabled = s.blend_disabled != 0;
    strip.surface = s.surface;
    strip.previous_parent = s.previous_parent;
    strip.uv_motion.enabled = s.uv_enabled != 0;
    strip.uv_motion.amplitude = std::bit_cast<float>(s.uv_amplitude);
    strip.uv_motion.phase = s.uv_phase;
    strip.uv_motion.offset = {
        std::bit_cast<float>(s.uv_offset[0]), std::bit_cast<float>(s.uv_offset[1])
    };
    if (s.fogged != 0 && !fog_off) {
        // UpdateViewContext's terms (renderer/world/fog.h): the slope per integer unit is fog_mul
        // over the near plane, the offset fog_add.
        strip.fogged = true;
        strip.fog = {
            (1.0f / renderer::world::kNear) * std::bit_cast<float>(s.fog_mul),
            std::bit_cast<float>(s.fog[0]),
            std::bit_cast<float>(s.fog[1]),
            std::bit_cast<float>(s.fog[2])
        };
        strip.fog_colour = s.fog_colour;
    }
    if (s.upload_count != 0) {
        strip.uploads = uploads;
        strip.upload_count = static_cast<int>(s.upload_count);
    }
    return strip;
}

// What the walk finds, kept in the tick's lists (display_list::parse's Out).
struct ListOut {
    std::vector<std::uint8_t>& packets;
    std::vector<renderer::EffectVertex>& strip_vertices;
    std::vector<renderer::EffectStrip>& strip_list;
    std::vector<renderer::ImageUpload>& uploads;
    std::vector<QuadMark>& quad_marks;
    std::vector<State::MarkedMobys>& marked_mobys;
    const std::vector<display_list::Run>& runs;
    bool coverage = false;
    bool fog_off = false;

    // An image sent: where its bytes are in `gif` (pieces), and its upload once a strip took it.
    struct Sent {
        display_list::Image image;
        std::size_t first_piece = 0, piece_count = 0;
        std::uint32_t bytes = 0;
        std::optional<renderer::ImageUpload> taken;
    };

    std::vector<Sent> images;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> pieces;
    TakenImages taken_images;  // the strips' images in `uploads`
    std::array<display_list::Vertex, display_list::kMostStripVertices> vertices{};
    display_list::Strip pending;

    void gif(const std::uint8_t* bytes, std::uint32_t n) {
        packets.insert(packets.end(), bytes, bytes + n);
    }

    std::uint64_t gif_size() const { return packets.size(); }

    void quad_mark(std::uint32_t marker, std::uint64_t test, std::uint64_t zbuf, bool zbuf_seen) {
        quad_marks.push_back({marker, test, zbuf, zbuf_seen});
    }

    void texture_mobys(std::uint32_t first, std::uint32_t count, bool narrow) {
        marked_mobys.push_back({first, count, narrow});
    }

    std::uint32_t start_image(const display_list::Image& image) {
        images.push_back({image, pieces.size(), 0, 0, std::nullopt});
        return static_cast<std::uint32_t>(images.size() - 1);
    }

    void fill(std::uint32_t image, std::uint64_t at, const std::uint8_t*, std::uint32_t bytes) {
        pieces.emplace_back(at, bytes);
        ++images[image].piece_count;
        images[image].bytes += bytes;
    }

    std::uint32_t image_bytes(std::uint32_t image) const { return images[image].bytes; }

    bool latest_image(std::uint32_t dbp, std::uint32_t& index) const {
        for (std::size_t i = images.size(); i-- > 0;) {
            if (images[i].image.dbp == dbp) {
                index = static_cast<std::uint32_t>(i);
                return true;
            }
        }
        return false;
    }

    // The image's bytes so far, the first time a strip takes it; the same upload each time after.
    void take_image(std::uint32_t index) {
        Sent& sent = images[index];
        if (!sent.taken) {
            renderer::ImageUpload upload;
            upload.dbp = sent.image.dbp;
            upload.dbw = sent.image.dbw;
            upload.dpsm = static_cast<std::uint8_t>(sent.image.dpsm);
            upload.width = sent.image.width;
            upload.height = sent.image.height;
            upload.data.reserve(sent.bytes);
            for (std::size_t i = 0; i < sent.piece_count; ++i) {
                const auto& [at, bytes] = pieces[sent.first_piece + i];
                upload.data.insert(
                    upload.data.end(), packets.begin() + at, packets.begin() + at + bytes
                );
            }
            sent.taken = std::move(upload);
        }
        taken_images.take(index);
    }

    display_list::Vertex* strip(const display_list::Strip& s, std::uint32_t) {
        pending = s;
        return vertices.data();
    }

    void strip_done() {
        const auto first = static_cast<std::uint32_t>(strip_vertices.size());
        strip_vertices.resize(first + pending.count);
        std::memcpy(
            strip_vertices.data() + first, vertices.data(), pending.count * sizeof(vertices[0])
        );
        const int taken_first = taken_images.strip([&](std::uint32_t index) {
            uploads.push_back(*images[index].taken);
            return static_cast<int>(uploads.size() - 1);
        });
        strip_list.push_back(effect_strip(pending, first, taken_first, fog_off));
    }

    std::uint32_t strips() const { return static_cast<std::uint32_t>(strip_list.size()); }

    void before_mobys(std::uint32_t from, std::uint32_t to) {
        for (std::uint32_t i = from; i < to; ++i) {
            strip_list[i].before_mobys = true;
        }
    }

    // Where the byte at `position` of the list's VIF data was in game memory (the scratchpad's as
    // 0x70000000 on).
    std::uint32_t origin(std::uint64_t position) const {
        for (const display_list::Run& run : runs) {
            if (position < run.bytes) {
                return run.address + static_cast<std::uint32_t>(position);
            }
            position -= run.bytes;
        }
        return 0;
    }

    bool covering() const { return coverage; }

    void program(std::uint32_t imm, const std::uint8_t* data, std::uint32_t n) {
        draw_coverage::program(imm, {data, n});
    }

    void unpack(
        std::uint32_t address, std::uint32_t vn, std::uint32_t vl, std::uint32_t count,
        std::uint64_t position, const std::uint8_t* data, std::uint32_t n
    ) {
        draw_coverage::unpack(address, vn, vl, count, origin(position), {data, n});
    }

    void start(
        std::uint32_t command, std::uint32_t imm, bool made, std::uint64_t alpha,
        std::uint64_t test, std::uint64_t tex0
    ) {
        draw_coverage::start(command, imm, made, alpha, test, tex0);
    }
};

// The 2D path of the list from `chain`, and what else the walk finds in it.
struct ListWalk {
    std::vector<std::uint8_t> gif;
    display_list::Found found;
};

ListWalk direct_packets(
    std::span<const std::uint8_t> ram,
    std::uint32_t chain,
    std::vector<renderer::EffectVertex>& strip_vertices,
    std::vector<renderer::EffectStrip>& strips,
    std::vector<renderer::ImageUpload>& uploads,
    std::vector<QuadMark>& quad_marks,
    std::vector<State::MarkedMobys>& texture_mobys
) {
    const ListMemory memory{ram};
    // The lists start with the room the last ones took: grown from nothing they doubled their way
    // to megabytes each tick, with a copy a doubling.
    thread_local std::size_t run_room = 0;
    thread_local std::size_t gif_room = 0;
    std::vector<display_list::Run> runs;
    runs.reserve(run_room);
    const bool whole = display_list::follow_chain(memory, chain, [&](const display_list::Run& run) {
        runs.push_back(run);
    });
    if (!whole) {
        static bool noted = false;
        if (!noted) {
            noted = true;
            log::warn("display list from {:#x} runs past {} bytes: a looping chain, cut", chain,
                      ram.size());
        }
    }
    run_room = runs.size();
    if (const std::optional<std::string> dump = env_string(env::Var::DumpVif)) {
        if (std::FILE* f = std::fopen(dump->c_str(), "wb")) {
            std::vector<std::uint8_t> bytes;
            for (const display_list::Run& run : runs) {
                bytes.resize(run.bytes);
                memory.read(bytes.data(), run.address, run.bytes);
                std::fwrite(bytes.data(), 1, bytes.size(), f);
            }
            std::fclose(f);
        }
    }

    ListWalk walk;
    walk.gif.reserve(gif_room);
    static const bool& strip_fog_off = stats::probe(
        "OPENRAC_STRIP_FOG_OFF", "reference: the effect strips drawn without the GS fog"
    );
    ListOut out{walk.gif, strip_vertices, strips, uploads, quad_marks, texture_mobys, runs};
    out.coverage = draw_coverage::armed();
    out.fog_off = strip_fog_off;
    thread_local std::array<std::uint8_t, display_list::kWindowBytes> window;
    display_list::Stream<ListMemory> stream(
        memory, runs.data(), static_cast<std::uint32_t>(runs.size()), window.data(),
        static_cast<std::uint32_t>(window.size())
    );
    walk.found = display_list::parse(stream, out);
    gif_room = walk.gif.size();
    return walk;
}

// The inverse of a view matrix (a rotation and a translation, column-major).
renderer::Mat4 rigid_inverse(const renderer::Mat4& m) {
    renderer::Mat4 r{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            r[4 * j + i] = m[4 * i + j];
        }
    }
    for (int i = 0; i < 3; ++i) {
        r[12 + i] = -(r[i] * m[12] + r[4 + i] * m[13] + r[8 + i] * m[14]);
    }
    r[15] = 1.0f;
    return r;
}

// The game mode word, as the game's front end names it (rac1: port/game/rac1/host/front_end.c); 6
// in the boot program is the flight between planets. 0 for a game without one.
std::uint32_t game_mode_address() {
    return openrac_game_front_end != nullptr ? openrac_game_front_end->game_mode : 0;
}

}  // namespace

// The generation the first native-quad marker in a 2D list names (ui_quad): an A+D write of
// kUiQuadMarker to the NOP register. None when the list has no marker.
std::optional<std::uint32_t> marker_generation(std::span<const std::uint8_t> packets) {
    // A list in play is tens of thousands of bytes without a marker: the marker's two bytes are
    // looked for where they lie, and a doubleword read whole where they are found.
    constexpr auto low = static_cast<std::uint8_t>(renderer::GifInterpreter::kUiQuadMarker & 0xFF);
    constexpr auto high = static_cast<std::uint8_t>(renderer::GifInterpreter::kUiQuadMarker >> 8);
    const std::uint8_t* const bytes = packets.data();
    for (std::size_t at = 0; at + 9 <= packets.size(); at += 8) {
        if (bytes[at + 7] != high || bytes[at + 6] != low || bytes[at + 8] != 0x7F) {
            continue;
        }
        const auto value = byte_order::read_little_endian<std::uint64_t>(bytes + at);
        return static_cast<std::uint32_t>(value >> 24) & 0x3F;
    }
    return std::nullopt;
}

namespace {

// A tick's list walked: its 2D path and its strips' vertices (the walk's own, or the rooms the
// list SPU wrote them to), its strips and marks, and the generation its first native-quad marker
// names (marker_generation).
struct WalkedList {
    std::vector<std::uint8_t> gif_store;
    std::vector<renderer::EffectVertex> vertex_store;
    std::span<const std::uint8_t> gif;
    std::span<const renderer::EffectVertex> strip_vertices;
    std::vector<renderer::EffectStrip> strips;
    std::vector<QuadMark> quad_marks;
    std::vector<renderer::ImageHash> image_hashes;  // of the images the walk hashed (the SPU's)
    display_list::Found found;
    std::optional<std::uint32_t> named;
    bool in_rooms = false;
};

#if defined(__lv2ppu__)

namespace cell = scene::cell;

// The list the game sent last (display_list_sent), and whether the list SPU has it to walk.
struct SentList {
    std::uint32_t chain = 0;
    bool queued = false;
};

SentList g_sent_list;

// OPENRAC_LIST_CHECK: the PPU's own walk of the list sent, made as it was sent, for the tick that
// shows the list to compare the SPU's with.
struct CheckedList {
    bool walked = false;
    ListWalk walk;
    std::vector<renderer::EffectVertex> strip_vertices;
    std::vector<renderer::EffectStrip> strips;
    std::vector<renderer::ImageUpload> uploads;
    std::vector<QuadMark> quad_marks;
    std::vector<State::MarkedMobys> texture_mobys;
};

CheckedList g_checked_list;

const bool& list_check() {
    static const bool& check = stats::probe(
        "OPENRAC_LIST_CHECK",
        "reference: each display list the list SPU walks walked by the PPU too, and compared"
    );
    return check;
}

// Compares the SPU's walk with the PPU's of the same list (CheckedList). `uploads` and
// `texture_mobys`: what the SPU's walk added, the uploads from `upload_base` of the tick's on.
void check_list(
    const WalkedList& walked,
    std::span<const renderer::ImageUpload> uploads,
    int upload_base,
    std::span<const State::MarkedMobys> texture_mobys
) {
    const CheckedList& ppu = g_checked_list;
    std::string differs;
    const auto differ = [&](const char* what) {
        differs += differs.empty() ? "" : ", ";
        differs += what;
    };
    if (walked.gif.size() != ppu.walk.gif.size()
        || std::memcmp(walked.gif.data(), ppu.walk.gif.data(), walked.gif.size()) != 0) {
        differ("the 2D path");
    }
    if (walked.strip_vertices.size() != ppu.strip_vertices.size()
        || std::memcmp(
               walked.strip_vertices.data(), ppu.strip_vertices.data(),
               walked.strip_vertices.size_bytes()
           ) != 0) {
        differ("the strips' vertices");
    }
    const auto same_strip = [&](const renderer::EffectStrip& a, const renderer::EffectStrip& b) {
        return a.previous_parent == b.previous_parent && a.first == b.first && a.count == b.count
               && a.clamp == b.clamp && a.tex0 == b.tex0 && a.tex1 == b.tex1 && a.alpha == b.alpha
               && a.test == b.test && a.upload_count == b.upload_count
               && (a.upload_count == 0 || a.uploads - upload_base == b.uploads)
               && a.surface == b.surface && a.uv_motion.enabled == b.uv_motion.enabled
               && std::bit_cast<std::uint32_t>(a.uv_motion.amplitude)
                      == std::bit_cast<std::uint32_t>(b.uv_motion.amplitude)
               && a.uv_motion.phase == b.uv_motion.phase
               && std::memcmp(&a.uv_motion.offset, &b.uv_motion.offset, sizeof a.uv_motion.offset)
                      == 0
               && a.fogged == b.fogged && std::memcmp(&a.fog, &b.fog, sizeof a.fog) == 0
               && a.fog_colour == b.fog_colour && a.before_mobys == b.before_mobys
               && a.z_masked == b.z_masked && a.z_written == b.z_written
               && a.blend_disabled == b.blend_disabled;
    };
    if (!std::ranges::equal(walked.strips, ppu.strips, same_strip)) {
        differ("the strips");
    }
    const auto same_upload = [](const renderer::ImageUpload& a, const renderer::ImageUpload& b) {
        return a.dbp == b.dbp && a.dbw == b.dbw && a.dpsm == b.dpsm && a.x == b.x && a.y == b.y
               && a.width == b.width && a.height == b.height && a.data == b.data;
    };
    if (!std::ranges::equal(uploads, ppu.uploads, same_upload)) {
        differ("the strips' images");
    }
    const auto same_mark = [](const QuadMark& a, const QuadMark& b) {
        return a.marker == b.marker && a.test == b.test && a.zbuf == b.zbuf
               && a.zbuf_seen == b.zbuf_seen;
    };
    if (!std::ranges::equal(walked.quad_marks, ppu.quad_marks, same_mark)) {
        differ("the quad marks");
    }
    const auto same_mobys = [](const State::MarkedMobys& a, const State::MarkedMobys& b) {
        return a.first == b.first && a.count == b.count && a.narrow == b.narrow;
    };
    if (!std::ranges::equal(texture_mobys, ppu.texture_mobys, same_mobys)) {
        differ("the marked mobys");
    }
    const display_list::Found& a = walked.found;
    const display_list::Found& b = ppu.walk.found;
    if (a.before_world != b.before_world || a.first_offscreen != b.first_offscreen
        || a.world_marker != b.world_marker || a.moby_marker != b.moby_marker) {
        differ("the marks' places");
    }
    if (walked.named != marker_generation(ppu.walk.gif)) {
        differ("the quads' generation");
    }
    static std::uint32_t lists = 0, differing = 0;
    ++lists;
    if (!differs.empty()) {
        ++differing;
        static log::Capped told(40);
        if (told()) {
            log::warn(
                "list check, frame {}: the SPU's walk differs from the PPU's in {} ({} and {} "
                "bytes of 2D path)",
                g->index, differs, walked.gif.size(), ppu.walk.gif.size()
            );
        }
    }
    if (lists % 600 == 0) {
        log::info("list check: {} lists walked by both, {} differing", lists, differing);
    }
}

// The walk of the list at `shown` as the list SPU left it (scene/cell/list_worker.h), when that
// is the list the game sent last and the SPU walked it whole: the 2D path and the vertices where
// the SPU wrote them, the rest from its log, kept as direct_packets keeps it. False when the walk
// is the PPU's to do.
bool rooms_list(
    std::uint32_t shown,
    WalkedList& walked,
    std::vector<renderer::ImageUpload>& tick_uploads,
    std::vector<State::MarkedMobys>& tick_texture_mobys
) {
    const SentList sent = std::exchange(g_sent_list, {});
    cell::ListRooms rooms;
    if (!sent.queued || !cell::wait_list(rooms)) {
        return false;
    }
    // The coverage notes and the dump read the list's VIF data, which only the PPU's walk has.
    const cell::ListOutcome& outcome = *rooms.outcome;
    if (sent.chain != shown || outcome.result != cell::kListWalked || outcome.whole == 0
        || draw_coverage::armed() || env_string(env::Var::DumpVif)) {
        return false;
    }
    static const bool& strip_fog_off = stats::probe(
        "OPENRAC_STRIP_FOG_OFF", "reference: the effect strips drawn without the GS fog"
    );
    const std::span<const std::uint8_t> gif(rooms.gif, outcome.gif_bytes);
    std::vector<renderer::EffectStrip> strips;
    std::vector<QuadMark> quad_marks;
    std::vector<State::MarkedMobys> texture_mobys;
    std::vector<renderer::ImageUpload> uploads;  // each image the strips take, once
    std::vector<renderer::ImageUpload> taken;    // as the strips take them (TakenImages)
    std::vector<renderer::ImageHash> image_hashes;
    const int upload_base = static_cast<int>(tick_uploads.size());
    TakenImages taken_images;
    std::uint32_t first = 0;
    const std::uint8_t* at = rooms.log;
    const std::uint8_t* const end = at + outcome.log_bytes;
    // The next `bytes` of the log as a T, stepped over; false past the log's end.
    const auto body = [&](auto& value, std::size_t bytes) {
        if (static_cast<std::size_t>(end - at) < bytes) {
            return false;
        }
        std::memcpy(&value, at, sizeof value);
        at += bytes;
        return true;
    };
    bool whole = true;
    while (whole && at != end) {
        cell::ListRecord head;
        whole = body(head, sizeof head);
        if (!whole) {
            break;
        }
        switch (head.kind) {
        case cell::kRecordQuadMark: {
            cell::ListQuadMark mark;
            whole = body(mark, sizeof mark);
            quad_marks.push_back({mark.marker, mark.test, mark.zbuf, mark.zbuf_seen != 0});
            break;
        }
        case cell::kRecordMobys: {
            cell::ListMobys mobys;
            whole = body(mobys, sizeof mobys);
            texture_mobys.push_back({mobys.first, mobys.count, mobys.narrow != 0});
            break;
        }
        case cell::kRecordUpload: {
            display_list::Image image;
            whole = body(image, cell::list_body_bytes(sizeof image));
            renderer::ImageUpload upload;
            upload.dbp = image.dbp;
            upload.dbw = image.dbw;
            upload.dpsm = static_cast<std::uint8_t>(image.dpsm);
            upload.width = image.width;
            upload.height = image.height;
            for (std::uint32_t i = 0; whole && i < head.a; ++i) {
                cell::ListPiece piece;
                whole = body(piece, sizeof piece) && piece.at <= gif.size()
                        && piece.bytes <= gif.size() - piece.at;
                if (whole) {
                    const auto bytes = gif.subspan(piece.at, piece.bytes);
                    upload.data.insert(upload.data.end(), bytes.begin(), bytes.end());
                }
            }
            uploads.push_back(std::move(upload));
            break;
        }
        case cell::kRecordTake:
            whole = head.a < uploads.size() && !taken_images.full();
            if (whole) {
                taken_images.take(head.a);
            }
            break;
        case cell::kRecordStrip: {
            display_list::Strip strip;
            whole = body(strip, cell::list_body_bytes(sizeof strip));
            const int taken_first = taken_images.strip([&](std::uint32_t upload) {
                taken.push_back(uploads[upload]);
                return upload_base + static_cast<int>(taken.size() - 1);
            });
            strips.push_back(effect_strip(strip, first, taken_first, strip_fog_off));
            first += strip.count;
            break;
        }
        case cell::kRecordImage: {
            cell::ListImage image;
            whole = body(image, sizeof image) && image.at <= gif.size()
                    && (image_hashes.empty() || image_hashes.back().at < image.at);
            image_hashes.push_back(
                {image.at, image.bytes,
                 {image.hash[0], image.hash[1], image.hash[2], image.hash[3]}}
            );
            break;
        }
        case cell::kRecordBeforeMobys:
            whole = head.a <= head.b && head.b <= strips.size();
            for (std::uint32_t i = head.a; whole && i < head.b; ++i) {
                strips[i].before_mobys = true;
            }
            break;
        default:
            whole = false;
            break;
        }
    }
    if (!whole || first != outcome.vertex_count) {
        static log::Capped told(10);
        if (told()) {
            log::warn("frame {}: the list SPU's log does not read whole; the PPU walks the list",
                      g->index);
        }
        return false;
    }
    walked.gif = gif;
    walked.strip_vertices = {
        reinterpret_cast<const renderer::EffectVertex*>(rooms.vertices), outcome.vertex_count
    };
    walked.strips = std::move(strips);
    walked.quad_marks = std::move(quad_marks);
    walked.image_hashes = std::move(image_hashes);
    walked.found = outcome.found;
    if (outcome.generation != cell::kNoGeneration) {
        walked.named = outcome.generation;
    }
    walked.in_rooms = true;
    if (g_checked_list.walked) {
        check_list(walked, taken, upload_base, texture_mobys);
    }
    tick_uploads.insert(
        tick_uploads.end(), std::make_move_iterator(taken.begin()),
        std::make_move_iterator(taken.end())
    );
    tick_texture_mobys.insert(tick_texture_mobys.end(), texture_mobys.begin(), texture_mobys.end());
    return true;
}

#endif

// The list at `shown` walked for the tick that shows it: by the list SPU where it has, else here.
// The images its strips take are added to `uploads`, the mobys it marks to `texture_mobys`.
WalkedList walked_list(
    std::span<const std::uint8_t> ram,
    std::uint32_t shown,
    std::vector<renderer::ImageUpload>& uploads,
    std::vector<State::MarkedMobys>& texture_mobys
) {
    WalkedList walked;
#if defined(__lv2ppu__)
    if (rooms_list(shown, walked, uploads, texture_mobys)) {
        return walked;
    }
#endif
    ListWalk walk = direct_packets(
        ram, shown, walked.vertex_store, walked.strips, uploads, walked.quad_marks, texture_mobys
    );
    walked.gif_store = std::move(walk.gif);
    walked.gif = walked.gif_store;
    walked.strip_vertices = walked.vertex_store;
    walked.found = walk.found;
    walked.named = marker_generation(walked.gif);
    return walked;
}

// Reads the window's events: the game's input from them, the window's own keys, the overlay's
// and the debug menu's, then the settings their menus changed. False once the window was closed.
bool read_window_events() {
    SDL_Event event;
    while (platform::poll_event(event)) {
        if (event.type == SDL_EVENT_QUIT) {
            return false;
        }
        const bool consumed = window_key(event) || debug_overlay::event(event)
                              || debug_menu::event(event, openrac_game_loaded_overlay());
        debug_overlay::camera_debug_event(event);
        if (consumed) {
            continue;  // the window's own keys; the debug overlay's; the port's debug menu (debug_menu.h)
        }
        g->input.handle_event(event);
    }
    apply_mouse_capture();
    // A controls file changed beside the game (the launcher) is applied within a second.
    g->controls.poll(static_cast<double>(SDL_GetTicks()) / 1000.0);
    g->input.update();
    // The controllers connected are remembered beside the controls, for the launcher.
    if (g->input.take_devices_changed()) {
        g->controls.remember(g->input.devices());
    }
    // The port's rows on the game's Video options page (options_menu.h), and the overlay's drawer
    // and menus: a changed one is applied. Before the debug menu, which adds its entry to the
    // Options list options_menu gives the game.
    const bool changed = options_menu::update(openrac_game_loaded_overlay());
    if (debug_overlay::take_settings_changed() || changed) {
        apply_settings();
    }
    debug_menu::update(openrac_game_loaded_overlay(), g->index);
    // A start or travel a mod asked for (interface 1.8), where the developer menu starts a level.
    mods::play_update();
    debug_overlay::meat_proxy_review_update();
    // A console's menus are the disc's: no entry or item of a mod's, and no Exit (mod_ui.h).
    if (!settings::kRetailOnly) {
        // The mods' entries go after the Planets entry debug_menu put in the same list (mod_menu.h).
        mod_menu::update(openrac_game_loaded_overlay());
        // The mods' items in the main menu and their pages of the game's widgets (mod_ui.h).
        mod_ui::update(openrac_game_loaded_overlay());
    }
    return true;
}

// Uses the world the game draws now: the level loaded (`level`, -1 the boot program), or one of
// the boot program's worlds.
int world_to_draw(std::span<const std::uint8_t> ram, int level) {
    if (openrac_game_flight != nullptr) {
        if (const int flight = openrac_game_flight(); flight >= 0) {
            return -2 - flight;
        }
    }
    // The boot program's worlds: the flight between planets (game mode 6), else the title world.
    // A flight between planets also plays inside a planet's program. The game draws it by the ship's
    // state (dispatch_game_state_update): the planet in the take-off (0), the landing (8) and while
    // the ship leaves along its path (3, 7); space only in state 4 (DrawSpaceFlightFrame), whose
    // world is the flight world's. The mode there is the level's own copy of the word
    // (openrac_game_mode), not the boot program's.
    int world = openrac_game_has_level(level)            ? level
                : word_at(ram, game_mode_address()) == 6 ? -2
                                                         : -1;
    std::uint32_t level_mode = 0xFFFFFFFFu;
    if (world >= 0 && openrac_game_front_end != nullptr && openrac_game_front_end->ship_state != 0
        && openrac_game_mode != nullptr && openrac_game_mode(&level_mode) != 0 && level_mode == 6) {
        const std::uint32_t ship = word_at(ram, openrac_game_front_end->ship_state);
        if (ship == 4) {
            world = -2;
        }
    }
    return world;
}

// Uses the requested world after graphics ownership returns.
void use_world(std::span<const std::uint8_t> ram, int level) {
    const int world = world_to_draw(ram, level);
    use_level(world);
    // The flight between planets plays while the game reads the next level from the disc; its
    // number is already the level word's. Its files are read meanwhile, not after the flight.
    if (world == -2 && openrac_game_front_end != nullptr && openrac_game_front_end->level != 0) {
        const std::uint32_t next = word_at(ram, openrac_game_front_end->level);
        if (next < static_cast<std::uint32_t>(openrac_game_front_end->levels)) {
            preload_level(static_cast<int>(next));
        }
    }
}

// Puts the camera the game's world renderers drew with this tick into `state`, if they ran.
void copy_world_camera(host::GameState& state) {
    if (g->world_camera) {
        state.camera_position = g->world_camera->camera_position;
        state.forward = g->world_camera->forward;
        state.left = g->world_camera->left;
        state.up = g->world_camera->up;
        state.tan_half_fov_x = g->world_camera->tan_half_fov_x;
        state.tan_half_fov_y = g->world_camera->tan_half_fov_y;
        state.fog_colour = g->world_camera->fog_colour;
        state.fog_near = g->world_camera->fog_near;
        state.fog_far = g->world_camera->fog_far;
        state.fog_near_f = g->world_camera->fog_near_f;
        state.fog_far_f = g->world_camera->fog_far_f;
        state.background_colour = g->world_camera->background_colour;
        state.moby_view = g->world_camera->moby_view;
        // A level's world under a menu's moby context: its mobys, not the menu's in the globals.
        if (g->world_under_menu && g->world_camera_mobys) {
            state.mobys = g->world_camera->mobys;
            state.moby_gates.clear();  // read with the globals' mobys, not these
            state.nanotech_orbs = g->world_camera->nanotech_orbs;
        }
    }
}

// Consumes the camera only when committing the captured tick.
void take_world_camera(host::GameState& state) {
    copy_world_camera(state);
    g->world_camera.reset();
    g->world_under_menu = false;
}

// Logs the camera this tick is drawn from (OPENRAC_CAM_LOG). `world_ran`: the game's world
// renderers ran this tick.
void log_camera(const host::GameState& state, bool world_ran) {
    // OPENRAC_CAM_LOG: the camera each frame is drawn from (position, forward, up), in the log.
    static const bool& cam_log =
        stats::probe("OPENRAC_CAM_LOG", "the camera each tick is drawn from, in the log");
    if (cam_log) {
        log::info(
            "cam {} {:.3f} {:.3f} {:.3f} f {:.4f} {:.4f} {:.4f} u {:.4f} {:.4f} {:.4f} world {}",
            g->index,
            state.camera_position[0],
            state.camera_position[1],
            state.camera_position[2],
            state.forward[0],
            state.forward[1],
            state.forward[2],
            state.up[0],
            state.up[1],
            state.up[2],
            world_ran ? 1 : 0
        );
    }
}

// Reads where a scripted run is (g_route): the level, the game mode and when the player got
// control.
void follow_route(std::span<const std::uint8_t> ram, int level) {
    // The game mode (the loaded level's copy, or the boot program's word) and control (Route).
    std::uint32_t mode = 0;
    const bool in_level = openrac_game_has_level(level);
    if (!(in_level && openrac_game_mode != nullptr && openrac_game_mode(&mode) != 0)) {
        mode = game_mode_address() != 0 ? word_at(ram, game_mode_address()) : 0;
    }
    g_route.level = in_level ? level : -1;
    g_route.mode = static_cast<int>(mode);
    if (!skippable()) {
        g_route.skippable_from = -1;
    } else if (g_route.skippable_from < 0) {
        g_route.skippable_from = static_cast<std::int64_t>(g->index);
    }
    if (g_route.control < 0) {
        g_route.streak = in_level && mode == 0 ? g_route.streak + 1 : 0;
        if (g_route.streak >= kControlHold) {
            g_route.control = static_cast<std::int64_t>(g->index);
            log::info("control at frame {} (level {})", g->index, level);
        }
    }
}

// The OPENRAC_TRACE file, opened on first use (nullptr: no trace).
std::FILE* trace_file() {
    static std::FILE* trace = [] {
        const std::optional<std::string> path = env_string(env::Var::Trace);
        std::FILE* f = path && !path->empty() ? std::fopen(path->c_str(), "w") : nullptr;
        if (path && f == nullptr) {
            log::warn("OPENRAC_TRACE: cannot write {}", *path);
        }
        return f;
    }();
    return trace;
}

// The part of the last tick's trace line after "c" (the level onwards), which a kept picture
// repeats.
std::string g_trace_rest;

// Writes one line of OPENRAC_TRACE: the window frame and the frames since control, then `rest`.
void write_trace_line(std::FILE* trace, const std::string& rest) {
    std::string line = std::format(
        "{{\"f\":{},\"c\":{}",
        g->index,
        g_route.control < 0 ? std::string("null")
                            : std::to_string(static_cast<std::int64_t>(g->index) - g_route.control)
    );
    line += rest;
    std::fwrite(line.data(), 1, line.size(), trace);
    std::fflush(trace);  // a crash keeps every tick before it
}

// Writes this tick's line of OPENRAC_TRACE. `draws`: the layers the game drew (frame()).
void trace_tick(const host::GameState& state, std::uint32_t draws) {
    // OPENRAC_TRACE=FILE: one JSON line a window frame, for port/tools/regress
    // (docs/port/REGRESSION.md): f the window frame, c frames since control (null before), lv the
    // level (-1 the boot program), m the game mode, cam/fw the camera's position and forward row,
    // hp/hr/hs the hero's position, rotation and state, mb the live mobys, dr the layers the game
    // drew, k 1 on a frame that kept the last picture (trace_kept).
    if (std::FILE* trace = trace_file()) {
        const auto num = [](float v) {
            return std::isfinite(v) ? std::format("{:.4f}", v) : std::string("null");
        };
        const auto vec = [&](const float* v) {
            return std::format("[{},{},{}]", num(v[0]), num(v[1]), num(v[2]));
        };
        std::string line = std::format(
            ",\"lv\":{},\"m\":{},\"cam\":{},\"fw\":{}",
            g_route.level,
            g_route.mode,
            vec(state.camera_position.data()),
            vec(state.forward.data())
        );
        float hp[3]{}, hr[3]{};
        std::int32_t hs = 0;
        if (openrac_game_hero != nullptr && openrac_game_hero(hp, hr, &hs) != 0) {
            line += std::format(",\"hp\":{},\"hr\":{},\"hs\":{}", vec(hp), vec(hr), hs);
        }
        line += std::format(",\"mb\":{},\"dr\":{}", state.mobys.size(), draws);
        g_trace_rest = line;
        write_trace_line(trace, line + "}\n");
    }
}

// The trace line of a frame that kept the last picture (keep_picture): the last tick's values
// again, marked k. Without it a run ending on such a frame looked to the regress runner as if it
// stopped short of its route (Gaspar).
void trace_kept() {
    if (std::FILE* trace = trace_file(); trace != nullptr && !g_trace_rest.empty()) {
        write_trace_line(trace, g_trace_rest + ",\"k\":1}\n");
    }
}

// Whether a scripted run is over: OPENRAC_CONTROL_FRAMES frames after control.
bool run_over() {
    // OPENRAC_CONTROL_FRAMES=N: the run ends N frames after control (a route's length).
    static const std::int64_t control_frames = env::integer(env::Var::ControlFrames, -1);
    if (control_frames >= 0 && g_route.control >= 0
        && static_cast<std::int64_t>(g->index) >= g_route.control + control_frames) {
        log::info("{} frames after control: the run ends", control_frames);
        return true;
    }
    return false;
}

// Writes the game's main memory at the frame OPENRAC_DUMP_RAM names.
void dump_ram(std::span<const std::uint8_t> ram) {
    // OPENRAC_DUMP_RAM=FRAME: the game's active main memory at that frame, to ram_FRAME.bin.
    static const std::optional<std::uint64_t> dump_ram = env_frame(env::Var::DumpRam);
    if (dump_ram && g->index == *dump_ram) {
        const std::string path = std::format("ram_{}.bin", g->index);
        if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
            // The console's bytes in a row, a piece at a time.
            std::vector<std::uint8_t> piece(0x10000);
            for (std::size_t at = 0; at < ram.size(); at += piece.size()) {
                const std::size_t bytes = std::min(piece.size(), ram.size() - at);
                guest_memory::read_bytes(piece.data(), ram, at, bytes);
                std::fwrite(piece.data(), 1, bytes, f);
            }
            std::fclose(f);
            log::info("main memory written to {}", path);
        }
    }
}

// Logs the game's state for bring-up (OPENRAC_DEBUG, each 100 ticks): the level, the camera, the
// front end's words and the pad, the fog, the effects, the sky and the particles drawn.
void log_tick_state(
    std::span<const std::uint8_t> ram, const host::GameState& state, int level, std::uint32_t draws
) {
    log::info(
        "frame {}: level {}, camera {:.1f} {:.1f} {:.1f}, forward {:.2f} {:.2f} {:.2f}, "
        "fov {:.3f}, {} mobys, layers drawn {:#x}",
        g->index,
        level,
        state.camera_position[0],
        state.camera_position[1],
        state.camera_position[2],
        state.forward[0],
        state.forward[1],
        state.forward[2],
        state.tan_half_fov_y,
        state.mobys.size(),
        draws
    );
    if (const openrac_front_end* fe = openrac_game_front_end) {
        // The first pad's block: +0x100 the sticks, +0x194 its socket, +0x198 its state,
        // +0x1A0 the buttons held, +0x1A4 the raw word.
        // The level's own game mode (openrac_game_mode: rac1's level copy of its mode word, 6 in
        // the ship's landing, 2 in a cutscene, 0 in play), or -1 outside a level.
        std::uint32_t level_mode = 0xFFFFFFFFu;
        if (openrac_game_mode == nullptr || openrac_game_mode(&level_mode) == 0) {
            level_mode = 0xFFFFFFFFu;
        }
        log::info(
            "  mode {} level mode {} dialog kind {} step {} level word {} title exit {} pad {:#x}",
            static_cast<int>(word_at(ram, fe->game_mode)),
            static_cast<int>(level_mode),
            static_cast<int>(word_at(ram, fe->dialog)),
            static_cast<int>(word_at(ram, fe->dialog + 0x1C)),
            static_cast<int>(word_at(ram, fe->level)),
            static_cast<int>(word_at(ram, fe->title_exit)),
            word_at(ram, fe->pad + 0x1A4)
        );
        float axes[4]{};
        guest_memory::read_numbers(axes, ram, fe->pad + 0x100, 4);
        log::info(
            "  pad socket {} state {} held {:#x}, right {:.3f} {:.3f}, left {:.3f} {:.3f}",
            word_at(ram, fe->pad + 0x194),
            word_at(ram, fe->pad + 0x198),
            word_at(ram, fe->pad + 0x1A0),
            axes[0],
            axes[1],
            axes[2],
            axes[3]
        );
    }
    log::info(
        "  fog colour {:.0f} {:.0f} {:.0f}, depth {:.0f} to {:.0f}, F {:.0f} to {:.0f}",
        state.fog_colour[0] * 255,
        state.fog_colour[1] * 255,
        state.fog_colour[2] * 255,
        state.fog_near,
        state.fog_far,
        state.fog_near_f,
        state.fog_far_f
    );
    if (state.moby_view) {
        // How many of the live mobys MobyProc's distance test leaves undrawn, and fades.
        std::size_t culled = 0, fading = 0;
        for (const host::LiveMoby& m : state.mobys) {
            if (m.address + 0x100 > ram.size()) {
                continue;
            }
            const auto fade = g->profile->moby_distance_fade(ram, m.address, state);
            culled += fade ? 0 : 1;
            fading += fade && *fade < 0x80 ? 1 : 0;
        }
        log::info(
            "  moby draw cap {} units, near plane {:.0f}: {} of {} mobys beyond their draw "
            "distance, {} fading",
            state.moby_view->draw_cap,
            state.moby_view->near_plane,
            culled,
            state.mobys.size(),
            fading
        );
    }
    static const std::optional<std::uint64_t> fx_dump = env_frame(env::Var::FxDump);
    if (fx_dump && g->index >= *fx_dump && g->index < *fx_dump + 100) {
        for (const renderer::EffectQuad& e : g->effects) {
            log::info(
                "    quad {:.1f} {:.1f} {:.1f} {:.2f} | {:.1f} {:.1f} {:.1f} | "
                "{:.1f} {:.1f} {:.1f} | {:.1f} {:.1f} {:.1f} rgba {:#x} "
                "st {:.2f},{:.2f} {:.2f},{:.2f} tex0 {:#x} alpha {:#x} clamp {:#x}",
                e.corner[0][0],
                e.corner[0][1],
                e.corner[0][2],
                e.corner[0][3],
                e.corner[1][0],
                e.corner[1][1],
                e.corner[1][2],
                e.corner[2][0],
                e.corner[2][1],
                e.corner[2][2],
                e.corner[3][0],
                e.corner[3][1],
                e.corner[3][2],
                e.rgba[0],
                e.st[0][0],
                e.st[0][1],
                e.st[3][0],
                e.st[3][1],
                e.tex0,
                e.alpha,
                e.clamp
            );
        }
    }
    if (!g->sky_sprites.empty()) {
        const auto& [r, tex0] = g->sky_sprites.front();
        // The sprite's record is the console's bytes, copied out of the game's memory (sky_sprite).
        const auto size = byte_order::read_little_endian<float>(r.data() + 0x1C);
        log::info(
            "  {} sky sprites; the first RGBA {:#x} size {:.3f} TEX0 {:#x} ALPHA {:#x}",
            g->sky_sprites.size(),
            r[4] | r[5] << 8 | r[6] << 16 | static_cast<std::uint32_t>(r[7]) << 24,
            size,
            tex0,
            r[3]
        );
    }
    if (!g->particles.empty()) {
        int kinds[4] = {0, 0, 0, 0};
        for (const State::Particle& p : g->particles) {
            kinds[p.record[1] & 3]++;
        }
        log::info(
            "  {} particles (sprites {}, flat {}, lines {}, ribbons {})",
            g->particles.size(),
            kinds[0],
            kinds[1],
            kinds[2],
            kinds[3]
        );
    }
    if (!g->effects.empty()) {
        const renderer::EffectQuad& e = g->effects.front();
        log::info(
            "  {} effect quads; the first at {:.1f} {:.1f} {:.1f}, "
            "TEX0 {:#x}, ALPHA {:#x}, RGBA {:#x}",
            g->effects.size(),
            e.corner[0][0],
            e.corner[0][1],
            e.corner[0][2],
            e.tex0,
            e.alpha,
            e.rgba[0]
        );
    }
    log::info(
        "  load stage {:#x} retries {} snd state {:#x}",
        word_at(ram, 0x0015EF48),
        word_at(ram, 0x0015EFBC),
        word_at(ram, word_at(ram, 0x001517D0) + 8) & 0xFFFF
    );
}

// Logs the mobys near the hero (OPENRAC_MOBY_LOG).
void log_mobys_near_hero(std::span<const std::uint8_t> ram, const host::GameState& state) {
    // OPENRAC_MOBY_LOG=N[:RADIUS]: every N ticks, the mobys within RADIUS game units of the hero
    // (default 20) in the log: class, address, state, mode bits, animation, position, the distance,
    // the collision radius and the update function, for seeing what an object is doing.
    static const std::optional<std::string_view> moby_log = env::value(env::Var::MobyLog);
    // N read as std::atoi read it, held to int's range, where atoi's answer was undefined.
    static const std::int64_t moby_every =
        std::min<std::int64_t>(env::read_integer(moby_log, 10, 0), std::numeric_limits<int>::max());
    if (moby_every > 0 && g->index % static_cast<std::uint64_t>(moby_every) == 0) {
        const std::size_t colon = moby_log->find(':');
        const float radius =
            colon != std::string_view::npos
                ? static_cast<float>(env::read_number(moby_log->substr(colon + 1), 0.0))
                : 20.0f;
        const host::LiveMoby* hero = nullptr;
        for (const host::LiveMoby& m : state.mobys) {
            if (m.class_id == 0) {
                hero = &m;
                break;
            }
        }
        for (const host::LiveMoby& m : state.mobys) {
            if (hero == nullptr || m.address + 0x100 > ram.size()) {
                continue;
            }
            const float dx = m.matrix[12] - hero->matrix[12], dy = m.matrix[13] - hero->matrix[13],
                        dz = m.matrix[14] - hero->matrix[14];
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (d > radius) {
                continue;
            }
            const auto b = [&](std::uint32_t field) { return byte_at(ram, m.address + field); };
            float sphere[4];
            guest_memory::read_numbers(sphere, ram, m.address, 4);
            const auto t = guest_memory::read<float>(ram, m.address + 0x54);
            log::info(
                "moby {} class {} at {:#x}: state {} mode {:#06x} seq {} frame {} t {:.2f} "
                "pos {:.2f} {:.2f} {:.2f} dist {:.2f} radius {:.2f} "
                "update {:#x} pvars {:#x} draw {} {} {:#x}",
                g->index,
                m.class_id,
                m.address,
                b(0x20),
                static_cast<unsigned>(guest_memory::read<std::uint16_t>(ram, m.address + 0x34)),
                b(0x52),
                b(0x50),
                t,
                m.matrix[12],
                m.matrix[13],
                m.matrix[14],
                d,
                sphere[3],
                word_at(ram, m.address + 0x74),
                word_at(ram, m.address + 0x78),
                b(0x30),
                b(0x31),
                static_cast<unsigned>(guest_memory::read<std::uint16_t>(ram, m.address + 0x32))
            );
        }
    }
}

// Returns the third light the moby program gives a moby from the point lights (Going Commando's
// MobyProc): the eight after the light bank's 16 sets, {colour, falloff, position, reach}, a light
// whose x and y are both 0 left out (0x2A51C8). Each light within reach of the moby's sphere
// centre (+0x00, units of 1/1024) gives its colour times 1 - distance / reach, from it towards the
// moby (0x2A5810). One is the light as it is, its colour at least 0; several are summed, the
// directions weighted by each colour's (r + g + b) x 0.332 and normalised (0x2A5960). Returns the
// colour (w 0) and world direction (w 0), or nothing when no light reaches the moby.
std::optional<std::array<float, 8>> moby_point_light(
    std::span<const std::uint8_t> ram, gaddr bank, std::uint32_t moby
) {
    constexpr std::uint32_t kPoints = 16 * 0x40;
    if (bank == 0 || bank + kPoints + 8 * 0x20 > ram.size() || moby + 0x10 > ram.size()) {
        return std::nullopt;
    }
    std::array<float, 4> centre;
    guest_memory::read_numbers(centre.data(), ram, moby, centre.size());
    std::array<float, 3> colour{}, direction{}, single{};
    int count = 0;
    for (std::uint32_t i = 0; i < 8; ++i) {
        const std::uint32_t at = bank + kPoints + i * 0x20;
        // x and y both 0, as bits: the light is left out before any of it is read as a float.
        if (guest_memory::read<std::uint64_t>(ram, at + 0x10) == 0) {
            continue;
        }
        std::array<float, 8> light;
        guest_memory::read_numbers(light.data(), ram, at, light.size());
        const float reach = light[7] * 1024.0f;
        std::array<float, 3> away{};
        float squared = 0.0f;
        for (int c = 0; c < 3; ++c) {
            away[c] = centre[c] - light[4 + c] * 1024.0f;
            squared += away[c] * away[c];
        }
        if (!(squared - reach * reach <= 0.0f) || squared <= 0.0f) {
            continue;
        }
        const float distance = std::sqrt(squared);
        const float weight = 1.0f - distance * (1.0f / 1024.0f / light[7]);
        const float luminance =
            (light[0] * weight + light[1] * weight + light[2] * weight) * 0.33203125f;
        for (int c = 0; c < 3; ++c) {
            colour[c] += light[c] * weight;
            single[c] = away[c] / distance;
            direction[c] += single[c] * luminance;
        }
        ++count;
    }
    if (count == 0) {
        return std::nullopt;
    }
    if (count == 1) {
        direction = single;
    }
    std::array<float, 8> out{};
    for (int c = 0; c < 3; ++c) {
        out[c] = std::max(colour[c], 0.0f);
    }
    const float length = std::sqrt(
        direction[0] * direction[0] + direction[1] * direction[1] + direction[2] * direction[2]
    );
    if (!(length > 0.0f) || !std::isfinite(length)) {
        return std::nullopt;
    }
    for (int c = 0; c < 3; ++c) {
        out[4 + c] = direction[c] / length;
    }
    return out;
}

// The live mobys of one tick, as pose_mobys reads them for keep_tick: each one drawn and its
// address and joints, the joint palette they index, the hero's shadow, and the mobys the game
// drew into a texture.

// "Draw distance: Original": ShrubProc's choice for the tick, from the camera the game's world
// renderers drew with (`world_ran`, not under a menu; read then, State::world_shrub_view); none to
// keep the last tick's, empty at any other step (the shrubs' distances alone, scaled:
// LevelScene::choose_scenery). Read at the end of the tick instead, the main menu's own camera
// culled every shrub of the title world (the tanks and lights by the hangar).
std::optional<std::vector<host::ShrubDraw>> shrub_draws(
    std::span<const std::uint8_t> ram, bool world_ran
) {
    if (!settings::get().original_draw_distance()) {
        return std::vector<host::ShrubDraw>{};
    }
    if (!world_ran) {
        return std::nullopt;
    }
    const profiling::Zone trace("Shrub draws");
    const int level = openrac_game_loaded_overlay();
    const std::uint64_t since = stats::game_part_clock();
    auto draws = g->profile->shrub_draws(
        ram, level, g->world_shrub_view ? *g->world_shrub_view : g->profile->shrub_view(ram, level)
    );
    stats::game_part("shrub draws", since);
    return draws;
}

// Captures the ties and shrubs as the game holds them, one per loaded instance
// (GameProfile::scenery_matrices), when the world ran this tick; none for a game that never moves
// them, or when the words do not point at as many records in memory.
std::optional<scene::GameScenery> scenery_matrices(
    std::span<const std::uint8_t> ram, bool world_ran, const host::GameState& state
) {
    const auto words = g->profile->scenery_matrices();
    if (!world_ran || (words[0] == 0 && words[1] == 0)) {
        return std::nullopt;
    }
    auto captured = capture_scenery(
        ram,
        words,
        state,
        settings::get().draw_distance_scale(),
        {g->level.instances[static_cast<std::size_t>(scene::Layer::Ties)].size(),
         g->level.instances[static_cast<std::size_t>(scene::Layer::Shrubs)].size()}
    );
    const auto& result = captured.scenery;
    const std::uint32_t tie_cap = captured.tie_cap;
    const float shrub_cap = captured.shrub_cap;
    std::optional<scene::Pvs::Mask> mask;
    if (occlusion_address() != 0) {
        if (const gaddr m = openrac_relocate_data(occlusion_address());
            m + sizeof(scene::Pvs::Mask) <= ram.size()) {
            mask.emplace();
            guest_memory::read_bytes(mask->data(), ram, m, mask->size());
        }
    }
    // Once a level: which visibility the culls use and the caps they read, for a player's log.
    static int logged_level = -100;
    if (logged_level != g->loaded) {
        logged_level = g->loaded;
        log::info(
            "level {}: scenery culls from the game's records: occlusion mask {}, {} ties, {} "
            "shrubs, {} terrain fragments; caps {} (ties) and {:.0f} (shrubs); draw distance {}",
            g->loaded,
            mask ? "read" : "unavailable",
            result.tie_hidden.size(),
            result.shrub_hidden.size(),
            result.terrain_occlusion.size(),
            tie_cap,
            shrub_cap,
            settings::get().draw_distance == 0 ? std::string("Unlimited")
                                               : std::format("{}%", settings::get().draw_distance)
        );
    }
    // OPENRAC_SCENERY_LOG: what the culls above leave out, every 100 ticks.
    static const bool& scenery_log = stats::probe(
        "OPENRAC_SCENERY_LOG", "the ties, shrubs and terrain the game's culls leave out"
    );
    if (scenery_log && g->index % 100 == 0) {
        const auto out = [](const std::vector<std::uint8_t>& v) {
            return std::count_if(v.begin(), v.end(), [](std::uint8_t b) { return b != 0; });
        };
        std::size_t seen_bits = 0, terrain_seen = 0;
        if (mask) {
            for (const std::uint8_t b : *mask) {
                seen_bits += static_cast<std::size_t>(std::popcount(b));
            }
        }
        for (std::size_t i = 0; i < result.terrain_occlusion.size(); ++i) {
            terrain_seen += (!mask || scene::Pvs::visible(*mask, result.terrain_occlusion[i]))
                                    && !(i < result.terrain_far.size() && result.terrain_far[i])
                                ? 1
                                : 0;
        }
        log::info(
            "scenery {}: mask {} of 1024 bits; ties {} of {} left out; shrubs {} of {} left out; "
            "terrain {} of {} fragments drawn; caps {} and {:.0f}; draw distance {}%",
            g->index,
            seen_bits,
            out(result.tie_hidden),
            result.tie_hidden.size(),
            out(result.shrub_hidden),
            result.shrub_hidden.size(),
            terrain_seen,
            result.terrain_occlusion.size(),
            tie_cap,
            shrub_cap,
            settings::get().draw_distance
        );
    }
    return std::move(captured.scenery);
}

// The palette room the last tick's mobys took (it grew by doubling, a copy each time).
std::size_t g_palette_room = 0;

// A moby's palette (`size` matrices; null with a size: every joint the identity) given slots in
// the scene's palette after those placed before it; a moby with none is drawn as stored.
void place_pose(
    const PoseJob& job,
    const assets::rac1::JointMatrix* pose,
    std::size_t size,
    TickMobys& mobys
) {
    if (size == 0) {
        return;
    }
    scene::Instance& instance =
        job.target ? mobys.target_mobys[job.index].instance : mobys.live[job.index];
    instance.palette = static_cast<int>(mobys.palette.size());
    if (!job.target) {
        mobys.joints[job.index] = job.joints;
    }
    for (int j = 0; j < job.joints; ++j) {
        // Columns: the images of the axes, then the translation, which the palette has in
        // packed units (the mesh is in packed units / 1024).
        scene::LevelScene::JointColumns c{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        if (pose != nullptr && static_cast<std::size_t>(j) < size) {
            const auto& f = pose[static_cast<std::size_t>(j)];
            for (int i = 0; i < 3; ++i) {
                c[4 * i + 0] = f[i][0];
                c[4 * i + 1] = f[i][1];
                c[4 * i + 2] = f[i][2];
                c[4 * i + 3] = 0.0f;
            }
            // A division by 1024, as a product: a power of two, so the same number.
            constexpr float kUnit = 1.0f / 1024.0f;
            c[12] = f[3][0] * kUnit;
            c[13] = f[3][1] * kUnit;
            c[14] = f[3][2] * kUnit;
            c[15] = 1.0f;
        }
        mobys.palette.push_back(c);
    }
}

// A moby's palette worked out on this processor.
std::vector<assets::rac1::JointMatrix> pose_here(
    std::span<const std::uint8_t> ram, const PoseJob& job
) {
    return job.keys ? scene::moby_palette(ram, job.address, *job.keys)
                    : scene::moby_palette(ram, job.address);
}

#ifdef __lv2ppu__
// The tick's poses given to the SPU (scene/cell/worker.h): false when there is none to give
// them to, or the game's pose layers keep records, which only the PPU reads.
bool queue_spu_poses(std::span<const std::uint8_t> ram, std::vector<PoseJob>& jobs) {
    namespace cell = scene::cell;
    if (!cell::worker_running() || scene::moby_layer_records()
        || jobs.size() > cell::kPoseTasks) {
        return false;
    }
    const std::uint32_t extra = scene::extra_joint_modifier_moby();
    std::size_t matrices = 0;
    for (PoseJob& job : jobs) {
        job.room = matrices;
        matrices += static_cast<std::size_t>(job.joints);
    }
    auto* const rooms = cell::pose_rooms(matrices);
    cell::PoseTask* const tasks = cell::pose_tasks();
    std::uint32_t count = 0;
    for (PoseJob& job : jobs) {
        if (extra != 0 && job.address == extra) {
            job.on_ppu = true;
            continue;
        }
        cell::PoseTask& task = tasks[count++];
        task = cell::PoseTask{};
        task.moby = job.address;
        task.room = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(rooms + job.room));
        task.joints = static_cast<std::uint32_t>(job.joints);
        if (job.keys) {
            task.flags = cell::kTaskKeysGiven | (job.keys->plain ? cell::kTaskPlain : 0);
            task.key_a = job.keys->a;
            task.key_b = job.keys->b;
            task.t = job.keys->t;
        }
    }
    return cell::queue_poses(count, ram);
}
#endif

#ifdef __lv2ppu__
// A pose the SPU was given placed as it left it: false when it left it to the PPU.
bool place_spu_pose(const PoseJob& job, std::uint32_t outcome, TickMobys& mobys) {
    namespace cell = scene::cell;
    const std::uint32_t matrices = cell::outcome_matrices(outcome);
    switch (cell::outcome_kind(outcome)) {
    case cell::kPosePosed:
        place_pose(job, cell::pose_rooms(0) + job.room, matrices, mobys);
        return true;
    case cell::kPoseIdentity:
        place_pose(job, nullptr, matrices, mobys);
        return true;
    case cell::kPoseEmpty:
        return true;
    default:
        return false;
    }
}
#endif

// The poses an SPU worked out for `mobys` given their slots, once it has done them; the ones it
// was not given, or left to the PPU, posed here. Before the game runs again: the poses are read
// from the game's memory as it was when they were asked for.
void complete_poses(std::span<const std::uint8_t> ram, TickMobys& mobys) {
    if (mobys.pending_poses.empty()) {
        return;
    }
    std::uint64_t since = stats::game_part_clock();
    // What the SPU made of each pose it was given, in order; none when it stopped answering.
    const std::uint32_t* outcomes = nullptr;
#ifdef __lv2ppu__
    outcomes = scene::cell::wait_poses();
#endif
    stats::game_part("pose wait", since);
    since = stats::game_part_clock();
    mobys.palette.reserve(g_palette_room);
    std::size_t task = 0;
    for (const PoseJob& job : mobys.pending_poses) {
#ifdef __lv2ppu__
        if (!job.on_ppu && outcomes != nullptr && place_spu_pose(job, outcomes[task++], mobys)) {
            continue;
        }
#endif
        const auto pose = pose_here(ram, job);
        place_pose(job, pose.data(), pose.size(), mobys);
    }
    (void)outcomes;  // read only where there is an SPU
    (void)task;
    mobys.pending_poses.clear();
    g_palette_room = mobys.palette.size();
    stats::game_part("pose slots", since);
}

// Reads the live mobys this tick: which are drawn, how (blend, light, colour, the camera they
// were drawn with) and in what pose, and the hero's shadow. Mobys the game drew but did not list
// are added to `state`. `world_ran`, `only_own_camera`: the world renderers ran this tick, and
// only mobys with a camera of their own were drawn without them; `under_menu`: that world is a
// level's under a menu (world_under_menu); `debug`: OPENRAC_DEBUG.
TickMobys pose_mobys(
    std::span<const std::uint8_t> ram,
    host::GameState& state,
    bool world_ran,
    bool only_own_camera,
    bool under_menu,
    bool debug
) {
    const profiling::Zone trace("Pose mobys");
    std::uint64_t pose_since = stats::game_part_clock();
    // Draw distance (settings.h) for MobyProc's distance test (host::moby_proc_distance_fade).
    if (state.moby_view) {
        state.moby_view->scale = settings::get().draw_distance_scale();
    }
    // Active distance at Match: the mobys the game leaves asleep loop their animation in the
    // picture (frontend/sleeping_mobys.h). Read from the game's memory, never written to it.
    const bool animate_sleeping = !settings::get().original_active_distance;
    if (g->sleeping_level != g->loaded || !animate_sleeping) {
        g->sleeping_mobys.reset();
        g->sleeping_level = g->loaded;
    }
    if (animate_sleeping) {
        std::vector<std::uint32_t> addresses;
        addresses.reserve(state.mobys.size());
        for (const host::LiveMoby& m : state.mobys) {
            addresses.push_back(m.address);
        }
        g->sleeping_mobys.tick(
            ram,
            addresses,
            {state.camera_position[0], state.camera_position[1], state.camera_position[2]},
            g->profile->moby_anim_fields(),
            world_ran && !under_menu
        );
    }

    // The live mobys, by class, each in the pose its animation fields give (scene/moby_pose.h):
    // its joint palette goes to the scene, which skins the class's mesh with it. OPENRAC_ANIM=0
    // draws every moby in its bind pose.
    static const bool animate = env::flag(env::Var::Anim);
    std::vector<scene::Instance> live;
    std::vector<std::uint32_t> live_addresses;
    std::vector<int> live_joints;
    std::vector<scene::LevelScene::JointColumns> palette;
    // With the room the last tick's took (each grew by doubling, a copy each time).
    thread_local std::size_t live_room = 0;
    live.reserve(live_room);
    live_addresses.reserve(live_room);
    live_joints.reserve(live_room);
    std::vector<renderer::ShadowCapsule> shadows;
    std::uint32_t shadow_moby = 0;
    scene::MobyShadowState shadow_state;
    std::vector<renderer::ShadowSet> shadow_sets;
    const bool every_shadow = g->profile->every_moby_casts_shadow();
    const bool game_shadows = kStencilShadowsDrawn && g->profile->shadow_directions() != 0;
    std::vector<Kept::TargetMoby> target_mobys;
    // The point lights' third light of each moby they reach, where the game lights mobys by them;
    // as many as the shader's moby_point_lights holds (mesh.vert).
    std::vector<std::array<float, 8>> point_lit;
    constexpr std::size_t kPointLitMobys = 32;
    const gaddr point_bank = g->profile->mobys_take_point_lights() && light_bank_address() != 0
                                 ? openrac_relocate_data(light_bank_address())
                                 : 0;

    std::vector<PoseJob> pose_jobs;
    std::array<std::optional<renderer::Vec3>, 2> water_hands{};
    // Mobys the game drew into a texture, and the ones it drew that are not in its list. The game
    // renders some mobys into a target the 2D layer then copies onto the screen: the vendor's item
    // and salesman screens (ReRAC interaction.md 9.3), the page menus' widgets (the 3D Ratchet and
    // the item previews, ReRAC menu_models.rs). It sets a zoom of 1.0 for them instead of the
    // frame's 0.63: a moby drawn with a wider tangent than the frame's goes into the texture at its
    // marker. The zoom does not reach the moby program's scales: drawn with it, the models sat at
    // the targets' edges at a third of their size, as ReRAC found too; they are drawn with the
    // frame's focal lengths (the frame camera's GameState::focal_x). A moby not in the list (the
    // vendor's own) is read from its address, with its bangles (GameProfile::add_moby); with the
    // frame's camera (the item's hologram over the vendor) it is drawn in the world.
    const std::size_t listed = state.mobys.size();
    std::unordered_map<std::uint32_t, const host::GameState*> into_texture;
    // Over a world drawn under a menu (`under_menu`): the menu's mobys, drawn on the screen at their
    // markers in the 2D path with their own cameras, after the world.
    std::unordered_map<std::uint32_t, const host::GameState*> on_screen;
    std::array<float, 2> frame_focal{};
    {
        const auto drawn = [&](std::uint32_t address) {
            return std::any_of(
                state.mobys.begin(), state.mobys.end(), [&](const host::LiveMoby& m) {
                    return m.address == address;
                }
            );
        };
        // A level's world under a menu is not the frame's camera: the menu's own cameras are
        // (frontend/menu_layers.h).
        std::vector<float> own_tans;
        own_tans.reserve(g->moby_cameras.size());
        for (const auto& [address, camera] : g->moby_cameras) {
            own_tans.push_back(camera.tan_half_fov_x);
        }
        const FrameZoom zoom = frame_zoom(world_ran && !under_menu, state.tan_half_fov_x, own_tans);
        if (zoom.camera == FrameZoom::kWorld) {
            frame_focal = {state.focal_x, state.focal_y};
        } else if (zoom.camera >= 0) {
            const host::GameState& narrowest =
                g->moby_cameras[static_cast<std::size_t>(zoom.camera)].second;
            frame_focal = {narrowest.focal_x, narrowest.focal_y};
        }
        // Mobys the 2D path drew with lists of their own (the last list read: Going Commando's is
        // a tick behind its mobys), into a narrow buffer (`narrow`) or anywhere.
        const auto marked = [&](std::uint32_t address, bool narrow) {
            return std::any_of(
                g->texture_mobys.begin(), g->texture_mobys.end(), [&](const State::MarkedMobys& m) {
                    return (m.narrow || !narrow) && address >= m.first
                           && address < m.first + m.count * 0x100u;
                }
            );
        };
        const bool narrow_buffers = g->profile->own_mobys_into_narrow_buffers();
        for (const auto& [address, camera] : g->moby_cameras) {
            OwnCameraLayer layer =
                narrow_buffers && marked(address, true) && frame_focal[0] > 0.0f
                    ? OwnCameraLayer::Texture
                    : own_camera_layer(
                          camera.tan_half_fov_x, zoom, frame_focal[0] > 0.0f, under_menu
                      );
            // A moby first drawn this tick, which the list (a tick behind) does not show yet: not
            // in the world this frame. Its layer is known from the next list. Placed in the world,
            // Fizzwidget showed for a frame as a head over the ship's canopy where level 0's closing
            // scene cuts to the cockpit; retail draws him only into the screen's buffer. Into the
            // texture it is drawn only at a marker, so it waits a frame.
            if (narrow_buffers && layer == OwnCameraLayer::World && !marked(address, false)) {
                layer = OwnCameraLayer::Texture;
            }
            switch (layer) {
                case OwnCameraLayer::Texture:
                    into_texture.emplace(address, &camera);
                    break;
                case OwnCameraLayer::Screen:
                    on_screen.emplace(address, &camera);
                    break;
                case OwnCameraLayer::World:
                    break;
            }
            if (!drawn(address)) {
                g->profile->add_moby(ram, address, state.mobys);
            }
        }
    }
    const auto hero_rig = read_hero_shadow_rig(
        openrac_game_front_end,
        g->loaded,
        g->scene.hero_shadow_enabled(),
        g->profile->shadow_directions() != 0
    );

    const bool inspect_bones = debug_overlay::picker_snapshot_needed();
#ifdef OPENRAC_LIGHT_AUTHORING
    auto attached_catalog =
        enhanced_graphics_available() ? enhanced::current_object_lights(g->level.game) : nullptr;
    if (attached_catalog && attached_catalog->objects.empty()) {
        attached_catalog.reset();
    }
#endif
    const bool free_camera = debug_overlay::free_camera_enabled();

    // Where the picture is the game's own (a console: its 4:3 frame from the camera as the game
    // left it, a frame a tick), a skinned moby the world's camera cannot see is left out, as the
    // scene's own test would leave it out of the picture after its pose was worked out: of some
    // 160 mobys Kerwan's draw distances pass, about 36 are in view. The scene tests the box of
    // the moby's sphere against the frustum; here the sphere, twice as large, against the four
    // sides opened a little, so nothing the scene would draw is left out.
    struct View {
        bool known = false;
        renderer::Vec3 eye{}, forward{}, left{}, up{};
        float sin_x = 0, cos_x = 1, sin_y = 0, cos_y = 1;

        bool hides(const std::array<float, 4>& sphere) const {
            if (!known || !(sphere[3] > 0.0f)) {
                return false;
            }
            const renderer::Vec3 c{sphere[0] - eye[0], sphere[1] - eye[1], sphere[2] - eye[2]};
            const auto along = [&](const renderer::Vec3& axis) {
                return c[0] * axis[0] + c[1] * axis[1] + c[2] * axis[2];
            };
            const float depth = along(forward);
            const float reach = 2.0f * sphere[3] + 0.5f;
            // Its distance outside a side's plane, at either hand, is more than its reach.
            return std::fabs(along(left)) * cos_x - depth * sin_x > reach
                   || std::fabs(along(up)) * cos_y - depth * sin_y > reach;
        }
    } view;

    if (settings::kRetailOnly && world_ran && !under_menu && !free_camera
        && state.tan_half_fov_x > 0.0f && state.tan_half_fov_y > 0.0f) {
        view.eye = state.camera_position;
        view.forward = state.forward;
        view.left = state.left;
        view.up = state.up;
        const float tan_x = state.tan_half_fov_x * 1.1f + 0.05f;
        const float tan_y = state.tan_half_fov_y * 1.1f + 0.05f;
        view.cos_x = 1.0f / std::sqrt(1.0f + tan_x * tan_x);
        view.sin_x = tan_x * view.cos_x;
        view.cos_y = 1.0f / std::sqrt(1.0f + tan_y * tan_y);
        view.sin_y = tan_y * view.cos_y;
        bool finite = true;
        for (const renderer::Vec3* v : {&view.eye, &view.forward, &view.left, &view.up}) {
            for (const float x : *v) {
                finite = finite && std::isfinite(x);
            }
        }
        view.known = finite;
    }
    stats::game_part("pose cameras", pose_since);
    pose_since = stats::game_part_clock();
    // The first half of a moby in game memory holds what the tests below read (its sphere, mode
    // and draw distance): asked for a few mobys ahead, with the moby's place in the list
    // (common/prefetch.h).
    constexpr std::size_t kAhead = 4;
    const host::MobyProcFar far_test = g->profile->moby_distance_is_moby_proc()
                                           ? host::MobyProcFar::of_view(state)
                                           : host::MobyProcFar{};
    // The mobys the loop takes, by their places in the list: all of them, or, where the state
    // has their gates (GameState::moby_gates), the ones the loop's first tests would not leave
    // out: a hidden one, one with a draw distance of 0 and one the far test culls are told here
    // from the gates, by the same tests, and neither their records nor their places in the list
    // are read. One the far test finds well within its reach, and the sides' test keeps, is
    // marked (kWhole): its fade is 0x80, as the profile's call would say of it.
    constexpr std::uint32_t kWhole = 0x80000000u;
    std::vector<std::uint32_t> order(state.mobys.size());
    {
        std::uint32_t* next = order.data();
        std::size_t first_ungated = 0;
        if (state.moby_gates.size() == listed) {
            first_ungated = listed;
#ifdef OPENRAC_LIGHT_AUTHORING
            const bool far_tells = false;  // a moby out of reach may still light what is seen
#else
            const bool far_tells = world_ran && far_test.usable() && !free_camera;
#endif
            const bool no_own_camera = g->moby_cameras.empty();
            const host::MobyGate* const gates = state.moby_gates.data();
            for (std::size_t i = 0; i < listed; ++i) {
                const host::MobyGate& gate = gates[i];
                if ((gate.mode & 0x81) != 0 || gate.draw_distance == 0) {
                    continue;
                }
                std::uint32_t whole = 0;
                if (far_tells
                    && (no_own_camera
                        || std::none_of(
                            g->moby_cameras.begin(), g->moby_cameras.end(),
                            [&](const auto& c) { return c.first == state.mobys[i].address; }
                        ))) {
                    const host::MobyProcFar::Reach reach = far_test.reach_of(
                        gate.sphere[0], gate.sphere[1], gate.sphere[2], gate.sphere[3],
                        gate.draw_distance
                    );
                    if (reach == host::MobyProcFar::Reach::Culled) {
                        continue;
                    }
                    if (reach == host::MobyProcFar::Reach::Whole) {
                        if (host::moby_beyond_the_sides(gate.sphere.data(), state)) {
                            continue;
                        }
                        whole = kWhole;
                    }
                }
                *next++ = static_cast<std::uint32_t>(i) | whole;
            }
        }
        for (std::size_t i = first_ungated; i < state.mobys.size(); ++i) {
            *next++ = static_cast<std::uint32_t>(i);
        }
        order.resize(static_cast<std::size_t>(next - order.data()));
    }
    for (std::size_t turn = 0; turn < order.size(); ++turn) {
        const std::size_t index = order[turn] & ~kWhole;
        const bool whole = (order[turn] & kWhole) != 0;
        if (turn + kAhead < order.size()) {
            const host::LiveMoby& ahead = state.mobys[order[turn + kAhead] & ~kWhole];
            prefetch(&ahead);
            if (ahead.address + 0x100 <= ram.size()) {
                prefetch(ram.data() + ahead.address);
            }
        }
        bool light_only = false;
        const host::LiveMoby& m = state.mobys[index];
        const bool extra = index >= listed;
        // Hidden (mode bits 0x81): MobyProc does not draw it (the parked ship while the landing one
        // comes down, Clank's spare parts, Umbris's water plates, whose wave grid is drawn instead).
        if (m.address + 0x36 <= ram.size() && (byte_at(ram, m.address + 0x34) & 0x81) != 0) {
            continue;
        }
        // A draw distance (+0x32) of 0: MobyProc's distance test never passes, so the game never draws
        // it. Volumes and blockers the levels place as mobys (Veldin's grey box behind the start, the
        // walls of Kalebo III's landing) are such: untextured, they showed as solid grey walls.
        if (!extra && m.address + 0x34 <= ram.size()
            && guest_memory::read<std::uint16_t>(ram, m.address + 0x32) == 0) {
            continue;
        }
        // Beyond its draw distance, or wholly behind the near plane: MobyProc does not draw it
        // (GameProfile::moby_distance_fade, which gives the fade of the ones it draws). Pokitaru
        // places two mobys of class 1161 with a turn of -5 pi, past the reach of the game's sine;
        // their rows come out thousands long and their spheres thousands of units away, so the
        // game never draws them, while drawn here they covered the sky in cyan. A moby the game
        // draws with a camera of its own (the menus', the vendor's) is not the world camera's to
        // cull or fade.
        const bool own_camera =
            std::any_of(g->moby_cameras.begin(), g->moby_cameras.end(), [&](const auto& c) {
                return c.first == m.address;
            });
        std::optional<std::uint8_t> distance_fade = std::uint8_t{0x80};
        if (!extra && world_ran && m.address + 0x34 <= ram.size() && !own_camera) {
            // Most of a level's mobys are far beyond their draw distances: those are told here,
            // by the test's own sums, without the profile's call (host::MobyProcFar). The freecam
            // flies away from the game's camera, whose depth and sides it is not: a moby behind
            // Ratchet is in its view. Kept by its draw distance from the game's camera in any
            // direction, the window's own view of the freecam culls the rest.
            if (whole) {
                // Told from its gate: within its reach by more than the fade's 16 units.
            } else if (far_test.usable() && !free_camera && m.address + 0x100 <= ram.size()
                       && far_test.culls(ram.data(), m.address)) {
                distance_fade = std::nullopt;
            } else if (free_camera) {
                distance_fade = host::moby_free_camera_reach(ram, m.address, state);
            } else if (state.moby_view && g->profile->keeps_game_draw_distance(m.class_id)) {
                host::GameState retail = state;
                retail.moby_view->scale = 1.0f;
                distance_fade = g->profile->moby_distance_fade(ram, m.address, retail);
            } else {
                distance_fade = g->profile->moby_distance_fade(ram, m.address, state);
            }
        }
        if (!distance_fade) {
#ifdef OPENRAC_LIGHT_AUTHORING
            // An unseen mesh may still carry a light whose sphere reaches visible receivers.
            const auto model = g->level.moby_classes.find(m.class_id);
            if (!attached_catalog || model == g->level.moby_classes.end()) {
                continue;
            }
            const auto key =
                enhanced::object_light_key(g->level, scene::Layer::Mobys, model->second.first);
            const auto lights = attached_catalog->objects.find(key);
            if (lights == attached_catalog->objects.end()
                || std::none_of(
                    lights->second.begin(), lights->second.end(), [](const auto& light) {
                        return light.enabled;
                    }
                )) {
                continue;
            }
            light_only = true;
#else
            continue;
#endif
        }
        if (only_own_camera
            && std::none_of(g->moby_cameras.begin(), g->moby_cameras.end(), [&](const auto& c) {
                   return c.first == m.address;
               })) {
            continue;
        }
        auto cls = g->level.moby_classes.find(m.model_class);
        if (cls == g->level.moby_classes.end() && !m.model_only) {
            cls = g->level.moby_classes.find(m.class_id);
        }
        if (cls == g->level.moby_classes.end()) {
            continue;
        }
        // Out of the camera's view (`view`): a skinned moby of the world's with the game's own
        // sphere for its bounds, as the scene bounds it (LevelScene::instance_bounds), and not the
        // hero or what he holds, which his shadow's pass draws from elsewhere.
        if (!extra && !own_camera && !light_only && animate && m.class_id != 0
            && !cls->second.second && g->level.overridden_models == 0
            && g->level.models[cls->second.first].joints > 0 && !hero_rig.owns(m.address)
            && !hero_rig.anchors(m.address, false) && view.hides(m.world_sphere)) {
            continue;
        }
        scene::Instance instance{cls->second.first, m.matrix, {1, 1, 1, 1}};
        instance.lighting_only = light_only;
        instance.gameplay_essential = g->profile->gameplay_essential(m.class_id);
        instance.occlusion = m.occlusion;
        if (extra || into_texture.contains(m.address)) {
            instance.occlusion = scene::Pvs::always;
        }
        // Authored bounds do not cover debug stand-ins or replacement meshes.
        if (!cls->second.second && g->level.overridden_models == 0) {
            instance.world_sphere = m.world_sphere;
        }
        // How MobyProc blends it (ReRAC's MobyBlend, from the game's moby draw). Its vertex alpha is
        // its alpha byte (+0x23) times its distance fade (GameProfile::moby_distance_fade: the last 16
        // units of its draw distance) >> 7. Mode bit 0x200 (+0x34) adds it; the fade below 0x80 or
        // mode bit 8 blends it with the fading alpha test (blend 3: Z written from As 0x08, so a
        // far moby comes in gradually instead of at once); else a vertex alpha below 0x80 blends it
        // at that alpha (the explosions' flashes start at 0x20..0x40 and fade out; a fireball can
        // be spawned below 0x80).
        if (m.address + 0x36 <= ram.size()) {
            const unsigned mode = guest_memory::read<std::uint16_t>(ram, m.address + 0x34);
            const unsigned fade = distance_fade.value_or(0x80);
            const unsigned alpha = (fade * byte_at(ram, m.address + 0x23)) >> 7;
            // Its shine distance (+0x73, 0x18 for a class with metal packets, 32 for the Gadgetron
            // logo) for the metal pass, in the tie-only `lights` slot as -1 - distance (mesh.vert).
            // Read only where the record reaches it, as the light word below is.
            const std::uint8_t shine =
                m.address + 0x74 <= ram.size() ? byte_at(ram, m.address + 0x73) : std::uint8_t{0};
            if (shine != 0) {
                instance.lights = -1 - static_cast<int>(shine);
            }
            if ((mode & 0x200) != 0) {
                instance.blend = 2;
                instance.tint[3] = static_cast<float>(alpha) / 128.0f;
            } else if (fade < 0x80 || (mode & 8) != 0) {
                instance.blend = 3;
                instance.tint[3] = static_cast<float>(alpha) / 128.0f;
            } else if (alpha < 0x80) {
                instance.blend = 1;
                instance.tint[3] = static_cast<float>(alpha) / 128.0f;
            }
        }
        // Its light word (+0x38: set 0, set 1, the cross-fade) and ambient colour (+0x3C), as
        // MobyProc reads them to light it.
        if (!g->level.light_sets.empty() && m.address + 0x100 <= ram.size()) {
            const auto light = guest_memory::read<std::uint32_t>(ram, m.address + 0x38);
            const auto ambient = guest_memory::read<std::uint32_t>(ram, m.address + 0x3C);
            instance.moby_light =
                {static_cast<float>(light & 0xFF),
                 static_cast<float>(light >> 8 & 0xFF),
                 static_cast<float>(light >> 16 & 0xFF) / 256.0f,
                 1.0f};
            // w: with mode bit 0x10, 1 + its glow word's RGB (+0x90 in Ratchet & Clank), which
            // MobyProc's glow list draws its glow packets in; 0 without (a 24-bit integer is exact
            // in a float).
            const std::uint32_t at = g->profile->moby_glow_word();
            const std::uint32_t glow =
                guest_memory::read<std::uint32_t>(ram, m.address + at) & 0xFFFFFFu;
            instance.moby_ambient =
                {static_cast<float>(ambient & 0xFF) / 128.0f,
                 static_cast<float>(ambient >> 8 & 0xFF) / 128.0f,
                 static_cast<float>(ambient >> 16 & 0xFF) / 128.0f,
                 (byte_at(ram, m.address + 0x34) & 0x10) != 0 ? static_cast<float>(glow) + 1.0f
                                                              : 0.0f};
            if (point_bank != 0 && point_lit.size() < kPointLitMobys) {
                if (const auto light = moby_point_light(ram, point_bank, m.address)) {
                    point_lit.push_back(*light);
                    instance.moby_light[0] += 256.0f * static_cast<float>(point_lit.size());
                }
            }
        }
        // Preserve explicit gameplay colour writes while that RGB is still
        // current. Countdown crates restore their saved colour between flashes;
        // once restored they automatically resume normal GI. No class whitelist.
        if (m.address + 0x3f <= ram.size()) {
            const unsigned colour = byte_at(ram, m.address + 0x3c)
                                    | byte_at(ram, m.address + 0x3d) << 8
                                    | byte_at(ram, m.address + 0x3e) << 16;
            if (g->scripted_moby_colours.matches(g->loaded, m.address, colour)) {
                instance.moby_light[3] = -1.0f;
            }
        }
        // Drawn by the game with a camera of its own: placed so the world's camera sees it where
        // that camera did (M' = V_world^-1 V_own M), as ReRAC draws the menu's frame objects.
        for (const auto& [address, camera] : g->moby_cameras) {
            if (into_texture.contains(m.address)) {
                break;
            }
            if (address == m.address && instance.moby_light[3] == 1.0f) {
                // One of the 2D layer's: in a picture wider than the game's it is cut at the game's
                // picture's sides (mesh.vert), where those parked beside the screen stay unseen.
                instance.moby_light[3] = 2.0f;
            }
            if (address == m.address) {
                instance.world_sphere = {};  // this object belongs to another camera's space
                instance.occlusion = scene::Pvs::always;
            }
            // Drawn on the screen with its own camera: not placed in the world's.
            if (address == m.address && on_screen.contains(m.address)) {
                break;
            }
            if (address == m.address
                && (camera.camera_position != state.camera_position
                    || camera.forward != state.forward)) {
                instance.matrix = renderer::multiply(
                    rigid_inverse(state.view()), renderer::multiply(camera.view(), instance.matrix)
                );
                break;
            }
        }
        bool attached_bones = false;
#ifdef OPENRAC_LIGHT_AUTHORING
        if (attached_catalog && !attached_catalog->objects.empty()) {
            const auto lights = attached_catalog->objects.find(
                enhanced::object_light_key(g->level, scene::Layer::Mobys, instance.model)
            );
            attached_bones =
                lights != attached_catalog->objects.end()
                && std::any_of(lights->second.begin(), lights->second.end(), [](const auto& light) {
                       return light.enabled && !light.bone.empty();
                   });
        }
#endif

        // Unweighted joints are needed only by bone attachments or explicit developer inspection.
        const auto& model = g->level.models[instance.model];
        const int joints =
            std::max(model.joints, (inspect_bones || attached_bones) ? int(model.bones.size()) : 0);
        if (debug && g->index % 100 == 0 && m.class_id == 0) {
            // The hero, for bring-up: where he is and what his animation fields and pose say.
            const auto pose = scene::moby_palette(ram, m.address);
            const auto b = [&](std::uint32_t field) { return byte_at(ram, m.address + field); };
            const auto t = guest_memory::read<float>(ram, m.address + 0x54);
            bool finite = !pose.empty();
            for (const auto& f : pose) {
                for (const auto& row : f) {
                    for (float x : row) {
                        finite = finite && std::isfinite(x) && std::fabs(x) < 1.0e6f;
                    }
                }
            }
            log::info(
                "  hero at {:#x}: position {:.2f} {:.2f} {:.2f}, scale {:.3f}, "
                "keys {}:{} -> {}:{} t {:.3f}, {} joints posed ({} in the mesh), {}, mode {:#x}",
                m.address,
                m.matrix[12],
                m.matrix[13],
                m.matrix[14],
                m.matrix[0],
                b(0x52),
                b(0x50),
                b(0x53),
                b(0x51),
                t,
                pose.size(),
                joints,
                finite ? "finite" : "NOT finite",
                static_cast<unsigned>(guest_memory::read<std::uint16_t>(ram, m.address + 0x34))
            );
        }
        // Its pose, evaluated after the loop with the others' on several threads.
        if (animate && joints > 0) {
            const bool target = into_texture.contains(m.address) || on_screen.contains(m.address);
            pose_jobs.push_back(
                {m.address, joints, target, target ? target_mobys.size() : live.size()}
            );
        }
        // Only world instances attach to water; menu and render-to-texture previews keep their poses.
        instance.floats_on_water = g->profile->floats_on_water(m.class_id)
                                   && instance.moby_light[3] < 1.5f
                                   && !into_texture.contains(m.address);
        if (const auto t = into_texture.find(m.address); t != into_texture.end()) {
            target_mobys.push_back({m.address, instance, *t->second});
            target_mobys.back().camera.focal_x = frame_focal[0];
            target_mobys.back().camera.focal_y = frame_focal[1];
            continue;
        }
        if (const auto t = on_screen.find(m.address); t != on_screen.end()) {
            target_mobys.push_back({m.address, instance, *t->second, true});
            continue;
        }
        const bool owned_by_hero = hero_rig.owns(m.address);
        // Keep the body fallback for games without an attachment callback or during state transitions.
        instance.hero_shadow_anchor = hero_rig.anchors(m.address, m.class_id == 0 && !extra);
        instance.hero_shadow_caster = (owned_by_hero || instance.hero_shadow_anchor)
                                      && openrac_game_has_level(g->loaded)
                                      && instance.moby_light[3] < 1.5f && instance.tint[3] > 0;
        instance.gameplay_essential |= owned_by_hero || instance.hero_shadow_anchor;
        live_joints.push_back(instance.palette >= 0 ? joints : 0);
        if (every_shadow && game_shadows && openrac_game_has_level(g->loaded) && animate && !extra
            && instance.moby_light[3] < 1.5f && instance.tint[3] > 0.0f) {
            const auto directions = OPENRAC_DATA(g->profile->shadow_directions());
            const auto cast =
                g->profile->shadow_slab_on_up_axis()
                    ? scene::moby_shadow_state_on_axis(ram, m.address, directions, state.view())
                    : scene::moby_shadow_state(ram, m.address, directions, state.view());
            if (cast.enabled) {
                // A sleeping moby's shadow takes the pose it is drawn in.
                const auto keys =
                    animate_sleeping ? g->sleeping_mobys.keys(ram, m.address) : std::nullopt;
                auto capsules = scene::moby_shadows(
                    ram, m.address, m.matrix, cast.scale, keys ? &*keys : nullptr
                );
                if (debug && g->index % 100 == 0) {
                    log::info(
                        "Moby shadow {:#x} class {}: {} proxies, slot {}, extrusion {:.2f} {:.2f} "
                        "{:.2f}, slab {:.3f}..{:.3f}, scale {:.3f}",
                        m.address,
                        m.class_id,
                        capsules.size(),
                        cast.direction_index,
                        cast.extrusion[0],
                        cast.extrusion[1],
                        cast.extrusion[2],
                        cast.heights[0],
                        cast.heights[1],
                        cast.scale
                    );
                }
                if (!capsules.empty()) {
                    shadow_sets.push_back(
                        {m.address, std::move(capsules), cast.extrusion, cast.heights}
                    );
                }
            }
        }
        if (!every_shadow && game_shadows && openrac_game_has_level(g->loaded) && animate
            && instance.hero_shadow_anchor && instance.moby_light[3] < 1.5f && instance.tint[3] > 0.0f) {
            const auto directions = OPENRAC_DATA(g->profile->shadow_directions());
            shadow_state = scene::moby_shadow_state(ram, m.address, directions, state.view());
            if (shadow_state.enabled) {
                shadows = scene::moby_shadows(ram, m.address, m.matrix, shadow_state.scale);
                shadow_moby = m.address;
            }
            if (debug && g->index % 100 == 0) {
                log::info(
                    "Hero shadow: {} proxies, slot {}, table {:#x}, "
                    "extrusion {:.2f} {:.2f} {:.2f}, slab {:.3f}..{:.3f}, scale {:.3f}",
                    shadows.size(),
                    shadow_state.direction_index,
                    directions,
                    shadow_state.extrusion[0],
                    shadow_state.extrusion[1],
                    shadow_state.extrusion[2],
                    shadow_state.heights[0],
                    shadow_state.heights[1],
                    shadow_state.scale
                );
            }
        }
        if (animate && instance.hero_shadow_anchor && g->game.starts_with("rac1-") && g->loaded == 1
            && enhanced_graphics_available() && settings::get().enhanced_graphics) {
            const auto pose = scene::moby_pose_matrices(ram, m.address);
            // Ratchet's two palm roots, identified by their finger children in the
            // extracted class-0 skeleton; joint 56 also carries the wrench attachment.
            constexpr std::array<unsigned, 2> palms{56, 76};
            for (unsigned hand = 0; hand < palms.size(); ++hand) {
                if (palms[hand] >= pose.size()) {
                    continue;
                }
                const auto& translation = pose[palms[hand]][3];
                const auto point = renderer::transform_point(
                    m.matrix,
                    {translation[0] / 1024.f, translation[1] / 1024.f, translation[2] / 1024.f}
                );
                if (std::all_of(point.begin(), point.end(), [](float value) {
                        return std::isfinite(value);
                    })) {
                    water_hands[hand] = point;
                }
            }
        }
        live.push_back(instance);
        live_addresses.push_back(m.address);
    }
    // The mods' props (interface 1.12): their meshes where the mods posed them, lit as a moby of the
    // level is, identified across frames by a key no game address takes.
    if (!only_own_camera && !under_menu) {
        const std::vector<mods::PropDraw> props = mods::props_drawn();
        for (std::size_t i = 0; i < props.size(); ++i) {
            const auto model =
                std::find_if(g->prop_models.begin(), g->prop_models.end(), [&](const auto& m) {
                    return m.first == props[i].mesh;
                });
            if (model == g->prop_models.end()) {
                continue;
            }
            renderer::Mat4 place = props[i].matrix;
            // Fixed to a moby's joint (interface 1.18, prop_attach): drawn only while that moby is,
            // at the joint's frame as the moby is drawn now, times the prop's offset there.
            if (props[i].attached_moby != 0) {
                const auto moby =
                    std::find_if(state.mobys.begin(), state.mobys.end(), [&](const auto& m) {
                        return m.address == props[i].attached_moby;
                    });
                if (moby == state.mobys.end()
                    || std::find(live_addresses.begin(), live_addresses.end(), moby->address)
                           == live_addresses.end()) {
                    continue;
                }
                const auto pose = scene::moby_pose_matrices(ram, moby->address);
                if (props[i].attached_joint < 0
                    || static_cast<std::size_t>(props[i].attached_joint) >= pose.size()) {
                    continue;
                }
                // Its rows are the images of the joint's axes, then its place in packed units.
                const auto& f = pose[static_cast<std::size_t>(props[i].attached_joint)];
                const renderer::Mat4 joint{
                    f[0][0],
                    f[0][1],
                    f[0][2],
                    0.0f,
                    f[1][0],
                    f[1][1],
                    f[1][2],
                    0.0f,
                    f[2][0],
                    f[2][1],
                    f[2][2],
                    0.0f,
                    f[3][0] / 1024.0f,
                    f[3][1] / 1024.0f,
                    f[3][2] / 1024.0f,
                    1.0f,
                };
                // The joint's frame in the world, its axes made unit again: the moby's own scale
                // (Ratchet's is about 0.15) stays out, so the offset and the prop's mesh are in the
                // game's units.
                renderer::Mat4 frame = renderer::multiply(moby->matrix, joint);
                for (int c = 0; c < 3; ++c) {
                    const float* axis = &frame[static_cast<std::size_t>(4 * c)];
                    const float length =
                        std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
                    if (length > 1e-6f) {
                        for (int r = 0; r < 3; ++r) {
                            frame[static_cast<std::size_t>(4 * c + r)] /= length;
                        }
                    }
                }
                place = renderer::multiply(frame, props[i].matrix);
                mods::prop_placed(props[i].id, place);  // where the mod's prop_frame finds it
            }
            scene::Instance instance{model->second, place, props[i].tint};
            instance.moby_light = {0.0f, 0.0f, 0.0f, 1.0f};
            instance.occlusion = scene::Pvs::always;
            instance.blend = props[i].blend;
            if (instance.blend != 0) {
                // A glow or a spark: drawn with the mobys' blended groups, no shadow.
                live.push_back(instance);
                live_addresses.push_back(0xFFFFFF00u + static_cast<std::uint32_t>(props[i].id));
                live_joints.push_back(0);
                continue;
            }
            // A prop casts the hero's kind of shadow (a board under his feet goes with his): in the
            // Enhanced shadow map as his equipment does, and, while the game draws his shadow, as
            // one capsule along the mesh's longer side, half its shorter side thick.
            instance.hero_shadow_caster = openrac_game_has_level(g->loaded);
            if (shadow_moby != 0 && model->second < g->level.models.size()) {
                const scene::Model& mesh = g->level.models[model->second];
                const renderer::Vec3 size{
                    mesh.max[0] - mesh.min[0], mesh.max[1] - mesh.min[1], mesh.max[2] - mesh.min[2]
                };
                // The mesh's up is its shortest side; the capsule runs along the longest.
                int along = 0, across = 0;
                for (int k = 1; k < 3; ++k) {
                    along = size[k] > size[along] ? k : along;
                }
                int up = along == 0 ? 1 : 0;
                for (int k = 0; k < 3; ++k) {
                    up = k != along && size[k] < size[up] ? k : up;
                }
                across = 3 - along - up;
                renderer::Vec3 a{}, b{};
                for (int k = 0; k < 3; ++k) {
                    a[k] = b[k] = 0.5f * (mesh.min[k] + mesh.max[k]);
                }
                const float radius = 0.5f * size[across];
                a[along] = mesh.min[along] + radius;
                b[along] = mesh.max[along] - radius;
                renderer::ShadowCapsule capsule;
                capsule.a = renderer::transform_point(place, a);
                capsule.b = renderer::transform_point(place, b);
                // The matrix's scale along the side the radius was measured on.
                const renderer::Vec3 o = renderer::transform_point(place, renderer::Vec3{});
                renderer::Vec3 unit{};
                unit[across] = 1.0f;
                const renderer::Vec3 u = renderer::transform_point(place, unit);
                const float scale = std::sqrt(
                    (u[0] - o[0]) * (u[0] - o[0]) + (u[1] - o[1]) * (u[1] - o[1])
                    + (u[2] - o[2]) * (u[2] - o[2])
                );
                capsule.radius_a = capsule.radius_b = radius * scale;
                capsule.segments_a = capsule.segments_b = 8;
                shadows.push_back(capsule);
            }
            live.push_back(instance);
            live_addresses.push_back(0xFFFFFF00u + static_cast<std::uint32_t>(props[i].id));
            live_joints.push_back(0);
        }
    }
    stats::game_part("pose instances", pose_since);
    pose_since = stats::game_part_clock();
    // The keys the port gives the mobys the game leaves asleep.
    if (animate_sleeping) {
        for (PoseJob& job : pose_jobs) {
            job.keys = g->sleeping_mobys.keys(ram, job.address);
        }
    }
    live_room = live.size();
    TickMobys mobys{
        std::move(live),
        std::move(live_addresses),
        std::move(live_joints),
        std::move(palette),
        std::move(shadows),
        shadow_moby,
        shadow_state,
        std::move(shadow_sets),
        std::move(target_mobys),
        water_hands,
        std::move(point_lit),
        std::nullopt,
        std::nullopt,
        {}
    };
    // The poses: each a pure function of the game's memory. On the PS3 an SPU works them out
    // while this thread reads the rest of the tick (complete_poses gives them their slots before
    // the tick is kept); elsewhere they are evaluated here, in parallel (the costliest part of
    // reading the scene, about 1.5 ms a tick for 180 mobys on a phone's fast core), and given
    // palette slots in the loop's order, as one thread gave them.
#ifdef __lv2ppu__
    const bool on_spu = queue_spu_poses(ram, pose_jobs);
#else
    constexpr bool on_spu = false;
#endif
    if (on_spu) {
        mobys.pending_poses = std::move(pose_jobs);
        stats::game_part("pose palettes", pose_since);
    } else {
        std::vector<std::vector<assets::rac1::JointMatrix>> poses(pose_jobs.size());
        parallel::for_each(pose_jobs.size(), [&](std::size_t i) {
            poses[i] = pose_here(ram, pose_jobs[i]);
        });
        stats::game_part("pose palettes", pose_since);
        pose_since = stats::game_part_clock();
        mobys.palette.reserve(g_palette_room);
        for (std::size_t k = 0; k < pose_jobs.size(); ++k) {
            place_pose(pose_jobs[k], poses[k].data(), poses[k].size(), mobys);
        }
        g_palette_room = mobys.palette.size();
        stats::game_part("pose slots", pose_since);
    }
    mobys.shrubs = shrub_draws(ram, world_ran && !under_menu);
    mobys.scenery = scenery_matrices(ram, world_ran && !under_menu, state);
    return mobys;
}

// Gives the scene this tick's fog and the lights as the game holds them.
void light_scene(std::span<const std::uint8_t> ram, const host::GameState& state) {
    g->scene.set_fog(
        state.fog_colour, state.fog_near, state.fog_far, state.fog_near_f, state.fog_far_f
    );
    // The light bank as the game holds it now (16 sets of 0x40 bytes; the executable's, each
    // level's copy elsewhere): the level loader fills it from the gameplay file, and the game changes
    // sets at run time (the page menus write set 14 for their frame mobys, fog zones the hero's).
    if (light_bank_address() != 0) {
        const gaddr bank = openrac_relocate_data(light_bank_address());
        if (bank + 16 * 0x40 <= ram.size()) {
            std::vector<float> sets(16 * 16);
            guest_memory::read_numbers(sets.data(), ram, bank, sets.size());
            g->scene.set_light_sets(sets);
            if (bank + 16 * 0x40 + 8 * 0x20 <= ram.size()) {
                std::array<float, 64> points{};
                guest_memory::read_numbers(points.data(), ram, bank + 16 * 0x40, points.size());
                g->scene.set_point_lights(points);
            }
        }
    }
    // The game's occlusion mask, which picks retail's fallback outside the baked grid.
    std::optional<scene::Pvs::Mask> occlusion;
    if (occlusion_address() != 0) {
        const gaddr mask = openrac_relocate_data(occlusion_address());
        if (mask + sizeof(scene::Pvs::Mask) <= ram.size()) {
            occlusion.emplace();
            guest_memory::read_bytes(occlusion->data(), ram, mask, occlusion->size());
        }
    }
    g->scene.set_game_pvs(occlusion);
}

// Keeps this tick's scene for the frames drawn until the next one (Kept), the last tick's as
// where they move from, and counts the tick.
void keep_tick(
    std::span<const std::uint8_t> ram,
    host::GameState&& state,
    std::uint32_t draws,
    TickMobys&& mobys
) {
    const profiling::Zone trace("Capture world");

    // What this tick drew, kept for the frames drawn until the next one (between): the scene
    // then moves from the last tick's camera and mobys to this one's.
    Kept& k = *g->kept;
    if (k.level != g->loaded) {
        k.has_state = false;
        k.live.clear();
        k.addresses.clear();
        k.joints.clear();
        k.shadows.clear();
        k.shadow_moby = 0;
        k.shadow_sets.clear();
        k.shrubs.clear();
        k.scenery = {};
        k.prev_scenery = {};
        k.level = g->loaded;
        // A new level's frames cost what they cost: the system forgets the last level's
        // (performance_hint.h).
        platform::workload_reset();
        g->water_impulses.clear();
    }
    const bool adjacent = g->index == k.frame + 1;
    // The last tick's state goes to its place whole (a level's 900 mobys are not copied), and
    // is this tick's again only once it is written below.
    k.prev_state = std::move(k.state);
    k.has_prev_state = k.has_state && adjacent;
    k.prev_matrices.clear();
    k.prev_spheres.clear();
    k.prev_poses.clear();
    // The spheres and the poses are read only for a picture between two ticks.
    const bool between = interpolating();
    for (std::size_t i = 0; adjacent && i < k.live.size() && i < k.addresses.size(); ++i) {
        k.prev_matrices.add(k.addresses[i], k.live[i].matrix);
        if (!between) {
            continue;
        }
        k.prev_spheres[k.addresses[i]] = k.live[i].world_sphere;
        if (i < k.joints.size() && k.joints[i] > 0 && k.live[i].palette >= 0) {
            k.prev_poses[k.addresses[i]] = {k.live[i].palette, k.joints[i]};
        }
    }
    k.prev_matrices.added();
    k.water_impulses.swap(g->water_impulses);
    g->water_impulses.clear();
    // Read by the enhanced water alone (enhanced/renderer): where there is none, the tick's
    // mobys are not gone through for their classes (0.12 ms of a PS3's tick on Kerwan).
    if (adjacent && k.has_state && enhanced_graphics_available()) {
        water_projectile_impulses(*g->profile, state.mobys, k.prev_state.mobys, k.water_impulses);
    }
    k.prev_palette = std::move(k.palette);
    k.prev_shadows = std::move(k.shadows);
    k.prev_shadow_moby = k.shadow_moby;
    k.prev_shadow_sets = std::move(k.shadow_sets);
    // A captured-pose gap has no valid one-tick interpolation endpoint.
    if (!adjacent) {
        k.prev_palette.clear();
        k.prev_shadows.clear();
        k.prev_shadow_moby = 0;
        k.prev_shadow_sets.clear();
    }
    k.shadows = std::move(mobys.shadows);
    k.shadow_moby = mobys.shadow_moby;
    k.prev_shadow_state = k.shadow_state;
    k.shadow_state = mobys.shadow_state;
    k.shadow_sets = std::move(mobys.shadow_sets);
    k.water_hands = mobys.water_hands;
    if (mobys.shrubs) {
        k.shrubs = std::move(*mobys.shrubs);
    }
    if (mobys.scenery) {
        k.prev_scenery = adjacent ? std::move(k.scenery.matrices)
                                  : std::array<std::vector<std::array<float, 12>>, 2>{};
        k.scenery = std::move(*mobys.scenery);
    }
    k.hero_airborne =
        g->profile->hero_state() != 0
            ? scene::hero_airborne(
                  ram, OPENRAC_DATA(g->profile->hero_state()), g->profile->hero_air_frames()
              )
            : std::nullopt;
    std::uint32_t mode = 0;
    // The level's mode while a real-time cutscene plays (the profile's). Movies bypass world
    // reconstruction.
    const auto cutscene_mode = g->profile->cutscene_mode();
    const bool has_mode = openrac_game_mode != nullptr && openrac_game_mode(&mode) != 0;
    k.cutscene = has_mode && cutscene_mode && mode == *cutscene_mode;
    // Both games report mode zero for normal play. Unknown modes retain the native lens.
    k.gameplay_camera = has_mode && mode == 0;
    // Kept whole, not copied (a level's 900 mobys): the tick reads it from here on.
    k.state = std::move(state);
    k.has_state = true;
    k.live = std::move(mobys.live);
    k.target_mobys = std::move(mobys.target_mobys);
    k.texture_variant = g->profile->texture_variant(ram);
    k.addresses = std::move(mobys.addresses);
    k.joints = std::move(mobys.joints);
    k.palette = std::move(mobys.palette);
    k.draws = draws;
    k.haze.clear();
    for (const mods::HazeDraw& h : mods::haze_drawn()) {
        k.haze.push_back({h.position[0], h.position[1], h.position[2], h.radius, h.strength});
    }
    k.has_camera =
        k.state.forward[0] != 0.0f || k.state.forward[1] != 0.0f || k.state.forward[2] != 0.0f;
    g->last_tick_menu =
        k.before_world >= 0x40000;  // the last tick's, read before this one's is kept
    k.frame = g->index++;
}

// The current tick's packet data is cheap to capture even when its world pose will be dropped.
struct TickPackets {
    // The 2D path and the strips' vertices: the tick's own (the stores), or the list SPU's rooms
    // (`in_rooms`: held for the tick that keeps them, scene/cell/list_worker.h).
    std::vector<std::uint8_t> packet_store;
    std::span<const std::uint8_t> packets;
    std::vector<renderer::ImageHash> image_hashes;
    std::vector<renderer::EffectVertex> strip_vertex_store;
    std::span<const renderer::EffectVertex> strip_vertices;
    bool in_rooms = false;
    std::vector<renderer::EffectStrip> strips;
    std::size_t before_world = 0;
    const std::vector<renderer::UiQuad>* named_quads = nullptr;
};

// Keeps this tick's 2D path (the display list's direct GIF data, from `chain` where the game
// sends it so, else the list the game's profile says is shown in the program `level`) and where its
// world goes in it. Returns the native quads its markers name, if they are still kept.
TickPackets capture_2d_path(
    std::span<const std::uint8_t> ram,
    std::uint32_t chain,
    int level,
    std::uint32_t draws,
    bool debug
) {
    TickPackets k;
    // OPENRAC_DUMP_DRAWS=N or N-M: the frames whose 2D draws are logged.
    static const std::optional<FrameRange> dump_at = env_frames(env::Var::DumpDraws);
    if (dump_at) {
        renderer::g_dump_draws = dump_at->holds(g->index);
    }
    if (renderer::g_dump_draws) {
        log::info("frame {}: the 2D path's draws", g->index);
    }
    // The 2D path: the frame's direct GIF data, drawn by the direct renderer.
    // RAC1 keeps two alternating list buffers and the sent list is one tick behind; Deadlocked
    // submits the title's list through VIF1 DMA without that RAC1 buffer-index convention, and
    // so does Going Commando: their profiles say so (sends_display_list).
    const bool sent_chain = g->profile->sends_display_list();
    const std::uint32_t shown = sent_chain ? chain : g->profile->shown_chain(ram, level);
    g->texture_mobys.clear();
    renderer::g_quads_sample_targets = g->profile->own_mobys_into_narrow_buffers();
    draw_coverage::begin_tick(level, g->index);
    WalkedList walk = walked_list(ram, shown, g->effect_uploads, g->texture_mobys);
    const std::vector<QuadMark>& quad_marks = walk.quad_marks;
    const auto at = [](std::uint64_t offset) {
        return offset == display_list::kNone ? SIZE_MAX : static_cast<std::size_t>(offset);
    };
    std::size_t before_world = at(walk.found.before_world);
    const std::size_t first_offscreen = at(walk.found.first_offscreen);
    const std::size_t world_marker = at(walk.found.world_marker);
    const std::size_t moby_marker = at(walk.found.moby_marker);
    // The effect quads the list marks (openrac_game_effect_quad_marker) take the TEST and ZBUF in
    // effect there: Going Commando's flight sparks and flames test alpha GEQUAL 0x60, and the
    // pixels that pass write Z. A list of this tick marks this tick's quads. Going Commando's list
    // is the last tick's (the game builds the next while one is sent), so it marks the last tick's
    // quads: each of this tick's takes the registers of the last tick's quads drawn with the same
    // TEX0, TEX1, CLAMP and ALPHA, when they all had the same (a quad new in this tick, or one whose
    // state the last tick drew with two TESTs, is drawn as before: no alpha test, no Z).
    std::size_t quads_marked = 0, marks_stale = 0;
    const auto apply = [&](renderer::EffectQuad& q, std::uint64_t test, std::uint64_t zbuf) {
        q.test = test;
        q.zbuf = zbuf;
        q.registers = test != 0;
        ++quads_marked;
    };
    const std::uint32_t generation = g->effect_generation & 0xFFF;
    const std::uint32_t last_generation = (g->effect_generation - 1) & 0xFFF;

    struct Registers {
        std::uint64_t test, zbuf;
        bool ambiguous;
    };

    std::map<std::array<std::uint64_t, 4>, Registers> by_state;
    for (const QuadMark& m : quad_marks) {
        const std::uint32_t index = m.marker & 0xFFFFF;
        const std::uint64_t zbuf = m.zbuf_seen ? m.zbuf : 0;
        if ((m.marker >> 20) == generation && index < g->effects.size()) {
            apply(g->effects[index], m.test, zbuf);
        } else if ((m.marker >> 20) == last_generation && index < g->effect_states_before.size()) {
            const auto [at, added] = by_state.try_emplace(
                g->effect_states_before[index], Registers{m.test, zbuf, false}
            );
            if (!added && (at->second.test != m.test || at->second.zbuf != zbuf)) {
                at->second.ambiguous = true;
            }
        } else {
            ++marks_stale;
        }
    }
    if (!by_state.empty()) {
        for (renderer::EffectQuad& q : g->effects) {
            const auto found = by_state.find({q.tex0, q.tex1, q.clamp, q.alpha});
            if (found != by_state.end() && !found->second.ambiguous) {
                apply(q, found->second.test, found->second.zbuf);
            }
        }
    }
    if (debug && marks_stale > 0) {
        log::info(
            "frame {}: {} effect quad marks name another tick's quads ({} applied)",
            g->index,
            marks_stale,
            quads_marked
        );
    }
    stats::gauge("effect quads marked", double(quads_marked));
    // The markers in a list index the quads of the tick that built it, and the list shown is the
    // one the last tick built (the game builds the next while this one is sent), one tick behind
    // the quads just recorded; FadeToBlack sends an old list again. Drawn with this tick's quads, a
    // marker named another quad whenever they changed, and the HUD (the bolts, the health, a
    // HelpDesk frame) and the menus flashed for a tick: the white flicker, and the palettes landing
    // on pixels that 8587dcfa held the last layer for. Each marker names its tick's generation
    // (ui_quad); the quads of the last four ticks that drew any are kept, and the list is drawn
    // with the ones it names.
    if (!g->ui_quads.empty()) {
        const std::uint32_t generation = g->ui_generation & 0x3F;
        g->ui_kept[generation & 3] = {generation, std::move(g->ui_quads)};
        ++g->ui_generation;
    }
    const std::vector<renderer::UiQuad>* named_quads = nullptr;
    if (const auto named = walk.named) {
        for (const auto& [generation, quads] : g->ui_kept) {
            if (generation == *named && !quads.empty()) {
                named_quads = &quads;
            }
        }
        if (debug && !named_quads) {
            log::info(
                "frame {}: the 2D list names the quads of generation {}, no longer kept; the last "
                "ones stand in",
                g->index,
                *named
            );
        }
    }
    // A store moved keeps its bytes where they are: the views stay on them.
    k.strip_vertices = walk.strip_vertices;
    k.strip_vertex_store = std::move(walk.vertex_store);
    k.strips = std::move(walk.strips);
    k.packets = walk.gif;
    k.packet_store = std::move(walk.gif_store);
    k.image_hashes = std::move(walk.image_hashes);
    k.in_rooms = walk.in_rooms;
    // Only a level's frame is ordered so: the boot program (title, main menu) starts VU1 programs
    // of its own before its 2D path, and draws its world natively, all of its 2D path after it.
    // A frame with mobys and no VU1 program in its chain (the vendor's menu: its frozen world, then
    // the vendor, which the port draws natively, then its screens rendered to textures and put on
    // the monitors): what comes before the first render to a texture is the picture under the mobys.
    // A level's frame whose terrain was drawn has the world's marker where it was (put by the
    // terrain pass, rac1/host/render_native.c): the split is there, or at a VU1 program started
    // before it. The first VU1 program alone was too fragile: the port's world renderers send
    // none, and the first is the world text's sprite pass (func_001F7B70), which runs only while
    // there is any. On Kerwan in play there was none: all of the 2D path, the HUD with it, was
    // taken as coming before the world and drawn under it. On Rilgar the split moved from frame
    // to frame, and the HUD and the sea's layers flickered.
    if (world_marker != SIZE_MAX) {
        before_world = std::min(before_world, world_marker);
    }
    if (before_world == SIZE_MAX && (draws & 0x10u) != 0) {
        before_world = first_offscreen;
    }
    // A game whose menus draw their mobys on the screen late in their 2D path (Going Commando's
    // Ship Shack: its frame saved to a texture first, then its panels, then the ship): what comes
    // before them is under them, wherever the first render to a texture was.
    if (moby_marker != SIZE_MAX && g->profile->own_mobys_split_the_2d()) {
        before_world = moby_marker;
    }
    // The flight between planets is drawn as the boot program draws it, also when it starts from a
    // planet whose level program is still loaded (world_to_draw: the flight's world): split there,
    // the planet's name was taken as coming before the world and the stars hid it.
    k.before_world = openrac_game_has_level(level) && world_to_draw(ram, level) >= 0
                         ? std::min(before_world, k.packets.size())
                         : 0;
    k.named_quads = named_quads;
    return k;
}

bool sends_image(std::span<const std::uint8_t> packets);

// Decides how this tick's frames start (frontend/tick_picture.h): the last frame standing, the last
// frame under the tick's 2D, or a cleared frame. `level`: the level program loaded.
void choose_repeat_frame(int level, bool debug) {
    Kept& k = *g->kept;
    const TickPicture picture = g->tick_pictures.choose(
        {k.draws,
         k.has_camera,
         openrac_game_has_level(level) != 0,
         k.packets.size(),
         k.before_world,
         g->frame.id() != 0,
         level}
    );
    // A movie's tick starts from a cleared frame: the game's picture before it does not show
    // around the movie.
    k.movie = g->movie_playing;
    g->repeat_frame = !k.movie && picture == TickPicture::Repeat;
    g->overdraw = !k.movie && picture == TickPicture::Overdraw;
    // The picture stands, but the chip still took the images the tick's list sent: kept, a block
    // the game sends once is there when a later tick draws from it.
    if (g->repeat_frame && g->hud && g->profile->repeated_ticks_send_images()
        && sends_image(k.packets)) {
        g->hud->retain_uploads(k.packets);
    }
    if (picture != TickPicture::Draw && debug) {
        log::info(
            "frame {}: {}",
            g->index,
            g->repeat_frame ? "the last frame stands" : "the 2D goes over the last frame"
        );
    }
    if (debug && k.frame % 100 == 0 && !k.strips.empty()) {
        int bare = 0;
        for (const auto& st : k.strips) {
            bare += st.upload_count == 0 ? 1 : 0;
        }
        log::info(
            "  {} strips ({} vertices, {} without their texture's upload), the first TEX0 {:#x} "
            "ALPHA {:#x}",
            k.strips.size(),
            k.strip_vertices.size(),
            bare,
            k.strips.front().tex0,
            k.strips.front().alpha
        );
        // The ones sent before the world's mobys (EffectStrip::before_mobys), drawn with the
        // liquids, by their GS state.
        std::map<std::tuple<std::uint64_t, std::uint64_t, bool>, int> early;
        for (const auto& st : k.strips) {
            if (st.before_mobys) {
                ++early[{st.alpha, st.test, st.z_masked}];
            }
        }
        for (const auto& [state, count] : early) {
            log::info(
                "    {} strips before the mobys: ALPHA {:#x} TEST {:#x}{}",
                count,
                std::get<0>(state),
                std::get<1>(state),
                std::get<2>(state) ? ", depth masked" : ""
            );
        }
    }
}

// Keeps the world effects, the sky and the particles the game drew this tick, and the native
// quads its 2D list names (`named_quads`, capture_2d_path), and clears what was gathered.
void keep_effects(
    std::span<const std::uint8_t> ram,
    const host::GameState& state,
    const std::vector<renderer::UiQuad>* named_quads
) {
    const profiling::Zone trace("Capture effects");

    Kept& k = *g->kept;
    // The game's quads as the next tick's list marks them, by index (capture_2d_path).
    g->effect_states_before.clear();
    for (const renderer::EffectQuad& e : g->effects) {
        g->effect_states_before.push_back({e.tex0, e.tex1, e.clamp, e.alpha});
    }
    std::uint64_t effects_since = stats::game_part_clock();
    effect_textures();  // before the sky's sprites go in front of the effect quads
    stats::game_part("effects textures", effects_since);
    effects_since = stats::game_part_clock();
    sky_sprite_quads(state);
    stats::game_part("effects sky", effects_since);
    effects_since = stats::game_part_clock();
    particle_quads(ram, state);
    stats::game_part("effects particles", effects_since);
    // The last tick's corners of the quads that carry an id, when it was the tick before this
    // one: a frame drawn between ticks moves each from there, as the mobys move (scene_hud.cpp's
    // set_packets). Kept effects of an older tick, or of a tick that kept no world, move nothing.
    k.prev_effect_corners.clear();
    if (g->profile->interpolates_effect_quads() && k.effects_frame + 1 == k.frame) {
        for (const renderer::EffectQuad& e : k.effects) {
            if (e.id != 0) {
                auto& corners = k.prev_effect_corners[e.id];
                std::memcpy(corners.data(), e.corner, sizeof(e.corner));
            }
        }
    }
    k.effects_frame = k.frame;
    ++g->effect_generation;
    // The two lists change places, and the gathering one is emptied below: it keeps the room a
    // tick's quads took. Moved, it began every tick with none and grew by copying its quads to a
    // new place some eight times.
    std::swap(k.effects, g->effects);
    k.effect_uploads = std::move(g->effect_uploads);
    k.sky_shells = g->sky_shells;
    k.sky_shell_mask = std::exchange(g->sky_shell_mask, 0u);
    k.sky_late_shells = std::exchange(g->sky_late_shells, 0u);
    k.sky_sprites_apart = g->sky_sprites_apart;
    // The list's own tick's quads (above). The game's FadeToBlack (after a story card, between
    // scenes) sends the last display list again for each of its frames, with its black over it,
    // and draws nothing itself: its markers still name the tick that built it, which is kept.
    // Without those quads the card's two lines were left out and only the band behind them was
    // drawn, a blue strip across the picture for the fade's two frames. A list whose tick is no
    // longer kept keeps the quads last drawn; a list without markers does not look at them.
    if (named_quads) {
        k.ui_quads = *named_quads;
    }
    g->ui_quads.clear();
    g->effects.clear();
    g->effect_uploads.clear();
    g->particles.clear();
    g->sky_sprites.clear();
}

// Reports what this tick drew: in the log (OPENRAC_FRAME_LOG) and to the debug overlay.
void report_tick(std::span<const std::uint8_t> ram, int level) {
    Kept& k = *g->kept;
    // OPENRAC_FRAME_LOG=FROM-TO: what each tick in that range drew, in the log.
    static const std::optional<FrameRange> frame_log = env_frames(env::Var::FrameLog);
    if (frame_log && frame_log->holds(k.frame)) {
        log::info(
            "tick {}: draws {:#x} camera {} 2D bytes {} before world {} quads {} effects {} "
            "mobys {}",
            k.frame,
            k.draws,
            k.has_camera,
            k.packets.size(),
            k.before_world,
            k.ui_quads.size(),
            k.effects.size(),
            k.live.size()
        );
    }
    // [debug tools] What the game holds this tick, for the overlay and the dump.
    debug_overlay::tick(
        {g->game.c_str(),
         ram,
         level,
         &k.state,
         k.draws,
         k.frame,
         k.packets.size(),
         k.ui_quads.size(),
         k.effects.size(),
         k.strips.size(),
         k.live.size()}
    );
}

// Whether a tick's 2D path sends the chip an image (an A+D write of TRXDIR 0, host to chip): the
// texture exists in the window only when that frame is drawn, as the 2D path's interpreter keeps
// the image it carries (GifInterpreter::image_data). The game sends many once (rac1: the Galactic
// Map's and the mission page's planet picture), so left out, it was never seen and the picture
// stayed empty or half drawn. A false match only keeps a frame that could have been left out.
bool sends_image(std::span<const std::uint8_t> packets) {
    // An A+D write is one GIF qword: the register's value in its low 8 bytes, the register's
    // address in the byte after them (documented: the GS manual's A+D packing).
    constexpr std::size_t kQwordBytes = 16;
    constexpr std::size_t kAddressByte = 8;
    // TRXDIR's XDIR field (bits 0-1) for a transfer from the host to the chip (documented).
    constexpr std::uint32_t kHostToLocal = 0;

    // Every qword is read as one: a GIF tag or image data read so is the false match above.
    for (std::size_t at = 0; at + kQwordBytes <= packets.size(); at += kQwordBytes) {
        const auto value = byte_order::read_little_endian<std::uint64_t>(packets.data() + at);

        // A transfer to the chip: its image follows in the packets.
        if (packets[at + kAddressByte] == renderer::gs::kTrxdir
            && renderer::gs::bits(value, 0, 2) == kHostToLocal) {
            return true;
        }
    }

    return false;
}

// A skipped gameplay picture still applies its uploads; menu/background copies need a drawn frame.
bool retain_tick_uploads() {
    const Kept& tick = *g->kept;
    if (!sends_image(tick.packets)) {
        return true;
    }
    return g->hud && (tick.draws & OPENRAC_DRAW_TERRAIN) != 0
           && g->hud->retain_uploads(tick.packets);
}

// Whether the tick's own frame is left out because the tick came late. Counts and warns.
bool leave_late_frame() {
    // The tick's own frame (when frames are drawn between ticks, part way from the last tick's
    // scene, by the refresh it is shown at). A tick that comes more than a tick late (set_tick: the
    // machine draws frames slower than the game ticks) is not drawn, so that drawing never slows
    // the game's time: the next tick's frame shows where the game got to. At most three in a row,
    // so that a picture still comes; a machine slower than that runs the game slow, as it must.
    // Said when it goes on (a quarter of a hundred ticks' frames left out), not for the odd tick
    // that comes late after the system held the program up.
    static int ticks = 0;
    static int left_out = 0;
    static int said = 0;
    if (++ticks >= 100) {
        if (left_out >= 25 && said++ < 3) {
            log::warn(
                "a frame takes longer to draw ({:.1f} ms) than a game tick lasts ({:.1f} ms): "
                "{} of the last {} ticks' frames were left out to keep the game's speed. "
                "A lower render scale or fewer samples a pixel would help.",
                pacing.cost * 1000.0,
                pacing.period.count() * 1000.0,
                left_out,
                ticks
            );
        }
        ticks = 0;
        left_out = 0;
    }
    if (pacing.late > pacing.period && g->skipped < kMostSkipped && g->kept->has_camera
        && g->index > 1 && retain_tick_uploads()) {
        ++g->skipped;
        ++left_out;
        return true;
    }
    g->skipped = 0;
    return false;
}

// Applies owned uploads after the previous render job releases graphics ownership.
bool begin_capture(State& owner) {
    // A completed handoff releases every render job's scene owner before capture can mutate it.
    if (owner.kept.use_count() != 1) {
        log::error("cannot capture scene while a render job still owns it");
        return false;
    }
    // Deferred uploads belong to this frame, after the previous snapshot has finished.
    if (owner.renderer) {
        for (const auto& image : owner.pending_images) {
            owner.renderer->textures().upload(image);
        }
    }
    // What the game sent during the last tick goes again once that tick's list has been replayed.
    owner.pending_images = std::move(owner.images_after_list);
    owner.images_after_list.clear();
    return read_window_events();
}

// Uses prepared CPU values only while their level remains loaded.
host::GameState captured_state(
    std::span<const std::uint8_t> ram, int level, std::optional<PreparedTick>& prepared
) {
    // A level transition invalidates the interpretation of the previously prepared instances.
    if (prepared && prepared->level != g->loaded) {
        prepared.reset();
    }

    // Synchronous frames and transitions still capture after acquiring graphics ownership.
    return prepared ? std::move(prepared->state) : g->profile->read_state(ram, level);
}

// Draws the tick's own frame, or leaves it to between when the frame cap holds it back.
void draw_tick_frame() {
    // The frame cap may hold the tick's own frame back: the tick is never made to wait for it. The
    // frame is then drawn between ticks, when it is due (between), or not at all when the next
    // tick comes first (a cap under the game's tick rate).
    if (!frame_due(std::chrono::steady_clock::now()) && retain_tick_uploads()) {
        pacing.first_pending = true;
        return;
    }
    pacing.first_pending = false;
    draw_kept(true);
}

// The run's pace in the verbose log, every 300 ticks: the game's ticks, the ticks given a frame
// of their own and the game's updates (its speed: a field's worth each), a second; then where the
// window thread's time went, a tick (PacePart; the game is what is left of it), and what a job of
// the render thread took, where there is one. A performance
// capture costs milliseconds a tick itself; this costs nothing to speak of.
int g_pace_frames = 0;

void note_tick() {
    static int ticks = 0;
    static int on_time = 0;
    static auto since = std::chrono::steady_clock::now();
    static auto last = since;
    static std::uint32_t updates = openrac_game_updates();
    const auto now = std::chrono::steady_clock::now();
    // A tick that took no longer than the game's tick lasts (a little over, for the wait's slack):
    // the game's own frame skip runs one update after such a tick, two after a longer one.
    on_time += now - last <= pacing.period + std::chrono::milliseconds(1) ? 1 : 0;
    // A tick that stood for a quarter of a second, which a player sees as a stop (a menu that
    // opens late), with where the window thread's share of it went.
    static auto spent_before = pacing.spent;
    if (now - last > std::chrono::milliseconds(250) && ticks != 0) {
        const auto ms = [](std::chrono::steady_clock::duration d) {
            return std::chrono::duration<double, std::milli>(d).count();
        };
        const auto part = [&](PacePart p) {
            const auto i = static_cast<std::size_t>(p);
            return ms(pacing.spent[i] - spent_before[i]);
        };
        log::verbose(
            "a long tick, frame {}: {:.0f} ms; {:.0f} posing ahead, {:.0f} waiting for the render "
            "thread, {:.0f} the tick's read and handoff",
            g ? g->index : 0,
            ms(now - last),
            part(PacePart::Posed),
            part(PacePart::Render),
            part(PacePart::Frame)
        );
    }
    spent_before = pacing.spent;
    last = now;
    if (++ticks < 300) {
        return;
    }
    const double seconds = std::chrono::duration<double>(now - since).count();
    const auto ms_a_tick = [](PacePart part) {
        const auto spent = pacing.spent[static_cast<std::size_t>(part)];
        return std::chrono::duration<double, std::milli>(spent).count() / ticks;
    };
    const double posed = ms_a_tick(PacePart::Posed);
    const double render = ms_a_tick(PacePart::Render);
    const double read = ms_a_tick(PacePart::Frame);
    const double due = ms_a_tick(PacePart::Due);
    const RenderWorker::Worked worked =
        g && g->render_worker ? g->render_worker->take_worked() : RenderWorker::Worked{};
    log::verbose(
        "pace: {:.1f} ticks a second, {:.1f} of them with a frame, {:.1f} on time; {:.1f} updates "
        "a second; ms a tick: {:.1f} the game, {:.1f} waiting for the tick's time, {:.1f} posing "
        "ahead, {:.1f} waiting for the render thread, {:.1f} the tick's read and handoff; {:.1f} "
        "ms a job of the render thread",
        ticks / seconds,
        g_pace_frames / seconds,
        on_time / seconds,
        (openrac_game_updates() - updates) / seconds,
        seconds * 1000.0 / ticks - posed - render - read - due,
        due,
        posed,
        render,
        read,
        worked.jobs != 0
            ? std::chrono::duration<double, std::milli>(worked.time).count() / worked.jobs
            : 0.0
    );
    pacing.spent = {};
    spent_before = pacing.spent;
    updates = openrac_game_updates();
    ticks = g_pace_frames = on_time = 0;
    since = now;
}

// Keeps effects and schedules the committed tick unless pacing leaves it out.
// `scene`: the measurement of reading the tick (common/stats.h), ended before the frame is drawn.
bool finish_tick(
    std::span<const std::uint8_t> ram,
    const host::GameState& state,
    const std::vector<renderer::UiQuad>* named_quads,
    int level,
    bool debug,
    std::optional<stats::Scope>& scene
) {
    choose_repeat_frame(level, debug);
    {
        const stats::Scope part("effects read");
        keep_effects(ram, state, named_quads);
    }
    report_tick(ram, level);
    scene.reset();

    // A late simulation tick may deliberately leave its displayed frame out.
    if (leave_late_frame()) {
        return true;
    }
    ++g_pace_frames;

    draw_tick_frame();
    return !g->render_failed;
}

}  // namespace

#if defined(__lv2ppu__)

namespace {

// The list SPU's records of the mobys are the frame's own (scene/cell/list_job.h).
static_assert(
    sizeof(host::LiveMoby) == sizeof(cell::MobyRecord)
        && offsetof(host::LiveMoby, address) == offsetof(cell::MobyRecord, address)
        && offsetof(host::LiveMoby, class_id) == offsetof(cell::MobyRecord, class_id)
        && offsetof(host::LiveMoby, model_class) == offsetof(cell::MobyRecord, model_class)
        && offsetof(host::LiveMoby, model_only) == offsetof(cell::MobyRecord, model_only)
        && offsetof(host::LiveMoby, occlusion) == offsetof(cell::MobyRecord, occlusion)
        && offsetof(host::LiveMoby, world_sphere) == offsetof(cell::MobyRecord, world_sphere)
        && offsetof(host::LiveMoby, matrix) == offsetof(cell::MobyRecord, matrix),
    "the list SPU writes the frame's record of a moby"
);
static_assert(
    sizeof(host::MobyGate) == sizeof(cell::GateRecord)
        && offsetof(host::MobyGate, sphere) == offsetof(cell::GateRecord, sphere)
        && offsetof(host::MobyGate, draw_distance) == offsetof(cell::GateRecord, draw_distance)
        && offsetof(host::MobyGate, mode) == offsetof(cell::GateRecord, mode),
    "the list SPU writes the frame's record of a moby's gate"
);
static_assert(
    sizeof(host::MobyLeft) == sizeof(cell::MobyLeft)
        && offsetof(host::MobyLeft, index) == offsetof(cell::MobyLeft, index)
        && offsetof(host::MobyLeft, address) == offsetof(cell::MobyLeft, address)
        && offsetof(host::MobyLeft, what) == offsetof(cell::MobyLeft, what)
        && offsetof(host::MobyLeft, state) == offsetof(cell::MobyLeft, state)
        && host::kMobyLeftRead == cell::kMobyLeftRead
        && host::kMobyLeftNanotech == cell::kMobyLeftNanotech,
    "the list SPU leaves a moby as the profile takes it"
);

// The read of the level's mobys the list SPU was asked for (mobys_ahead): the table it reads, and
// the game's updates so far when it was asked.
struct MobysAsked {
    bool asked = false;   // this tick, whether or not the SPU took it
    bool queued = false;
    std::uint32_t updates = 0;
    host::MobyTable table;
};

MobysAsked g_mobys_asked;

const bool& mobys_check() {
    static const bool& check = stats::probe(
        "OPENRAC_MOBYS_CHECK",
        "reference: each read of the mobys the list SPU makes made by the PPU too, and compared"
    );
    return check;
}

// Compares the SPU's read of the level's mobys (`ahead`) with the PPU's own of the memory as it is
// when the tick is read (`own`).
void check_mobys(const host::GameState& ahead, const host::GameState& own) {
    const auto same = [](const auto& a, const auto& b) {
        return std::memcmp(&a, &b, sizeof a) == 0;
    };
    std::string differs;
    if (ahead.mobys.size() != own.mobys.size() || ahead.moby_gates.size() != own.moby_gates.size()
        || ahead.moby_gates.size() != ahead.mobys.size()) {
        differs = std::format("{} mobys for {}", ahead.mobys.size(), own.mobys.size());
    } else if (ahead.nanotech_orbs.size() != own.nanotech_orbs.size()
               || !std::equal(
                   ahead.nanotech_orbs.begin(), ahead.nanotech_orbs.end(),
                   own.nanotech_orbs.begin(), same
               )) {
        differs = "the nanotech centres";
    }
    for (std::size_t i = 0; differs.empty() && i < own.mobys.size(); ++i) {
        const host::LiveMoby& a = ahead.mobys[i];
        const host::LiveMoby& b = own.mobys[i];
        const host::MobyGate& gate_a = ahead.moby_gates[i];
        const host::MobyGate& gate_b = own.moby_gates[i];
        const char* field = nullptr;
        if (a.address != b.address) {
            field = "address";
        } else if (a.class_id != b.class_id) {
            field = "class";
        } else if (a.model_class != b.model_class || a.model_only != b.model_only) {
            field = "model class";
        } else if (a.occlusion != b.occlusion) {
            field = "occlusion word";
        } else if (!same(a.world_sphere, b.world_sphere)) {
            field = "sphere";
        } else if (!same(a.matrix, b.matrix)) {
            field = "matrix";
        } else if (!same(gate_a.sphere, gate_b.sphere)) {
            field = "gate's sphere";
        } else if (gate_a.draw_distance != gate_b.draw_distance || gate_a.mode != gate_b.mode) {
            field = "gate's draw distance or mode";
        }
        if (field != nullptr) {
            differs = std::format("moby {} at {:#x}, its {}", i, b.address, field);
        }
    }
    static std::uint32_t reads = 0, differing = 0;
    ++reads;
    if (!differs.empty()) {
        ++differing;
        static log::Capped told(40);
        if (told()) {
            log::warn(
                "mobys check, frame {}: the SPU's read differs from the PPU's in {}",
                g->index, differs
            );
        }
    }
    if (reads % 600 == 0) {
        log::info("mobys check: {} reads made by both, {} differing", reads, differing);
    }
}

}  // namespace

#endif

void mobys_ahead([[maybe_unused]] std::span<const std::uint8_t> ram) {
#if defined(__lv2ppu__)
    // The SPU's records are the game's thread's own as it is run by default (run_game_as_the_ee).
    static const bool off = env::flag(env::Var::MobysSpuOff) || env::flag(env::Var::RoundNearest)
                            || env::flag(env::Var::Denormals);
    // Once a tick: the game's moby renderer is called for each of a frame's lists of mobys.
    const std::uint32_t updates = openrac_game_updates();
    if (off || !g || (g_mobys_asked.asked && g_mobys_asked.updates == updates)) {
        return;
    }
    g_mobys_asked = {true, false, updates, {}};
    if (const auto table = g->profile->moby_table(ram, openrac_game_loaded_overlay())) {
        g_mobys_asked.queued = cell::queue_mobys(ram, table->first, table->end);
        g_mobys_asked.table = *table;
    }
#endif
}

namespace {

// The tick's read of the game's state: the level's mobys as the list SPU read them where it was
// asked to (`asked`, mobys_ahead) and nothing has run an update or changed the table since.
host::GameState read_tick_state(
    std::span<const std::uint8_t> ram, int level, [[maybe_unused]] bool asked
) {
#if defined(__lv2ppu__)
    // OPENRAC_WRITE writes into game memory at the vertical blank, after the SPU's read.
    static const bool written = env::value(env::Var::Write).has_value();
    cell::MobysRead read;
    if (asked && cell::wait_mobys(read) && read.outcome->result == cell::kMobysRead && !written) {
        const cell::MobysOutcome& outcome = *read.outcome;
        host::MobysAhead ahead;
        ahead.table = g_mobys_asked.table;
        ahead.mobys = {reinterpret_cast<const host::LiveMoby*>(read.mobys), outcome.count};
        ahead.gates = {reinterpret_cast<const host::MobyGate*>(read.gates), outcome.count};
        ahead.left = {reinterpret_cast<const host::MobyLeft*>(read.left), outcome.left};
        if (auto state = g->profile->read_state_ahead(ram, level, ahead)) {
            if (mobys_check()) {
                check_mobys(*state, g->profile->read_state(ram, level));
            }
            return std::move(*state);
        }
    }
#endif
    return g->profile->read_state(ram, level);
}

}  // namespace

bool prepare_frame(std::span<const std::uint8_t> ram) try {
    const profiling::Zone trace("Prepare next scene");
    const PaceSpan span(PacePart::Posed);

    // A tick prepared on an earlier vsync whose frame() never ran (an undrawn tick keeps the last
    // picture, program/undrawn_ticks.h) is that tick's, not this one's: drawn, the galactic map's
    // first tick showed the level's mobys from the tick before.
    if (g) {
        g->prepared_tick.reset();
    }
    // A read of the mobys asked of the list SPU is this tick's alone.
    bool mobys_asked = false;
#if defined(__lv2ppu__)
    mobys_asked = g_mobys_asked.queued && g_mobys_asked.updates == openrac_game_updates();
    g_mobys_asked.asked = g_mobys_asked.queued = false;
#endif
    // Synchronous frames have no previous job to overlap, and never allocate a preparation slot.
    if (!g || !render_pending()) {
        return true;
    }

    const int level = openrac_game_loaded_overlay();

    // Loading and flight transitions need exclusive graphics ownership before changing level resources.
    if (level < 0 || world_to_draw(ram, level) != g->loaded) {
        return true;
    }

    // Late ticks may discard their world snapshot after retaining the packet uploads.
    if (pacing.late > pacing.period && g->skipped < kMostSkipped && g->world_camera) {
        return true;
    }
    const auto started = std::chrono::steady_clock::now();
    PreparedTick prepared;
    prepared.level = g->loaded;
    const std::uint64_t read_since = stats::game_part_clock();
    prepared.state = read_tick_state(ram, level, mobys_asked);
    stats::game_part("read state", read_since);
    static bool noting = false;  // the profile's diagnostics run (the game's thread, at its vsync)
    if (const bool recording = effects_dump::armed(); recording || noting) {
        const host::DiagnosticsInput diagnostics{
            [](std::uint32_t address) { return OPENRAC_DATA(address); }, openrac_game_diagnostics
        };
        noting = recording;
        if (recording) {
            effects_dump::note(g->profile->diagnostics(ram, level, prepared.state, diagnostics));
        } else {
            g->profile->diagnostics_off(diagnostics);
        }
    }
    const bool world_ran = g->world_camera.has_value();
    const bool only_own_camera = !world_ran && !g->moby_cameras.empty();
    const bool under_menu = world_ran && g->world_under_menu;
    copy_world_camera(prepared.state);
    const bool debug = stats::probe("OPENRAC_DEBUG", "the game's state each 100 ticks, in the log");
    prepared.mobys = pose_mobys(ram, prepared.state, world_ran, only_own_camera, under_menu, debug);
    prepared.seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    g->prepared_tick = std::move(prepared);
    return true;
} catch (const std::exception& failure) {
    g->render_failed = true;
    log::error("cannot prepare next frame: {}", failure.what());
    return false;
} catch (...) {
    g->render_failed = true;
    log::error("cannot prepare next frame: unknown exception");
    return false;
}

bool frame(std::span<const std::uint8_t> ram, std::uint32_t chain, std::uint32_t draws) {
    const profiling::Zone trace("Capture tick");

    note_tick();
    const PaceSpan span(PacePart::Frame);
    // Resource changes require exclusive graphics ownership.
    if (!finish_render()) {
        return false;
    }
    if (!g) {
        return true;
    }
    // The window was closed.
    if (!begin_capture(*g)) {
        return false;
    }

    // [debug tools] Reading the tick from the game's memory, in parts: the "scene" row of the
    // overlay and of a performance capture (debug_overlay::begin times what is left of it).
    std::optional<stats::Scope> scene(std::in_place, "scene");

    // The level program loaded now (-1: the boot program, title and menus), as the port knows it.
    const int level = openrac_game_loaded_overlay();
    use_world(ram, level);
    auto prepared = std::exchange(g->prepared_tick, std::nullopt);
    std::optional<stats::Scope> part(std::in_place, "game state");
    host::GameState state = captured_state(ram, level, prepared);
    part.reset();
    // The world is drawn from the camera the game's world renderers used, not from whatever the
    // camera globals hold at the end of the frame (the page menu sets its own camera, at
    // (256, 256, 64) facing +x, to draw its frame objects, as ReRAC notes).
    // A tick on which the world renderers did not run but mobys were drawn with a camera of their
    // own (a page menu's frame objects): only those are drawn, as the game drew no others (the
    // pause page skips the Goodies frame while it has none).
    const bool world_ran = g->world_camera.has_value();
    const bool only_own_camera = !world_ran && !g->moby_cameras.empty();
    const bool under_menu = world_ran && g->world_under_menu;
    take_world_camera(state);
    log_camera(state, world_ran);
    follow_route(ram, level);
    trace_tick(state, draws);
    scripted_view(state.forward.data());
    // The run's frames are done.
    if (run_over()) {
        return false;
    }
    dump_ram(ram);

    // OPENRAC_DEBUG: the game's state each 100 frames, for bring-up.
    static const bool& debug =
        stats::probe("OPENRAC_DEBUG", "the game's state each 100 ticks, in the log");
    if (debug && g->index % 100 == 0) {
        log_tick_state(ram, state, level, draws);
    }
    log_mobys_near_hero(ram, state);
    part.emplace("2d path");
    auto packets = capture_2d_path(ram, chain, level, draws, debug);
    part.reset();
    // Catch up before posing hundreds of objects for a picture that will never be displayed.
    if (pacing.late > pacing.period && g->skipped < kMostSkipped && g->index > 1 && world_ran
        && (draws & OPENRAC_DRAW_TERRAIN) != 0 && g->hud
        && g->hud->retain_uploads(packets.packets)) {
        ++g->skipped;
        ++g->index;
        g->ui_quads.clear();
        g->moby_cameras.clear();
        g->effects.clear();
        ++g->effect_generation;
        g->effect_states_before.clear();
        g->effect_uploads.clear();
        // effect_quad's notes of the cleared quads go with them: effect_textures() would read
        // them against the next tick's quads.
        g->effect_texture_ids.clear();
        g->effect_hashed.clear();
        g->effect_sources = {};
        g->particles.clear();
        g->sky_sprites.clear();
        g->sky_shell_mask = 0;
        g->sky_late_shells = 0;
        // Poses an SPU is still working out for the tick left out: done before the game runs on.
        if (prepared) {
            complete_poses(ram, prepared->mobys);
        }
        return true;
    }
    part.emplace("moby poses");
    TickMobys mobys = prepared
                          ? std::move(prepared->mobys)
                          : pose_mobys(ram, state, world_ran, only_own_camera, under_menu, debug);
    g->moby_cameras.clear();
    stats::gauge("render preparation ms", prepared ? prepared->seconds * 1000.0 : 0.0);
    part.emplace("lights");
    light_scene(ram, state);
    g->scene.set_moby_point_lights(mobys.point_lit);
    g->scene.set_terrain_point_lights(g->profile->terrain_takes_point_lights());
    part.emplace("tick kept");
    complete_poses(ram, mobys);
    keep_tick(ram, std::move(state), draws, std::move(mobys));
    g->kept->world_under_menu = under_menu;
    // The pause menu runs in a mode of its own, but the world under it (the picture of the frame
    // it took, or a level's world drawn live under it) is the level's, seen with the camera it was
    // paused with: a gameplay camera when the game was paused from play.
    std::uint32_t mode_now = 0;
    const auto pause_mode = g->profile->pause_mode();
    const bool paused = pause_mode && openrac_game_mode != nullptr
                        && openrac_game_mode(&mode_now) != 0 && mode_now == *pause_mode;
    if (under_menu || paused) {
        g->kept->gameplay_camera = g->paused_from_play;
    } else if (world_ran) {
        g->paused_from_play = g->kept->gameplay_camera;
    }
    g->kept->packets = packets.packets;
    g->kept->packet_store = std::move(packets.packet_store);
    g->kept->image_hashes = std::move(packets.image_hashes);
    g->kept->strip_vertices = packets.strip_vertices;
    g->kept->strip_vertex_store = std::move(packets.strip_vertex_store);
    g->kept->strips = std::move(packets.strips);
#if defined(__lv2ppu__)
    if (packets.in_rooms) {
        scene::cell::hold_list_rooms();
    }
#endif
    g->kept->before_world = bytes_before_world(packets.before_world, under_menu);
    part.reset();
    return finish_tick(ram, g->kept->state, packets.named_quads, level, debug, scene);
}

void tick_waited(std::chrono::steady_clock::duration waited) {
    pacing.spent[static_cast<std::size_t>(PacePart::Due)] += waited;
}

void display_list_sent(std::span<const std::uint8_t> ram, std::uint32_t chain) {
#if defined(__lv2ppu__)
    g_sent_list = {chain, scene::cell::queue_list(ram, chain)};
    g_checked_list.walked = false;
    if (g_sent_list.queued && list_check()) {
        CheckedList& checked = g_checked_list;
        checked = CheckedList{};
        checked.walk = direct_packets(
            ram, chain, checked.strip_vertices, checked.strips, checked.uploads,
            checked.quad_marks, checked.texture_mobys
        );
        checked.walked = true;
    }
#else
    (void)ram;
    (void)chain;
#endif
}

bool keep_picture() {
    if (!g) {
        return true;
    }
    if (!read_window_events()) {
        return false;
    }
    // The blank is a window frame as a drawn tick is: the scripted presses (OPENRAC_PRESS), the
    // shots and the run's end count them. Not counted, a script waiting on a frame number during
    // such a wait (the boot's) waited for ever.
    ++g->index;
    trace_kept();
    if (run_over()) {
        return false;
    }
    // The console shows its frame buffer as it is: the picture stands and nothing is drawn again.
    // Drawn again, the kept tick's 2D read the textures a load had written over since (the flight's
    // planet name came out as a solid block and its planet striped, before the landing).
    g->repeat_frame = true;
    draw_kept(false);
    return !g->render_failed;
}

}  // namespace openrac::frontend
