// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The walk of a tick's display list (frame.cpp's direct_packets), written so that either of the
// PS3's processors can run it: whoever runs it reads game memory its own way (a Memory) and keeps
// what it finds its own way (an Out), in streams of bounded size (an SPU's local store holds a
// window of the list, not the list). frame.cpp runs it on the host's own processor.
//
// The chain is followed as the DMA controller follows a source chain (the tag's upper half goes to
// VIF, as the game's lists are sent with TTE): first its tags alone (follow_chain), which give the
// runs of VIF data in order; then those runs as one stream (Stream), whose VIF codes parse steps
// through. The data each DIRECT sends straight to the GS is the 2D path (HUD, menus, text, fades),
// kept as a DIRECT of its own (NOP NOP NOP DIRECT, then the data); the codes that feed VU1 (UNPACK,
// MPG and the rest) are stepped over by their sizes, except the effect strips' packets, whose
// vertices are kept. What VU1 draws, the world, has renderers of its own.
//
// No floating point: a float is copied as its bits (the SPU's own single floats round toward
// zero). Read by both processors' compilers (C++17, no library beyond <cstdint> and <cstring>).

#pragma once

#include <cstdint>
#include <cstring>

namespace openrac::frontend::display_list {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

// A run's address with this bit: an offset in the scratchpad (16 KB at 0x70000000 in game memory,
// where the game builds some packets: the page menus' 2D setup among them).
inline constexpr u32 kScratchpad = 0x70000000u;
inline constexpr u32 kScratchpadBytes = 0x4000u;

// The tags followed at most: a chain that runs on longer loops.
inline constexpr u32 kMostSteps = 20000;

// Where a gif offset of the walk's results is not: nothing of that kind was found.
inline constexpr u64 kNone = ~u64{0};

// The markers the port's own code writes to the GS's NOP register (A+D to 0x7F), in a value's top
// 16 bits (renderer::GifInterpreter and openrac/game_host.h name them; frame.cpp checks they
// agree).
inline constexpr u64 kWorldMarker = 0x574C;
inline constexpr u64 kMobyMarker = 0x4D42;
inline constexpr u64 kEffectQuadMarker = 0x4551;
inline constexpr u64 kPreviousParentMarker = 0x4550;
inline constexpr u64 kWorldMobysMarker = 0x4D57;
inline constexpr u64 kWorldShrubsMarker = 0x5357;
inline constexpr u64 kSurfaceMarker = 0x5754;
inline constexpr u64 kUvMotionMarker = 0x5755;
inline constexpr u64 kUiQuadMarker = 0x4E55;

// The most vertices an effect strip's packet unpacks (an UNPACK's count).
inline constexpr u32 kMostStripVertices = 256;

// The most images a strip takes (Out::take_image): its TEX0's CLUT and its pixels.
inline constexpr u32 kStripImages = 2;

// A run of the list's VIF data: `bytes` at `address`, an offset in game memory (or kScratchpad |
// an offset in the scratchpad).
struct Run {
    u32 address = 0;
    u32 bytes = 0;
};

// An effect strip as its packet and the GS registers before it give it. The floats are their bits;
// fog_mul is the view context's fog_mul, the slope's other factor (frame.cpp makes the slope).
struct Strip {
    u64 tex0 = 0, tex1 = 0, clamp = 0, alpha = 0x44, test = 0;
    u32 first = 0, count = 0;
    u32 surface = 0;
    u32 previous_parent = 0;
    u32 uv_amplitude = 0;  // a float's bits, negated for the second texture
    u32 uv_phase = 0;
    u32 uv_offset[2] = {};
    u32 fog_mul = 0;  // with `fogged`: a float's bits, then the offset and the clamps
    u32 fog[3] = {};
    u32 fog_colour = 0;
    u32 upload_count = 0;  // the images taken just before it (Out::take_image)
    u8 uv_enabled = 0;
    u8 fogged = 0;
    u8 z_masked = 0;
    u8 z_written = 0;
    u8 blend_disabled = 0;
    u8 unused[3] = {};
};

// A strip's vertex: as renderer::EffectVertex lays it out.
struct Vertex {
    u32 x = 0, y = 0, z = 0;  // floats' bits
    u32 s = 0, t = 0;
    u32 rgba = 0;  // the chip's bytes, R low
};

// An image the list sends the GS (BITBLTBUF, TRXREG, TRXDIR 0, then IMAGE data).
struct Image {
    u32 dbp = 0, dbw = 0;
    u32 dpsm = 0;
    u32 width = 0, height = 0;
    u32 wanted = 0;  // the bytes the transfer takes
};

// Where the walk found its marks, as offsets in the 2D path (kNone: none).
struct Found {
    u64 before_world = kNone;     // the first VU1 program started
    u64 first_offscreen = kNone;  // the first DIRECT whose FRAME is away from the picture's pages
    u64 world_marker = kNone;     // the world's marker (one PACKED A+D write alone in a DIRECT)
    u64 moby_marker = kNone;      // the first moby marker so
};

// The number of `n` bytes at `p`, in the console's (little-endian) order.
inline u64 little_endian(const u8* p, u32 n) {
    u64 value = 0;
    for (u32 i = n; i-- > 0;) {
        value = (value << 8) | p[i];
    }
    return value;
}

inline u64 le64(const u8* p) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    u64 value;
    std::memcpy(&value, p, 8);
    return value;
#elif defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    u64 value;
    std::memcpy(&value, p, 8);
    return __builtin_bswap64(value);
#else
    return little_endian(p, 8);
#endif
}

