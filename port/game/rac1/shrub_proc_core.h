// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// ShrubProc in the host's own floating point (shrub_proc.h, ShrubArithmetic::Host): the walk of
// the shrub classes and their instances, the tests, fades and billboards, written once for the
// PS3's two processors. The PPU runs it in shrub_proc.cpp, an SPU in scene/cell/poses.cpp, each
// reading game memory its own way: the numbers and their order are the same, so are the instances
// drawn and their alphas. A billboard's corners may be a last place apart (the square root of each
// processor's library).
//
// Every sum is a double, rounded to nearest on both processors; a float is made only of the
// answer. The SPU's own single floats round toward zero, so none is summed here.
//
// Read by both processors' compilers (C++17, no library beyond <cstdint>, <cstring>, <cmath>).

#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

namespace openrac::game::rac1::shrub_core {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using s32 = std::int32_t;

// ShrubProc's lists in the scratchpad, each a run of 4-byte entries: the billboards (0x2000 to
// 0x2C00), a class's opaque meshes (0x2C00 to 0x3000), the fading meshes (0x3700 to 0x3B00) and
// the meshes clipped at the guard band (0x3D00 to 0x3F00). An instance that finds its list full
// is not drawn.
inline constexpr int kBillboardSlots = 0xC00 / 4;
inline constexpr int kOpaqueSlots = 0x400 / 4;
inline constexpr int kFadingSlots = 0x400 / 4;
inline constexpr int kClippedSlots = 0x200 / 4;

// The shrub globals, at the same distance from the moby table's end pointer in every program of
// both versions (gp - 0x6834 on in the NTSC-U boot program).
inline constexpr u32 kClassCount = 0x4AC;  // the classes in the class table, then the instances
inline constexpr u32 kMatrices = 0x4BC;    // 0x40 bytes an instance: columns, colour, scale
inline constexpr u32 kDrawCap = 0x4C4;     // the draw distance cap (500), a float's bits

// The camera as shrub_view gives it, in words: the eye, the view matrix's rows, the near plane,
// the sides, the guard band, the radius scales, the depth guards and the draw distance cap.
inline constexpr u32 kViewWords = 23;

inline float float_of(u32 bits) {
    float f;
    std::memcpy(&f, &bits, sizeof f);
    return f;
}

// The view in the host's own numbers.
struct View {
    double eye[3] = {};
    double rows[3][3] = {};
    double near_plane = 0;
    double sides[2] = {}, guard[2] = {}, depth[2] = {};
    double radius[3] = {};
    double cap = 0;
    s32 cap_bits = 0;
};

inline View view_of(const u32* word) {
    View v;
    for (double& x : v.eye) {
        x = float_of(*word++);
    }
    for (auto& row : v.rows) {
        for (double& x : row) {
            x = float_of(*word++);
        }
    }
    v.near_plane = float_of(*word++);
    for (double& x : v.sides) {
        x = float_of(*word++);
    }
    for (double& x : v.guard) {
        x = float_of(*word++);
    }
    for (double& x : v.radius) {
        x = float_of(*word++);
    }
    for (double& x : v.depth) {
        x = float_of(*word++);
    }
    v.cap_bits = static_cast<s32>(*word);
    v.cap = float_of(*word);
    return v;
}

// What the per-instance part (0x228F0C..0x229124) makes of one instance.
struct Verdict {
    bool culled = false;      // past its draw distance or wholly behind the near plane
    bool off_sides = false;   // wholly outside the 4:3 view's sides
    bool clipped = false;     // across the guard band: drawn whole by the clipping program
    bool billboard = false;   // a billboard goes to the list, at billboard_alpha
    bool mesh = true;         // the mesh is drawn (false: the billboard alone)
    u32 billboard_alpha = 0;  // GS units
    s32 mesh_fade = 0x8000;   // min(.., 0x8000); 0x8000 the opaque list, else alpha fade >> 8
};

// A float to 20.12 fixed point, as the console's ftoi12 cuts and holds it.
inline s32 fixed12(double x) {
    const double scaled = x * 4096.0;
    if (scaled >= 2147483647.0) {
        return 0x7FFFFFFF;
    }
    if (scaled <= -2147483648.0) {
        return static_cast<s32>(0x80000000u);
    }
    return static_cast<s32>(scaled);
}

inline s32 min32(s32 a, s32 b) {
    return a < b ? a : b;
}

// The first test, by its own sums in their order: whether the instance is culled. Most of a
// level's shrubs are, each tick; the test is asked first, of numbers held in registers (a number
// stored and read straight back stalls the PS3's processor).
inline bool culls(float s0, float s1, float s2, float s3, double distance, const View& v) {
    const double r = s3;
    const double rel0 = static_cast<double>(s0) - v.eye[0];
    const double rel1 = static_cast<double>(s1) - v.eye[1];
    const double rel2 = static_cast<double>(s2) - v.eye[2];
    double z = 0.0;
    z += v.rows[0][2] * rel0;
    z += v.rows[1][2] * rel1;
    z += v.rows[2][2] * rel2;
    const double near_test = v.near_plane - (z + r);
    const double far_test = (distance - r) - (z - r);
    return far_test < 0 || !(near_test < 0);
}

// The console's tests, fades and cross-fade in the same order, without its rounding: an instance
// within a rounding of an edge may be judged a tick apart from the console; nothing else differs.
// `distance` is already capped and not 0.
inline Verdict judge(
    const float sphere[4], double distance, u32 fade_distance, bool has_billboard, const View& v
) {
    Verdict out;
    const double r = sphere[3];
    double view[3] = {};
    for (int i = 0; i < 3; ++i) {
        const double rel = static_cast<double>(sphere[i]) - v.eye[i];
        for (int j = 0; j < 3; ++j) {
            view[j] += v.rows[i][j] * rel;
        }
    }
    const double z = view[2];
    const double side[2] = {z + r, z - r};
    const double near_test = v.near_plane - side[0];
    const double far_test = (distance - r) - side[1];
    if (far_test < 0 || !(near_test < 0)) {
        out.culled = true;
        return out;
    }
    const s32 far_fade = fixed12(far_test);
    double scaled_x = 0;
    for (int k = 0; k < 2; ++k) {
        const double scaled = v.sides[k] * z;
        const double across = std::fabs(view[k]);
        const double reach = v.radius[k] * r;
        const double inside = scaled - (across - reach);
        const double clip = scaled * v.guard[k] - (across + reach * v.radius[2]);
        const double depth = side[k] - v.depth[k];
        out.off_sides = out.off_sides || inside < 0;
        // Across the guard band, in front of the near depth guard or behind the far one.
        out.clipped = out.clipped || clip < 0 || (k == 0 ? !(depth < 0) : depth < 0);
        if (k == 0) {
            scaled_x = scaled;
        }
    }
    if (out.clipped) {
        return out;
    }
    s32 mesh = far_fade;
    if (has_billboard) {
        // The cross-fade, the high halves of the console's 64-bit words: below F the mesh alone,
        // from F + 8 the billboard alone.
        const s32 fade = static_cast<s32>(fade_distance & 0xFF) << 12;
        s32 billboard = 0x8000;
        if (fade != 0) {
            const s32 into = fixed12(z > 0.0 ? z : 0.0) - fade;
            mesh = 0x8000 - into - (scaled_x != 0 ? 1 : 0);
            if (into < 0) {
                out.mesh_fade = min32(mesh, 0x8000);
                return out;
            }
            billboard = min32(into, 0x8000);
        }
        const u32 alpha = static_cast<u32>(billboard) >> 8;
        out.billboard = true;
        if (alpha == 0x80) {
            // The billboard alone, fading at half the mesh's rate towards the draw distance.
            out.mesh = false;
            out.billboard_alpha = static_cast<u32>(min32(far_fade >> 1, 0x8000)) >> 8;
            return out;
        }
        out.billboard_alpha = alpha;
    }
    out.mesh_fade = min32(mesh, 0x8000);
    return out;
}

// An instance's 0x20 bytes as the walk reads them: its bounding sphere, its draw distance (a
// float's bits) and fade distance, and its index among the level's instances.
struct Instance {
    float sphere[4];
    u32 distance_bits;
    u8 fade_distance;
    u16 index;
};

// What the walk gives of one instance it draws, for `Sink::put`. The fields set are named by the
// flags: a later instance of the same index sets only its own.
inline constexpr u32 kSetMesh = 1;
inline constexpr u32 kSetBillboard = 2;

// The billboard sprite of instance block `block` (its 0x40 bytes) from the class's record
// `record` (fade, width, height, bottom offset): turned about Z towards the eye (the direction to
// the instance from it, normalised in 3D, its x and y kept), corners origin
// + y W (d.y, -d.x, 0) + (z H + offset) Z for (y, z) in (+-1/2, 0 or 1), the sizes times the class
// scale and the instance's column lengths (4.12, as the loader packs them), in the sphere's
// 1/1024 units. Column-major, as renderer::Mat4.
template <typename Memory>
void billboard_matrix(const Memory& m, u32 block, u32 record, const View& v, float out[16]) {
    const u32 lengths = m.template at<u32>(block + 0x2C);
    const double across = static_cast<double>(static_cast<s32>(lengths & 0xFFFF)) / 4096.0;
    const double up = static_cast<double>(static_cast<s32>(lengths >> 16)) / 4096.0;
    const double scale = m.template at<float>(block + 0x3C);
    const double w = m.template at<float>(record + 4) * across * scale / 1024.0;
    const double h = m.template at<float>(record + 8) * up * scale / 1024.0;
    const double o = m.template at<float>(record + 12) * up * scale / 1024.0;
    const float x = m.template at<float>(block + 0x30);
    const float y = m.template at<float>(block + 0x34);
    const float z = m.template at<float>(block + 0x38);
    const double rx = x - v.eye[0], ry = y - v.eye[1], rz = z - v.eye[2];
    const double q = 1.0 / std::sqrt(rx * rx + ry * ry + rz * rz);
    const double dx = rx * q, dy = ry * q;
    const float matrix[16] = {
        static_cast<float>(dx),     static_cast<float>(dy),      0, 0,
        static_cast<float>(w * dy), static_cast<float>(-w * dx), 0, 0,
        0,                          0,                           static_cast<float>(h), 0,
        x,                          y,                           static_cast<float>(z + o), 1,
    };
    std::memcpy(out, matrix, sizeof matrix);
}

// The walk: ShrubProc over the classes of `class_table` and the instances of each, with the
// level's shrub globals at `moby_end` (the moby table's end pointer). `m.at<T>(address)` reads a
// number of game memory (0 where there is none), `m.instance(address, n, instance)` the n-th
// instance of a class's run from `address`; `sink.begin(count)` is told the level's instances
// before any is put, `sink.put(index, flags, mesh, billboard, matrix)` takes what an instance draws
// (matrix only with kSetBillboard). The instance count, or -1 when the globals are not usable
// (nothing begun or put).
template <typename Memory, typename Sink>
s32 walk(const Memory& m, u32 moby_end, u32 class_table, const View& v, Sink& sink) {
    const s32 classes = m.template at<s32>(moby_end + kClassCount);
    const u32 matrices = m.template at<u32>(moby_end + kMatrices);
    const s32 count = m.template at<s32>(moby_end + kClassCount + 4);
    if (class_table == 0 || classes <= 0 || classes > 0x100 || count <= 0 || count > 0x10000) {
        return -1;
    }
    sink.begin(count);
    int billboards = 0, fading = 0, clipped = 0;
    float matrix[16];
    for (s32 c = 0; c < classes; ++c) {
        const u32 cls = m.template at<u32>(class_table + 4 * static_cast<u32>(c));
        // Mode bit 0 leaves the class out.
        if ((m.template at<u16>(cls + 0x14) & 1) != 0) {
            continue;
        }
        const u16 instances = m.template at<u16>(cls + 0x16);
        const u32 first = m.template at<u32>(cls + 0x18);
        const u32 record = m.template at<u32>(cls + 0x1C);
        int opaque = 0;
        for (u32 n = 0; n < instances; ++n) {
            Instance inst;
            m.instance(first, n, inst);
            // pminw with the cap on the floats' bits; 0 skips the instance.
            const bool capped = v.cap_bits < static_cast<s32>(inst.distance_bits);
            if ((capped ? v.cap_bits : static_cast<s32>(inst.distance_bits)) == 0) {
                continue;
            }
            const double distance = capped ? v.cap : float_of(inst.distance_bits);
            if (culls(inst.sphere[0], inst.sphere[1], inst.sphere[2], inst.sphere[3], distance, v)) {
                continue;
            }
            const Verdict verdict =
                judge(inst.sphere, distance, inst.fade_distance, record != 0, v);
            if (verdict.culled || inst.index >= static_cast<u32>(count)) {
                continue;
            }
            // Wholly outside the 4:3 view's sides the game culls it; the port's wider pictures
            // draw it as the game would there, and it takes no place in the game's lists.
            const bool counted = !verdict.off_sides;
            if (verdict.clipped) {
                if (!counted || clipped < kClippedSlots) {
                    clipped += counted ? 1 : 0;
                    sink.put(inst.index, kSetMesh, 0x80, 0, nullptr);
                }
                continue;
            }
            u32 flags = 0;
            u8 billboard = 0;
            if (verdict.billboard) {
                if (counted && billboards == kBillboardSlots) {
                    continue;
                }
                billboards += counted ? 1 : 0;
                flags |= kSetBillboard;
                billboard = static_cast<u8>(verdict.billboard_alpha);
                billboard_matrix(m, matrices + 0x40u * inst.index, record, v, matrix);
            }
            u8 mesh = 0;
            if (verdict.mesh) {
                if (verdict.mesh_fade == 0x8000) {
                    if (!counted || opaque < kOpaqueSlots) {
                        opaque += counted ? 1 : 0;
                        flags |= kSetMesh;
                        mesh = 0x80;
                    }
                } else if (!counted || fading < kFadingSlots) {
                    fading += counted ? 1 : 0;
                    flags |= kSetMesh;
                    mesh = static_cast<u8>(static_cast<u32>(verdict.mesh_fade) >> 8);
                }
            }
            if (flags != 0) {
                sink.put(inst.index, flags, mesh, billboard, matrix);
            }
        }
    }
    return count;
}

}  // namespace openrac::game::rac1::shrub_core