inline u32 le32(const u8* p) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    u32 value;
    std::memcpy(&value, p, 4);
    return value;
#elif defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    u32 value;
    std::memcpy(&value, p, 4);
    return __builtin_bswap32(value);
#else
    return static_cast<u32>(little_endian(p, 4));
#endif
}

// The generation the first native-quad marker of a 2D path names (frame.cpp's marker_generation,
// which reads the path whole), taken as the path goes by in pieces of whole qwords: the first
// doubleword whose top 16 bits are kUiQuadMarker with the NOP register's address in the byte
// after it.
class MarkerScan {
public:
    void take(const u8* d, u32 n) {
        constexpr u8 low = static_cast<u8>(kUiQuadMarker & 0xFF);
        constexpr u8 high = static_cast<u8>(kUiQuadMarker >> 8);
        for (u32 at = 0; !m_named && at + 16 <= n; at += 16) {
            if (m_has_last && m_last[7] == high && m_last[6] == low && d[at] == 0x7F) {
                name(m_last);
            } else if (d[at + 7] == high && d[at + 6] == low && d[at + 8] == 0x7F) {
                name(d + at);
            }
            std::memcpy(m_last, d + at + 8, 8);
            m_has_last = true;
        }
    }

    bool named() const { return m_named; }
    u32 generation() const { return m_generation; }

private:
    void name(const u8* doubleword) {
        m_named = true;
        m_generation = static_cast<u32>(le64(doubleword) >> 24) & 0x3F;
    }

    u8 m_last[8] = {};  // the path's last doubleword so far
    bool m_has_last = false;
    bool m_named = false;
    u32 m_generation = 0;
};

// A game address as an offset in game memory of `ram_size` bytes: openrac/guest.h's
// openrac_guest_ram_address_for_size (its uncached views at 0x20000000 and 0x30000000).
inline u32 game_offset(u32 address, u32 ram_size) {
    if (address < ram_size) {
        return address;
    }
    if (address >= 0x20000000u && address - 0x20000000u < ram_size) {
        return address - 0x20000000u;
    }
    if (address >= 0x30000000u && address - 0x30000000u < ram_size) {
        return address - 0x30000000u;
    }
    return address & 0x01FFFFFFu;
}

// Follows the chain from game address `chain`, giving `put` each run of VIF data in order (a run
// of no bytes is not given). False when it was cut: the data ran past game memory's size (a tag
// that points back, from a bad pointer, would grow it by up to 1 MB a tag over kMostSteps).
// `memory`: size() and word(offset), the console's 32-bit number at an offset of game memory.
template <class Memory, class Put>
bool follow_chain(const Memory& memory, u32 chain, Put&& put) {
    const u32 ram_size = memory.size();
    const auto word_at = [&](u32 at) -> u32 {
        at = game_offset(at, ram_size);
        return static_cast<u64>(at) + 4 <= ram_size ? memory.word(at) : 0;
    };
    u64 total = 0;
    const auto append = [&](u32 at, u32 bytes) {
        at = game_offset(at, ram_size);
        if (bytes != 0 && static_cast<u64>(at) + bytes <= ram_size) {
            put(Run{at, bytes});
            total += bytes;
        }
    };
    const auto append_scratchpad = [&](u32 at, u32 bytes) {
        at &= 0x3FF0u;
        if (bytes != 0 && at + bytes <= kScratchpadBytes) {
            put(Run{kScratchpad | at, bytes});
            total += bytes;
        }
    };
    u32 tag_at = game_offset(chain, ram_size) & ~0xFu;
    u32 stack[2] = {0, 0};
    int depth = 0;
    for (u32 steps = 0; tag_at != 0 && steps < kMostSteps; ++steps) {
        if (total > ram_size) {
            return false;
        }
        const u32 lo = word_at(tag_at);
        const u32 raw_addr = word_at(tag_at + 4);
        const bool from_spr = (raw_addr & 0x80000000u) != 0;
        const u32 addr = raw_addr & 0x7FFFFFF0u;
        const u32 qwc = lo & 0xFFFFu;
        const u32 id = (lo >> 28) & 7u;
        append(tag_at + 8, 8);  // the two VIF codes in the tag
        const u32 after = tag_at + 16;
        if (from_spr && id != 0 && id != 3 && id != 4) {
            break;  // a chain continuing in the scratchpad: not followed
        }
        switch (id) {
            case 0:  // refe
                from_spr ? append_scratchpad(addr, qwc * 16) : append(addr, qwc * 16);
                tag_at = 0;
                break;
            case 1:  // cnt
                append(after, qwc * 16);
                tag_at = after + qwc * 16;
                break;
            case 2:  // next
                append(after, qwc * 16);
                tag_at = addr;
                break;
            case 3:  // ref
            case 4:  // refs
                from_spr ? append_scratchpad(addr, qwc * 16) : append(addr, qwc * 16);
                tag_at = after;
                break;
            case 5:  // call
                append(after, qwc * 16);
                if (depth < 2) {
                    stack[depth++] = after + qwc * 16;
                }
                tag_at = addr;
                break;
            case 6:  // ret
                append(after, qwc * 16);
                tag_at = depth > 0 ? stack[--depth] : 0;
                break;
            default:  // end
                append(after, qwc * 16);
                tag_at = 0;
                break;
        }
    }
    return true;
}

// The runs as one stream of bytes, read through a window of `room` bytes. `memory`: read(to,
// address, bytes), a run's bytes in the console's order (the scratchpad's too, where it can).
template <class Memory>
class Stream {
public:
    Stream(const Memory& memory, const Run* runs, u32 count, u8* window, u32 room)
        : m_memory(memory), m_runs(runs), m_count(count), m_window(window), m_room(room) {
        for (u32 i = 0; i < count; ++i) {
            m_total += runs[i].bytes;
        }
    }

    // The bytes not yet taken.
    u64 left() const { return m_total - m_position; }

    // Where the next byte is in the stream.
    u64 position() const { return m_position; }

    // The next `n` bytes (at most half the window, and at most left()), in the window until the
    // next take.
    const u8* take(u32 n) {
        if (m_end - m_start < n) {
            std::memmove(m_window, m_window + m_start, m_end - m_start);
            m_end -= m_start;
            m_start = 0;
            fill();
        }
        const u8* at = m_window + m_start;
        m_start += n;
        m_position += n;
        return at;
    }

    // Steps over the next `n` bytes (at most left()).
    void skip(u64 n) {
        m_position += n;
        const u32 held = m_end - m_start;
        if (n <= held) {
            m_start += static_cast<u32>(n);
            return;
        }
        n -= held;
        m_start = m_end = 0;
        while (n != 0 && m_run < m_count) {
            const u32 in_run = m_runs[m_run].bytes - m_in_run;
            if (n < in_run) {
                m_in_run += static_cast<u32>(n);
                return;
            }
            n -= in_run;
            ++m_run;
            m_in_run = 0;
        }
    }

private:
    void fill() {
        while (m_end < m_room && m_run < m_count) {
            const Run& run = m_runs[m_run];
            const u32 bytes = run.bytes - m_in_run < m_room - m_end ? run.bytes - m_in_run
                                                                     : m_room - m_end;
            m_memory.read(m_window + m_end, run.address + m_in_run, bytes);
            m_end += bytes;
            m_in_run += bytes;
            if (m_in_run == run.bytes) {
                ++m_run;
                m_in_run = 0;
            }
        }
    }

    const Memory& m_memory;
    const Run* m_runs;
    u32 m_count;
    u8* m_window;
    u32 m_room;
    u32 m_start = 0, m_end = 0;  // the window's bytes not yet taken
    u32 m_run = 0, m_in_run = 0;  // where the window's next byte comes from
    u64 m_position = 0, m_total = 0;
};

// The window a Stream for parse needs: an UNPACK's data whole (256 vertices of four words), and as
// much again.
inline constexpr u32 kWindowBytes = 8192;

// Parses the stream's VIF codes into `out`:
//   gif(bytes, n) and gif_size(): the 2D path, appended;
//   quad_mark(marker, test, zbuf, zbuf_seen): an effect quad's marker and the first context's TEST
//     and ZBUF in effect there (zbuf_seen: the list had set ZBUF by then);
//   texture_mobys(first, count, narrow): the mobys a moby marker names, and whether the frame was a
//     buffer narrower than the picture then;
//   start_image(Image) -> index; fill(index, gif offset, data, bytes); image_bytes(index); the
//     latest image at a block, latest_image(dbp, index) -> bool;
//   take_image(index): an image the next strip is drawn after (its bytes so far, once taken);
//   strip(Strip, count) -> room for its vertices, then strip_done(); strips(): an effect strip
//     appended (its `first` and its images the Out's to set);
//   before_mobys(from, to): the strips [from, to) were sent before the world's shrubs or mobys;
//   covering(), program(imm, data, n), unpack(address, vn, vl, count, position, data, n),
//     start(command, imm, strip_made, alpha, test, tex0): OPENRAC_DRAW_COVERAGE's notes.
template <class Memory, class Out>
Found parse(Stream<Memory>& in, Out& out) {
    Found found;
    // The GS registers the strips are drawn with, as the DIRECT data before them leaves them (A+D
    // writes), and the strip being unpacked: its GIF tag at VU address 0, then ST (V2-32) at 1,
    // RGBA (V4-8) at 2 and positions (V3-32) at 3, drawn by an MSCAL (func_L00_001FDE48's packet).
    // The GS keeps two contexts of TEX0, TEX1, CLAMP, ALPHA and TEST: a strip whose PRIM has CTXT
    // set is drawn with the second (Oltanis's ice draws its second layer so, another texture
    // blended half over the first).
    struct Context {
        u64 tex0 = 0, tex1 = 0, clamp = 0, alpha = 0x44, test = 0, zbuf = 0;
        bool zbuf_seen = false;
    };

    Context contexts[2];
    u64 reg_prim = 0, reg_fogcol = 0;
    bool strip_context = false;
    // Scoped parent of vertices in a display list produced one tick before the captured mobys.
    u32 previous_effect_parent = 0;
    // The fog line the liquid grid's packet gives the strip program (build_interpolated_dma_packet,
    // func_L02_002A52D0, unpacks it to VU addresses 0x3AC to 0x3AF): the view context's fog_mul
    // (0x3AC.w), screen_bias with fog_add in w (0x3AE), then the far and near F (0x3AF.x, .y).
    // A strip whose GIF tag turns the GS fog on gets F per vertex from it, as the world programs
    // compute theirs (renderer/world/fog.h). Bit i of vu_fog_set: VU address 0x3AC + i unpacked.
    u32 vu_fog[16] = {};
    u32 vu_fog_set = 0;
    bool strip_fog = false;
    bool strip_blend_disabled = false;
    // The strip's unpacked data, copied out of the stream.
    static u8 strip_st[kMostStripVertices * 8];
    static u8 strip_rgba[kMostStripVertices * 4];
    static u8 strip_xyz[kMostStripVertices * 12];
    bool has_st = false, has_rgba = false, has_xyz = false;
    u32 strip_count = 0;
    bool strip_tag = false;
    u32 surface = 0;
    bool uv_enabled = false;
    u32 uv_amplitude = 0, uv_phase = 0;
    u32 uv_offsets[4] = {};
    bool second_texture = false;
    // The images sent through the DIRECT data (BITBLTBUF, TRXREG, then IMAGE data); a strip takes
    // the latest ones at its TEX0's blocks.
    u64 reg_bitbltbuf = 0, reg_trxreg = 0;
    bool filling = false;  // an image is being sent: `image` and its bytes so far
    u32 image = 0;
    u32 filling_bytes = 0;
    const auto open = [&] { return filling && out.image_bytes(image) < filling_bytes; };
    const auto start_image = [&] {
        Image sent;
        sent.dbp = static_cast<u32>((reg_bitbltbuf >> 32) & 0x3FFF);
        sent.dbw = static_cast<u32>((reg_bitbltbuf >> 48) & 0x3F);
        sent.dpsm = static_cast<u32>((reg_bitbltbuf >> 56) & 0x3F);
        sent.width = static_cast<u32>(reg_trxreg & 0xFFF);
        sent.height = static_cast<u32>((reg_trxreg >> 32) & 0xFFF);
        const u32 bits = sent.dpsm == 0x00                        ? 32
                         : sent.dpsm == 0x01                      ? 24
                         : sent.dpsm == 0x02 || sent.dpsm == 0x0A ? 16
                         : sent.dpsm == 0x13                      ? 8
                         : sent.dpsm == 0x14                      ? 4
                                                                  : 32;
        filling_bytes = static_cast<u32>(static_cast<u64>(sent.width) * sent.height * bits / 8);
        sent.wanted = filling_bytes;
        image = out.start_image(sent);
        filling = true;
    };
    // More of the image being sent, `data` at `gif` in the 2D path: what it still takes of
    // `bytes`.
    const auto fill = [&](u64 gif, const u8* data, u32 bytes) {
        const u32 so_far = out.image_bytes(image);
        const u32 take = bytes < filling_bytes - so_far ? bytes : filling_bytes - so_far;
        if (take != 0) {
            out.fill(image, gif, data, take);
        }
    };
    // Each context's FRAME width in pixels, as the list sets it (the picture's until it does).
    u32 frame_width[2] = {512, 512};
    u32 image_left = 0;  // IMAGE data a tag announced that runs on into the next DIRECT
    // The scenery markers bracket the strips drawn before the native shrub or moby pass.
    bool at_world = false, after_early_effects = false;
    u32 strips_at_world = 0, strips_after_early_effects = 0;

    // A DIRECT's GIF data, read a piece at a time: the tag being read, the PACKED registers it
    // has left (their descriptors `hi`, the next one's `r`), or bytes to step over or to fill
    // the image with.
    u64 direct_at = 0;  // where the DIRECT being read starts in the 2D path
    u32 packed_left = 0, nreg = 0, r = 0;
    u64 hi = 0;
    u32 skip_left = 0, image_run = 0;
    bool image_run_fills = false;
    // One A+D write.
    const auto write = [&](u64 value, u64 address) {
        switch (address & 0xFF) {
            case 0x7F: {
                const u64 marker = value >> 48;
                // Only explicitly attached strips follow a delayed parent transform.
                if (marker == kPreviousParentMarker) {
                    previous_effect_parent = static_cast<u32>(value);
                }
                if (marker == kWorldMarker && !at_world) {
                    at_world = true;
                    strips_at_world = out.strips();
                }
                const bool shrubs_started = marker == kWorldShrubsMarker && at_world;
                // The first scenery marker closes the early effects pass.
                if (!after_early_effects && (shrubs_started || marker == kWorldMobysMarker)) {
                    after_early_effects = true;
                    strips_after_early_effects = out.strips();
                }
                if (marker == kMobyMarker) {
                    // Mobys drawn while the frame is a buffer narrower than the picture go into a
                    // texture (the cockpit screen's Fizzwidget, 256 x 256 at page 0x1DF), whatever
                    // their camera's field of view.
                    out.texture_mobys(
                        static_cast<u32>(value),
                        static_cast<u32>(value >> 32) & 0xFFFFu,
                        frame_width[(reg_prim >> 9) & 1] < 512
                    );
                }
                if (marker == kEffectQuadMarker) {
                    out.quad_mark(
                        static_cast<u32>(value),
                        contexts[0].test,
                        contexts[0].zbuf,
                        contexts[0].zbuf_seen
                    );
                } else if (marker == kSurfaceMarker) {
                    surface = static_cast<u32>(value);
                    uv_enabled = false;
                    uv_amplitude = uv_phase = 0;
                    uv_offsets[0] = uv_offsets[1] = uv_offsets[2] = uv_offsets[3] = 0;
                } else if (marker == kUvMotionMarker) {
                    const u32 field = static_cast<u32>((value >> 32) & 0xFFFF);
                    const u32 bits = static_cast<u32>(value);
                    if (field == 0) {
                        uv_enabled = true;
                        uv_amplitude = bits;
                    } else if (field == 1) {
                        uv_phase = bits;
                    } else if (field < 6) {
                        uv_offsets[field - 2] = bits;
                    }
                }
                break;
            }
            case 0x50:
                reg_bitbltbuf = value;
                break;
            case 0x52:
                reg_trxreg = value;
                break;
            case 0x53:
                if ((value & 3) == 0) {
                    start_image();
                }
                break;
            case 0x06:
            case 0x07:
                contexts[(address & 0xFF) - 0x06].tex0 = value;
                break;
            case 0x08:
            case 0x09:
                contexts[(address & 0xFF) - 0x08].clamp = value;
                break;
            case 0x14:
            case 0x15:
                contexts[(address & 0xFF) - 0x14].tex1 = value;
                break;
            case 0x00:
                reg_prim = value;
                break;
            case 0x3D:
                reg_fogcol = value;
                break;
            case 0x42:
            case 0x43:
                contexts[(address & 0xFF) - 0x42].alpha = value;
                break;
            case 0x47:
            case 0x48:
                contexts[(address & 0xFF) - 0x47].test = value;
                break;
            case 0x4E:
            case 0x4F:
                contexts[(address & 0xFF) - 0x4E].zbuf = value;
                contexts[(address & 0xFF) - 0x4E].zbuf_seen = true;
                break;
            case 0x4C:
            case 0x4D:
                frame_width[(address & 0xFF) - 0x4C] = static_cast<u32>((value >> 16) & 0x3F) * 64;
                // A FRAME away from the draw buffer (page 0) and the display buffer (page 0x70):
                // the first render to a texture.
                if (found.first_offscreen == kNone && (value & 0x1FF) != 0
                    && (value & 0x1FF) != 0x70) {
                    found.first_offscreen = direct_at;
                }
                break;
            default:
                break;
        }
    };
    // `n` bytes of the DIRECT's data (whole qwords), `left` more after them in the DIRECT, at
    // `gif` in the 2D path.
    const auto track = [&](const u8* d, u32 n, u32 left, u64 gif) {
        u32 p = 0;
        while (p < n) {
            if (image_run != 0) {
                const u32 bytes = image_run < n - p ? image_run : n - p;
                if (image_run_fills) {
                    fill(gif + p, d + p, bytes);
                }
                image_run -= bytes;
                p += bytes;
                continue;
            }
            if (skip_left != 0) {
                const u32 bytes = skip_left < n - p ? skip_left : n - p;
                skip_left -= bytes;
                p += bytes;
                continue;
            }
            if (packed_left != 0) {
                if (((hi >> (4 * r)) & 0xF) == 0xE) {
                    write(le64(d + p), le64(d + p + 8));
                }
                --packed_left;
                r = r + 1 == nreg ? 0 : r + 1;
                p += 16;
                continue;
            }
            const u64 lo = le64(d + p);
            hi = le64(d + p + 8);
            p += 16;
            const u32 nloop = static_cast<u32>(lo & 0x7FFF);
            const u32 flg = static_cast<u32>((lo >> 58) & 3);
            const u32 registers = static_cast<u32>((lo >> 60) & 0xF);
            nreg = registers == 0 ? 16 : registers;
            if (flg == 0) {
                packed_left = nloop * nreg;
                r = 0;
            } else if (flg == 1) {
                // Past the DIRECT's end, what is left of it is stepped over with it.
                skip_left = ((nloop * nreg + 1) / 2) * 16;
            } else {
                const u32 in_direct = (n - p) + left;
                const u32 bytes = nloop * 16 < in_direct ? nloop * 16 : in_direct;
                // Image data runs on into the next DIRECT only for a transfer the game opened (as
                // the direct renderer reads it): without one this is not GIF data, and the next
                // DIRECT is read from its first tag.
                image_run_fills = open();
                image_left = image_run_fills ? nloop * 16 - bytes : 0;
                image_run = bytes;
            }
        }
    };

    while (in.left() >= 4) {
        const u32 code = le32(in.take(4));
        const u32 command = (code >> 24) & 0x7F;
        const u32 imm = code & 0xFFFF;
        const u32 num = (code >> 16) & 0xFF;
        if (command == 0x20) {
            in.skip(in.left() < 4 ? in.left() : 4);
        } else if (command == 0x30 || command == 0x31) {
            in.skip(in.left() < 16 ? in.left() : 16);
        } else if (command == 0x4A) {
            const u32 size = (num == 0 ? 256u : num) * 8;
            if (size > in.left()) {
                in.skip(in.left());
            } else if (out.covering()) {
                out.program(imm, in.take(size), size);
            } else {
                in.skip(size);
            }
        } else if (command == 0x50 || command == 0x51) {
            const u32 size = (imm == 0 ? 65536u : imm) * 16;
            if (size > in.left()) {
                break;
            }
            // NOP NOP NOP DIRECT, in the console's byte order, as the data after it is and the
            // direct renderer reads it.
            const u8 head[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                 static_cast<u8>(imm), static_cast<u8>(imm >> 8), 0, 0x50};
            direct_at = out.gif_size();
            out.gif(head, 16);
            // A new DIRECT is read from its first tag, but for image data that runs on into it.
            packed_left = skip_left = 0;
            image_run = image_left < size ? image_left : size;
            image_run_fills = image_run != 0 && open();
            image_left -= image_run;
            for (u32 done = 0; done < size;) {
                const u32 n = size - done < kWindowBytes / 2 ? size - done : kWindowBytes / 2;
                const u8* d = in.take(n);
                // The world's marker (renderer::GifInterpreter::kWorldMarker) and the first moby
                // marker (kMobyMarker, where the game drew mobys of a list of their own): one
                // PACKED A+D write to the NOP register, a DIRECT of its own.
                if (done == 0 && imm == 2 && (le64(d + 24) & 0xFF) == 0x7F) {
                    const u64 marker = le64(d + 16) >> 48;
                    if (found.world_marker == kNone && marker == kWorldMarker) {
                        found.world_marker = direct_at;
                    }
                    if (found.moby_marker == kNone && marker == kMobyMarker) {
                        found.moby_marker = direct_at;
                    }
                }
                const u64 gif = out.gif_size();
                out.gif(d, n);
                track(d, n, size - done - n, gif);
                done += n;
            }
            // What a tag announced past the DIRECT's end is not read from the next one.
            image_run = 0;
        } else if (command >= 0x60) {
            const u32 vn = (command >> 2) & 3;
            const u32 vl = command & 3;
            const u32 bits = vl == 0 ? 32 : vl == 1 ? 16 : vl == 2 ? 8 : 16;
            const u32 count = num == 0 ? 256 : num;
            const u32 components = vl == 3 ? 1 : vn + 1;
            const u32 size = ((count * components * bits + 31) / 32) * 4;
            if (size > in.left()) {
                in.skip(in.left());
                continue;
            }
            const u64 position = in.position();
            const u8* data = in.take(size);
            const u32 address = imm & 0x3FF;
            if (out.covering()) {
                out.unpack(address, vn, vl, count, position, data, size);
            }
            if (vn == 3 && vl == 0 && count == 1 && address == 0) {
                // A strip's GIF tag: a triangle strip (PRIM 4) of NLOOP vertices.
                const u64 tag = le64(data);
                strip_tag = ((tag >> 47) & 7) == 4 && (tag & 0x7FFF) >= 3;
                strip_count = static_cast<u32>(tag & 0x7FFF);
                second_texture = ((tag >> 56) & 1) != 0;
                // PRIM's FGE (bit 5): the tag's PRIM when PRE is set, else the register's.
                const u64 prim = ((tag >> 46) & 1) != 0 ? tag >> 47 : reg_prim;
                strip_fog = ((prim >> 5) & 1) != 0;
                strip_context = ((prim >> 9) & 1) != 0;
                strip_blend_disabled = ((tag >> 46) & 1) != 0 && ((prim >> 6) & 1) == 0;
                has_st = has_rgba = has_xyz = false;
            } else if (strip_tag && address == 1 && vn == 1 && vl == 0 && count == strip_count) {
                std::memcpy(strip_st, data, count * 8);
                has_st = true;
            } else if (strip_tag && address == 2 && vn == 3 && vl == 2 && count == strip_count) {
                std::memcpy(strip_rgba, data, count * 4);
                has_rgba = true;
            } else if (strip_tag && address == 3 && vn == 2 && vl == 0 && count == strip_count) {
                std::memcpy(strip_xyz, data, count * 12);
                has_xyz = true;
            }
            if (vn == 3 && vl == 0) {
                for (u32 q = 0; q < count; ++q) {
                    const u32 at_vu = (address + q) & 0x3FF;
                    if (at_vu >= 0x3AC && at_vu <= 0x3AF) {
                        const u32 i = at_vu - 0x3AC;
                        for (u32 w = 0; w < 4; ++w) {
                            vu_fog[i * 4 + w] = le32(data + q * 16 + w * 4);
                        }
                        vu_fog_set |= 1u << i;
                    }
                }
            }
        } else if ((command == 0x14 || command == 0x15 || command == 0x17)
                   && found.before_world == kNone) {
            // The first VU1 program the frame starts: the 2D data so far comes before the world.
            found.before_world = out.gif_size();
        }
        if (command == 0x14 || command == 0x15 || command == 0x17) {
            const u32 strips_before = out.strips();
            const Context& gs = contexts[strip_tag && strip_context ? 1 : 0];
            if (strip_tag && has_st && has_rgba && has_xyz) {
                Strip strip;
                strip.count = strip_count;
                strip.tex0 = gs.tex0;
                strip.tex1 = gs.tex1;
                strip.clamp = gs.clamp;
                strip.alpha = gs.alpha;
                strip.test = gs.test;
                strip.z_masked = gs.zbuf_seen && ((gs.zbuf >> 32) & 1) != 0;
                strip.z_written = gs.zbuf_seen && ((gs.zbuf >> 32) & 1) == 0;
                strip.blend_disabled = strip_blend_disabled;
                strip.surface = surface;
                strip.previous_parent = previous_effect_parent;
                strip.uv_enabled = uv_enabled;
                strip.uv_phase = uv_phase;
                // UpdateViewContext's terms (renderer/world/fog.h): the slope per integer unit is
                // fog_mul over the near plane, the offset fog_add.
                if (strip_fog && (vu_fog_set & 0xD) == 0xD) {
                    strip.fogged = 1;
                    strip.fog_mul = vu_fog[3];
                    strip.fog[0] = vu_fog[11];
                    strip.fog[1] = vu_fog[12];
                    strip.fog[2] = vu_fog[13];
                    strip.fog_colour = static_cast<u32>(reg_fogcol & 0xFFFFFF);
                }
                const u32 uv_at = second_texture ? 2u : 0u;
                strip.uv_offset[0] = uv_offsets[uv_at];
                strip.uv_offset[1] = uv_offsets[uv_at + 1];
                strip.uv_amplitude = second_texture ? uv_amplitude ^ 0x80000000u : uv_amplitude;
                const u32 tbp = static_cast<u32>(gs.tex0 & 0x3FFF);
                const u32 cbp = static_cast<u32>((gs.tex0 >> 37) & 0x3FFF);
                const u32 blocks[kStripImages] = {cbp, tbp};
                for (const u32 block : blocks) {
                    u32 index = 0;
                    if (out.latest_image(block, index) && out.image_bytes(index) > 0) {
                        out.take_image(index);
                        ++strip.upload_count;
                    }
                }
                Vertex* vertices = out.strip(strip, strip_count);
                for (u32 k = 0; k < strip_count; ++k) {
                    Vertex& v = vertices[k];
                    v.x = le32(strip_xyz + k * 12);
                    v.y = le32(strip_xyz + k * 12 + 4);
                    v.z = le32(strip_xyz + k * 12 + 8);
                    v.s = le32(strip_st + k * 8);
                    v.t = le32(strip_st + k * 8 + 4);
                    v.rgba = le32(strip_rgba + k * 4);
                }
                out.strip_done();
            }
            if (out.covering()) {
                out.start(command, imm, out.strips() > strips_before, gs.alpha, gs.test, gs.tex0);
            }
            strip_tag = false;
        }
    }
    // Keep the early effects below the scenery, including partially blended surface layers.
    if (after_early_effects) {
        const u32 from = at_world ? strips_at_world : 0;
        if (from < strips_after_early_effects) {
            out.before_mobys(from, strips_after_early_effects);
        }
    }
    return found;
}

}  // namespace openrac::frontend::display_list
