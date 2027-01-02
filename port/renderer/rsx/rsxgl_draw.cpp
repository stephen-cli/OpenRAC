// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// What reaches the RSX (rsxgl_internal.h): the surface drawn into, GL's state, the layer's
// programs and their numbers, draws, clears, and the copies between framebuffers.
//
// Which way up. A texture's and an off-screen framebuffer's rows are in GL's order in memory, the
// first row y = 0, so what is drawn into a texture is sampled as GL samples it. The screen's rows
// run downwards. The RSX's own window coordinates count rows of memory, so the viewport turns y
// over on the screen and nowhere else, and with it the winding that faces front.

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <malloc.h>
#include <map>
#include <memory>
#include <vector>

#include "common/env.h"
#include "common/log.h"
#include "common/prefetch.h"
#include "renderer/gl/gpu_draw.h"
#include "renderer/rsx/rsxgl_internal.h"
#include "renderer/rsx/rsxgl_spu.h"
#include "rsx_programs.h"

namespace openrac::rsxgl {

using namespace openrac::gl;

namespace {

// ---- The programs ----

// A vertex program.
struct Loaded {
    const rsxVertexProgram* vertex = nullptr;
    const void* vertex_code = nullptr;
};

// A fragment program.
struct Fragment {
    const rsxFragmentProgram* program = nullptr;
    Memory code;  // in the RSX's memory, where the RSX reads a fragment program from
};

// The parts of mesh.fp and of direct.fp that a draw can do without (the programs say what
// each is). A set of parts is the sum of their numbers, and each program is assembled once
// for every set (cmake/Window.cmake names the parts in this order): the RSX fills a pixel
// the faster the shorter its program (README.md, "Fragment programs by their parts").
namespace mesh_part {
constexpr u32 kMaterial = 1;
constexpr u32 kCutout = 2;
constexpr u32 kLeftOut = 4;
constexpr u32 kFog = 8;
constexpr u32 kAdded = 16;
constexpr u32 kSets = 32;
}  // namespace mesh_part

namespace direct_part {
constexpr u32 kFog = 1;
constexpr u32 kAlphaTest = 2;
constexpr u32 kWeight = 4;
constexpr u32 kSets = 8;
}  // namespace direct_part

const unsigned char* const kMeshFragments[mesh_part::kSets] = {
    programs::mesh_00_fpo, programs::mesh_01_fpo, programs::mesh_02_fpo, programs::mesh_03_fpo,
    programs::mesh_04_fpo, programs::mesh_05_fpo, programs::mesh_06_fpo, programs::mesh_07_fpo,
    programs::mesh_08_fpo, programs::mesh_09_fpo, programs::mesh_10_fpo, programs::mesh_11_fpo,
    programs::mesh_12_fpo, programs::mesh_13_fpo, programs::mesh_14_fpo, programs::mesh_15_fpo,
    programs::mesh_16_fpo, programs::mesh_17_fpo, programs::mesh_18_fpo, programs::mesh_19_fpo,
    programs::mesh_20_fpo, programs::mesh_21_fpo, programs::mesh_22_fpo, programs::mesh_23_fpo,
    programs::mesh_24_fpo, programs::mesh_25_fpo, programs::mesh_26_fpo, programs::mesh_27_fpo,
    programs::mesh_28_fpo, programs::mesh_29_fpo, programs::mesh_30_fpo, programs::mesh_31_fpo,
};

const unsigned char* const kDirectFragments[direct_part::kSets] = {
    programs::direct_00_fpo,
    programs::direct_01_fpo,
    programs::direct_02_fpo,
    programs::direct_03_fpo,
    programs::direct_04_fpo,
    programs::direct_05_fpo,
    programs::direct_06_fpo,
    programs::direct_07_fpo,
};

Loaded g_direct;
Loaded g_sky;
Loaded g_mesh;
Loaded g_moby;
Loaded g_effect;
Fragment g_sky_fragment;
Fragment g_copy_fragment;
Fragment g_mesh_fragments[mesh_part::kSets];      // mesh.vp's draws and moby.vp's
Fragment g_direct_fragments[direct_part::kSets];  // direct.vp's draws and effect.vp's
Fragment g_modulate_fragments[4];                 // modulate.fp: its weight 1, seen 2
// An effect draw's depth test is its program's, by the scene's depth buffer on unit 1
// (modulate.fp's part seen; "The effects' quads at a smaller size").
bool g_effect_seen = false;
const Fragment* g_fragment_set = nullptr;  // the RSX's fragment program now
Image g_white;  // one white texel: what a unit samples when the draw binds nothing

// ---- What the RSX was last told ----
//
// A picture's effect and 2D draws come by the hundred and differ from one to the next in a
// texture or a blend, while a draw's words were its vertex array's attributes, its program's
// constants, its texture and GL's whole state. What the RSX was last told of these is kept, and
// a draw tells it what differs. Words that reach the RSX another way (a record's, copied; an
// instance's in place; a pass's by the SPU) are not followed: they forget what they may have
// changed (forget_told).

// An attribute's vertex array: where it is, and its stride, size and type as one number.
struct AttributeTold {
    u32 offset = 0;
    u32 form = 0;
};

AttributeTold g_attribute_told[kAttributes];
u32 g_attributes_told = 0;  // a bit for each attribute whose g_attribute_told is the RSX's

// A unit's texture: its memory and shape, and how it is sampled.
struct TextureTold {
    u32 offset = 0;
    u32 size = 0;
    u32 pitch = 0;
    u32 sampled = 0;
    bool operator==(const TextureTold&) const = default;
};

TextureTold g_texture_told[kTextureUnits];
u32 g_textures_told = 0;  // a bit for each unit, as g_attributes_told

// The constants of the direct, effect or sky program: the rows from its first that the RSX
// has. They are the loaded vertex program's: another's load ends them (use_vertex).
constexpr u32 kMostConstantsTold = 13;

struct ConstantsTold {
    u32 count = 0;
    alignas(16) float rows[kMostConstantsTold][4];
};

ConstantsTold g_constants_told;
u32 g_constant_loads = 1;  // counts the loads of such constants and their losses

// The GL program the told constants were worked out from, its count of changes then
// (Program::changed) and the fragment program its draw took: a draw of that program, unchanged
// and with no other load of constants since, works nothing out.
struct UniformsTold {
    GLuint program = 0;
    u32 changed = 0;
    u32 loads = 0;
    const Fragment* fragment = nullptr;
};

UniformsTold g_uniforms_told;

// Commands are being written somewhere else than the command buffer (Capture): what is kept of
// the RSX is neither compared with nor changed.
bool g_capturing = false;

void forget_told() {
    g_attributes_told = 0;
    g_textures_told = 0;
    g_constants_told.count = 0;
    ++g_constant_loads;
}

// The layer's own vertices for a copy, in the direct program's layout.
struct CopyVertex {
    float x, y, z;
    float s, t, q;
    unsigned char rgba[4];
    float fog;
};

constexpr u32 kCopyVertices = 6;

void load(Loaded& into, const unsigned char* vertex) {
    into.vertex = reinterpret_cast<const rsxVertexProgram*>(vertex);
    void* code = nullptr;
    u32 size = 0;
    rsxVertexProgramGetUCode(into.vertex, &code, &size);
    into.vertex_code = code;
}

bool load(Fragment& into, const unsigned char* fragment) {
    into.program = reinterpret_cast<const rsxFragmentProgram*>(fragment);
    void* code = nullptr;
    u32 size = 0;
    rsxFragmentProgramGetUCode(into.program, &code, &size);
    into.code = allocate(size);
    if (into.code.address == nullptr) {
        return false;
    }
    write_memory(into.code.address, code, size);
    return true;
}

// ---- The surface ----

u32 turned(const Target& target, GLint y, GLint high) {
    const GLint top = target.screen ? static_cast<GLint>(target.height) - y - high : y;
    return static_cast<u32>(std::clamp(top, 0, static_cast<GLint>(target.height)));
}

void apply_viewport(const Target& target) {
    const auto x = static_cast<float>(g.viewport[0]);
    const auto y = static_cast<float>(g.viewport[1]);
    const auto wide = static_cast<float>(g.viewport[2]);
    const auto high = static_cast<float>(g.viewport[3]);
    // GL's depth: -1 to 1 in device coordinates is 0 to 1 in the buffer.
    const float scale[4] = {wide * 0.5f, target.screen ? -high * 0.5f : high * 0.5f, 0.5f, 0.0f};
    const float offset[4] = {
        x + wide * 0.5f,
        target.screen ? static_cast<float>(target.height) - y - high * 0.5f : y + high * 0.5f,
        0.5f,
        0.0f,
    };
    rsxSetViewport(
        g.context,
        static_cast<u16>(std::clamp(g.viewport[0], 0, 4095)),
        static_cast<u16>(turned(target, g.viewport[1], g.viewport[3])),
        static_cast<u16>(std::clamp(g.viewport[2], 0, 4096)),
        static_cast<u16>(std::clamp(g.viewport[3], 0, 4096)),
        0.0f,
        1.0f,
        scale,
        offset
    );
}

void apply_scissor(const Target& target) {
    if (!g.scissor_test) {
        rsxSetScissor(
            g.context, 0, 0, static_cast<u16>(target.width), static_cast<u16>(target.height)
        );
        return;
    }
    const GLint x0 = std::clamp(g.scissor[0], 0, static_cast<GLint>(target.width));
    const GLint x1 = std::clamp(g.scissor[0] + g.scissor[2], x0, static_cast<GLint>(target.width));
    const GLint y0 = std::clamp(g.scissor[1], 0, static_cast<GLint>(target.height));
    const GLint y1 = std::clamp(g.scissor[1] + g.scissor[3], y0, static_cast<GLint>(target.height));
    rsxSetScissor(
        g.context,
        static_cast<u16>(x0),
        static_cast<u16>(turned(target, y0, y1 - y0)),
        static_cast<u16>(x1 - x0),
        static_cast<u16>(y1 - y0)
    );
}

// Z-cull for the surface whose depth buffer is at `offset`, where it has cull memory
// (rsxgl_internal.h, claim_cull).
void apply_cull(u32 offset) {
    if (!cull_live(offset)) {
        rsxSetZCullEnable(g.context, GCM_FALSE, GCM_FALSE);
        return;
    }
    rsxSetZCullEnable(g.context, GCM_TRUE, GCM_FALSE);
    rsxSetZCullControl(g.context, GCM_ZCULL_GREATER, GCM_ZCULL_MSB);
    rsxSetZCullLimit(g.context, 0x100, 0x100);
}

// Makes `target` the RSX's surface; on the screen, the colour buffer of that number.
void set_surface(const Target& target, u32 screen_buffer) {
    gcmSurface surface;
    std::memset(&surface, 0, sizeof surface);
    surface.type = GCM_SURFACE_TYPE_LINEAR;
    surface.antiAlias = GCM_SURFACE_CENTER_1;
    surface.width = static_cast<u16>(target.width);
    surface.height = static_cast<u16>(target.height);
    for (int i = 0; i < 4; ++i) {
        surface.colorLocation[i] = GCM_LOCATION_RSX;
        surface.colorPitch[i] = 64;
    }
    // The screen's too, though its alpha is never shown: onto an X8R8G8B8 surface RPCS3 blended
    // with a source alpha of one (tools/ps3/rsxgl-test; the console itself was not asked).
    surface.colorFormat = GCM_SURFACE_A8R8G8B8;
    surface.colorTarget = GCM_SURFACE_TARGET_0;
    if (target.screen) {
        surface.colorOffset[0] = g.colour[screen_buffer].offset;
        surface.colorPitch[0] = g.colour_pitch;
    } else if (target.colour != nullptr) {
        surface.colorOffset[0] = target.colour->memory.offset;
        surface.colorPitch[0] = target.colour->pitch;
    } else {
        surface.colorTarget = GCM_SURFACE_TARGET_NONE;
    }
    // A surface has a depth buffer whether GL attached one or not: without one the screen's
    // stands in, and the draws neither test nor write depth (apply_state).
    surface.depthFormat = GCM_SURFACE_ZETA_Z24S8;
    surface.depthLocation = GCM_LOCATION_RSX;
    surface.depthOffset = target.depth != nullptr ? target.depth->memory.offset : g.depth.offset;
    surface.depthPitch = target.depth != nullptr ? target.depth->pitch : g.depth_pitch;
    // Its buffers' tiled regions (rsxgl_internal.h, allocate_surface): the screen's are laid
    // out for one, an image where it was made to be drawn into.
    if (surface.colorTarget != GCM_SURFACE_TARGET_NONE
        && (target.screen || target.colour->surface)) {
        bind_surface(surface.colorOffset[0], surface.colorPitch[0], target.height);
    }
    if (target.depth == nullptr || target.depth->surface) {
        bind_surface(
            surface.depthOffset,
            surface.depthPitch,
            target.depth != nullptr ? target.depth->height : g.height
        );
    }
    rsxSetSurface(g.context, &surface);
    apply_cull(surface.depthOffset);
    // What was drawn into the surface before may be read as a texture now.
    g.texels_written = true;
}

// The surface the RSX draws into. False when the framebuffer has nothing to draw into.
bool apply_target(Target& target) {
    if (!target_of(g.draw_framebuffer, target)) {
        return false;
    }
    if (g.target_stale) {
        set_surface(target, g.drawn);
        g.target_stale = false;
        g.state_stale = true;
    }
    return true;
}

// Takes the RSX off the surface it draws into, onto the screen's next colour buffer, where
// nothing is drawn. RPCS3 writes a surface back to the program's memory when it stops being the
// target, which a read of that memory waits for.
void park_target() {
    Target screen;
    target_of(0, screen);
    set_surface(screen, (g.drawn + 1) % kBuffers);
    g.target_stale = true;
}

// ---- GL's state ----

u32 colour_mask() {
    return (g.colour_write[0] ? GCM_COLOR_MASK_R : 0) | (g.colour_write[1] ? GCM_COLOR_MASK_G : 0)
           | (g.colour_write[2] ? GCM_COLOR_MASK_B : 0)
           | (g.colour_write[3] ? GCM_COLOR_MASK_A : 0);
}

// GL's blend factors, equations and comparisons have the RSX's own numbers.
void apply_blend() {
    rsxSetBlendEnable(g.context, g.blend ? GCM_TRUE : GCM_FALSE);
    rsxSetBlendEquation(
        g.context, static_cast<u16>(g.blend_equation), static_cast<u16>(g.blend_equation)
    );
    rsxSetBlendFunc(
        g.context,
        static_cast<u16>(g.blend_factor[0]),
        static_cast<u16>(g.blend_factor[1]),
        static_cast<u16>(g.blend_factor[2]),
        static_cast<u16>(g.blend_factor[3])
    );
    rsxSetBlendColor(g.context, g.blend_colour, 0);
    g.blend_stale = false;
}

// Whether a blend factor is the target's alpha, which the lay-over of the effects' smaller
// target leaves as it was ("The effects' quads at a smaller size").
bool reads_alpha(GLenum factor) {
    return factor == GL_DST_ALPHA || factor == GL_ONE_MINUS_DST_ALPHA;
}

void apply_state(const Target& target) {
    // A draw that blends by the target's alpha, after a run of the effects' batches worth
    // drawing smaller.
    if (g.alpha_watch && g.blend
        && (reads_alpha(g.blend_factor[0]) || reads_alpha(g.blend_factor[1])
            || reads_alpha(g.blend_factor[2]) || reads_alpha(g.blend_factor[3]))) {
        g.alpha_read = true;
    }
    if (!g.state_stale) {
        if (g.blend_stale) {
            apply_blend();
        }
        return;
    }
    apply_viewport(target);
    apply_scissor(target);
    const bool has_depth = target.screen || target.depth != nullptr;
    rsxSetDepthTestEnable(g.context, g.depth_test && has_depth ? GCM_TRUE : GCM_FALSE);
    rsxSetDepthFunc(g.context, g.depth_function);
    rsxSetDepthWriteEnable(g.context, g.depth_write && has_depth ? GCM_TRUE : GCM_FALSE);
    // Depths written in an order that is not the cull's are nothing its memory follows.
    const bool culls_order = g.depth_function == GL_GEQUAL || g.depth_function == GL_GREATER
                             || g.depth_function == GL_EQUAL || g.depth_function == GL_NEVER;
    const u32 depth_offset = target.depth != nullptr ? target.depth->memory.offset : g.depth.offset;
    if (has_depth && g.depth_test && g.depth_write && !culls_order && cull_live(depth_offset)) {
        spoil_cull(depth_offset);
        apply_cull(depth_offset);
    }
    rsxSetZMinMaxControl(
        g.context,
        g.depth_clamp ? GCM_FALSE : GCM_TRUE,
        g.depth_clamp ? GCM_TRUE : GCM_FALSE,
        GCM_FALSE
    );
    rsxSetColorMask(g.context, colour_mask());
    apply_blend();
    rsxSetCullFaceEnable(g.context, g.cull ? GCM_TRUE : GCM_FALSE);
    rsxSetCullFace(g.context, g.cull_face == GL_FRONT ? GCM_CULL_FRONT : GCM_CULL_BACK);
    // Off the screen the picture is upside down in the RSX's eyes, and so is every winding.
    const bool counter = (g.front_face == GL_CCW) == target.screen;
    rsxSetFrontFace(g.context, counter ? GCM_FRONTFACE_CCW : GCM_FRONTFACE_CW);
    g.state_stale = false;
}

// A value GL has already makes nothing stale, here and in the setters below: the renderer sets
// its state for every batch of a pass.
void enable(GLenum what, bool on) {
    bool* held = nullptr;
    switch (what) {
        case GL_SCISSOR_TEST:
            held = &g.scissor_test;
            break;
        case GL_BLEND:
            held = &g.blend;
            break;
        case GL_DEPTH_TEST:
            held = &g.depth_test;
            break;
        case GL_DEPTH_CLAMP:
            held = &g.depth_clamp;
            break;
        case GL_CULL_FACE:
            held = &g.cull;
            break;
        default:
            return;
    }
    if (*held == on) {
        return;
    }
    *held = on;
    (what == GL_BLEND ? g.blend_stale : g.state_stale) = true;
}

void gl_enable(GLenum what) {
    enable(what, true);
}

void gl_disable(GLenum what) {
    enable(what, false);
}

void gl_viewport(GLint x, GLint y, GLsizei wide, GLsizei high) {
    g.viewport[0] = x;
    g.viewport[1] = y;
    g.viewport[2] = wide;
    g.viewport[3] = high;
    g.state_stale = true;
}

void gl_scissor(GLint x, GLint y, GLsizei wide, GLsizei high) {
    g.scissor[0] = x;
    g.scissor[1] = y;
    g.scissor[2] = wide;
    g.scissor[3] = high;
    g.state_stale = true;
}

void depth_function(GLenum function) {
    if (g.depth_function == function) {
        return;
    }
    g.depth_function = function;
    g.state_stale = true;
}

void depth_mask(GLboolean on) {
    const bool write = on != GL_FALSE;
    if (g.depth_write == write) {
        return;
    }
    g.depth_write = write;
    g.state_stale = true;
}

void colour_write(GLboolean r, GLboolean green, GLboolean b, GLboolean a) {
    const bool write[4] = {r != GL_FALSE, green != GL_FALSE, b != GL_FALSE, a != GL_FALSE};
    if (std::equal(std::begin(write), std::end(write), std::begin(g.colour_write))) {
        return;
    }
    std::copy(std::begin(write), std::end(write), std::begin(g.colour_write));
    g.state_stale = true;
}

void blend_function(
    GLenum source, GLenum destination, GLenum source_alpha, GLenum destination_alpha
) {
    const GLenum factor[4] = {source, destination, source_alpha, destination_alpha};
    if (std::equal(std::begin(factor), std::end(factor), std::begin(g.blend_factor))) {
        return;
    }
    std::copy(std::begin(factor), std::end(factor), std::begin(g.blend_factor));
    g.blend_stale = true;
}

void blend_equation(GLenum equation) {
    if (g.blend_equation == equation) {
        return;
    }
    g.blend_equation = equation;
    g.blend_stale = true;
}

u32 packed_colour(GLfloat r, GLfloat green, GLfloat b, GLfloat a) {
    const auto channel = [](GLfloat value) {
        return static_cast<u32>(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    return channel(a) << 24 | channel(r) << 16 | channel(green) << 8 | channel(b);
}

void blend_colour(GLfloat r, GLfloat green, GLfloat b, GLfloat a) {
    const u32 colour = packed_colour(r, green, b, a);
    if (g.blend_colour == colour) {
        return;
    }
    g.blend_colour = colour;
    g.blend_stale = true;
}

void cull_face(GLenum face) {
    g.cull_face = face;
    g.state_stale = true;
}

void front_face(GLenum winding) {
    g.front_face = winding;
    g.state_stale = true;
}

void clear_colour(GLfloat r, GLfloat green, GLfloat b, GLfloat a) {
    g.clear_colour = packed_colour(r, green, b, a);
}

void clear_depth(GLdouble depth) {
    g.clear_depth = static_cast<GLfloat>(depth);
}

// As GL clears: within the scissor, and only what the masks let be written.
void clear(GLbitfield mask) {
    Target target;
    if (!apply_target(target)) {
        return;
    }
    apply_state(target);
    u32 what = 0;
    if ((mask & GL_COLOR_BUFFER_BIT) != 0 && (target.screen || target.colour != nullptr)) {
        what |= (g.colour_write[0] ? GCM_CLEAR_R : 0) | (g.colour_write[1] ? GCM_CLEAR_G : 0)
                | (g.colour_write[2] ? GCM_CLEAR_B : 0) | (g.colour_write[3] ? GCM_CLEAR_A : 0);
        rsxSetClearColor(g.context, g.clear_colour);
    }
    const bool has_depth = target.screen || target.depth != nullptr;
    if (has_depth && (mask & GL_DEPTH_BUFFER_BIT) != 0 && g.depth_write) {
        what |= GCM_CLEAR_Z;
    }
    if (has_depth && (mask & GL_STENCIL_BUFFER_BIT) != 0) {
        what |= GCM_CLEAR_S;
    }
    if ((what & (GCM_CLEAR_Z | GCM_CLEAR_S)) != 0) {
        // In doubles: a float has no 16777215.5, and a depth of one came out as 2^24, nothing
        // once shifted.
        const auto depth = static_cast<u32>(
            std::clamp(static_cast<double>(g.clear_depth), 0.0, 1.0) * 16777215.0 + 0.5
        );
        rsxSetClearDepthStencil(g.context, depth << 8);
    }
    if ((what & GCM_CLEAR_Z) != 0) {
        // The depth buffer's z-cull begins at a clear: the cull memory holds what is drawn
        // from one on.
        const u32 offset = target.depth != nullptr ? target.depth->memory.offset : g.depth.offset;
        const u32 rows = target.depth != nullptr ? target.depth->height : g.height;
        const bool was_live = cull_live(offset);
        if (g.scissor_test) {
            spoil_cull(offset);
        } else if (claim_cull(offset, target.width, rows) && !was_live) {
            rsxSetZCullInvalidate(g.context);
        }
        if (was_live != cull_live(offset)) {
            apply_cull(offset);
        }
    }
    if (what != 0) {
        rsxClearSurface(g.context, what);
    }
}

// ---- Textures ----

// GL's filters between levels, GL_NEAREST_MIPMAP_NEAREST to GL_LINEAR_MIPMAP_LINEAR: the RSX has
// its own in the same order.
constexpr GLenum kFirstMipFilter = 0x2700;
constexpr GLenum kLastMipFilter = 0x2703;

// A filter for a texture of that many levels. With one level a filter between levels is the
// filter within the level (the renderer's are linear).
u8 filter(GLenum gl, u32 levels) {
    if (levels > 1 && gl >= kFirstMipFilter && gl <= kLastMipFilter) {
        return static_cast<u8>(GCM_TEXTURE_NEAREST_MIPMAP_NEAREST + (gl - kFirstMipFilter));
    }
    return gl == GL_NEAREST ? GCM_TEXTURE_NEAREST : GCM_TEXTURE_LINEAR;
}

u8 wrap(GLenum gl) {
    return gl == GL_CLAMP_TO_EDGE ? GCM_TEXTURE_CLAMP_TO_EDGE : GCM_TEXTURE_REPEAT;
}

// A texture on a unit of the RSX, sampled as `sampler` says (the texture's own way without one).
void load_texture(
    u32 unit, Image& texture, const Sampler* sampler, u8 zfunc = GCM_TEXTURE_ZFUNC_LESS
) {
    const u8 format = static_cast<u8>(
        (texture.depth ? GCM_TEXTURE_FORMAT_DEPTH24_D8 : GCM_TEXTURE_FORMAT_A8R8G8B8)
        | GCM_TEXTURE_FORMAT_LIN
    );
    const u8 min_filter =
        filter(sampler != nullptr ? sampler->min_filter : texture.min_filter, texture.levels);
    const u8 mag_filter = filter(sampler != nullptr ? sampler->mag_filter : texture.mag_filter, 1);
    const u8 wrap_s = wrap(sampler != nullptr ? sampler->wrap_s : texture.wrap_s);
    const u8 wrap_t = wrap(sampler != nullptr ? sampler->wrap_t : texture.wrap_t);
    texture.used = g.sync;
    // The unit has this texture, sampled so, already (what the RSX was last told).
    if (!g_capturing && unit < kTextureUnits) {
        const TextureTold told{
            texture.memory.offset,
            texture.width << 16 | texture.height,
            texture.pitch,
            u32{format} << 24 | u32{zfunc} << 20 | texture.levels << 16 | u32{min_filter} << 12
                | u32{mag_filter} << 8 | u32{wrap_s} << 4 | u32{wrap_t},
        };
        if ((g_textures_told & 1u << unit) != 0 && g_texture_told[unit] == told) {
            return;
        }
        g_texture_told[unit] = told;
        g_textures_told |= 1u << unit;
    }
    gcmTexture loaded;
    std::memset(&loaded, 0, sizeof loaded);
    loaded.format = format;
    loaded.mipmap = static_cast<u8>(texture.levels);
    loaded.dimension = GCM_TEXTURE_DIMS_2D;
    loaded.cubemap = GCM_FALSE;
    loaded.remap = GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT
                   | GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT
                   | GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT
                   | GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT
                   | GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT
                   | GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT
                   | GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT
                   | GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT;
    loaded.width = static_cast<u16>(texture.width);
    loaded.height = static_cast<u16>(texture.height);
    loaded.depth = 1;
    loaded.location = GCM_LOCATION_RSX;
    loaded.pitch = texture.pitch;
    loaded.offset = texture.memory.offset;
    const auto index = static_cast<u8>(unit);
    rsxLoadTexture(g.context, index, &loaded);
    rsxTextureControl(g.context, index, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
    rsxTextureFilter(g.context, index, 0, min_filter, mag_filter, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
    rsxTextureWrapMode(g.context, index, wrap_s, wrap_t, GCM_TEXTURE_CLAMP_TO_EDGE, 0, zfunc, 0);
}

// The texture GL has on a unit, or the white texel.
void load_bound_texture(u32 unit) {
    Image* texture = image(g.texture[unit]);
    const auto sampler = g.samplers.find(g.sampler[unit]);
    load_texture(
        unit,
        texture != nullptr ? *texture : g_white,
        texture != nullptr && sampler != g.samplers.end() ? &sampler->second : nullptr
    );
}

// ---- The direct program's numbers ----

constexpr float kOpaque = 255.0f / 128.0f;  // the chip's 0x80 is 1

// direct.vp's seven constants (programs/direct.fp says what each is) from direct.frag's uniforms.
void direct_constants(const Program& program, float c[7][4]) {
    const auto value = [&](DirectUniform uniform) {
        return program.uniforms[static_cast<std::size_t>(uniform)][0];
    };
    std::memset(c, 0, sizeof(float) * 7 * 4);
    const auto& offset = program.uniforms[static_cast<std::size_t>(DirectUniform::PixelOffset)];
    c[0][0] = offset[0];
    c[0][1] = offset[1];
    // The texture function.
    const bool textured = value(DirectUniform::Textured) != 0.0f;
    const bool texture_alpha = textured && value(DirectUniform::Tcc) != 0.0f;
    const int function = static_cast<int>(value(DirectUniform::Tfx));
    const float alpha_scale = value(DirectUniform::TexAlphaScale);
    if (!textured) {
        c[1][3] = 1.0f;
    } else if (function == 1) {
        c[1][1] = 1.0f;
    } else {
        c[1][0] = kOpaque;
        c[1][2] = function >= 2 ? 1.0f : 0.0f;
    }
    if (!texture_alpha) {
        c[2][2] = 1.0f;
    } else if (function == 0) {
        c[2][0] = kOpaque * alpha_scale;
    } else {
        c[2][1] = alpha_scale;
        c[2][2] = function == 2 ? 1.0f : 0.0f;
    }
    // Fog.
    const bool fog = value(DirectUniform::FogEnable) != 0.0f;
    const auto& fog_colour = program.uniforms[static_cast<std::size_t>(DirectUniform::FogColour)];
    c[2][3] = fog ? 1.0f : 0.0f;
    c[3][0] = fog_colour[0] / 255.0f;
    c[3][1] = fog_colour[1] / 255.0f;
    c[3][2] = fog_colour[2] / 255.0f;
    c[3][3] = fog ? 0.0f : 1.0f;
    // The alpha test: d is alpha less the reference, both whole numbers.
    switch (static_cast<int>(value(DirectUniform::AlphaTest))) {
        case 2:  // less
            c[4][0] = -1.0f;
            c[4][2] = -0.5f;
            break;
        case 3:  // less or equal
            c[4][0] = -1.0f;
            c[4][2] = 0.5f;
            break;
        case 4:  // equal
            c[4][1] = -1.0f;
            c[4][2] = 0.5f;
            break;
        case 5:  // greater or equal
            c[4][0] = 1.0f;
            c[4][2] = 0.5f;
            break;
        case 6:  // greater
            c[4][0] = 1.0f;
            c[4][2] = -0.5f;
            break;
        case 7:  // not equal
            c[4][1] = 1.0f;
            c[4][2] = -0.5f;
            break;
        default:  // off, or always
            c[4][2] = 1.0f;
            break;
    }
    // The second pass of the double draw keeps what the test fails.
    if (value(DirectUniform::AlphaTest) != 0.0f && value(DirectUniform::AlphaKeepFailing) != 0.0f) {
        c[4][0] = -c[4][0];
        c[4][1] = -c[4][1];
        c[4][2] = -c[4][2];
    }
    c[4][3] = value(DirectUniform::AlphaRef);
    // The blend's weight of the source.
    const float fix = value(DirectUniform::SourceFix);
    switch (static_cast<int>(value(DirectUniform::SourceScale))) {
        case 1:
            c[5][1] = kOpaque;
            break;
        case 2:
            c[5][0] = fix;
            break;
        case 3:
            c[5][2] = kOpaque;
            break;
        case 4:
            c[5][3] = std::min(fix, 1.0f);
            break;
        default:
            c[5][0] = 1.0f;
            break;
    }
    c[6][0] = 255.0f;
    c[6][1] = 0.5f;
    c[6][2] = kOpaque;
}

// The numbers of a copy: the texture as it is, alpha with it.
void copy_constants(float c[7][4]) {
    std::memset(c, 0, sizeof(float) * 7 * 4);
    c[1][1] = 1.0f;
    c[2][1] = 1.0f;
    c[3][3] = 1.0f;
    c[4][2] = 1.0f;
    c[5][0] = 1.0f;
    c[6][0] = 255.0f;
    c[6][1] = 0.5f;
    c[6][2] = 1.0f;
}

// The RSX's programs are told to it when they change: a draw's fragment program is the one
// with the parts the draw needs, whatever its vertex program.
void use_vertex(ProgramKind kind, const Loaded& program) {
    if (g.loaded != kind) {
        rsxLoadVertexProgram(g.context, program.vertex, program.vertex_code);
        g.loaded = kind;
        g_constants_told.count = 0;
        ++g_constant_loads;
    }
}

void use_fragment(const Fragment& fragment) {
    if (g_fragment_set != &fragment) {
        rsxLoadFragmentProgramLocation(
            g.context, fragment.program, fragment.code.offset, GCM_LOCATION_RSX
        );
        g_fragment_set = &fragment;
    }
}

// Makes `program` and `fragment` the RSX's, with `count` constants of four numbers from its
// row `first`: the rows of them the RSX has not already (what the RSX was last told). The rows
// before `first` are the caller's to have loaded. (librsx's rsxSetVertexProgramConstants counts
// single numbers and converts each to an integer on its way into the command buffer.)
void load_program(
    ProgramKind kind,
    const Loaded& program,
    const Fragment& fragment,
    const float* constants,
    u32 count,
    u32 first = 0
) {
    use_vertex(kind, program);
    use_fragment(fragment);
    ConstantsTold& told = g_constants_told;
    ++g_constant_loads;
    if (first + count > kMostConstantsTold) {
        told.count = 0;
        rsxLoadVertexProgramParameterBlock(
            g.context, program.vertex->const_start + first, count, constants
        );
        return;
    }
    // Of the rows given, counted from the first of them.
    const auto has = [&](u32 row) {
        return first + row < told.count
               && std::memcmp(told.rows[first + row], constants + row * 4, sizeof told.rows[0])
                      == 0;
    };
    for (u32 row = 0; row < count;) {
        if (has(row)) {
            ++row;
            continue;
        }
        u32 end = row + 1;
        while (end < count && !has(end)) {
            ++end;
        }
        rsxLoadVertexProgramParameterBlock(
            g.context, program.vertex->const_start + first + row, end - row, constants + row * 4
        );
        row = end;
    }
    std::memcpy(told.rows[first], constants, sizeof told.rows[0] * count);
    // Rows kept past what is known of the RSX's, with a gap before them, stay unknown.
    if (told.count >= first) {
        told.count = std::max(told.count, first + count);
    }
}

// Whether the RSX has the constants and the fragment program of a draw of the GL program
// `name`: it was the last to load constants, and no uniform of it changed since.
bool uniforms_told(ProgramKind kind, GLuint name, const Program& program) {
    const UniformsTold& told = g_uniforms_told;
    if (g.loaded != kind || told.program != name || told.changed != program.changed
        || told.loads != g_constant_loads || told.fragment == nullptr) {
        return false;
    }
    use_fragment(*told.fragment);
    return true;
}

// After the load of a draw's constants: they are the GL program `name`'s as it is.
void tell_uniforms(GLuint name, const Program& program) {
    g_uniforms_told = {name, program.changed, g_constant_loads, g_fragment_set};
}

// The parts of direct.fp that a draw needs, from the numbers of its texcoord[1] to [6]
// (direct_constants' second row on).
u32 direct_parts(const float of[6][4]) {
    const float* fog_weight = of[1];
    const float* fog = of[2];
    const float* test = of[3];
    const float* weight = of[4];
    u32 parts = 0;
    if (fog_weight[3] != 0.0f || fog[3] != 1.0f) {
        parts |= direct_part::kFog;
    }
    if (test[0] != 0.0f || test[1] != 0.0f || test[2] < 0.0f) {
        parts |= direct_part::kAlphaTest;
    }
    if (weight[0] != 1.0f || weight[1] != 0.0f || weight[2] != 0.0f || weight[3] != 0.0f) {
        parts |= direct_part::kWeight;
    }
    return parts;
}

void load_direct(const float constants[7][4]) {
    load_program(
        ProgramKind::Direct,
        g_direct,
        g_direct_fragments[direct_parts(constants + 1)],
        &constants[0][0],
        7
    );
}

// ---- The effect program's numbers ----

constexpr u32 kEffectConstants = 15;
// Where direct.vp's rows after its first lie among them, and how many they are.
constexpr u32 kEffectDirectFirst = 7;
constexpr u32 kEffectDirectRows = 6;

// The fragment program of an effect.vp draw with these numbers of texcoord[1] to [6]:
// modulate.fp where it writes what direct.fp does, with texcoord[1] made what it reads there.
const Fragment& effect_fragment(float of[kEffectDirectRows][4]) {
    const u32 parts = direct_parts(of);
    float* rgb = of[0];
    const float* alpha = of[1];
    const float* weight = of[4];
    const float out = of[5][2];
    const bool modulates = rgb[0] != 0.0f && rgb[1] == 0.0f && rgb[2] == 0.0f && rgb[3] == 0.0f
                           && alpha[1] == 0.0f && alpha[2] == 0.0f;
    const bool weighs = (parts & direct_part::kWeight) != 0;
    const bool weight_fits =
        !weighs
        || (weight[0] == 0.0f && weight[1] == out && weight[2] == 0.0f && weight[3] == 0.0f);
    if ((parts & (direct_part::kFog | direct_part::kAlphaTest)) != 0 || !modulates
        || !weight_fits) {
        return g_direct_fragments[parts];
    }
    rgb[1] = rgb[2] = rgb[0];
    rgb[3] = weighs ? alpha[0] : alpha[0] * out;
    return g_modulate_fragments[(weighs ? 1 : 0) | (g_effect_seen ? 2 : 0)];
}

// effect.vp's constants (programs/effect.vp says what each is) from effect.vert's uniforms and
// direct.frag's.
void effect_constants(const Program& program, float c[kEffectConstants][4]) {
    std::memset(c, 0, sizeof(float) * kEffectConstants * 4);
    const auto* projection = program.uniforms.data() + effect::kViewProjection;
    const auto* view = program.uniforms.data() + effect::kView;
    for (std::size_t column = 0; column < 4; ++column) {
        for (std::size_t row = 0; row < 4; ++row) {
            c[row][column] = projection[column][row];
        }
        // The view looks down -z; the game's raw units are 1024 to one.
        c[4][column] = -1024.0f * view[column][2];
    }
    const auto& fog_line = program.uniforms[effect::kFogLine];
    c[5][0] = fog_line[0];
    c[5][1] = fog_line[1];
    c[5][2] = std::min(fog_line[2], fog_line[3]);
    c[5][3] = std::max(fog_line[2], fog_line[3]);
    c[6][0] = 1.0f / 255.0f;
    c[6][3] = 1.0f;
    // texcoord[7]: where the vertex is in a target its viewport is the whole of, and its depth
    // there, each times w.
    c[13][0] = c[13][1] = c[13][2] = 0.5f;
    c[13][3] = 1.0f;
    c[14][0] = c[14][1] = c[14][2] = 0.5f;
    float direct[7][4];
    direct_constants(program, direct);
    std::memcpy(c[kEffectDirectFirst], direct[1], sizeof(float) * kEffectDirectRows * 4);
}

// ---- The sky program's numbers ----

// sky.vp's five constants from sky.vert's uniforms: the rows of view_projection * shell (a
// uniform matrix is four slots, its columns), and the tint.
void sky_constants(const Program& program, float c[5][4]) {
    const auto* projection = program.uniforms.data() + sky::kViewProjection;
    const auto* shell = program.uniforms.data() + sky::kShell;
    for (std::size_t row = 0; row < 4; ++row) {
        for (std::size_t column = 0; column < 4; ++column) {
            float sum = 0.0f;
            for (std::size_t k = 0; k < 4; ++k) {
                sum += projection[k][row] * shell[column][k];
            }
            c[row][column] = sum;
        }
    }
    const auto& tint = program.uniforms[sky::kTint];
    c[4][0] = tint[0];
    c[4][1] = tint[1];
    c[4][2] = tint[2];
    c[4][3] = 1.0f;
}

// ---- The mesh program's numbers ----

constexpr u32 kMeshInstanceConstants = 9;   // mesh.vp's c[0] to c[8]
constexpr u32 kMeshDrawConstants = 7;       // c[9] to c[15]
constexpr u32 kMeshPassFirstConstant = 25;  // c[25] to c[29] are the pass's (programs/moby.vp)
constexpr u32 kMeshPassConstants = 5;

// The pass of the mobys a draw of the mesh program is of (scene/moby_passes.h), as mesh.frag
// tells them apart; Solid is the static layers' passes too.
enum class MobyPass {
    Solid,
    Glow,
    Effects,
    Metal,
};

MobyPass moby_pass(const Program& program) {
    if (program.uniforms[mesh::kMetalPass][0] != 0.0f) {
        return MobyPass::Metal;
    }
    if (program.uniforms[mesh::kEffectPass][0] != 0.0f) {
        return MobyPass::Effects;
    }
    return program.uniforms[mesh::kGlowPass][0] != 0.0f ? MobyPass::Glow : MobyPass::Solid;
}

// mesh.vp's constants of a draw from mesh.vert's and mesh.frag's uniforms (programs/mesh.fp says
// what the fragment program's are).
void mesh_constants(const Program& program, float c[kMeshDrawConstants][4]) {
    const auto value = [&](u32 slot) {
        return program.uniforms[slot][0];
    };
    const MobyPass pass = moby_pass(program);
    std::memset(c, 0, sizeof(float) * kMeshDrawConstants * 4);
    std::memcpy(c[0], program.uniforms[mesh::kFogParams].data(), sizeof(float) * 4);
    // The viewer's sun (mesh.frag's kSun), on what the level did not light. The blended mobys
    // and the metal packets get none.
    if (value(mesh::kLighting) != 0.0f && pass != MobyPass::Effects && pass != MobyPass::Metal) {
        c[1][0] = 0.45f * 0.36f;
        c[1][1] = 0.45f * 0.48f;
        c[1][2] = 0.45f * 0.80f;
        c[1][3] = 0.55f;
    } else {
        c[1][3] = 1.0f;
    }
    c[2][0] = 1.0f / 255.0f;
    c[2][2] = 1.0e-20f;
    c[2][3] = 1.0f;
    // The metal packets' texel is the chrome or glass picture's, not the material's.
    if (pass == MobyPass::Metal) {
        c[3][0] = c[3][1] = c[3][2] = c[3][3] = 1.0f;
    } else {
        std::memcpy(c[3], program.uniforms[mesh::kMaterialColour].data(), sizeof(float) * 4);
    }
    const auto& fog_colour = program.uniforms[mesh::kFogColour];
    const bool fog = fog_colour[3] > 0.5f;
    c[4][0] = fog_colour[0];
    c[4][1] = fog_colour[1];
    c[4][2] = fog_colour[2];
    c[4][3] = fog ? 1.0f : 0.0f;
    // The cutout: a solid pass keeps a cutout material's opaque texels (alpha from 0.99), the
    // translucent pass its part-transparent ones (0.02 to 0.99) and nothing of another material.
    const bool cutout = value(mesh::kCutout) != 0.0f;
    const bool translucent = value(mesh::kTranslucentPass) != 0.0f;
    c[5][1] = 1.0f;
    c[5][3] = 1.0f;
    c[6][0] = fog ? 0.0f : 1.0f;
    // The glow faces and the blended mobys: every texel at its alpha, or in two draws split at
    // an alpha reference (glow_split: 1 the texels at or above it, 2 the rest). The metal
    // packets: every texel.
    if (pass != MobyPass::Solid) {
        const float reference =
            pass == MobyPass::Effects ? value(mesh::kEffectReference) : 96.0f / 128.0f;
        const float split = pass == MobyPass::Metal ? 0.0f : value(mesh::kGlowSplit);
        if (split == 1.0f) {
            c[5][0] = 1.0f;
            c[5][1] = -reference;
        } else if (split != 0.0f) {
            c[5][0] = -1.0f;
            c[5][1] = reference - 1.0e-5f;
        }
        // An added moby's alpha is in its colour (pass_constants).
        const bool added = pass == MobyPass::Effects && value(mesh::kEffectAdditive) != 0.0f;
        c[6][1] = added ? 0.0f : 1.0f;
        return;
    }
    if (translucent && cutout) {
        c[5][0] = 1.0f;
        c[5][1] = -0.02f;
        c[5][2] = -1.0f;
        c[5][3] = 0.98999f;
    } else if (translucent) {
        c[5][1] = -1.0f;
    } else if (cutout) {
        c[5][0] = 1.0f;
        c[5][1] = -0.99f;
    }
    c[6][1] = translucent ? 1.0f : 0.0f;
    c[6][2] = translucent ? 0.0f : 1.0f;
}

// The parts of mesh.fp that a draw needs, from mesh_constants' numbers and the pass's
// (texcoord[3] to [6] are `draw`'s fourth row on, texcoord[7] the pass's first).
u32 mesh_parts(
    ProgramKind kind,
    const float draw[kMeshDrawConstants][4],
    const float pass[kMeshPassConstants][4]
) {
    const float* material = draw[3];
    const float* fog = draw[4];
    const float* cutout = draw[5];
    const float* rest = draw[6];
    u32 parts = kind == ProgramKind::Moby ? mesh_part::kLeftOut : 0;
    if (material[0] != 1.0f || material[1] != 1.0f || material[2] != 1.0f || material[3] != 1.0f) {
        parts |= mesh_part::kMaterial;
    }
    if (cutout[0] != 0.0f || cutout[1] != 1.0f || cutout[2] != 0.0f || cutout[3] != 1.0f) {
        parts |= mesh_part::kCutout;
    }
    if (fog[3] != 0.0f || rest[0] != 1.0f) {
        parts |= mesh_part::kFog;
    }
    if (pass[0][0] != 0.0f || pass[0][1] != 1.0f) {
        parts |= mesh_part::kAdded;
    }
    return parts;
}

// The constants of a draw's pass, c[25] to c[29] (programs/moby.vp says what each is; mesh.vp
// reads the first).
void pass_constants(const Program& program, float c[kMeshPassConstants][4]) {
    const MobyPass pass = moby_pass(program);
    std::memset(c, 0, sizeof(float) * kMeshPassConstants * 4);
    const bool added =
        pass == MobyPass::Effects && program.uniforms[mesh::kEffectAdditive][0] != 0.0f;
    c[0][0] = added ? 1.0f : 0.0f;
    c[0][1] = added ? 0.0f : 1.0f;
    c[0][2] = kOpaque;
    // The glow packets' faces are the glow pass's and no other's; the blended mobys and the
    // metal packets are drawn whole.
    c[1][0] = pass == MobyPass::Solid ? -2.0f : pass == MobyPass::Glow ? 2.0f : 0.0f;
    c[1][1] = pass == MobyPass::Glow ? -1.0f : 1.0f;
    if (pass != MobyPass::Metal) {
        return;
    }
    // MobyProc's pull toward the camera (mesh.vert).
    c[1][2] = program.uniforms[mesh::kClipZeroToOne][0] != 0.0f ? 0.5e-4f : 1.0e-4f;
    // st = (e.xy + 1) / 2, e the normal in camera space, t growing downward.
    const auto* view = program.uniforms.data() + mesh::kView;
    for (std::size_t column = 0; column < 3; ++column) {
        c[2][column] = 0.5f * view[column][0];
        c[3][column] = -0.5f * view[column][1];
    }
    c[2][3] = c[3][3] = 0.5f;
    c[4][0] = c[4][1] = c[4][2] = 112.0f / 128.0f;
    c[4][3] = 1.0f;
}

// A buffer's bytes in the program's memory: where its filler lent them, else read from the RSX's
// at the first call and written with it from then on (buffer_data).
const unsigned char* kept_bytes(Buffer& buffer) {
    if (buffer.lent != nullptr) {
        return buffer.lent;
    }
    if (buffer.kept.size() != buffer.size) {
        buffer.kept.resize(buffer.size);
        read_memory(buffer.kept.data(), buffer.memory.address, buffer.size);
    }
    return buffer.kept.data();
}

// Where the bound vertex array has the value of an instance for `attribute`: its first, and the
// bytes from one to the next. Null when the attribute is not one value an instance. They are
// read in the program's memory, where the buffer's bytes are kept from its first such draw.
// `for_spu`: a job of the SPU's may read them there (Buffer::spu_reads).
const float* instance_values(u32 attribute, u32& stride, bool for_spu = false) {
    const auto array = g.vertex_arrays.find(g.vertex_array);
    if (array == g.vertex_arrays.end()) {
        return nullptr;
    }
    const Attribute& instanced = array->second.attributes[attribute];
    const auto buffer = g.buffers.find(instanced.buffer);
    if (!instanced.enabled || instanced.divisor == 0 || instanced.type != GL_FLOAT
        || buffer == g.buffers.end() || buffer->second.memory.address == nullptr) {
        return nullptr;
    }
    stride = static_cast<u32>(instanced.stride);
    buffer->second.spu_reads = buffer->second.spu_reads || for_spu;
    return reinterpret_cast<const float*>(kept_bytes(buffer->second) + instanced.pointer);
}

// The value of `instance` read into `into`, which keeps what it has where the vertex array has
// no such value (`values` null).
template <std::size_t Count>
void stepped(const float* values, u32 stride, GLsizei instance, float (&into)[Count]) {
    if (values != nullptr) {
        std::memcpy(
            into,
            reinterpret_cast<const unsigned char*>(values) + stride * static_cast<u32>(instance),
            sizeof into
        );
    }
}

// mesh.vp's constants of an instance are what mesh.vert works out at every vertex from the
// instance's matrix and tint, and a picture has thousands of instances: the sums are the vector
// unit's, four numbers at a time. They round as the same sums one number at a time do: a product
// (a multiply-add onto minus zero), then an add.
using Quad = __vector float;

// What a draw's instances have in common of those sums, each number four times over: of constant
// `row` (0 to 3 the rows of view_projection * model, 4 the depth), what the model's row `k` is
// weighed by.
struct MeshWeights {
    alignas(16) float of[5][4][4];

    void set(const Program& program) {
        const auto* projection = program.uniforms.data() + mesh::kViewProjection;
        const auto* view = program.uniforms.data() + mesh::kView;
        for (std::size_t k = 0; k < 4; ++k) {
            for (std::size_t i = 0; i < 4; ++i) {
                for (std::size_t row = 0; row < 4; ++row) {
                    of[row][k][i] = projection[k][row];
                }
                of[4][k][i] = view[k][2];
            }
        }
    }
};

// The constants of an instance from its matrix (`model`: 16 numbers, columns, as GL has a matrix,
// at any word's place) and tint. `lit`: its vertices take its colours of the light texture
// (light_stream), which mesh.vp scales by c[7].w: a byte of 0x80 is 1. The first eight go to
// `c` and the ninth to `last`, each at a multiple of 16: the RSX takes nine as a block of eight
// and a block of one, and instances_in_place writes them where its commands have them.
void mesh_instance_constants(
    const MeshWeights& weights,
    const float* model,
    const float* tint,
    bool lit,
    float c[kMeshInstanceConstants - 1][4],
    float last[4]
) {
    float(*const first)[4] = c;
    float(*const rest)[4] = c + 4;
    // The vector unit loads from multiples of 16 alone: the columns are pieced together of the
    // five such loads the 64 bytes lie in.
    const __vector unsigned char turn = __builtin_vec_lvsl(0, model);
    const Quad b0 = __builtin_vec_ld(0, model);
    const Quad b1 = __builtin_vec_ld(16, model);
    const Quad b2 = __builtin_vec_ld(32, model);
    const Quad b3 = __builtin_vec_ld(48, model);
    const Quad b4 = __builtin_vec_ld(63, model);
    const Quad column0 = __builtin_vec_perm(b0, b1, turn);
    const Quad column1 = __builtin_vec_perm(b1, b2, turn);
    const Quad column2 = __builtin_vec_perm(b2, b3, turn);
    const Quad column3 = __builtin_vec_perm(b3, b4, turn);
    // The model's rows: a constant is a number for each column.
    const Quad xs02 = __builtin_vec_mergeh(column0, column2);
    const Quad xs13 = __builtin_vec_mergeh(column1, column3);
    const Quad zs02 = __builtin_vec_mergel(column0, column2);
    const Quad zs13 = __builtin_vec_mergel(column1, column3);
    const Quad row0 = __builtin_vec_mergeh(xs02, xs13);
    const Quad row1 = __builtin_vec_mergel(xs02, xs13);
    const Quad row2 = __builtin_vec_mergeh(zs02, zs13);
    const Quad row3 = __builtin_vec_mergel(zs02, zs13);
    const Quad minus = {-0.0f, -0.0f, -0.0f, -0.0f};
    const Quad zero = __builtin_vec_xor(minus, minus);
    const auto product = [&](std::size_t constant, std::size_t k, Quad row) {
        return __builtin_vec_madd(__builtin_vec_ld(0, weights.of[constant][k]), row, minus);
    };
    // The processor runs these in the order written and waits for each one's operands: the
    // products first, then the sums a step of every constant at a time, so that no step waits
    // for the one before it.
    const Quad p00 = product(0, 0, row0);
    const Quad p10 = product(1, 0, row0);
    const Quad p20 = product(2, 0, row0);
    const Quad p01 = product(0, 1, row1);
    const Quad p11 = product(1, 1, row1);
    const Quad p21 = product(2, 1, row1);
    const Quad p02 = product(0, 2, row2);
    const Quad p12 = product(1, 2, row2);
    const Quad p22 = product(2, 2, row2);
    const Quad p03 = product(0, 3, row3);
    const Quad p13 = product(1, 3, row3);
    const Quad p23 = product(2, 3, row3);
    Quad sum0 = __builtin_vec_add(zero, p00);
    Quad sum1 = __builtin_vec_add(zero, p10);
    Quad sum2 = __builtin_vec_add(zero, p20);
    const Quad p30 = product(3, 0, row0);
    const Quad p40 = product(4, 0, row0);
    sum0 = __builtin_vec_add(sum0, p01);
    sum1 = __builtin_vec_add(sum1, p11);
    sum2 = __builtin_vec_add(sum2, p21);
    const Quad p31 = product(3, 1, row1);
    const Quad p41 = product(4, 1, row1);
    sum0 = __builtin_vec_add(sum0, p02);
    sum1 = __builtin_vec_add(sum1, p12);
    sum2 = __builtin_vec_add(sum2, p22);
    const Quad p32 = product(3, 2, row2);
    const Quad p42 = product(4, 2, row2);
    sum0 = __builtin_vec_add(sum0, p03);
    sum1 = __builtin_vec_add(sum1, p13);
    sum2 = __builtin_vec_add(sum2, p23);
    const Quad p33 = product(3, 3, row3);
    const Quad p43 = product(4, 3, row3);
    Quad sum3 = __builtin_vec_add(zero, p30);
    Quad sum4 = __builtin_vec_add(zero, p40);
    __builtin_vec_st(sum0, 0, first[0]);
    __builtin_vec_st(sum1, 0, first[1]);
    __builtin_vec_st(sum2, 0, first[2]);
    sum3 = __builtin_vec_add(sum3, p31);
    sum4 = __builtin_vec_add(sum4, p41);
    __builtin_vec_st(row0, 0, rest[2]);
    __builtin_vec_st(row1, 0, rest[3]);
    sum3 = __builtin_vec_add(sum3, p32);
    sum4 = __builtin_vec_add(sum4, p42);
    __builtin_vec_st(row2, 0, last);
    std::memcpy(rest[1], tint, sizeof(float) * 4);
    sum3 = __builtin_vec_add(sum3, p33);
    sum4 = __builtin_vec_add(sum4, p43);
    rest[2][3] = 0.0f;
    rest[3][3] = kOpaque;
    last[3] = lit ? 1.0f : 0.0f;
    __builtin_vec_st(sum3, 0, first[3]);
    // The view looks down -z; the game's raw units are 1024 to one.
    const Quad raw = {-1024.0f, -1024.0f, -1024.0f, -1024.0f};
    __builtin_vec_st(__builtin_vec_madd(raw, sum4, minus), 0, rest[0]);
}

// ---- The moby program's numbers ----

constexpr u32 kMobyFirstConstant = 16;  // moby.vp's c[16] to c[24] are an instance's
constexpr u32 kMobyInstanceConstants = 9;
constexpr u32 kJointFirstConstant = 32;  // then the joints' matrices, three rows a joint
constexpr u32 kJointsHeld = (468 - kJointFirstConstant) / 3;  // the RSX has 468 constants

// The RSX program a draw with `program` bound takes: the mesh program's draws with `skinning`
// set, or of a pass only the mobys have, are the live mobys'.
ProgramKind drawn_kind(const Program& program) {
    return program.kind == ProgramKind::Mesh
                   && (program.uniforms[mesh::kSkinning][0] != 0.0f
                       || moby_pass(program) != MobyPass::Solid)
               ? ProgramKind::Moby
               : program.kind;
}

// The metal pass's alpha of an instance (mesh.vert): MobyProc's gate, full up to 16 game units
// nearer than the moby's shine distance (`lights` = -1 - distance; 0x18 unless the class changes
// it), none past it.
float moby_shine(const Program& program, const float* model, float lights) {
    const auto* view = program.uniforms.data() + mesh::kView;
    const float reach = lights < -1.5f ? -lights - 1.0f : 24.0f;
    float centre = -view[3][2];
    for (std::size_t k = 0; k < 3; ++k) {
        centre -= view[k][2] * model[12 + k];
    }
    return std::clamp((reach - centre) / 16.0f, 0.0f, 1.0f);
}

// moby.vp's constants of an instance (programs/moby.vp says what each is): what mesh.vert works
// out at every vertex from the instance's moby_light and moby_ambient and the uniform arrays they
// index, which is the same for all of an instance's vertices.
void moby_instance_constants(
    const Program& program,
    const float* light,
    const float* ambient,
    bool skinned,
    float shine,
    float c[kMobyInstanceConstants][4]
) {
    std::memset(c, 0, sizeof(float) * kMobyInstanceConstants * 4);
    c[0][0] = c[0][1] = c[0][2] = 1.0f;
    c[0][3] = skinned ? 1.0f : 0.0f;
    c[4][3] = kOpaque;
    c[5][3] = shine;
    c[8][0] = 765.0f;
    c[8][1] = 0.5f;
    c[8][2] = -1.5f;
    // Not lit by MobyProc: the vertex's own colour, and the viewer's sun where it is asked for.
    if (std::fabs(light[3]) <= 0.5f) {
        return;
    }
    using Four = std::array<GLfloat, 4>;
    const Four* sets = program.uniforms.data() + mesh::kLightSets;
    const int first = static_cast<int>(light[0] + 0.5f);
    const auto set0 = static_cast<std::size_t>(first & 15) * 4;
    const auto set1 = static_cast<std::size_t>(static_cast<int>(light[1] + 0.5f) & 15) * 4;
    Four colour_a = sets[set0];
    Four direction_a = sets[set0 + 1];
    Four colour_b = sets[set0 + 2];
    Four direction_b = sets[set0 + 3];
    // Two sets cross-faded.
    const float fade = light[2];
    if (fade > 0.0f) {
        const auto mixed = [fade](Four& from, const Four& to) {
            for (std::size_t i = 0; i < 4; ++i) {
                from[i] += (to[i] - from[i]) * fade;
            }
        };
        const auto unit = [](Four& v) {
            const float length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            for (std::size_t i = 0; i < 3 && length > 0.0f; ++i) {
                v[i] /= length;
            }
        };
        mixed(colour_a, sets[set1]);
        mixed(direction_a, sets[set1 + 1]);
        mixed(colour_b, sets[set1 + 2]);
        mixed(direction_b, sets[set1 + 3]);
        unit(direction_a);
        unit(direction_b);
    }
    for (std::size_t i = 0; i < 3; ++i) {
        c[0][i] = ambient[i];
        c[1][i] = colour_a[i];
        c[2][i] = -direction_a[i];
        c[3][i] = colour_b[i];
        c[4][i] = -direction_b[i];
    }
    c[1][3] = -std::fabs(colour_a[3]);
    c[2][3] = 1.0f;
    c[3][3] = -std::fabs(colour_b[3]);
    // A point-lit moby's third light: the record its first number names above the set's.
    const int point = (first >> 8) - 1;
    if (point >= 0 && point < 32) {
        const Four* points = program.uniforms.data() + mesh::kMobyPointLights;
        for (std::size_t i = 0; i < 3; ++i) {
            c[5][i] = points[2 * point][i];
            c[6][i] = -points[2 * point + 1][i];
        }
    }
    // The glow colour of a moby whose mode has 0x10: 1 + its RGB as a whole number.
    if (ambient[3] > 0.5f) {
        const auto glow = static_cast<u32>(std::lround(ambient[3])) - 1;
        c[7][0] = static_cast<float>(glow & 255) / 128.0f;
        c[7][1] = static_cast<float>(glow >> 8 & 255) / 128.0f;
        c[7][2] = static_cast<float>(glow >> 16 & 255) / 128.0f;
        c[7][3] = 1.0f;
        c[8][3] = 1.0f;
    }
}

// The joints the RSX's constants hold now: a moby is several draws of a frame (a material each),
// and the constants stay through them and through the other programs' draws.
struct JointsLoaded {
    const Image* palette = nullptr;
    u32 frame = 0;
    u32 written = 0;
    u32 first = 0;
    u32 joints = 0;
};

JointsLoaded g_joints_loaded;

// Matrices (four columns each) written into the command buffer as moby.vp's rows: below, with
// the instances written in place. False where librsx's words are not laid out as it writes them.
bool joints_in_place(const float* matrices, u32 joints);

// Hands the RSX `joints` matrices of the palette texture from `first` (four columns a matrix)
// as moby.vp's rows. False when the palette has not so many.
bool load_joints(const Image& palette, u32 first, u32 joints) {
    if (joints == 0 || joints > kJointsHeld
        || (static_cast<std::size_t>(first) + joints) * 16 > palette.floats.size()) {
        return false;
    }
    if (g_joints_loaded.palette == &palette && g_joints_loaded.frame == g.frame
        && g_joints_loaded.written == palette.written && g_joints_loaded.first == first
        && g_joints_loaded.joints >= joints) {
        return true;
    }
    g_joints_loaded = {&palette, g.frame, palette.written, first, joints};
    const float* matrix = palette.floats.data() + static_cast<std::size_t>(first) * 16;
    if (joints_in_place(matrix, joints)) {
        return true;
    }
    float rows[kJointsHeld * 3][4];
    for (u32 joint = 0; joint < joints; ++joint, matrix += 16) {
        for (u32 row = 0; row < 3; ++row) {
            for (u32 column = 0; column < 4; ++column) {
                rows[joint * 3 + row][column] = matrix[column * 4 + row];
            }
        }
    }
    rsxLoadVertexProgramParameterBlock(
        g.context, g_moby.vertex->const_start + kJointFirstConstant, joints * 3, &rows[0][0]
    );
    return true;
}

// The highest of `of` (a number a vertex, Buffer::OfVertices) over a draw's vertices: `count`
// from `first`, or the vertices its indices name. `width` is the bytes of an index, 0 for a draw
// without indices; the indices are read in the program's memory (kept_bytes). `range`, where it
// is asked for, takes the first and the last of those vertices that `of` has.
u32 highest_drawn(
    const std::vector<unsigned char>& of,
    u32 first,
    u32 count,
    u32 width,
    Buffer* elements,
    u32* range = nullptr
) {
    u32 highest = 0;
    u32 lowest_vertex = ~0u;
    u32 highest_vertex = 0;
    if (width == 0) {
        const u32 end = std::min<u32>(first + count, static_cast<u32>(of.size()));
        for (u32 vertex = first; vertex < end; ++vertex) {
            highest = std::max<u32>(highest, of[vertex]);
        }
        if (range != nullptr && first < end) {
            range[0] = first;
            range[1] = end - 1;
        }
        return highest;
    }
    const unsigned char* index = kept_bytes(*elements) + first;
    for (u32 i = 0; i < count; ++i, index += width) {
        u32 vertex = 0;
        if (width == 4) {
            std::memcpy(&vertex, index, 4);
        } else {
            u16 narrow = 0;
            std::memcpy(&narrow, index, 2);
            vertex = narrow;
        }
        if (vertex < of.size()) {
            highest = std::max<u32>(highest, of[vertex]);
            lowest_vertex = std::min(lowest_vertex, vertex);
            highest_vertex = std::max(highest_vertex, vertex);
        }
    }
    if (range != nullptr && lowest_vertex <= highest_vertex) {
        range[0] = lowest_vertex;
        range[1] = highest_vertex;
    }
    return highest;
}

// Whether `kept` is what a pass over the buffer's vertices as they are would give.
bool of_vertices_read(const Buffer::OfVertices& kept, u32 written, u32 pointer, u32 stride) {
    return kept.read && kept.written == written && kept.pointer == pointer && kept.stride == stride;
}

// What a tie's or shrub's draw has of light slots: one past the highest that its vertices name
// (0 where none names one), the first and the last of its vertices, and the buffer they are in.
// Read once for a draw, as joints_drawn is. `width` is the bytes of an index, 0 for a draw
// without indices. Null for a vertex array without light slots.
struct SlotsDrawn {
    u32 written = 0;  // the buffers' counts of writes, summed
    u32 slots = 0;
    u32 range[2] = {0, 0};
    GLuint buffer = 0;
    bool read = false;
};

std::map<std::array<u32, 4>, SlotsDrawn> g_slots_drawn;

// Counts what ends every kept draw (replay_draws): they name entries of g_slots_drawn.
u32 g_kept_epoch = 1;

// The draws of a picture are the last picture's, and the map is thousands of them deep: a walk
// down it is memory the processor has to wait for at every step (2 us a draw on a console). The
// last answers are kept by their keys' sum, one step away.
struct SlotsFound {
    std::array<u32, 4> key{};
    SlotsDrawn* kept = nullptr;
};

std::array<SlotsFound, 2048> g_slots_found;

SlotsFound& slots_found(const std::array<u32, 4>& key) {
    const u32 sum = key[0] * 0x9E3779B1u ^ key[1] * 0x85EBCA77u ^ key[2] * 0xC2B2AE3Du ^ key[3];
    return g_slots_found[(sum ^ sum >> 15) % g_slots_found.size()];
}

// A pass over a buffer's vertices reads them in `source`, the bytes the buffer was filled with,
// where the caller has them (read_vertex_array); else in the RSX's memory, a word at a time.
void read_vertex(void* to, const Buffer& buffer, const unsigned char* source, u32 at, u32 bytes) {
    if (source != nullptr) {
        std::memcpy(to, source + at, bytes);
    } else {
        read_memory(to, static_cast<const unsigned char*>(buffer.memory.address) + at, bytes);
    }
}

// One past the light slot each of the buffer's vertices names, for the attribute `slot`: read in
// one pass, and kept while the buffer is as it was.
const Buffer::OfVertices& slots_named(
    Buffer& buffer, const Attribute& slot, const unsigned char* source
) {
    const u32 stride = slot.stride > 0 ? static_cast<u32>(slot.stride) : 4;
    Buffer::OfVertices& named = buffer.slots;
    if (of_vertices_read(named, buffer.written, slot.pointer, stride)) {
        return named;
    }
    const u32 size = buffer.size;
    const u32 vertices = size >= slot.pointer + 4 ? (size - slot.pointer - 4) / stride + 1 : 0;
    named.of.resize(vertices);
    u32 at = slot.pointer;
    for (u32 vertex = 0; vertex < vertices; ++vertex, at += stride) {
        float value = -1.0f;
        read_vertex(&value, buffer, source, at, sizeof value);
        named.of[vertex] =
            value < 0.0f ? 0
                         : static_cast<unsigned char>(std::min(255u, static_cast<u32>(value) + 1));
    }
    named = {std::move(named.of), buffer.written, slot.pointer, stride, true};
    return named;
}

const SlotsDrawn* slots_drawn(u32 first, u32 count, u32 width) {
    const auto array = g.vertex_arrays.find(g.vertex_array);
    if (array == g.vertex_arrays.end()) {
        return nullptr;
    }
    const Attribute& slot = array->second.attributes[mesh::kLightSlot];
    const auto slot_buffer = g.buffers.find(slot.buffer);
    const auto elements = width != 0 ? g.buffers.find(array->second.elements) : g.buffers.end();
    if (!slot.enabled || slot.type != GL_FLOAT || slot_buffer == g.buffers.end()
        || slot_buffer->second.memory.address == nullptr
        || (width != 0 && elements == g.buffers.end())) {
        return nullptr;
    }
    const u32 written = slot_buffer->second.written + (width != 0 ? elements->second.written : 0);
    const std::array<u32, 4> key{
        slot.buffer, width != 0 ? array->second.elements : 0, first, count
    };
    SlotsFound& found = slots_found(key);
    if (found.kept != nullptr && found.key == key && found.kept->read
        && found.kept->written == written) {
        return found.kept;
    }
    if (g_slots_drawn.size() > 16384) {
        join_instances();       // a queued draw has its entry
        g_slots_drawn.clear();  // draws of buffers long gone
        ++g_kept_epoch;
        g_slots_found.fill({});
    }
    SlotsDrawn& kept = g_slots_drawn[key];
    found = {key, &kept};
    if (kept.read && kept.written == written) {
        return &kept;
    }
    const Buffer::OfVertices& named = slots_named(slot_buffer->second, slot, nullptr);
    kept.read = true;
    kept.written = written;
    kept.buffer = slot.buffer;
    kept.range[0] = kept.range[1] = 0;
    kept.slots = highest_drawn(
        named.of, first, count, width, width != 0 ? &elements->second : nullptr, kept.range
    );
    return &kept;
}

// ---- The lit ties' and shrubs' colours ----

// A lit tie or shrub has a colour for each light slot its vertices name, from its first texel of
// the light texture. The RSX is given them as an attribute: a colour for each vertex of the
// instance (R, G, B, A bytes; 0x80 is 1), in the RSX's memory from the instance's first draw and
// read at the vertex's own index, so that an instance costs its draw one attribute. They are
// the colours of one light texture and one buffer of vertices as both were when they were made.
struct LightStreams {
    struct Stream {
        Memory memory;
        u32 first_vertex = 0;
        u32 vertices = 0;
        bool stale = false;  // its texels have been written since
    };

    const Image* texture = nullptr;
    GLuint buffer = 0;
    u32 buffer_written = 0;
    std::map<u32, Stream> of;  // by the instance's first texel

    // The streams' memory: pieces of blocks, one after the other. The RSX's allocator takes
    // over half a millisecond for a piece, and a frame may want dozens. A stream that grows
    // leaves its old piece to the next of that size (`left`, by bytes): the instances of a
    // model grow by the same steps.
    struct Left {
        Memory memory;
        u32 frame = 0;  // State::frame when it was left: draws of that frame may still read it
    };

    std::vector<Memory> blocks;
    std::multimap<u32, Left> left;
    // The vertices that one instance's draws have named together, first to last by the first:
    // a model's, which its next instance is given a stream for at once.
    std::map<u32, u32> models;
    u32 block_size = 0;  // the last block's
    u32 block_used = 0;
    u32 bytes = 0;  // of the blocks' pieces handed out
};

LightStreams g_light_streams;

// The streams found last, by their first texel (as g_slots_found): a picture asks for one an
// instance, and the map of them is as deep. With the stream is what light_stream answered from
// it (an SpuStream), for as long as nothing of the stream has changed (`as_of` is
// g_streams_as_of then): an instance of the next draw, or of the next picture, is answered from
// this line alone (Instances::colours_of), not from the stream's own memory and the checks
// before it. The SPU answers its instances from the same lines (rsxgl_spu.h): four streams to a
// bucket, so that the streams of a picture all have their place, and nothing here is changed
// while the SPU has a job (join_instances).
u32 g_streams_as_of = 1;  // counts the changes that make every answer kept an old one
LightStreams::Stream* g_stream_of[kSpuStreamBuckets][kSpuStreamsABucket];

struct StreamFound {
    SpuStream* answer = nullptr;
    LightStreams::Stream** stream = nullptr;
};

// The place of the stream whose first texel is `first`: its own, or one taken for it (with no
// stream there yet).
StreamFound stream_found(u32 first) {
    const u32 bucket = spu_stream_bucket(first);
    SpuStream* const answers = spu::streams()[bucket];
    u32 taken = kSpuStreamsABucket;
    for (u32 i = 0; i < kSpuStreamsABucket; ++i) {
        if (g_stream_of[bucket][i] != nullptr && answers[i].first == first) {
            return {&answers[i], &g_stream_of[bucket][i]};
        }
        if (taken == kSpuStreamsABucket
            && (g_stream_of[bucket][i] == nullptr || answers[i].as_of != g_streams_as_of)) {
            taken = i;
        }
    }
    if (taken == kSpuStreamsABucket) {
        static u32 turn = 0;
        taken = turn++ % kSpuStreamsABucket;
    }
    answers[taken] = {first, 0, 0, 0, 0, {}};
    g_stream_of[bucket][taken] = nullptr;
    return {&answers[taken], &g_stream_of[bucket][taken]};
}

// What was answered for `first` and holds now, or null.
const SpuStream* stream_answer(u32 first) {
    const SpuStream* const answers = spu::streams()[spu_stream_bucket(first)];
    for (u32 i = 0; i < kSpuStreamsABucket; ++i) {
        if (answers[i].first == first && answers[i].as_of == g_streams_as_of) {
            return &answers[i];
        }
    }
    return nullptr;
}

void drop_light_streams() {
    join_instances();
    if (!g_light_streams.of.empty()) {
        log::verbose(
            "rsxgl: the colours of {} lit instances given back, {} bytes",
            g_light_streams.of.size(),
            g_light_streams.bytes
        );
    }
    for (Memory& block : g_light_streams.blocks) {
        retire(block);
    }
    g_light_streams = {};
    std::memset(spu::streams(), 0, sizeof(SpuStream) * kSpuStreamBuckets * kSpuStreamsABucket);
    std::memset(g_stream_of, 0, sizeof g_stream_of);
    ++g_streams_as_of;
}

// A piece of the streams' blocks for `bytes`; no address when the RSX has no memory for a block.
Memory stream_memory(u32 bytes) {
    constexpr u32 kBlock = 256 * 1024;
    bytes = (bytes + 15) & ~15u;
    // A piece left of just this size, once the RSX has drawn the frame whose draws read it.
    const auto [from, to] = g_light_streams.left.equal_range(bytes);
    for (auto piece = from; piece != to; ++piece) {
        if (frame_done(piece->second.frame)) {
            const Memory memory = piece->second.memory;
            g_light_streams.left.erase(piece);
            return memory;
        }
    }
    if (g_light_streams.blocks.empty()
        || bytes > g_light_streams.block_size - g_light_streams.block_used) {
        const u32 size = std::max(bytes, kBlock);
        const Memory block = allocate(size);
        if (block.address == nullptr) {
            return {};
        }
        g_light_streams.blocks.push_back(block);
        g_light_streams.block_size = size;
        g_light_streams.block_used = 0;
    }
    const Memory& block = g_light_streams.blocks.back();
    const u32 at = g_light_streams.block_used;
    g_light_streams.block_used += bytes;
    g_light_streams.bytes += bytes;
    return {static_cast<unsigned char*>(block.address) + at, block.offset + at};
}

// The light texture's texels (A8R8G8B8, which no draw of the RSX's reads) in the program's
// memory: read from the RSX's once, and written with it from then on (write_rgba).
const std::vector<u32>& kept_texels(const Image& texture) {
    const std::size_t held = static_cast<std::size_t>(texture.width) * texture.height;
    if (texture.kept.size() != held) {
        texture.kept.resize(held);
        for (u32 row = 0; row < texture.height; ++row) {
            read_memory(
                texture.kept.data() + static_cast<std::size_t>(row) * texture.width,
                static_cast<const unsigned char*>(texture.memory.address)
                    + static_cast<std::size_t>(row) * texture.pitch,
                static_cast<std::size_t>(texture.width) * 4
            );
        }
    }
    return texture.kept;
}

// Where the RSX reads the colours of the instance whose first texel is `first`, for a draw of
// the vertices `drawn` has: the offset of vertex 0's colour. False where there are none to
// give: no such texel, or no memory.
bool light_stream(const Image& texture, u32 first, const SlotsDrawn& drawn, u32& offset) {
    join_instances();
    const auto buffer = g.buffers.find(drawn.buffer);
    if (texture.memory.address == nullptr || texture.depth
        || first >= texture.width * texture.height || buffer == g.buffers.end()) {
        return false;
    }
    if (g_light_streams.texture != &texture || g_light_streams.buffer != drawn.buffer
        || g_light_streams.buffer_written != buffer->second.written) {
        drop_light_streams();
        g_light_streams.texture = &texture;
        g_light_streams.buffer = drawn.buffer;
        g_light_streams.buffer_written = buffer->second.written;
    }
    const StreamFound found = stream_found(first);
    if (*found.stream == nullptr) {
        *found.stream = &g_light_streams.of[first];
    }
    LightStreams::Stream& stream = **found.stream;
    const bool covers = stream.memory.address != nullptr && stream.first_vertex <= drawn.range[0]
                        && drawn.range[1] < stream.first_vertex + stream.vertices;
    if (!covers) {
        // An instance's draws are a material each: the stream grows to the vertices of them all.
        u32 from = drawn.range[0];
        u32 to = drawn.range[1];
        if (stream.memory.address != nullptr) {
            from = std::min(from, stream.first_vertex);
            to = std::max(to, stream.first_vertex + stream.vertices - 1);
            g_light_streams.left.emplace(
                (stream.vertices * 4 + 15) & ~15u, LightStreams::Left{stream.memory, g.frame}
            );
            // What this instance has shown of its model, with what others have.
            auto& models = g_light_streams.models;
            auto known = models.upper_bound(to);
            while (known != models.begin() && std::prev(known)->second >= from) {
                known = std::prev(known);
                from = std::min(from, known->first);
                to = std::max(to, known->second);
                known = models.erase(known);
            }
            models[from] = to;
        } else {
            const auto known = g_light_streams.models.upper_bound(from);
            if (known != g_light_streams.models.begin() && std::prev(known)->second >= to) {
                from = std::prev(known)->first;
                to = std::prev(known)->second;
            }
        }
        stream.memory = stream_memory((to - from + 1) * 4);
        if (stream.memory.address == nullptr) {
            g_light_streams.of.erase(first);
            *found.stream = nullptr;
            found.answer->as_of = 0;
            return false;
        }
        stream.first_vertex = from;
        stream.vertices = to - from + 1;
        stream.stale = true;
        found.answer->as_of = 0;
    }
    if (stream.stale) {
        const std::vector<u32>& texels = kept_texels(texture);
        const std::vector<unsigned char>& slot_of = buffer->second.slots.of;
        static std::vector<u32> colours;
        colours.resize(stream.vertices);
        for (u32 i = 0; i < stream.vertices; ++i) {
            const u32 vertex = stream.first_vertex + i;
            const u32 slot = vertex < slot_of.size() ? slot_of[vertex] : 0;
            const std::size_t texel = static_cast<std::size_t>(first) + slot - 1;
            const u32 argb = slot != 0 && texel < texels.size() ? texels[texel] : 0;
            colours[i] = argb << 8 | argb >> 24;
        }
        write_memory(stream.memory.address, colours.data(), colours.size() * 4);
        // Told at the next draw: this one's commands are being written.
        g.vertices_written = true;
        stream.stale = false;
    }
    // The RSX reads a vertex's colour at its index from the offset: the stream's first is not
    // vertex 0.
    if (stream.memory.offset < stream.first_vertex * 4) {
        return false;
    }
    offset = stream.memory.offset - stream.first_vertex * 4;
    *found.answer = {first, g_streams_as_of, stream.first_vertex, stream.vertices, offset, {}};
    return true;
}

}  // namespace

void light_texels_written(const Image& texture, u32 first, u32 end) {
    if (g_light_streams.texture != &texture) {
        return;
    }
    // An instance's colours are the texels from its first: the widest has 255.
    constexpr u32 kWidest = 255;
    const auto from = g_light_streams.of.lower_bound(first > kWidest ? first - kWidest : 0);
    if (from != g_light_streams.of.end() && from->first < end) {
        join_instances();
    }
    for (auto stream = from; stream != g_light_streams.of.end() && stream->first < end; ++stream) {
        stream->second.stale = true;
        SpuStream* const answers = spu::streams()[spu_stream_bucket(stream->first)];
        for (u32 i = 0; i < kSpuStreamsABucket; ++i) {
            if (answers[i].first == stream->first) {
                answers[i].as_of = 0;
            }
        }
    }
}

void light_texture_gone(const Image& texture) {
    if (g_light_streams.texture == &texture) {
        drop_light_streams();
    }
}

namespace {

// One past the highest joint that the draw's vertices give a weight; 0 where they have none. The
// vertices are read once for a draw, and the answer kept until one of their buffers is written.
// `width` is the bytes of an index, 0 for a draw without indices.
struct JointsDrawn {
    u32 written = 0;  // the buffers' counts of writes, summed
    u32 joints = 0;
};

std::map<std::array<u32, 4>, JointsDrawn> g_joints_drawn;

// One past the highest joint each vertex gives a weight, for the attributes `joints` (in
// `joint_buffer`) and `weights`: read in one pass, and kept with the joints' buffer while both
// are as they were. The sources are read_vertex's.
const Buffer::OfVertices& joints_weighed(
    Buffer& joint_buffer,
    const Buffer& weight_buffer,
    const Attribute& joints,
    const Attribute& weights,
    const unsigned char* joint_source,
    const unsigned char* weight_source
) {
    const u32 joint_stride = joints.stride > 0 ? static_cast<u32>(joints.stride) : 4;
    const u32 weight_stride = weights.stride > 0 ? static_cast<u32>(weights.stride) : 16;
    // One pass serves while both buffers are as they were: the weights' side of it is in the
    // count of writes, their place in the pointer.
    Buffer::OfVertices& weighed = joint_buffer.joints;
    const u32 both_written = joint_buffer.written + weight_buffer.written;
    const u32 places = joints.pointer ^ weights.pointer << 8 ^ weights.buffer << 20;
    const u32 strides = joint_stride ^ weight_stride << 16;
    if (of_vertices_read(weighed, both_written, places, strides)) {
        return weighed;
    }
    const u32 joint_size = joint_buffer.size;
    const u32 weight_size = weight_buffer.size;
    const u32 vertices = std::min(
        joint_size >= joints.pointer + 4 ? (joint_size - joints.pointer - 4) / joint_stride + 1 : 0,
        weight_size >= weights.pointer + 16
            ? (weight_size - weights.pointer - 16) / weight_stride + 1
            : 0
    );
    weighed.of.resize(vertices);
    u32 joint_at = joints.pointer;
    u32 weight_at = weights.pointer;
    for (u32 vertex = 0; vertex < vertices;
         ++vertex, joint_at += joint_stride, weight_at += weight_stride) {
        float weight[4];
        read_vertex(weight, weight_buffer, weight_source, weight_at, sizeof weight);
        unsigned char joint[4];
        read_vertex(joint, joint_buffer, joint_source, joint_at, sizeof joint);
        u32 highest = 0;
        for (u32 k = 0; k < 4; ++k) {
            if (weight[k] > 0.0f) {
                highest = std::max(highest, joint[k] + 1u);
            }
        }
        weighed.of[vertex] = static_cast<unsigned char>(std::min(highest, 255u));
    }
    weighed = {std::move(weighed.of), both_written, places, strides, true};
    return weighed;
}

u32 joints_drawn(u32 first, u32 count, u32 width) {
    const auto array = g.vertex_arrays.find(g.vertex_array);
    if (array == g.vertex_arrays.end()) {
        return 0;
    }
    const Attribute& joints = array->second.attributes[mesh::kJoints];
    const Attribute& weights = array->second.attributes[mesh::kWeights];
    const auto joint_buffer = g.buffers.find(joints.buffer);
    const auto weight_buffer = g.buffers.find(weights.buffer);
    const auto elements = width != 0 ? g.buffers.find(array->second.elements) : g.buffers.end();
    if (!joints.enabled || !weights.enabled || joints.type != GL_UNSIGNED_BYTE || joints.size != 4
        || weights.type != GL_FLOAT || weights.size != 4 || joint_buffer == g.buffers.end()
        || weight_buffer == g.buffers.end() || joint_buffer->second.memory.address == nullptr
        || weight_buffer->second.memory.address == nullptr
        || (width != 0 && elements == g.buffers.end())) {
        return 0;
    }
    const u32 written = joint_buffer->second.written + weight_buffer->second.written
                        + (width != 0 ? elements->second.written : 0);
    if (g_joints_drawn.size() > 4096) {
        g_joints_drawn.clear();  // draws of buffers long gone
    }
    JointsDrawn& kept =
        g_joints_drawn[{joints.buffer, width != 0 ? array->second.elements : 0, first, count}];
    if (kept.written == written) {
        return kept.joints;
    }
    const Buffer::OfVertices& weighed = joints_weighed(
        joint_buffer->second, weight_buffer->second, joints, weights, nullptr, nullptr
    );
    const u32 highest =
        highest_drawn(weighed.of, first, count, width, width != 0 ? &elements->second : nullptr);
    kept.written = written;
    kept.joints = highest;
    return highest;
}

// ---- Vertices ----

// The RSX's type of a GL attribute, or 0 for one it has none for. Bytes are parts of 255 to the
// RSX whether GL has them so or as whole numbers (a moby's joints, which moby.vp multiplies back).
u8 data_type(const Attribute& attribute) {
    if (attribute.type == GL_FLOAT) {
        return GCM_VERTEX_DATA_TYPE_F32;
    }
    if (attribute.type == GL_UNSIGNED_BYTE) {
        return GCM_VERTEX_DATA_TYPE_U8;
    }
    return 0;
}

void bind_attribute(u32 index, u32 offset, u32 stride, u32 size, u8 type) {
    const u32 bit = 1u << index;
    const u32 form = stride << 16 | size << 8 | type;
    if (g_capturing) {
        g_attributes_told &= ~bit;
    } else if ((g_attributes_told & bit) != 0 && g_attribute_told[index].offset == offset
               && g_attribute_told[index].form == form) {
        // The RSX has it so already (what the RSX was last told).
        return;
    } else {
        g_attribute_told[index] = {offset, form};
        g_attributes_told |= bit;
    }
    rsxBindVertexArrayAttrib(
        g.context,
        static_cast<u8>(index),
        0,
        offset,
        static_cast<u8>(stride),
        static_cast<u8>(size),
        type,
        GCM_LOCATION_RSX
    );
    g.attributes_bound |= bit;
}

void unbind_attributes(u32 kept) {
    for (u32 i = 0; i < kAttributes; ++i) {
        if ((g.attributes_bound & ~kept & 1u << i) != 0) {
            rsxBindVertexArrayAttrib(
                g.context,
                static_cast<u8>(i),
                0,
                0,
                0,
                0,
                GCM_VERTEX_DATA_TYPE_F32,
                GCM_LOCATION_RSX
            );
        }
    }
    g.attributes_bound &= kept;
    g_attributes_told &= kept;
}

// The attributes a kind of program reads, a bit each: the others of a vertex array are not told
// to the RSX.
u32 attributes_read(ProgramKind kind) {
    switch (kind) {
        case ProgramKind::Direct:
            return 0b1111;
        case ProgramKind::Mesh:
            return 0b1111 | 1u << mesh::kLightSlot;
        case ProgramKind::Effect:
            return 0b0111;
        case ProgramKind::Moby:
            return 0b1111 | 1u << mesh::kJoints | 1u << mesh::kWeights | 1u << mesh::kLightSlot;
        case ProgramKind::Sky:
            return 0b1101;
        case ProgramKind::None:
            break;
    }
    return 0;
}

// The bound vertex array's attributes that `kind` reads. False when one of them the RSX cannot
// read. With `bound`, the attributes bound are said there and the others are left for the caller
// to unbind.
bool bind_vertex_array(ProgramKind kind, u32* bound = nullptr) {
    const auto found = g.vertex_arrays.find(g.vertex_array);
    if (found == g.vertex_arrays.end()) {
        return false;
    }
    const u32 read = attributes_read(kind);
    u32 kept = 0;
    for (u32 i = 0; i < kAttributes; ++i) {
        const Attribute& attribute = found->second.attributes[i];
        // One value an instance is not the RSX's to read: the program's kind takes it, or not.
        if (!attribute.enabled || attribute.divisor != 0 || (read & 1u << i) == 0) {
            continue;
        }
        const auto buffer = g.buffers.find(attribute.buffer);
        const u8 type = data_type(attribute);
        if (buffer == g.buffers.end() || buffer->second.memory.address == nullptr || type == 0) {
            return false;
        }
        bind_attribute(
            i,
            buffer->second.memory.offset + attribute.pointer,
            static_cast<u32>(attribute.stride),
            static_cast<u32>(attribute.size),
            type
        );
        buffer->second.drawn = g.frame;
        kept |= 1u << i;
    }
    if (bound != nullptr) {
        *bound = kept;
        return true;
    }
    unbind_attributes(kept);
    return true;
}

// How many vertices the bound vertex array's buffers hold for `kind`'s attributes: a draw past
// them would have the RSX read memory that is not the buffer's.
u32 vertices_held(ProgramKind kind) {
    const auto found = g.vertex_arrays.find(g.vertex_array);
    if (found == g.vertex_arrays.end()) {
        return 0;
    }
    const u32 read = attributes_read(kind);
    u32 held = ~0u;
    for (u32 i = 0; i < kAttributes; ++i) {
        const Attribute& attribute = found->second.attributes[i];
        if (!attribute.enabled || attribute.divisor != 0 || (read & 1u << i) == 0) {
            continue;
        }
        const auto buffer = g.buffers.find(attribute.buffer);
        const u32 bytes = static_cast<u32>(attribute.size) * (attribute.type == GL_FLOAT ? 4u : 1u);
        if (buffer == g.buffers.end() || attribute.pointer + bytes > buffer->second.size) {
            return 0;
        }
        const u32 stride = attribute.stride > 0 ? static_cast<u32>(attribute.stride) : bytes;
        held = std::min(held, (buffer->second.size - attribute.pointer - bytes) / stride + 1);
    }
    return held;
}

u32 primitive(GLenum mode) {
    switch (mode) {
        case GL_POINTS:
            return GCM_TYPE_POINTS;
        case GL_LINES:
            return GCM_TYPE_LINES;
        case GL_LINE_STRIP:
            return GCM_TYPE_LINE_STRIP;
        case GL_TRIANGLE_STRIP:
            return GCM_TYPE_TRIANGLE_STRIP;
        case GL_TRIANGLE_FAN:
            return GCM_TYPE_TRIANGLE_FAN;
        default:
            return GCM_TYPE_TRIANGLES;
    }
}

void mark_used(const Target& target) {
    const auto mark = [](GLuint name) {
        if (Image* drawn = image(name)) {
            drawn->used = g.sync;
        }
    };
    if (!target.screen) {
        const Framebuffer& framebuffer = g.framebuffers[g.draw_framebuffer];
        mark(framebuffer.colour);
        mark(framebuffer.depth);
    }
}

// Why a draw was left out, said once in the log for each reason.
enum class LeftOut : u32 {
    NoProgram,   // the GL program has no RSX program yet
    NoTarget,    // the framebuffer has nothing to draw into
    NoVertices,  // an attribute the RSX cannot read, or no buffer behind one
    NoIndices,   // no element buffer, or indices of a type the RSX has not
    PastEnd,     // vertices past the end of their buffers
    ManyJoints,  // a moby of more joints than the RSX has constants for
};

void leave_out(LeftOut reason) {
    constexpr const char* kReasons[] = {
        "of GL programs the layer has no RSX program for",
        "into a framebuffer with nothing to draw into",
        "of vertex arrays the RSX cannot read",
        "of indices the RSX cannot read",
        "of vertices past the end of their buffers",
        "of mobys with more joints than the RSX's constants hold",
    };
    ++g.draws_left_out;
    const u32 bit = 1u << static_cast<u32>(reason);
    if ((g.left_out_logged & bit) == 0) {
        g.left_out_logged |= bit;
        log::info("rsxgl: draws {} are left out", kReasons[static_cast<u32>(reason)]);
    }
}

// Whether the bound program's draw has no pixel to write, whatever its vertices: the mesh
// program's translucent pass of a material without a cutout (mesh_constants). The renderer draws
// every instance in both passes, and an instance is a draw here.
bool draws_nothing(const Program& program) {
    return program.kind == ProgramKind::Mesh && moby_pass(program) == MobyPass::Solid
           && program.uniforms[mesh::kTranslucentPass][0] != 0.0f
           && program.uniforms[mesh::kCutout][0] == 0.0f;
}

// ---- Draws kept (glRecordDrawsOPENRAC, glReplayDrawsOPENRAC) ----
//
// A tie's or a shrub's draw is, before its instances, the same words every frame but for where
// its texture is: its vertex array's attributes, its fragment program, the constants of its
// material and pass.
// Working them out again is most of what such a draw costs the processor (the renderer's uniforms
// by name, then begin_draw). The renderer has the draws of a group of instances recorded once,
// under a number, and replayed from then on: the words are copied, the texture loaded from
// where it is now (a texture the game animates has new memory every frame), and the instances
// written as ever. A record holds while what its words came from is as it was (kept_holds); the renderer
// answers for the rest, that the group's draws and materials are the number's.

// The words of commands written somewhere else than the command buffer, to keep.
struct Capture {
    alignas(16) u32 words[1024];
    gcmContextData context{};
    gcmContextData* real = nullptr;

    void begin() {
        context.begin = context.current = words;
        context.end = words + std::size(words);
        context.callback = nullptr;
        real = g.context;
        g.context = &context;
        g_capturing = true;
    }

    // How many words were written.
    u32 end() {
        g.context = real;
        g_capturing = false;
        return static_cast<u32>(static_cast<u32*>(context.current) - words);
    }
};

Capture g_capture;

// Where the command buffer takes `count` words in one piece of it.
u32* piece_for(u32 count) {
    const auto room = [] {
        return static_cast<u32>(
            static_cast<u32*>(g.context->end) - static_cast<u32*>(g.context->current)
        );
    };
    // librsx goes to the command buffer's next piece for a command that does not fit.
    if (room() < count) {
        rsxSetNopCommand(g.context, count);
    }
    return static_cast<u32*>(g.context->current);
}

// Words into the command buffer, in one piece of it. What they tell the RSX is not followed
// (forget_told).
void put_words(const u32* words, u32 count) {
    if (count == 0) {
        return;
    }
    forget_told();
    u32* const out = piece_for(count);
    std::memcpy(out, words, std::size_t{count} * 4);
    g.context->current = out + count;
}

// The mesh program's uniforms a pass sets and begin_draw's words are of (mesh_constants,
// pass_constants, mesh_parts): the others it reads are a material's, which the renderer answers
// for, or an instance's.
constexpr u32 kKeptPassSlots[] = {
    mesh::kFogParams,
    mesh::kFogColour,
    mesh::kLighting,
    mesh::kGlowPass,
    mesh::kTranslucentPass,
    mesh::kEffectPass,
    mesh::kMetalPass,
    mesh::kSkinning,
};

// A draw of a record: its words after the attributes (the fragment program, the constants), the
// texture GL had on unit 0, and what its instances are drawn with.
struct KeptDraw {
    u32 words_at = 0;
    u32 words = 0;
    const Fragment* fragment = nullptr;
    GLuint texture = 0;
    bool textured = false;  // the texture was there: without one the draw samples the white texel
    Sampler sampled;        // how it was sampled then (the renderer sets one sampler for many)
    const SlotsDrawn* slots = nullptr;
    GLenum mode = 0;
    u32 indices_at = 0;
    GLsizei count = 0;
    u32 width = 0;
    u32 joints = 0;       // how many joints its vertices are skinned with (a moby's)
    bool placed = false;  // draw_elements_instanced gave it its indices
};

struct Kept {
    bool complete = false;
    bool failed = false;
    u32 epoch = 0;
    ProgramKind kind = ProgramKind::None;  // the RSX program its draws take (drawn_kind)
    GLuint program = 0;
    GLuint vertex_array = 0;
    std::array<GLfloat, 4> pass[std::size(kKeptPassSlots)] = {};
    u32 array_changed = 0;  // VertexArray::changed when it was recorded

    // A buffer the vertex array reads, as it was.
    struct Read {
        GLuint name = 0;
        u32 offset = 0;
        u32 size = 0;
        u32 written = 0;
    };

    std::vector<Read> buffers;
    bool bound_kept = false;
    u32 bound = 0;           // the attributes its binds bind
    std::vector<u32> binds;  // the vertex array's attributes
    std::vector<u32> words;  // the draws' own
    std::vector<KeptDraw> draws;
};

constexpr GLuint kMostKept = 1u << 16;
std::vector<std::unique_ptr<Kept>> g_kept;
// Counts the records made, ended and forgotten: what was made of several of them (a pass's
// table) is made again after one.
u32 g_records_changed = 1;
// Counts the changes of what the tables read (pass_sources_changed): a table is made again after
// one.
u32 g_pass_sources = 1;
// The records the passes' tables were made of or asked for: from the first to one past the last.
// The others' coming and going (the terrain's at every cell of the baked visibility, the
// mobys' with every moby) changes no table.
GLuint g_pass_records[2] = {~0u, 0};
GLuint g_recording_number = 0;

bool in_pass_tables(GLuint first, GLuint count) {
    return first < g_pass_records[1] && first + count > g_pass_records[0];
}

Kept* g_recording = nullptr;
KeptDraw* g_kept_draw = nullptr;  // the recorded draw begin_draw kept, until it has its indices

// The buffers a vertex array reads: its enabled attributes' and its indices'.
template <typename Each>
void buffers_read(const VertexArray& array, Each&& each) {
    GLuint seen[kAttributes + 1];
    u32 count = 0;
    const auto once = [&](GLuint name) {
        if (name != 0 && std::find(seen, seen + count, name) == seen + count) {
            seen[count++] = name;
            each(name);
        }
    };
    for (const Attribute& attribute : array.attributes) {
        if (attribute.enabled) {
            once(attribute.buffer);
        }
    }
    once(array.elements);
}

// Whether a draw with `program` bound can be of a record: the mesh program's, as stored (the
// terrain, a tie, a shrub) or a live moby's in any of its passes. A moby's record holds its
// draws' state as a tie's does; its instances are loaded one at a time as ever (their joints,
// their lights).
bool kept_kind(const Program& program) {
    return program.kind == ProgramKind::Mesh;
}

// And of a pass the SPU writes whole (replay_pass): the static layers' alone.
bool pass_kind(const Program& program) {
    return program.kind == ProgramKind::Mesh && drawn_kind(program) == ProgramKind::Mesh
           && moby_pass(program) == MobyPass::Solid;
}

// Opens `record` for the draws that follow, of the bound program and vertex array; 0 closes the
// one open. A record closed with a draw it could not hold is no record.
void record_draws(GLuint record) {
    if (in_pass_tables(record, 1)
        || (g_recording != nullptr && in_pass_tables(g_recording_number, 1))) {
        ++g_records_changed;
    }
    g_recording_number = record;
    if (g_recording != nullptr) {
        Kept& done = *g_recording;
        const bool placed =
            std::all_of(done.draws.begin(), done.draws.end(), [](const KeptDraw& d) {
                return d.placed;
            });
        done.complete = !done.failed && placed;
        g_recording = nullptr;
    }
    g_kept_draw = nullptr;
    const auto program = g.programs.find(g.program);
    const auto array = g.vertex_arrays.find(g.vertex_array);
    if (record == 0 || record >= kMostKept || program == g.programs.end()
        || array == g.vertex_arrays.end() || !kept_kind(program->second)) {
        return;
    }
    if (record >= g_kept.size()) {
        g_kept.resize(std::size_t{record} + 1);
    }
    g_kept[record] = std::make_unique<Kept>();
    Kept& kept = *g_kept[record];
    kept.epoch = g_kept_epoch;
    kept.kind = drawn_kind(program->second);
    kept.program = g.program;
    kept.vertex_array = g.vertex_array;
    kept.array_changed = array->second.changed;
    for (std::size_t i = 0; i < std::size(kKeptPassSlots); ++i) {
        kept.pass[i] = program->second.uniforms[kKeptPassSlots[i]];
    }
    // The buffers the RSX reads: a buffer of values an instance is read by the layer at each
    // draw, where it is then, and is in none of the record's words (the mobys' is written
    // every frame).
    VertexArray read = array->second;
    for (Attribute& attribute : read.attributes) {
        attribute.enabled = attribute.enabled && attribute.divisor == 0;
    }
    buffers_read(read, [&](GLuint name) {
        const auto buffer = g.buffers.find(name);
        if (buffer == g.buffers.end()) {
            kept.failed = true;
            return;
        }
        const Buffer& b = buffer->second;
        kept.buffers.push_back({name, b.memory.offset, b.size, b.written});
    });
    g_recording = &kept;
}

void drop_draw_records(GLuint first, GLuint count) {
    if (in_pass_tables(first, count)) {
        ++g_records_changed;
    }
    g_recording = nullptr;
    g_kept_draw = nullptr;
    for (GLuint record = first; record - first < count; ++record) {
        if (record < g_kept.size()) {
            g_kept[record].reset();
        }
    }
}

// The record open for a draw of `program`, which begin_draw is about to make; null when none is.
// A draw the record cannot hold ends it as no record.
Kept* recording(const Program& program) {
    Kept* const kept = g_recording;
    if (kept == nullptr) {
        return nullptr;
    }
    // The draw before this one was kept and never had its indices.
    if (g_kept_draw != nullptr || kept->failed || g.program != kept->program
        || g.vertex_array != kept->vertex_array || !kept_kind(program)
        || drawn_kind(program) != kept->kind) {
        kept->failed = true;
        g_kept_draw = nullptr;
        return nullptr;
    }
    return kept;
}

// What every draw does before its vertices: the surface, GL's state, the bound program as the
// RSX's with its numbers, the textures. Null when the draw is left out.
const Program* begin_draw(Target& target) {
    hand_over_written();
    tell_vertices();
    const auto program = g.programs.find(g.program);
    if (program == g.programs.end() || program->second.kind == ProgramKind::None) {
        leave_out(LeftOut::NoProgram);
        return nullptr;
    }
    if (draws_nothing(program->second)) {
        return nullptr;
    }
    if (!apply_target(target)) {
        leave_out(LeftOut::NoTarget);
        return nullptr;
    }
    tell_texels();  // after the surface: what was drawn before it may be read now
    const ProgramKind kind = drawn_kind(program->second);
    Kept* const kept = recording(program->second);
    // A record's first draw keeps the vertex array's attributes: its draws are all of one.
    const bool keeps_binds = kept != nullptr && !kept->bound_kept;
    u32 bound = 0;
    if (keeps_binds) {
        g_capture.begin();
    }
    const bool bindable = bind_vertex_array(kind, keeps_binds ? &bound : nullptr);
    if (keeps_binds) {
        const u32 words = g_capture.end();
        if (bindable) {
            kept->binds.assign(g_capture.words, g_capture.words + words);
            kept->bound = bound;
            kept->bound_kept = true;
            put_words(g_capture.words, words);
            unbind_attributes(bound);
        }
    }
    if (!bindable) {
        if (kept != nullptr) {
            kept->failed = true;
        }
        leave_out(LeftOut::NoVertices);
        return nullptr;
    }
    apply_state(target);
    switch (kind) {
        case ProgramKind::Direct: {
            if (uniforms_told(kind, program->first, program->second)) {
                break;
            }
            float constants[7][4];
            direct_constants(program->second, constants);
            load_direct(constants);
            tell_uniforms(program->first, program->second);
            break;
        }
        case ProgramKind::Effect: {
            if (uniforms_told(kind, program->first, program->second)) {
                break;
            }
            float constants[kEffectConstants][4];
            effect_constants(program->second, constants);
            const Fragment& fragment = effect_fragment(constants + kEffectDirectFirst);
            load_program(
                ProgramKind::Effect, g_effect, fragment, &constants[0][0], kEffectConstants
            );
            tell_uniforms(program->first, program->second);
            break;
        }
        case ProgramKind::Sky: {
            if (uniforms_told(kind, program->first, program->second)) {
                break;
            }
            float constants[5][4];
            sky_constants(program->second, constants);
            load_program(ProgramKind::Sky, g_sky, g_sky_fragment, &constants[0][0], 5);
            tell_uniforms(program->first, program->second);
            break;
        }
        case ProgramKind::Mesh:
        case ProgramKind::Moby: {
            const Loaded& loaded = kind == ProgramKind::Moby ? g_moby : g_mesh;
            use_vertex(kind, loaded);
            // The joints' constants hold numbers from the first: an instance without joints
            // weighs whatever is there by nothing.
            static bool joints_cleared = false;
            if (kind == ProgramKind::Moby && !joints_cleared) {
                joints_cleared = true;
                static const float kNothing[kJointsHeld * 3][4] = {};
                rsxLoadVertexProgramParameterBlock(
                    g.context,
                    loaded.vertex->const_start + kJointFirstConstant,
                    kJointsHeld * 3,
                    &kNothing[0][0]
                );
            }
            // A record keeps the words from here on: the fragment program is among them
            // whatever the RSX has now.
            if (kept != nullptr) {
                g_fragment_set = nullptr;
                g_capture.begin();
            }
            float constants[kMeshDrawConstants][4];
            mesh_constants(program->second, constants);
            rsxLoadVertexProgramParameterBlock(
                g.context,
                loaded.vertex->const_start + kMeshInstanceConstants,
                kMeshDrawConstants,
                &constants[0][0]
            );
            float of_pass[kMeshPassConstants][4];
            pass_constants(program->second, of_pass);
            use_fragment(g_mesh_fragments[mesh_parts(kind, constants, of_pass)]);
            rsxLoadVertexProgramParameterBlock(
                g.context,
                loaded.vertex->const_start + kMeshPassFirstConstant,
                kMeshPassConstants,
                &of_pass[0][0]
            );
            break;
        }
        case ProgramKind::None:
            break;
    }
    if (kept != nullptr) {
        const u32 words = g_capture.end();
        KeptDraw draw;
        draw.words_at = static_cast<u32>(kept->words.size());
        draw.words = words;
        draw.fragment = g_fragment_set;
        draw.texture = g.texture[0];
        const Image* const texture = image(draw.texture);
        draw.textured = texture != nullptr;
        const auto sampler = draw.textured ? g.samplers.find(g.sampler[0]) : g.samplers.end();
        const Image& read = draw.textured ? *texture : g_white;
        draw.sampled = sampler != g.samplers.end()
                           ? sampler->second
                           : Sampler{read.min_filter, read.mag_filter, read.wrap_s, read.wrap_t};
        kept->words.insert(kept->words.end(), g_capture.words, g_capture.words + words);
        kept->draws.push_back(draw);
        g_kept_draw = &kept->draws.back();
        put_words(g_capture.words, words);
    }
    load_bound_texture(0);
    return &program->second;
}

// What a draw's instances are to the bound program: the mesh program's numbers of each, from
// the vertex array's values an instance, and a moby's joints and lights besides; nothing to the
// others, whose instances are the same draw again. `joints` is how many joints the draw's
// vertices are skinned with (joints_drawn), `slots` how many light slots they name
// (slots_drawn).
struct Instances {
    const Program* program = nullptr;
    ProgramKind kind = ProgramKind::None;
    const float* model = nullptr;
    const float* tint = nullptr;
    u32 model_stride = 0;
    u32 tint_stride = 0;
    const float* palette = nullptr;
    const float* shine = nullptr;
    const float* light = nullptr;
    const float* ambient = nullptr;
    u32 palette_stride = 0;
    u32 shine_stride = 0;
    u32 light_stride = 0;
    u32 ambient_stride = 0;
    const Image* matrices = nullptr;  // the palette texture
    const float* lights = nullptr;
    u32 lights_stride = 0;
    const Image* colours = nullptr;  // the light texture
    u32 joints = 0;
    const SlotsDrawn* slots = nullptr;
    bool streams_kept = false;  // the light streams are of this draw's texture and vertices
    MeshWeights weights;

    Instances() = default;

    Instances(const Program* bound, u32 skinned_with, const SlotsDrawn* slots_named)
        : program(bound),
          kind(drawn_kind(*bound)),
          joints(skinned_with),
          slots(slots_named) {
        if (program->kind == ProgramKind::Mesh) {
            weights.set(*program);
            // A tie's or a shrub's instances are the SPU's to write (queue_instances).
            model = instance_values(mesh::kModel, model_stride, kind == ProgramKind::Mesh);
            tint = instance_values(mesh::kTint, tint_stride, kind == ProgramKind::Mesh);
        }
        // A lit tie or shrub among the mobys too: a shrub fading in at its draw distance is drawn
        // with the blended mobys (LevelScene::add_shrub_effects).
        if (kind == ProgramKind::Mesh || kind == ProgramKind::Moby) {
            lights = instance_values(mesh::kLights, lights_stride, kind == ProgramKind::Mesh);
            const auto texture = g.images.find(g.texture[mesh::kLightUnit]);
            if (texture != g.images.end()) {
                colours = &texture->second;
            }
            follow_streams();
        }
        if (kind == ProgramKind::Moby) {
            palette = instance_values(mesh::kPalette, palette_stride);
            shine = instance_values(mesh::kLights, shine_stride);
            light = instance_values(mesh::kMobyLight, light_stride);
            ambient = instance_values(mesh::kMobyAmbient, ambient_stride);
            const auto texture = g.images.find(g.texture[mesh::kPaletteUnit]);
            if (texture != g.images.end() && !texture->second.floats.empty()) {
                matrices = &texture->second;
            }
        }
    }

    // Whether the light streams are of the draw's texture and vertices (`slots`).
    void follow_streams() {
        streams_kept = false;
        if (colours != nullptr && slots != nullptr && g_light_streams.texture == colours
            && g_light_streams.buffer == slots->buffer) {
            const auto buffer = g.buffers.find(slots->buffer);
            streams_kept = buffer != g.buffers.end()
                           && g_light_streams.buffer_written == buffer->second.written;
        }
    }

    static const float* of_instance(
        const float* values, u32 stride, GLsizei instance, const float* none
    ) {
        return values != nullptr ? reinterpret_cast<const float*>(
                                       reinterpret_cast<const unsigned char*>(values)
                                       + stride * static_cast<u32>(instance)
                                   )
                                 : none;
    }

    // An instance's matrix and tint. Where the vertex array has no such value: the model as
    // stored, no tint.
    const float* placed(GLsizei instance) const {
        alignas(16
        ) static const float kAsStored[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        return of_instance(model, model_stride, instance, kAsStored);
    }

    const float* tinted(GLsizei instance) const {
        static const float kNoTint[4] = {1, 1, 1, 1};
        return of_instance(tint, tint_stride, instance, kNoTint);
    }

    // Where the RSX reads a lit tie's or shrub's colours (light_stream); false for an instance
    // that has none.
    bool colours_of(GLsizei instance, u32& at) const {
        // Its first colour in the light texture, -1 for what has none.
        float first_colour[1] = {-1.0f};
        stepped(lights, lights_stride, instance, first_colour);
        if (slots == nullptr || slots->slots == 0 || !(first_colour[0] >= 0.0f)
            || colours == nullptr) {
            return false;
        }
        const auto first = static_cast<u32>(first_colour[0] + 0.5f);
        if (streams_kept) {
            const SpuStream* const found = stream_answer(first);
            if (found != nullptr && found->first_vertex <= slots->range[0]
                && slots->range[1] < found->first_vertex + found->vertices) {
                at = found->offset;
                return true;
            }
        }
        return light_stream(*colours, first, *slots, at);
    }

    void load(GLsizei instance) const {
        if (program->kind != ProgramKind::Mesh) {
            return;
        }
        const Loaded& loaded = kind == ProgramKind::Moby ? g_moby : g_mesh;
        const float* placed = this->placed(instance);
        const float* tinted = this->tinted(instance);
        u32 colours_at = 0;
        const bool has_colours = colours_of(instance, colours_at);
        if (has_colours) {
            bind_attribute(mesh::kLights, colours_at, 4, 4, GCM_VERTEX_DATA_TYPE_U8);
        }
        alignas(16) float constants[kMeshInstanceConstants][4];
        mesh_instance_constants(weights, placed, tinted, has_colours, constants, constants[8]);
        rsxLoadVertexProgramParameterBlock(
            g.context, loaded.vertex->const_start, kMeshInstanceConstants, &constants[0][0]
        );
        if (kind != ProgramKind::Moby) {
            return;
        }
        // The instance's first matrix in the palette, -1 for one drawn as stored.
        float first[1] = {-1.0f};
        stepped(palette, palette_stride, instance, first);
        const bool skinned = first[0] >= 0.0f && matrices != nullptr
                             && load_joints(*matrices, static_cast<u32>(first[0] + 0.5f), joints);
        float lights_of[4] = {0, 0, 0, 0};
        stepped(light, light_stride, instance, lights_of);
        float ambient_of[4] = {0, 0, 0, 0};
        stepped(ambient, ambient_stride, instance, ambient_of);
        float shine_of[1] = {0.0f};
        stepped(shine, shine_stride, instance, shine_of);
        float lit[kMobyInstanceConstants][4];
        moby_instance_constants(
            *program, lights_of, ambient_of, skinned, moby_shine(*program, placed, shine_of[0]), lit
        );
        rsxLoadVertexProgramParameterBlock(
            g.context,
            loaded.vertex->const_start + kMobyFirstConstant,
            kMobyInstanceConstants,
            &lit[0][0]
        );
    }
};

// How many joints a moby's draw is skinned with: 0 for another program's draw. False, and the
// draw left out, when they are more than the RSX's constants hold.
bool joints_of_draw(const Program& program, u32 first, u32 count, u32 width, u32& joints) {
    joints = drawn_kind(program) == ProgramKind::Moby ? joints_drawn(first, count, width) : 0;
    if (joints > kJointsHeld) {
        leave_out(LeftOut::ManyJoints);
        return false;
    }
    return true;
}

// The light slots a tie's or shrub's draw names, in the mobys' passes too (a fading shrub): null
// for another program's draw.
const SlotsDrawn* slots_of_draw(const Program& program, u32 first, u32 count, u32 width) {
    return program.kind == ProgramKind::Mesh ? slots_drawn(first, count, width) : nullptr;
}

// ---- Instances written in place ----
//
// A tie's or a shrub's instance is to the RSX the binding of its colours, nine constants and
// the draw's own words, and a picture has thousands. librsx writes a command through a call
// that copies its numbers a word at a time; here an instance's commands are laid out once, in
// lines of 16 bytes, and written where the command buffer has come to: the vector unit's sums
// straight into their places, the draw's words copied from the first instance's.

// librsx's words for a command, written somewhere they are only read from.
struct Words {
    alignas(16) u32 words[1024];
    gcmContextData context{};

    Words() {
        context.begin = context.current = words;
        context.end = words + std::size(words);
        context.callback = nullptr;
    }

    u32 count() const { return static_cast<u32>(context.current - context.begin); }
};

// The most indices of a draw whose words are sure to fit there (librsx writes a word for every
// 256 of them).
constexpr GLsizei kMostIndicesInPlace = 200'000;

// An instance's commands in lines of four words: the binding of its colours (or nothing), two
// words of nothing and the first block's two, the block's eight constants, the same for the
// ninth, then the draw's words.
constexpr u32 kLinesBeforeDraw = 12;

// What those commands have that no draw changes, read out of librsx once: the binding and the
// two words before each block. Not usable where librsx's words are not laid out so.
struct InstanceWords {
    bool usable = false;
    u32 bind[4] = {};
    u32 bind_offset = 0;
    u32 block_base = 0;  // the first constant the blocks' words were read for
    u32 first_block[2] = {};
    u32 second_block[2] = {};

    InstanceWords() {
        constexpr u32 kSomewhere = 0x00ABCDE0;
        Words bound;
        rsxBindVertexArrayAttrib(
            &bound.context,
            mesh::kLights,
            0,
            kSomewhere,
            4,
            4,
            GCM_VERTEX_DATA_TYPE_U8,
            GCM_LOCATION_RSX
        );
        // Words of nothing bring the command buffer to a multiple of 16 bytes and to its next
        // piece: three of them are three zero words.
        Words nothing;
        nothing.words[0] = nothing.words[1] = nothing.words[2] = ~0u;
        rsxSetNopCommand(&nothing.context, 3);
        if (bound.count() != 4 || nothing.count() != 3 || nothing.words[0] != 0
            || nothing.words[1] != 0 || nothing.words[2] != 0) {
            return;
        }
        const auto offset = std::find(bound.words, bound.words + 4, kSomewhere);
        if (offset == bound.words + 4) {
            return;
        }
        std::copy(bound.words, bound.words + 4, bind);
        bind_offset = static_cast<u32>(offset - bound.words);
        usable = blocks(0);
    }

    // The blocks' words for constants from `base`. False when the nine are not a block of
    // eight and a block of one, each two words and its numbers.
    bool blocks(u32 base) {
        float numbers[kMeshInstanceConstants * 4];
        for (u32 i = 0; i < std::size(numbers); ++i) {
            numbers[i] = 1000.0f + static_cast<float>(i);
        }
        Words block;
        rsxLoadVertexProgramParameterBlock(&block.context, base, kMeshInstanceConstants, numbers);
        if (block.count() != 40 || std::memcmp(block.words + 2, numbers, 32 * 4) != 0
            || std::memcmp(block.words + 36, numbers + 32, 4 * 4) != 0) {
            return false;
        }
        block_base = base;
        std::copy(block.words, block.words + 2, first_block);
        std::copy(block.words + 34, block.words + 36, second_block);
        return true;
    }
};

InstanceWords& instance_words() {
    static InstanceWords fixed;
    return fixed;
}

// librsx's words for constants are blocks of eight at most: a word for how many the block has,
// the number of its first, and their numbers. The first word of each size, read out of librsx
// once. Not usable where its words are not laid out so.
struct BlockWords {
    static constexpr u32 kMost = 8;

    bool usable = false;
    u32 first[kMost + 1] = {};  // by how many constants the block has

    BlockWords() {
        constexpr u32 kBase = 100;
        float numbers[(kMost * 2 + 1) * 4];
        for (u32 i = 0; i < std::size(numbers); ++i) {
            numbers[i] = 1000.0f + static_cast<float>(i);
        }
        for (u32 constants = 1; constants <= kMost; ++constants) {
            Words block;
            const u32 base = kBase + constants;
            rsxLoadVertexProgramParameterBlock(&block.context, base, constants, numbers);
            if (block.count() != 2 + constants * 4 || block.words[1] != base
                || std::memcmp(block.words + 2, numbers, std::size_t{constants} * 16) != 0) {
                return;
            }
            first[constants] = block.words[0];
        }
        // More than eight are blocks of eight and one of the rest.
        constexpr u32 kBlock = 2 + kMost * 4;
        Words blocks;
        rsxLoadVertexProgramParameterBlock(&blocks.context, kBase, kMost * 2 + 1, numbers);
        const u32* const words = blocks.words;
        usable = blocks.count() == kBlock * 2 + 6 && words[0] == first[kMost] && words[1] == kBase
                 && std::memcmp(words + 2, numbers, kMost * 16) == 0
                 && words[kBlock] == first[kMost] && words[kBlock + 1] == kBase + kMost
                 && std::memcmp(words + kBlock + 2, numbers + kMost * 4, kMost * 16) == 0
                 && words[kBlock * 2] == first[1] && words[kBlock * 2 + 1] == kBase + kMost * 2
                 && std::memcmp(words + kBlock * 2 + 2, numbers + kMost * 8, 16) == 0;
    }
};

// librsx takes the joints' rows as an array, which is a copy of every matrix turned about, and
// copies that a word at a time. Here a row's four words go from the palette to where the command
// buffer has come to, as they are: nothing is worked out of them.
bool joints_in_place(const float* matrices, u32 joints) {
    static const BlockWords fixed;
    if (!fixed.usable) {
        return false;
    }
    const u32 base = g_moby.vertex->const_start + kJointFirstConstant;
    const u32 rows = joints * 3;
    const float* matrix = matrices;
    u32 row_of_matrix = 0;
    for (u32 row = 0; row < rows;) {
        const u32 count = std::min(rows - row, BlockWords::kMost);
        u32* out = piece_for(2 + count * 4);
        out[0] = fixed.first[count];
        out[1] = base + row;
        out += 2;
        for (const u32 end = row + count; row < end; ++row, out += 4) {
            // A row is the matrix's four columns at it.
            const float* const from = matrix + row_of_matrix;
            std::memcpy(out, from, 4);
            std::memcpy(out + 1, from + 4, 4);
            std::memcpy(out + 2, from + 8, 4);
            std::memcpy(out + 3, from + 12, 4);
            if (++row_of_matrix == 3) {
                row_of_matrix = 0;
                matrix += 16;
                openrac::prefetch(matrix + 64);
            }
        }
        g.context->current = out;
    }
    return true;
}

// ---- Instances left out (glTestInstancesOPENRAC, glCullInstancesOPENRAC) ----

static_assert(sizeof(SpuCullBounds) == sizeof(renderer::GpuCullBounds));

// The bytes of a test for the bound vertex array's instances, which the next draws leave the
// unseen out by. Without them every instance is drawn.
struct Culling {
    const unsigned char* seen = nullptr;

    bool leaves_out(GLsizei instance) const { return seen != nullptr && seen[instance] == 0; }
};

Culling g_culling;
// The tests the SPU has a job for: it reads a job's test until the queue is done.
constexpr u32 kMostTests = 16;
alignas(128) SpuTest g_tests[kMostTests];
u32 g_tests_held = 0;
u32 g_tests_through = 0;  // the jobs ever queued, up to the last test

// A test made here, where the SPU does not make it.
void test_here(const SpuTest& test) {
    const auto* const bounds =
        reinterpret_cast<const SpuCullBounds*>(static_cast<std::uintptr_t>(test.bounds));
    auto* const seen = reinterpret_cast<unsigned char*>(static_cast<std::uintptr_t>(test.seen));
    for (u32 i = 0; i < test.count; ++i) {
        seen[i] = spu_left_out(&test, &bounds[i]) == 0 ? 1 : 0;
    }
}

// The commands of the instances from `from` on, of `count`, that `culling` does not leave out,
// written one after the other at `out`, `words` an instance: `draw_words` are the draw's own,
// `draw_lines` lines of them at a multiple of 16.
void write_instances(
    const Instances& each,
    GLsizei from,
    GLsizei count,
    u32* out,
    u32 words,
    const u32* draw_words,
    u32 draw_lines,
    const Culling& culling
) {
    const InstanceWords& fixed = instance_words();
    for (GLsizei i = 0; i < count; ++i) {
        const GLsizei instance = from + i;
        if (culling.leaves_out(instance)) {
            continue;
        }
        u32 colours_at = 0;
        const bool lit = each.colours_of(instance, colours_at);
        if (lit) {
            std::copy(fixed.bind, fixed.bind + 4, out);
            out[fixed.bind_offset] = colours_at;
        } else {
            out[0] = out[1] = out[2] = out[3] = 0;
        }
        out[4] = out[5] = 0;
        out[6] = fixed.first_block[0];
        out[7] = fixed.first_block[1];
        mesh_instance_constants(
            each.weights,
            each.placed(instance),
            each.tinted(instance),
            lit,
            reinterpret_cast<float(*)[4]>(out + 8),
            reinterpret_cast<float*>(out + 44)
        );
        out[40] = out[41] = 0;
        out[42] = fixed.second_block[0];
        out[43] = fixed.second_block[1];
        for (u32 line = 0; line < draw_lines; ++line) {
            __builtin_vec_st(
                __builtin_vec_ld(0, draw_words + line * 4), 0, out + (kLinesBeforeDraw + line) * 4
            );
        }
        out += words;
    }
}

// ---- Passes written by the SPU (glPassTableOPENRAC, glReplayPassOPENRAC) ----
//
// A pass of a layer's ties or shrubs was a replay for each of its groups: the record found and
// held to be true, its words copied, room left for the instances a test's bytes count, a job for
// each draw. Here the pass is one job. The layer keeps, for a pass of a table of groups, every
// group's words as the SPU reads them (SpuGroup): the record's own with the vertex array's
// binds and each draw's texture; the SPU makes the test's bytes into draws by itself and writes
// them in words outside the command buffer (the ring), which the buffer calls. The layer writes
// a line of nothing where the call goes, and goes on.
//
// A table holds while what it was made of does: a buffer or a vertex array a table reads has the
// tables made again when it changes (pass_sources_changed), so that no group is looked at when
// the pass is handed over. Making a table again looks at each record's own buffers and vertex
// array (as kept_holds does), and a record whose are as they were is kept: a group's instances
// given again (scenery come into or gone out of its distance) are in none of its record's words,
// and end no record. One that is gone ends every record (records_ended). A texture is where it
// is now: its words are written again when it has other memory (the game's animated textures,
// every frame).

// Memory at a multiple of 128 bytes and whole 128s, as the SPU's transfers take it.
template <typename Of>
struct Aligned {
    Of* data = nullptr;
    std::size_t count = 0;

    Aligned() = default;
    Aligned(const Aligned&) = delete;
    Aligned& operator=(const Aligned&) = delete;

    ~Aligned() { std::free(data); }

    bool resize(std::size_t wanted) {
        std::free(data);
        count = 0;
        const std::size_t bytes = (std::max<std::size_t>(wanted, 1) * sizeof(Of) + 127) & ~127u;
        data = static_cast<Of*>(memalign(128, bytes));
        if (data == nullptr) {
            return false;
        }
        std::memset(data, 0, bytes);
        count = wanted;
        return true;
    }
};

constexpr u32 kPassTables = 8;
constexpr u32 kPassesATable = 3;
constexpr u32 kMostPassJobs = 8;  // of a frame, between two joins
constexpr u32 kPassMisses = 1024;

struct PassTable {
    struct Source {
        GLuint array = 0;
        u32 count = 0;
        u32 first_seen = 0;
        u32 place = 0;  // its record's, from a pass's first
    };

    std::vector<Source> groups;
    u32 instances = 0;
    u32 places = 0;  // one past the last group's place
    u32 named = 0;   // counts glPassTableOPENRAC

    // A draw of a group: its texture, as its words have it, and the light slots of its vertices.
    struct Draw {
        u32 texture_at = 0;  // its texture's words among the pass's
        u32 texture_words = 0;
        GLuint texture = 0;
        bool textured = false;
        Sampler sampled;
        u32 offset = 0;
        u32 width = 0;
        u32 height = 0;
        u32 pitch = 0;
        u32 levels = 0;
        const SlotsDrawn* slots = nullptr;
    };

    struct Group {
        u32 first_draw = 0;
        const float* lights = nullptr;  // its instances' first texels, where they have colours
        u32 stride = 0;
    };

    struct OfPass {
        bool built = false;
        // What it was made of, or could not be made of.
        u32 epoch = 0;
        u32 records = 0;
        u32 sources = 0;
        u32 named = 0;
        GLuint first_record = 0;
        GLuint program = 0;
        std::array<GLfloat, 4> pass[std::size(kKeptPassSlots)] = {};
        Aligned<SpuGroup> table;
        Aligned<u32> words;
        std::vector<Draw> draws;
        std::vector<Group> of_group;
        bool coloured = false;  // a draw of it has instances with colours
        const Image* colours = nullptr;
        GLuint slots_buffer = 0;
        // The job that read it last, where one has: its words are written again (a texture
        // with other memory) once that job is done, and without a wait when it is.
        bool handed = false;
        u32 job = 0;
    };

    OfPass passes[kPassesATable];
};

PassTable g_pass_tables[kPassTables];
alignas(128) SpuPass g_spu_passes[kMostPassJobs];
alignas(128) SpuMiss g_pass_misses[kMostPassJobs][kPassMisses];
u32 g_pass_jobs = 0;
alignas(128) SpuRing g_ring;
u32 g_ring_room_given = 0;  // the ring's room when the frame began

// ---- Instances written by the SPU (rsxgl_spu.h) ----

// A draw's instances the SPU has a job for: what the layer needs to write them itself, should
// the SPU not answer, or to bind the colours of an instance whose stream was not in its bucket.
struct Queued {
    Instances each;
    GLsizei from = 0;
    GLsizei count = 0;
    u32* out = nullptr;
    u32 words = 0;
    u32 job = 0;
    Culling culling;
    GLsizei kept = 0;  // how many of them are written: with a test's bytes, the ones seen
    // Or a pass's job: `out` is the line its call goes in, and nothing above but `job` is its.
    SpuPass* pass = nullptr;
    PassTable::OfPass* of_pass = nullptr;
};

Queued g_queued[kSpuJobs - 1 - kMostTests];
u32 g_queued_count = 0;
u32 g_queued_seen = 0;  // the first of them not yet seen done (hand_over_written)
bool g_joining = false;

// The words of the queued draws that have more than a job holds, until the queue is done.
alignas(16) u32 g_draw_words[16384];
u32 g_draw_words_held = 0;

u32 address(const void* memory) {
    return static_cast<u32>(reinterpret_cast<std::uintptr_t>(memory));
}

// Queues the instances as a job for the SPU, which writes them at `out`: `kept` of them, the
// ones a test's bytes do not leave out. False for instances
// the SPU's program cannot be given: without an SPU, all of them. The SPU's sums are not the
// vector unit's to the last bit, and two draws of one instance that did not agree in them would
// leave pixels open between their triangles: every draw that can be queued is, whatever its
// instances are in number.
bool queue_instances(
    const Instances& each,
    GLsizei from,
    GLsizei count,
    u32* out,
    u32 words,
    const u32* draw_words,
    u32 draw_lines,
    GLsizei kept
) {
    if (!spu::running() || g_joining || draw_lines > kSpuMostDrawLines || each.model == nullptr
        || each.tint == nullptr || each.model_stride == 0
        || each.tint_stride != each.model_stride) {
        return false;
    }
    // Colours: none in the whole draw, or streams the SPU can be answered from.
    const bool coloured = each.lights != nullptr && each.slots != nullptr && each.slots->slots != 0
                          && each.colours != nullptr;
    if (coloured && (!each.streams_kept || each.lights_stride != each.model_stride)) {
        return false;
    }
    // An instance's values lie within one stride: the SPU reads them as one run of memory.
    const u32 model = address(each.model);
    const u32 tint = address(each.tint);
    const u32 lights = coloured ? address(each.lights) : model;
    const u32 lowest = std::min({model, tint, lights});
    if (std::max({model + 64, tint + 16, lights + 4}) - lowest > each.model_stride) {
        return false;
    }
    const bool held = draw_lines <= kSpuDrawLinesHeld;
    if (g_queued_count == std::size(g_queued)
        || (!held && g_draw_words_held + draw_lines * 4 > std::size(g_draw_words))) {
        join_instances();
    }
    const InstanceWords& fixed = instance_words();
    const u32 stride = each.model_stride;
    const auto first = static_cast<u32>(from);
    SpuJob& job = spu::next();
    std::memcpy(job.weights, each.weights.of, sizeof job.weights);
    job.draw_at = 0;
    if (held) {
        std::memcpy(job.draw, draw_words, draw_lines * 16);
    } else {
        std::memcpy(g_draw_words + g_draw_words_held, draw_words, draw_lines * 16);
        job.draw_at = address(g_draw_words + g_draw_words_held);
        g_draw_words_held += draw_lines * 4;
    }
    std::copy(fixed.bind, fixed.bind + 4, job.bind);
    job.first_block[0] = job.first_block[1] = 0;
    job.first_block[2] = fixed.first_block[0];
    job.first_block[3] = fixed.first_block[1];
    job.second_block[0] = job.second_block[1] = 0;
    job.second_block[2] = fixed.second_block[0];
    job.second_block[3] = fixed.second_block[1];
    job.draw_lines = draw_lines;
    job.bind_offset = fixed.bind_offset;
    job.count = static_cast<u32>(count);
    job.out = address(out);
    job.model = model + first * stride;
    job.tint = tint + first * stride;
    job.lights = coloured ? lights + first * stride : 0;
    job.stride = stride;
    job.streams = address(spu::streams());
    job.seen = g_culling.seen != nullptr ? address(g_culling.seen + first) : 0;
    job.test = 0;
    job.pass = 0;
    job.as_of = g_streams_as_of;
    job.range[0] = coloured ? each.slots->range[0] : 0;
    job.range[1] = coloured ? each.slots->range[1] : 0;
    job.opaque = kOpaque;
    job.missed = 0;
    g_queued[g_queued_count++] =
        {each, from, count, out, words, spu::queued(), g_culling, kept, nullptr, nullptr};
    spu::queue();
    g.draws_by_spu += static_cast<u32>(kept);
    return true;
}

// The SPU wrote the instances whose streams it did not find as ones without colours: the layer
// finds them, and the instances keep the SPU's constants.
void bind_missed(const Queued& queued) {
    if (spu::job(queued.job).missed == 0) {
        return;
    }
    const InstanceWords& fixed = instance_words();
    // A job with a test's bytes wrote the instances seen, and which each is where it missed.
    const bool some = queued.culling.seen != nullptr;
    u32* out = queued.out;
    for (GLsizei i = 0; i < queued.kept; ++i, out += queued.words) {
        GLsizei instance = queued.from + i;
        if (some) {
            if (out[0] != kSpuMissedNote) {
                continue;
            }
            instance = queued.from + static_cast<GLsizei>(out[1]);
            out[0] = out[1] = 0;
        } else if (out[fixed.bind_offset] != 0) {
            continue;
        }
        u32 colours_at = 0;
        if (queued.each.colours_of(instance, colours_at)) {
            std::copy(fixed.bind, fixed.bind + 4, out);
            out[fixed.bind_offset] = colours_at;
            reinterpret_cast<float*>(out + 44)[3] = 1.0f;
            ++g.draws_again;
        }
    }
}

// The value an instance of `array` has for `attribute` (instance_values of it).
const float* values_of(GLuint array, u32 attribute, u32& stride) {
    const GLuint bound = g.vertex_array;
    g.vertex_array = array;
    const float* const values = instance_values(attribute, stride, true);
    g.vertex_array = bound;
    return values;
}

void to_a_line(std::vector<u32>& words) {
    while (words.size() % 4 != 0) {
        words.push_back(0);
    }
}

// A texture's words on unit 0, into the capture: how many.
u32 texture_words(Image& texture, const Sampler& sampled) {
    g_capture.begin();
    load_texture(0, texture, &sampled);
    return g_capture.end();
}

// Why a pass stays the layer's own, said once in the log for each reason.
bool no_pass(const char* why) {
    static const char* said[16] = {};
    for (const char*& one : said) {
        if (one == why) {
            break;
        }
        if (one == nullptr) {
            one = why;
            log::verbose("rsxgl: a pass is not the SPU's: {}", why);
            break;
        }
    }
    return false;
}

// Makes `p` of the records from `first_record` on, a group of `t` each. False when a group has
// no record that holds, or one the SPU's pass cannot take.
bool build_pass(PassTable& t, PassTable::OfPass& p, GLuint first_record) {
    // A job may be reading what is there.
    join_instances();
    p.built = false;
    p.epoch = g_kept_epoch;
    p.records = g_records_changed;
    p.sources = g_pass_sources;
    g_pass_records[0] = std::min(g_pass_records[0], first_record);
    g_pass_records[1] = std::max(g_pass_records[1], first_record + t.places);
    p.named = t.named;
    p.first_record = first_record;
    p.program = g.program;
    p.draws.clear();
    p.of_group.assign(t.groups.size(), {});
    p.coloured = false;
    p.colours = nullptr;
    p.slots_buffer = 0;
    if (t.groups.empty() || t.instances > kSpuMostPassSeen || !p.table.resize(t.groups.size())) {
        return no_pass("no groups, more instances than a pass has bytes for, or no memory");
    }
    const auto light = g.images.find(g.texture[mesh::kLightUnit]);
    const Image* const colours = light != g.images.end() ? &light->second : nullptr;
    static std::vector<u32> words;
    static Words own;
    words.clear();
    bool pass_kept = false;
    for (std::size_t gi = 0; gi < t.groups.size(); ++gi) {
        const PassTable::Source& source = t.groups[gi];
        SpuGroup& out = p.table.data[gi];
        const std::size_t record = std::size_t{first_record} + source.place;
        if (record >= g_kept.size() || g_kept[record] == nullptr) {
            return false;
        }
        const Kept& kept = *g_kept[record];
        // A record of no draw holds whatever has changed since: nothing is in it. The renderer
        // never has one made again (its group has no primitive of the pass).
        if (kept.complete && kept.draws.empty()) {
            continue;
        }
        if (!kept.complete || kept.epoch != g_kept_epoch || kept.program != g.program
            || kept.vertex_array != source.array || kept.kind != ProgramKind::Mesh) {
            return false;
        }
        if (!pass_kept) {
            std::memcpy(p.pass, kept.pass, sizeof p.pass);
            pass_kept = true;
        } else if (std::memcmp(p.pass, kept.pass, sizeof p.pass) != 0) {
            return no_pass("the groups' records are of different passes");
        }
        const auto array = g.vertex_arrays.find(source.array);
        if (array == g.vertex_arrays.end() || array->second.changed != kept.array_changed) {
            return no_pass("a vertex array changed since its record");
        }
        for (const Kept::Read& read : kept.buffers) {
            const auto buffer = g.buffers.find(read.name);
            if (buffer == g.buffers.end() || buffer->second.memory.offset != read.offset
                || buffer->second.size != read.size || buffer->second.written != read.written) {
                return no_pass("a buffer changed since its record");
            }
        }
        // The instances' values, as queue_instances takes them.
        u32 stride = 0, tint_stride = 0, lights_stride = 0;
        const float* const model = values_of(source.array, mesh::kModel, stride);
        const float* const tint = values_of(source.array, mesh::kTint, tint_stride);
        const float* const lights = values_of(source.array, mesh::kLights, lights_stride);
        if (model == nullptr || tint == nullptr || stride == 0 || tint_stride != stride
            || source.count == 0 || source.count > kSpuMostSeen) {
            return no_pass(
                "a group's instances are not values the SPU reads (or more than its most)"
            );
        }
        const bool lights_fit = lights != nullptr && lights_stride == stride;
        const u32 model_at = address(model);
        const u32 tint_at = address(tint);
        const u32 lights_at = lights_fit ? address(lights) : model_at;
        if (std::max({model_at + 64, tint_at + 16, lights_at + 4})
                - std::min({model_at, tint_at, lights_at})
            > stride) {
            return no_pass("a group's values of an instance are not within one stride");
        }
        const std::size_t group_at = words.size();
        words.insert(words.end(), {0u, 0u, 0u, 0u});
        // The attributes the record does not bind are unbound, whatever the RSX has bound.
        g_capture.begin();
        for (u32 i = 0; i < kAttributes; ++i) {
            if ((kept.bound & 1u << i) == 0) {
                rsxBindVertexArrayAttrib(
                    g.context,
                    static_cast<u8>(i),
                    0,
                    0,
                    0,
                    0,
                    GCM_VERTEX_DATA_TYPE_F32,
                    GCM_LOCATION_RSX
                );
            }
        }
        const u32 unbinds = g_capture.end();
        words.insert(words.end(), g_capture.words, g_capture.words + unbinds);
        words.insert(words.end(), kept.binds.begin(), kept.binds.end());
        to_a_line(words);
        words[group_at] = static_cast<u32>((words.size() - group_at - 4) / 4);
        words[group_at + 1] = static_cast<u32>(kept.draws.size());
        p.of_group[gi] = {static_cast<u32>(p.draws.size()), lights_fit ? lights : nullptr, stride};
        for (const KeptDraw& draw : kept.draws) {
            const bool slotted =
                draw.slots != nullptr && draw.slots->slots != 0 && colours != nullptr;
            // Colours the SPU cannot be answered for: the group's draws stay the layer's.
            if (draw.count > kMostIndicesInPlace || (slotted && lights != nullptr && !lights_fit)) {
                return no_pass("a draw of too many indices, or colours beside the instances' values"
                );
            }
            const bool coloured = slotted && lights_fit;
            if (coloured) {
                if (p.slots_buffer != 0 && p.slots_buffer != draw.slots->buffer) {
                    return no_pass("light slots in more than one buffer");
                }
                p.slots_buffer = draw.slots->buffer;
                p.coloured = true;
                p.colours = colours;
            }
            const std::size_t head = words.size();
            words.insert(
                words.end(),
                {0u,
                 0u,
                 coloured ? draw.slots->range[0] : 0u,
                 coloured ? draw.slots->range[1] : 0u,
                 coloured ? 1u : 0u,
                 0u,
                 0u,
                 0u}
            );
            words.insert(
                words.end(),
                kept.words.begin() + draw.words_at,
                kept.words.begin() + draw.words_at + draw.words
            );
            Image* const there = image(draw.texture);
            if ((there != nullptr) != draw.textured) {
                return no_pass("a texture came or went");
            }
            Image& texture = there != nullptr ? *there : g_white;
            PassTable::Draw of;
            of.texture_at = static_cast<u32>(words.size());
            of.texture_words = texture_words(texture, draw.sampled);
            of.texture = draw.texture;
            of.textured = draw.textured;
            of.sampled = draw.sampled;
            of.offset = texture.memory.offset;
            of.width = texture.width;
            of.height = texture.height;
            of.pitch = texture.pitch;
            of.levels = texture.levels;
            of.slots = draw.slots;
            words.insert(words.end(), g_capture.words, g_capture.words + of.texture_words);
            to_a_line(words);
            words[head] = static_cast<u32>((words.size() - head - 8) / 4);
            own.context.current = own.context.begin;
            rsxDrawIndexArray(
                &own.context,
                primitive(draw.mode),
                draw.indices_at,
                static_cast<u32>(draw.count),
                draw.width == 4 ? GCM_INDEX_TYPE_32B : GCM_INDEX_TYPE_16B,
                GCM_LOCATION_RSX
            );
            const std::size_t own_at = words.size();
            words.insert(words.end(), own.words, own.words + own.count());
            to_a_line(words);
            words[head + 1] = static_cast<u32>((words.size() - own_at) / 4);
            if (words[head + 1] > kSpuMostDrawLines) {
                return no_pass("a draw of too many words");
            }
            p.draws.push_back(of);
        }
        const std::size_t bytes = (words.size() - group_at) * 4;
        if (bytes > kSpuMostGroupBytes) {
            return no_pass("a group of too many words");
        }
        out.words = static_cast<u32>(group_at);  // an address once the words are where they stay
        out.bytes = static_cast<u32>(bytes);
        out.model = model_at;
        out.tint = tint_at;
        out.lights = lights_fit ? lights_at : 0;
        out.stride = stride;
        out.count = source.count;
        out.first_seen = source.first_seen;
    }
    if (!p.words.resize(words.size())) {
        return no_pass("no memory for the words");
    }
    std::memcpy(p.words.data, words.data(), words.size() * 4);
    for (std::size_t gi = 0; gi < t.groups.size(); ++gi) {
        SpuGroup& out = p.table.data[gi];
        if (out.bytes == 0) {
            continue;
        }
        out.words = address(p.words.data + out.words);
        // What the words came from ends every record when it changes.
        const auto array = g.vertex_arrays.find(t.groups[gi].array);
        array->second.in_pass = true;
        buffers_read(array->second, [](GLuint name) {
            const auto buffer = g.buffers.find(name);
            if (buffer != g.buffers.end()) {
                buffer->second.in_pass = true;
            }
        });
    }
    p.built = true;
    return true;
}

// Each draw's texture where it is now: its words written again where it has other memory.
// False when a texture came or went: the record is no longer true.
bool refresh_textures(PassTable::OfPass& p) {
    for (PassTable::Draw& draw : p.draws) {
        Image* const there = image(draw.texture);
        if ((there != nullptr) != draw.textured) {
            return false;
        }
        Image& texture = there != nullptr ? *there : g_white;
        if (texture.memory.offset != draw.offset || texture.width != draw.width
            || texture.height != draw.height || texture.pitch != draw.pitch
            || texture.levels != draw.levels) {
            // The pass's last job may be reading the words: seldom, since a pass is handed
            // over once a frame and the frame's end waits for the queue.
            if (p.handed && static_cast<std::int32_t>(spu::done() - p.job) <= 0) {
                join_instances();
            }
            if (texture_words(texture, draw.sampled) != draw.texture_words) {
                return false;
            }
            std::memcpy(
                p.words.data + draw.texture_at, g_capture.words, std::size_t{draw.texture_words} * 4
            );
            draw.offset = texture.memory.offset;
            draw.width = texture.width;
            draw.height = texture.height;
            draw.pitch = texture.pitch;
            draw.levels = texture.levels;
        }
        texture.used = g.sync;
    }
    return true;
}

// A pass's job is done: its counts, and the colours of the instances the SPU wrote without
// (their streams were not in their buckets), which the layer finds and binds in the ring's
// words. The RSX is handed the pass's call after this.
void finish_pass(const Queued& queued, bool answered) {
    const SpuPass& pass = *queued.pass;
    static bool said = false;
    if (!answered) {
        if (!said) {
            said = true;
            log::error("rsxgl: the SPU did not write a pass; its draws are left out");
        }
        return;
    }
    g.draws += pass.drawn;
    g.draws_in_place += pass.drawn;
    g.draws_by_spu += pass.drawn;
    g.draws_in_passes += pass.drawn;
    if ((pass.overflow != 0 || pass.missed > kPassMisses) && !said) {
        said = true;
        log::error(
            "rsxgl: a pass of the SPU's had no room ({} for its words, {} instances without "
            "their colours): draws are left out or unlit",
            pass.overflow,
            pass.missed
        );
    }
    const PassTable::OfPass& p = *queued.of_pass;
    if (pass.missed == 0 || p.colours == nullptr) {
        return;
    }
    const InstanceWords& fixed = instance_words();
    const SpuMiss* const misses = g_pass_misses[&pass - g_spu_passes];
    const u32 count = std::min<u32>(pass.missed, kPassMisses);
    for (u32 i = 0; i < count; ++i) {
        const SpuMiss& miss = misses[i];
        if (miss.group >= p.of_group.size()) {
            continue;
        }
        const PassTable::Group& group = p.of_group[miss.group];
        const std::size_t which = std::size_t{group.first_draw} + miss.draw;
        if (group.lights == nullptr || which >= p.draws.size() || p.draws[which].slots == nullptr) {
            continue;
        }
        float first = -1.0f;
        std::memcpy(
            &first,
            reinterpret_cast<const unsigned char*>(group.lights)
                + std::size_t{group.stride} * miss.instance,
            sizeof first
        );
        u32 colours_at = 0;
        if (!(first >= 0.0f)
            || !light_stream(
                *p.colours, static_cast<u32>(first + 0.5f), *p.draws[which].slots, colours_at
            )) {
            continue;
        }
        u32* const out = reinterpret_cast<u32*>(static_cast<std::uintptr_t>(miss.at));
        std::copy(fixed.bind, fixed.bind + 4, out);
        out[fixed.bind_offset] = colours_at;
        reinterpret_cast<float*>(out + 44)[3] = 1.0f;
        ++g.draws_again;
    }
}

}  // namespace

void pass_sources_changed() {
    ++g_pass_sources;
}

void records_ended() {
    ++g_kept_epoch;
}

// The ring's room for the frame to come: all of it but what the frames the RSX has not drawn
// to their end were written in. The SPU's queue is done, and the ring is the layer's to write.
void passes_frame_ended() {
    if (g_ring.base == 0) {
        return;
    }

    struct Written {
        u32 frame = 0;
        u32 bytes = 0;
    };

    static Written frames[8];
    const u32 size = g_ring.end - g_ring.base;
    frames[g.frame % std::size(frames)] = {g.frame, g_ring_room_given - g_ring.room};
    u32 held = 0;
    for (const Written& written : frames) {
        if (written.bytes != 0 && !frame_done(written.frame)) {
            held += written.bytes;
        }
    }
    g_ring.room = held < size ? size - held : 0;
    g_ring_room_given = g_ring.room;
}

void hand_over_written() {
    // What the system's own pieces were: the RSX draws while the frame is written.
    constexpr std::ptrdiff_t kWorth = 32 * 1024 / 4;
    u32* const current = g.context->current;
    if (current - g.handed < kWorth) {
        return;
    }
    u32* to = current;
    if (g_joining) {
        return;
    }
    // Up to the first instance the SPU has yet to write, or wrote without colours it could not
    // find: those are bound when the queue is done (the SPU reads the streams until then).
    const u32 done = spu::done();
    while (g_queued_seen < g_queued_count
           && static_cast<std::int32_t>(done - g_queued[g_queued_seen].job) > 0
           && (g_queued[g_queued_seen].pass != nullptr
                   ? g_queued[g_queued_seen].pass->missed == 0
                   : spu::job(g_queued[g_queued_seen].job).missed == 0)) {
        ++g_queued_seen;
    }
    if (g_queued_seen < g_queued_count) {
        to = g_queued[g_queued_seen].out;
    }
    if (to > g.handed) {
        hand_over_to(to);
    }
}

void join_instances() {
    if ((g_queued_count == 0 && g_tests_held == 0) || g_joining) {
        return;
    }
    g_joining = true;
    const u64 began = __builtin_ppc_get_timebase();
    const bool answered = spu::wait();
    g.ticks_spu += __builtin_ppc_get_timebase() - began;
    // The tests first: the draws written here read their bytes.
    for (u32 i = 0; !answered && i < g_tests_held; ++i) {
        test_here(g_tests[i]);
    }
    g_tests_held = 0;
    for (u32 i = 0; i < g_queued_count; ++i) {
        const Queued& queued = g_queued[i];
        const SpuJob& job = spu::job(queued.job);
        if (queued.pass != nullptr) {
            finish_pass(queued, answered);
            continue;
        }
        if (!answered) {
            write_instances(
                queued.each,
                queued.from,
                queued.count,
                queued.out,
                queued.words,
                job.draw_at != 0
                    ? reinterpret_cast<const u32*>(static_cast<std::uintptr_t>(job.draw_at))
                    : &job.draw[0][0],
                job.draw_lines,
                queued.culling
            );
            g.draws_again += static_cast<u32>(queued.kept);
        } else {
            bind_missed(queued);
        }
    }
    g_queued_count = 0;
    g_queued_seen = 0;
    g_pass_jobs = 0;
    g_draw_words_held = 0;
    g_joining = false;
    g.ticks_constants += __builtin_ppc_get_timebase() - began;
}

namespace {

// Which of `count` instances `view` (a renderer::GpuCullView) sees, by `bounds` (a
// renderer::GpuCullBounds each): a byte each at `seen`, 1 for one seen, which is at a multiple
// of 128 with room to the next multiple of 16. The SPU's to make, while the layer goes on: the
// bytes are there after join_tests.
void test_instances(const void* bounds, GLsizei count, const void* view, unsigned char* seen) {
    if (bounds == nullptr || view == nullptr || seen == nullptr || count <= 0) {
        return;
    }
    if (g_tests_held == kMostTests) {
        join_instances();
    }
    const auto& given = *static_cast<const renderer::GpuCullView*>(view);
    SpuTest& test = g_tests[g_tests_held];
    std::memset(&test, 0, sizeof test);
    std::memcpy(test.planes, given.planes.data(), sizeof test.planes);
    std::memcpy(test.pvs, given.pvs.data(), sizeof test.pvs);
    test.plane_count = std::min<u32>(given.plane_count, 6);
    test.use_pvs = given.use_pvs ? 1 : 0;
    test.bypass_ui = given.bypass_ui ? 1 : 0;
    test.bounds = address(bounds);
    test.count = static_cast<u32>(count);
    test.seen = address(seen);
    if (!spu::running() || g_joining || (test.seen & 127) != 0) {
        test_here(test);
        return;
    }
    ++g_tests_held;
    SpuJob& job = spu::next();
    job.test = address(&test);
    job.missed = 0;
    spu::queue();
    g_tests_through = spu::queued();
}

// The tests asked for are made: the draws queued after the last of them are not waited for.
void join_tests() {
    if (g_tests_held != 0 && !spu::wait_for(g_tests_through)) {
        join_instances();
    }
}

// The next instanced draws leave out the instances of the bound vertex array whose byte of a
// test that was joined is 0; null: every instance is drawn again.
void cull_instances(const unsigned char* seen) {
    g_culling.seen = seen;
}

}  // namespace

namespace {

// The first of a draw's instances written in place, for a tie's or a shrub's draw: how many
// (the rest are the caller's, an instance at a time). `draw_one` writes the draw's own words.
template <typename DrawOne>
GLsizei instances_in_place(
    const Instances& each, GLsizei instances, GLsizei indices, DrawOne&& draw_one
) {
    if (each.kind != ProgramKind::Mesh || each.program->kind != ProgramKind::Mesh
        || indices > kMostIndicesInPlace) {
        return 0;
    }
    InstanceWords& fixed = instance_words();
    const u32 base = g_mesh.vertex->const_start;
    if (!fixed.usable || (fixed.block_base != base && !fixed.blocks(base))) {
        return 0;
    }
    static Words drawn;
    drawn.context.current = drawn.context.begin;
    draw_one(&drawn.context);
    const u32 draw_lines = (drawn.count() + 3) / 4;
    std::fill(drawn.words + drawn.count(), drawn.words + draw_lines * 4, 0u);
    const u32 words = (kLinesBeforeDraw + draw_lines) * 4;  // of an instance
    const auto place = [] {
        return static_cast<u32*>(g.context->current);
    };
    const auto off_a_line = [&] {
        return static_cast<u32>(reinterpret_cast<std::uintptr_t>(place()) & 15) / 4;
    };
    GLsizei written = 0;
    while (written < instances) {
        // From a multiple of 16 bytes, as many instances as the command buffer's piece has room
        // for; a piece without room for one is left for the next (librsx goes there for a
        // command that does not fit).
        if (off_a_line() != 0) {
            rsxSetNopCommand(g.context, 4 - off_a_line());
        }
        auto room = static_cast<u32>(static_cast<u32*>(g.context->end) - place());
        if (off_a_line() != 0 || room < words) {
            rsxSetNopCommand(g.context, words);
            if (off_a_line() != 0) {
                rsxSetNopCommand(g.context, 4 - off_a_line());
            }
            room = static_cast<u32>(static_cast<u32*>(g.context->end) - place());
            if (off_a_line() != 0 || room < words) {
                break;
            }
        }
        // The instances from here that fill the room: with a test's bytes, as many as have the
        // room's count of seen among them.
        const auto slots = static_cast<GLsizei>(room / words);
        GLsizei count = std::min(instances - written, slots);
        GLsizei kept = count;
        if (g_culling.seen != nullptr) {
            const unsigned char* const seen = g_culling.seen + written;
            const GLsizei most = std::min<GLsizei>(instances - written, kSpuMostSeen);
            count = kept = 0;
            while (count < most && (kept < slots || seen[count] == 0)) {
                kept += seen[count++];
            }
        }
        u32* const out = place();
        // The SPU's to write, the layer going on after their room; or the layer's own.
        if (kept != 0
            && !queue_instances(each, written, count, out, words, drawn.words, draw_lines, kept)) {
            write_instances(each, written, count, out, words, drawn.words, draw_lines, g_culling);
        }
        // An instance with colours binds them: which did is not looked into.
        if (kept != 0 && each.slots != nullptr && each.colours != nullptr) {
            g.attributes_bound |= 1u << mesh::kLights;
            g_attributes_told &= ~(1u << mesh::kLights);
        }
        g.context->current = out + static_cast<std::size_t>(kept) * words;
        g.draws += static_cast<u32>(kept);
        g.draws_in_place += static_cast<u32>(kept);
        written += count;
    }
    return written;
}

// A draw's instances after its state: the ones written in place, then the rest one at a time.
// `before` is the clock when the state was done.
template <typename DrawOne>
void draw_instances(
    const Instances& each, GLsizei instances, GLsizei count, u64 before, DrawOne&& draw_one
) {
    const GLsizei in_place = instances_in_place(each, instances, count, draw_one);
    const u64 written = __builtin_ppc_get_timebase();
    g.ticks_constants += written - before;
    before = written;
    for (GLsizei instance = in_place; instance < instances; ++instance) {
        if (g_culling.leaves_out(instance)) {
            continue;
        }
        ++g.draws;
        each.load(instance);
        const u64 loaded = __builtin_ppc_get_timebase();
        draw_one(g.context);
        const u64 drawn = __builtin_ppc_get_timebase();
        g.ticks_constants += loaded - before;
        g.ticks_commands += drawn - loaded;
        before = drawn;
    }
}

// A draw with a program the layer has for the RSX; one without is left out. The RSX has no
// instances: each is a draw of its own.
void draw_arrays_instanced(GLenum mode, GLint first, GLsizei count, GLsizei instances) {
    Target target;
    if (count <= 0 || instances <= 0) {
        return;
    }
    const u64 began = __builtin_ppc_get_timebase();
    const Program* program = begin_draw(target);
    if (program == nullptr) {
        return;
    }
    if (static_cast<u32>(first) + static_cast<u32>(count) > vertices_held(drawn_kind(*program))) {
        leave_out(LeftOut::PastEnd);
        return;
    }
    u32 joints = 0;
    if (!joints_of_draw(*program, static_cast<u32>(first), static_cast<u32>(count), 0, joints)) {
        return;
    }
    const Instances each(
        program,
        joints,
        slots_of_draw(*program, static_cast<u32>(first), static_cast<u32>(count), 0)
    );
    u64 before = __builtin_ppc_get_timebase();
    g.ticks_state += before - began;
    ++g.draws_asked;
    for (GLsizei instance = 0; instance < instances; ++instance) {
        if (g_culling.leaves_out(instance)) {
            continue;
        }
        ++g.draws;
        each.load(instance);
        const u64 loaded = __builtin_ppc_get_timebase();
        rsxDrawVertexArray(
            g.context, primitive(mode), static_cast<u32>(first), static_cast<u32>(count)
        );
        const u64 drawn = __builtin_ppc_get_timebase();
        g.ticks_constants += loaded - before;
        g.ticks_commands += drawn - loaded;
        before = drawn;
    }
    mark_used(target);
}

void draw_arrays(GLenum mode, GLint first, GLsizei count) {
    draw_arrays_instanced(mode, first, count, 1);
}

// What writes an indexed draw's own words: `indices_at` is the first index in the RSX's memory.
auto index_draw(GLenum mode, u32 indices_at, GLsizei count, u32 width) {
    return [mode, indices_at, count, width](gcmContextData* context) {
        rsxDrawIndexArray(
            context,
            primitive(mode),
            indices_at,
            static_cast<u32>(count),
            width == 4 ? GCM_INDEX_TYPE_32B : GCM_INDEX_TYPE_16B,
            GCM_LOCATION_RSX
        );
    };
}

// Indexed: `indices` is where the first index is in the vertex array's element buffer. The RSX
// reads indices of 16 and of 32 bits, in the host's byte order as the renderer wrote them.
void draw_elements_instanced(
    GLenum mode, GLsizei count, GLenum type, const void* indices, GLsizei instances
) {
    if (count <= 0 || instances <= 0) {
        return;
    }
    const auto array = g.vertex_arrays.find(g.vertex_array);
    const auto elements =
        array != g.vertex_arrays.end() ? g.buffers.find(array->second.elements) : g.buffers.end();
    const auto first = static_cast<u32>(reinterpret_cast<std::uintptr_t>(indices));
    const u32 width = type == GL_UNSIGNED_INT ? 4 : type == GL_UNSIGNED_SHORT ? 2 : 0;
    if (elements == g.buffers.end() || elements->second.memory.address == nullptr || width == 0
        || first + width * static_cast<u32>(count) > elements->second.size) {
        leave_out(LeftOut::NoIndices);
        return;
    }
    Target target;
    const u64 began = __builtin_ppc_get_timebase();
    const Program* program = begin_draw(target);
    if (program == nullptr) {
        return;
    }
    elements->second.drawn = g.frame;
    u32 joints = 0;
    if (!joints_of_draw(*program, first, static_cast<u32>(count), width, joints)) {
        return;
    }
    const Instances each(
        program, joints, slots_of_draw(*program, first, static_cast<u32>(count), width)
    );
    const u32 indices_at = elements->second.memory.offset + first;
    // A record's draw: its indices, and the light slots its vertices name.
    if (g_kept_draw != nullptr) {
        KeptDraw& kept = *g_kept_draw;
        kept.slots = each.slots;
        kept.joints = joints;
        kept.mode = mode;
        kept.indices_at = indices_at;
        kept.count = count;
        kept.width = width;
        kept.placed = true;
        g_kept_draw = nullptr;
    }
    const u64 before = __builtin_ppc_get_timebase();
    g.ticks_state += before - began;
    ++g.draws_asked;
    draw_instances(each, instances, count, before, index_draw(mode, indices_at, count, width));
    mark_used(target);
}

// ---- Batches of one vertex array (glDrawArrayBatchesOPENRAC) ----
//
// The effect renderer's quads are, in a picture of a fight, hundreds of draws of one vertex array
// with one program, which differ in a texture, a blend and the uniforms of the texture function
// and the blend's weight. Made one at a time each was a draw from the start: its target and
// vertex array looked up, its vertices counted, every constant worked out. Here the first batch
// is such a draw, and each one after it tells the RSX its texture, blend and constants where
// they differ from the last (what the RSX was last told) and draws.
//
// A batch is compared with the one before it where the two lie, as whole numbers: a value made
// up again to be compared is read back out of memory just written, which the PPE waits for
// (a batch was 1 us of such comparisons). And a picture's batches go back and forth between a
// few sets of the uniforms, so the constants worked out from a set are kept for the call.
// `seen`: the batches are drawn into the smaller target ("The effects' quads at a smaller
// size"), their depth test the program's by that depth buffer.
void draw_batch_run(
    GLenum mode, const DrawBatchOPENRAC* batches, GLsizei count, const GLint* uniforms, Image* seen
) {
    const auto found = g.programs.find(g.program);
    if (count <= 0 || found == g.programs.end()) {
        return;
    }
    Program& program = found->second;
    const auto same = [](const GLfloat& a, const GLfloat& b) {
        return std::memcmp(&a, &b, sizeof a) == 0;
    };
    // A batch's texture, blend and uniforms become GL's: all of them without a batch before
    // it, and after `last` what differs from it, which is what GL has then. True when a
    // uniform changed.
    const auto take = [&](const DrawBatchOPENRAC& batch, const DrawBatchOPENRAC* last) {
        g.texture[0] = batch.texture;
        if (last == nullptr || batch.blend != last->blend) {
            enable(GL_BLEND, batch.blend != GL_FALSE);
        }
        if (last == nullptr || batch.blend_equation != last->blend_equation) {
            blend_equation(batch.blend_equation);
        }
        if (last == nullptr
            || !std::equal(
                std::begin(batch.blend_factor),
                std::end(batch.blend_factor),
                std::begin(last->blend_factor)
            )) {
            // In the smaller target alpha gathers what the batches hide of the picture
            // under them: nothing more for a batch that is added to it.
            const bool added = batch.blend_factor[0] == GL_ONE;
            blend_function(
                batch.blend_factor[0],
                batch.blend_factor[1],
                seen == nullptr ? batch.blend_factor[2]
                : added         ? GL_ZERO
                                : GL_ONE,
                seen == nullptr ? batch.blend_factor[3]
                : added         ? GL_ONE
                                : GL_ONE_MINUS_SRC_ALPHA
            );
        }
        if (last == nullptr || !same(batch.blend_alpha, last->blend_alpha)) {
            blend_colour(0.0f, 0.0f, 0.0f, batch.blend_alpha);
        }
        bool changed = false;
        for (int i = 0; i < DrawBatchOPENRAC::kValues; ++i) {
            const GLint at = uniforms[i];
            if ((last != nullptr && same(batch.value[i], last->value[i])) || at < 0
                || static_cast<std::size_t>(at) >= program.uniforms.size()) {
                continue;
            }
            const GLfloat value[4] = {batch.value[i], 0.0f, 0.0f, 0.0f};
            auto& slot = program.uniforms[static_cast<std::size_t>(at)];
            if (std::memcmp(&slot, value, sizeof value) != 0) {
                std::memcpy(&slot, value, sizeof value);
                ++program.changed;
                changed = true;
            }
        }
        return changed;
    };

    // The constants of a set of the batches' uniforms, and the fragment program they ask for:
    // the direct program's rows, the only ones those uniforms are in. The program's other
    // uniforms stay as they are for the call.
    struct Worked {
        GLfloat value[DrawBatchOPENRAC::kValues];
        float rows[kEffectDirectRows][4];
        const Fragment* fragment;
    };

    constexpr u32 kSets = 8;
    Worked worked[kSets];
    u32 sets = 0;
    // Of the batch whose uniforms GL has.
    const auto worked_out = [&](const DrawBatchOPENRAC& batch) -> const Worked& {
        for (u32 set = 0; set < std::min(sets, kSets); ++set) {
            if (std::memcmp(worked[set].value, batch.value, sizeof batch.value) == 0) {
                return worked[set];
            }
        }
        Worked& made = worked[sets++ % kSets];
        std::memcpy(made.value, batch.value, sizeof batch.value);
        float direct[7][4];
        direct_constants(program, direct);
        std::memcpy(made.rows, direct[1], sizeof made.rows);
        made.fragment = &effect_fragment(made.rows);
        return made;
    };
    Target target;
    const u64 began = __builtin_ppc_get_timebase();
    const DrawBatchOPENRAC* last = &batches[0];
    take(batches[0], nullptr);
    const Program* const drawn = begin_draw(target);
    if (drawn == nullptr) {
        return;
    }
    const ProgramKind kind = drawn_kind(*drawn);
    if (kind != ProgramKind::Effect) {
        leave_out(LeftOut::NoProgram);
        return;
    }
    if (seen != nullptr) {
        // Between four of the depth buffer's texels, where a pixel of half the size has its
        // middle, the RSX weighs the four comparisons: an edge is as soft as the pixel.
        Sampler sampled;
        sampled.min_filter = sampled.mag_filter = GL_LINEAR;
        sampled.wrap_s = sampled.wrap_t = GL_CLAMP_TO_EDGE;
        load_texture(1, *seen, &sampled, GCM_TEXTURE_ZFUNC_LEQUAL);
    }
    const u32 held = vertices_held(kind);
    for (GLsizei i = 0; i < count; ++i) {
        const DrawBatchOPENRAC& batch = batches[i];
        if (batch.count <= 0) {
            continue;
        }
        if (static_cast<u32>(batch.first) + static_cast<u32>(batch.count) > held) {
            leave_out(LeftOut::PastEnd);
            continue;
        }
        if (i != 0) {
            hand_over_written();
            const bool changed = take(batch, last);
            last = &batch;
            apply_state(target);
            if (changed) {
                const Worked& set = worked_out(batch);
                load_program(
                    ProgramKind::Effect,
                    g_effect,
                    *set.fragment,
                    &set.rows[0][0],
                    kEffectDirectRows,
                    kEffectDirectFirst
                );
                tell_uniforms(found->first, program);
            }
        }
        Image* const texture = image(batch.texture);
        const Sampler sampled{batch.min_filter, batch.mag_filter, batch.wrap_s, batch.wrap_t};
        load_texture(0, texture != nullptr ? *texture : g_white, &sampled);
        rsxDrawVertexArray(
            g.context, primitive(mode), static_cast<u32>(batch.first), static_cast<u32>(batch.count)
        );
        ++g.draws_asked;
        ++g.draws;
    }
    g.ticks_state += __builtin_ppc_get_timebase() - began;
    mark_used(target);
}

// ---- The effects' quads at a smaller size ----
//
// The quads of an explosion close to the camera cover the picture five to twenty times over,
// and the RSX fills a blended pixel no faster than its memory gives and takes it (README.md,
// "The effects' quads at a smaller size"). A run of batches that covers the target several
// times is drawn into a target of half its width and height, and that is laid over the
// target once: a quarter of the pixels, and the other batches and pictures as they were.
//
// The smaller target has no depth buffer: a pixel's depth test is modulate.fp's part seen,
// the target's depth buffer as a texture on unit 1 compared with the pixel's depth. It
// starts as nothing, and its alpha gathers what its batches hide of the picture under them
// (a blend's alpha factors, draw_batch_run), so laying it over is one ONE,
// ONE_MINUS_SRC_ALPHA blend of the whole.
//
// The target's alpha is the one thing laying it over does not leave as the batches would
// (each writes its own alpha there; the smaller target's alpha is what they hide). A blend
// that reads it keeps the batches before it as they are: in a call, none before its last
// batch of such a blend is drawn smaller; and a draw of such a blend after a run worth
// drawing smaller holds the next frame's runs at the target's size (State::alpha_read).

// A run is drawn smaller from this many times the target's pixels.
constexpr float kSmallerFrom = 3.0f;

// What a call's batches have in common, for the smaller target.
struct SmallerCall {
    bool may = false;  // the program's other uniforms and GL's state allow it
    int tcc = -1;      // where these uniforms are among a batch's values
    int tfx = -1;
    int source_scale = -1;
    Target target;
    Image* depth = nullptr;
};

SmallerCall smaller_call(const Program& program, const GLint* uniforms) {
    SmallerCall call;
    for (int i = 0; i < DrawBatchOPENRAC::kValues; ++i) {
        if (uniforms[i] == static_cast<GLint>(DirectUniform::Tcc)) {
            call.tcc = i;
        } else if (uniforms[i] == static_cast<GLint>(DirectUniform::Tfx)) {
            call.tfx = i;
        } else if (uniforms[i] == static_cast<GLint>(DirectUniform::SourceScale)) {
            call.source_scale = i;
        }
    }
    const auto framebuffer = g.framebuffers.find(g.draw_framebuffer);
    if (call.tcc < 0 || call.tfx < 0 || call.source_scale < 0 || g.draw_framebuffer == 0
        || framebuffer == g.framebuffers.end() || !target_of(g.draw_framebuffer, call.target)) {
        return call;
    }
    call.depth = image(framebuffer->second.depth);
    float direct[7][4];
    direct_constants(program, direct);
    const bool plain =
        (direct_parts(direct + 1) & (direct_part::kFog | direct_part::kAlphaTest)) == 0
        && program.uniforms[static_cast<std::size_t>(DirectUniform::Textured)][0] != 0.0f;
    const bool whole = g.viewport[0] == 0 && g.viewport[1] == 0
                       && g.viewport[2] == static_cast<GLint>(call.target.width)
                       && g.viewport[3] == static_cast<GLint>(call.target.height);
    call.may = plain && whole && call.target.colour != nullptr && call.depth != nullptr
               && call.depth->depth && call.target.width >= 2 && call.target.height >= 2
               && g.depth_test && g.depth_function == GL_GEQUAL && !g.depth_write && !g.scissor_test
               && g.colour_write[0] && g.colour_write[1] && g.colour_write[2] && g.colour_write[3];
    return call;
}

// Whether a batch may be drawn smaller: MODULATE with the texture's alpha (modulate.fp's
// draws), blended source-over or added by its alpha.
bool may_be_smaller(const SmallerCall& call, const DrawBatchOPENRAC& batch) {
    if (batch.blend == GL_FALSE || batch.blend_equation != GL_FUNC_ADD
        || batch.blend_factor[2] != GL_ONE || batch.blend_factor[3] != GL_ZERO
        || batch.value[call.tcc] == 0.0f || batch.value[call.tfx] != 0.0f) {
        return false;
    }
    const bool over = batch.blend_factor[0] == GL_SRC_ALPHA
                      && batch.blend_factor[1] == GL_ONE_MINUS_SRC_ALPHA
                      && batch.value[call.source_scale] == 0.0f;
    const bool added = batch.blend_factor[0] == GL_ONE && batch.blend_factor[1] == GL_ONE
                       && batch.value[call.source_scale] == 1.0f;
    return over || added;
}

void draw_copy(Image& source, const GLint from[4], const GLint to[4], bool linear, bool over);

void draw_array_batches(
    GLenum mode, const DrawBatchOPENRAC* batches, GLsizei count, const GLint* uniforms
) {
    const auto found = g.programs.find(g.program);
    if (count <= 0 || found == g.programs.end()) {
        return;
    }
    const SmallerCall call = smaller_call(found->second, uniforms);
    const float enough = kSmallerFrom * static_cast<float>(call.target.width)
                         * static_cast<float>(call.target.height);
    // Past the call's last batch that blends by the target's alpha.
    GLsizei readers_end = 0;
    for (GLsizei i = count; call.may && i > 0 && readers_end == 0; --i) {
        const DrawBatchOPENRAC& batch = batches[i - 1];
        if (batch.blend != GL_FALSE
            && (reads_alpha(batch.blend_factor[0]) || reads_alpha(batch.blend_factor[1]))) {
            readers_end = i;
        }
    }
    bool worthwhile = false;
    GLsizei from = 0;
    while (call.may && from < count) {
        // The next run of batches that covers enough.
        GLsizei first = std::max(from, readers_end);
        GLsizei end = first;
        float pixels = 0.0f;
        bool worth = false;
        while (first < count && !worth) {
            if (!may_be_smaller(call, batches[first])) {
                ++first;
                continue;
            }
            pixels = 0.0f;
            for (end = first; end < count && may_be_smaller(call, batches[end]); ++end) {
                pixels += batches[end].pixels;
            }
            worth = pixels >= enough;
            if (!worth) {
                first = end;
            }
        }
        if (!worth) {
            break;
        }
        worthwhile = true;
        draw_batch_run(mode, batches + from, first - from, uniforms, nullptr);
        from = end;
        const u32 wide = call.target.width / 2;
        const u32 high = call.target.height / 2;
        GLuint colour = 0;
        const GLuint smaller = g.alpha_read_before ? 0 : own_framebuffer(wide, high, colour);
        Image* const drawn = smaller != 0 ? image(colour) : nullptr;
        if (drawn == nullptr) {
            draw_batch_run(mode, batches + first, end - first, uniforms, nullptr);
            continue;
        }
        // Into the smaller target, cleared to nothing.
        const GLuint scene = g.draw_framebuffer;
        const GLint viewport[4] = {g.viewport[0], g.viewport[1], g.viewport[2], g.viewport[3]};
        const u32 clear_to = g.clear_colour;
        g.draw_framebuffer = smaller;
        g.target_stale = true;
        g.viewport[0] = g.viewport[1] = 0;
        g.viewport[2] = static_cast<GLint>(wide);
        g.viewport[3] = static_cast<GLint>(high);
        g.state_stale = true;
        g.clear_colour = 0;
        clear(GL_COLOR_BUFFER_BIT);
        g.clear_colour = clear_to;
        g_effect_seen = true;
        ++g_constant_loads;
        draw_batch_run(mode, batches + first, end - first, uniforms, call.depth);
        g_effect_seen = false;
        ++g_constant_loads;
        // And that over the target.
        g.draw_framebuffer = scene;
        g.target_stale = true;
        std::copy(std::begin(viewport), std::end(viewport), g.viewport);
        g.state_stale = true;
        const GLint all[4] = {0, 0, static_cast<GLint>(wide), static_cast<GLint>(high)};
        const GLint over[4] =
            {0, 0, static_cast<GLint>(call.target.width), static_cast<GLint>(call.target.height)};
        draw_copy(*drawn, all, over, true, true);
    }
    draw_batch_run(mode, batches + from, count - from, uniforms, nullptr);
    g.alpha_watch = g.alpha_watch || worthwhile;
}

// Whether `kept` holds: what its words came from is as it was. The buffers its vertex array
// reads are marked drawn, as a draw's are.
bool kept_holds(const Kept& kept, const Program& program) {
    if (kept.epoch != g_kept_epoch || g.vertex_array != kept.vertex_array || !kept_kind(program)
        || drawn_kind(program) != kept.kind) {
        return false;
    }
    // The numbers as bytes: a comparison of floats is slow on this processor, and a record of
    // other bytes that are the same numbers (a zero of the other sign) is only made again.
    for (std::size_t i = 0; i < std::size(kKeptPassSlots); ++i) {
        if (std::memcmp(&program.uniforms[kKeptPassSlots[i]], &kept.pass[i], sizeof kept.pass[i])
            != 0) {
            return false;
        }
    }
    const auto array = g.vertex_arrays.find(kept.vertex_array);
    if (array == g.vertex_arrays.end() || array->second.changed != kept.array_changed) {
        return false;
    }
    for (const Kept::Read& read : kept.buffers) {
        const auto buffer = g.buffers.find(read.name);
        if (buffer == g.buffers.end() || buffer->second.memory.offset != read.offset
            || buffer->second.size != read.size || buffer->second.written != read.written) {
            return false;
        }
        buffer->second.drawn = g.frame;
    }
    return true;
}

// Whether the textures of `kept`'s draws are there as they were when it was recorded.
bool kept_textures_hold(const Kept& kept) {
    for (const KeptDraw& draw : kept.draws) {
        if ((image(draw.texture) != nullptr) != draw.textured) {
            return false;
        }
    }
    return true;
}

// The draws of `record` again, for `instances` instances of the bound vertex array, of which
// `seen` (a joined test's bytes, the first instance's) says which are drawn. False when the
// record does not hold: the renderer makes the draws itself, into the record.
GLboolean replay_draws(GLuint record, const unsigned char* seen, GLsizei instances) {
    if (record >= g_kept.size() || g_kept[record] == nullptr || g_recording != nullptr) {
        return GL_FALSE;
    }
    Kept& kept = *g_kept[record];
    const auto program = g.programs.find(g.program);
    if (!kept.complete || instances <= 0 || program == g.programs.end()
        || g.program != kept.program) {
        return GL_FALSE;
    }
    const u64 began = __builtin_ppc_get_timebase();
    Target target;
    if (!kept_holds(kept, program->second) || !kept_textures_hold(kept) || !apply_target(target)) {
        kept.complete = false;
        return GL_FALSE;
    }
    if (kept.draws.empty()) {
        return GL_TRUE;
    }
    hand_over_written();
    tell_vertices();
    tell_texels();
    unbind_attributes(kept.bound);
    put_words(kept.binds.data(), static_cast<u32>(kept.binds.size()));
    g.attributes_bound |= kept.bound;
    apply_state(target);
    use_vertex(kept.kind, kept.kind == ProgramKind::Moby ? g_moby : g_mesh);
    Instances each(&program->second, 0, nullptr);
    const Culling culling = g_culling;
    g_culling.seen = seen;
    u64 before = began;
    for (const KeptDraw& draw : kept.draws) {
        put_words(kept.words.data() + draw.words_at, draw.words);
        g_fragment_set = draw.fragment;
        Image* const texture = image(draw.texture);
        load_texture(0, texture != nullptr ? *texture : g_white, &draw.sampled);
        each.slots = draw.slots;
        each.joints = draw.joints;
        each.follow_streams();
        const u64 stated = __builtin_ppc_get_timebase();
        g.ticks_state += stated - before;
        ++g.draws_asked;
        ++g.draws_replayed;
        draw_instances(
            each,
            instances,
            draw.count,
            stated,
            index_draw(draw.mode, draw.indices_at, draw.count, draw.width)
        );
        before = __builtin_ppc_get_timebase();
    }
    g_culling = culling;
    mark_used(target);
    return GL_TRUE;
}

void draw_elements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
    draw_elements_instanced(mode, count, type, indices, 1);
}

// The groups of a table, as the renderer names them.
void pass_table(
    GLuint table,
    GLsizei groups,
    const GLuint* arrays,
    const GLsizei* counts,
    const GLuint* first_seen,
    const GLuint* places
) {
    if (table >= kPassTables) {
        return;
    }
    join_instances();
    PassTable& t = g_pass_tables[table];
    t.groups.clear();
    t.instances = 0;
    t.places = 0;
    ++t.named;
    for (GLsizei i = 0; i < groups; ++i) {
        const u32 count = counts[i] > 0 ? static_cast<u32>(counts[i]) : 0;
        t.groups.push_back({arrays[i], count, first_seen[i], places[i]});
        t.instances = std::max(t.instances, first_seen[i] + count);
        t.places = std::max(t.places, places[i] + 1);
    }
}

// Whether the group's record in a pass is there and of this epoch.
bool pass_record_there(GLuint record) {
    return record < g_kept.size() && g_kept[record] != nullptr && g_kept[record]->complete
           && (g_kept[record]->draws.empty() || g_kept[record]->epoch == g_kept_epoch);
}

GLsizei pass_missing(GLuint table, GLuint, GLuint first_record, GLuint* groups, GLsizei most) {
    if (table >= kPassTables || groups == nullptr) {
        return 0;
    }
    const PassTable& t = g_pass_tables[table];
    GLsizei missing = 0;
    for (std::size_t gi = 0; gi < t.groups.size() && missing < most; ++gi) {
        if (!pass_record_there(first_record + t.groups[gi].place)) {
            groups[missing++] = static_cast<GLuint>(gi);
        }
    }
    return missing;
}

// The ring's words, taken once. False without them.
bool ring_there() {
    if (g_ring.base != 0) {
        return true;
    }
    u32* first = nullptr;
    u32 bytes = 0, io_base = 0;
    side_words(first, bytes, io_base);
    if (first == nullptr || bytes < 0x10000 || (address(first) & 15) != 0) {
        return false;
    }
    // The ring ends short of the memory the RSX may read: it reads its commands ahead, and a
    // console froze whole with a pass's words in the last 9 KB before the end.
    constexpr u32 kShortOfEnd = 0x10000;
    g_ring.base = address(first);
    g_ring.end = g_ring.base + (bytes & ~15u) - kShortOfEnd;
    g_ring.cursor = g_ring.base;
    g_ring.room = g_ring.end - g_ring.base;
    g_ring_room_given = g_ring.room;
    return true;
}

// A table's pass whole, as one job of the SPU's. False when it cannot be: the renderer draws the
// pass group by group, into the records this is waiting for.
GLboolean replay_pass(GLuint table, GLuint pass, GLuint first_record, const unsigned char* seen) {
    static const bool off = !env::flag(env::Var::RsxPasses);
    if (off || table >= kPassTables || pass >= kPassesATable || seen == nullptr || !spu::running()
        || g_joining || g_recording != nullptr || (address(seen) & 127) != 0) {
        return GL_FALSE;
    }
    const auto program = g.programs.find(g.program);
    if (program == g.programs.end() || !pass_kind(program->second)) {
        return GL_FALSE;
    }
    PassTable& t = g_pass_tables[table];
    PassTable::OfPass& p = t.passes[pass];
    const bool current = p.epoch == g_kept_epoch && p.records == g_records_changed
                         && p.sources == g_pass_sources && p.named == t.named
                         && p.first_record == first_record && p.program == g.program;
    if (current ? !p.built : !build_pass(t, p, first_record)) {
        return GL_FALSE;
    }
    for (std::size_t i = 0; i < std::size(kKeptPassSlots); ++i) {
        if (std::memcmp(&program->second.uniforms[kKeptPassSlots[i]], &p.pass[i], sizeof p.pass[i])
            != 0) {
            no_pass("the pass's uniforms are not its records'");
            return GL_FALSE;
        }
    }
    // The instances' colours are answered from streams of this light texture and these vertices
    // (Instances::follow_streams): until the layer's own draws have made them so, the pass is
    // theirs.
    if (p.coloured) {
        const auto light = g.images.find(g.texture[mesh::kLightUnit]);
        const auto buffer = g.buffers.find(p.slots_buffer);
        if (light == g.images.end() || &light->second != p.colours || buffer == g.buffers.end()
            || g_light_streams.texture != p.colours || g_light_streams.buffer != p.slots_buffer
            || g_light_streams.buffer_written != buffer->second.written) {
            no_pass("the light streams are of another texture or other vertices");
            return GL_FALSE;
        }
    }
    InstanceWords& fixed = instance_words();
    const u32 base = g_mesh.vertex->const_start;
    if (!ring_there() || !fixed.usable || (fixed.block_base != base && !fixed.blocks(base))) {
        return GL_FALSE;
    }
    Target target;
    if (!apply_target(target)) {
        return GL_FALSE;
    }
    if (!refresh_textures(p)) {
        p.built = false;
        no_pass("a texture came or went since the pass was made");
        return GL_FALSE;
    }
    if (g_queued_count == std::size(g_queued) || g_pass_jobs == kMostPassJobs) {
        join_instances();
    }
    hand_over_written();
    tell_vertices();
    tell_texels();
    apply_state(target);
    use_vertex(ProgramKind::Mesh, g_mesh);
    // The call's line: four words of nothing at a multiple of 16 bytes, which the SPU writes.
    const auto place = [] {
        return static_cast<u32*>(g.context->current);
    };
    const auto off_a_line = [&] {
        return (address(place()) & 15) / 4;
    };
    const auto room = [&] {
        return static_cast<u32>(static_cast<u32*>(g.context->end) - place());
    };
    if (off_a_line() != 0) {
        rsxSetNopCommand(g.context, 4 - off_a_line());
    }
    if (off_a_line() != 0 || room() < 4) {
        rsxSetNopCommand(g.context, 4);
        if (off_a_line() != 0) {
            rsxSetNopCommand(g.context, 4 - off_a_line());
        }
        if (off_a_line() != 0 || room() < 4) {
            return GL_FALSE;
        }
    }
    // The piece may have been another's turn to join.
    if (g_queued_count == std::size(g_queued) || g_pass_jobs == kMostPassJobs) {
        join_instances();
    }
    u32* const line = place();
    line[0] = line[1] = line[2] = line[3] = 0;
    g.context->current = line + 4;
    u32* first_side = nullptr;
    u32 side_bytes = 0, io_base = 0;
    side_words(first_side, side_bytes, io_base);
    SpuPass& of = g_spu_passes[g_pass_jobs];
    std::memset(&of, 0, sizeof of);
    of.groups = static_cast<u32>(t.groups.size());
    of.table = address(p.table.data);
    of.call_line = address(line);
    of.ring = address(&g_ring);
    of.misses = address(g_pass_misses[g_pass_jobs]);
    of.most_misses = kPassMisses;
    of.io_base = io_base;
    of.instances = t.instances;
    ++g_pass_jobs;
    MeshWeights weights;
    weights.set(program->second);
    SpuJob& job = spu::next();
    std::memset(&job, 0, sizeof job);
    std::memcpy(job.weights, weights.of, sizeof job.weights);
    std::copy(fixed.bind, fixed.bind + 4, job.bind);
    job.first_block[2] = fixed.first_block[0];
    job.first_block[3] = fixed.first_block[1];
    job.second_block[2] = fixed.second_block[0];
    job.second_block[3] = fixed.second_block[1];
    job.bind_offset = fixed.bind_offset;
    job.streams = address(spu::streams());
    job.as_of = g_streams_as_of;
    job.opaque = kOpaque;
    job.seen = address(seen);
    job.pass = address(&of);
    Queued& queued = g_queued[g_queued_count++];
    queued = Queued{};
    queued.out = line;
    queued.job = spu::queued();
    queued.pass = &of;
    queued.of_pass = &p;
    p.handed = true;
    p.job = queued.job;
    spu::queue();
    // What the RSX has after the pass's words is the last group's: nothing is taken as set.
    g.attributes_bound = (1u << kAttributes) - 1;
    g_fragment_set = nullptr;
    forget_told();
    ++g.passes_by_spu;
    mark_used(target);
    return GL_TRUE;
}

// ---- Copies ----

// A rectangle of a texture drawn over a rectangle of the draw framebuffer, both in GL's
// coordinates, with nothing of GL's state but the scissor. GL's state is told to the RSX again
// at the next draw.
// `over`: the texture is laid over what is there, its colour already weighed by its alpha,
// and the framebuffer's alpha is left.
void draw_copy(Image& source, const GLint from[4], const GLint to[4], bool linear, bool over) {
    Target target;
    if (!apply_target(target) || (!target.screen && target.colour == nullptr)) {
        return;
    }
    // The copy's own vertices, given back with the frame.
    Memory memory = allocate(kCopyVertices * sizeof(CopyVertex));
    if (memory.address == nullptr) {
        return;
    }
    CopyVertex vertices[kCopyVertices];
    const auto wide = static_cast<float>(target.width);
    const auto high = static_cast<float>(target.height);
    const float x[2] =
        {static_cast<float>(to[0]) / wide * 2.0f - 1.0f,
         static_cast<float>(to[2]) / wide * 2.0f - 1.0f};
    const float y[2] =
        {static_cast<float>(to[1]) / high * 2.0f - 1.0f,
         static_cast<float>(to[3]) / high * 2.0f - 1.0f};
    const float s[2] = {
        static_cast<float>(from[0]) / static_cast<float>(source.width),
        static_cast<float>(from[2]) / static_cast<float>(source.width),
    };
    const float t[2] = {
        static_cast<float>(from[1]) / static_cast<float>(source.height),
        static_cast<float>(from[3]) / static_cast<float>(source.height),
    };
    constexpr int corners[kCopyVertices][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}};
    for (u32 i = 0; i < kCopyVertices; ++i) {
        const int* corner = corners[i];
        vertices[i] = CopyVertex{
            x[corner[0]],
            y[corner[1]],
            0.0f,
            s[corner[0]],
            t[corner[1]],
            1.0f,
            {255, 255, 255, 255},
            1.0f,
        };
    }
    write_memory(memory.address, vertices, sizeof vertices);
    const u32 offset = memory.offset;
    retire(memory);

    const GLint whole[4] =
        {0, 0, static_cast<GLint>(target.width), static_cast<GLint>(target.height)};
    const GLint kept[4] = {g.viewport[0], g.viewport[1], g.viewport[2], g.viewport[3]};
    std::copy(std::begin(whole), std::end(whole), g.viewport);
    apply_viewport(target);
    std::copy(std::begin(kept), std::end(kept), g.viewport);
    apply_scissor(target);
    rsxSetDepthTestEnable(g.context, GCM_FALSE);
    rsxSetDepthWriteEnable(g.context, GCM_FALSE);
    rsxSetColorMask(
        g.context,
        GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B | (over ? 0 : GCM_COLOR_MASK_A)
    );
    rsxSetBlendEnable(g.context, over ? GCM_TRUE : GCM_FALSE);
    if (over) {
        rsxSetBlendEquation(g.context, GCM_FUNC_ADD, GCM_FUNC_ADD);
        rsxSetBlendFunc(
            g.context, GCM_ONE, GCM_ONE_MINUS_SRC_ALPHA, GCM_ONE, GCM_ONE_MINUS_SRC_ALPHA
        );
    }
    rsxSetCullFaceEnable(g.context, GCM_FALSE);
    g.state_stale = true;

    bind_attribute(
        0, offset + offsetof(CopyVertex, x), sizeof(CopyVertex), 3, GCM_VERTEX_DATA_TYPE_F32
    );
    bind_attribute(
        1, offset + offsetof(CopyVertex, s), sizeof(CopyVertex), 3, GCM_VERTEX_DATA_TYPE_F32
    );
    bind_attribute(
        2, offset + offsetof(CopyVertex, rgba), sizeof(CopyVertex), 4, GCM_VERTEX_DATA_TYPE_U8
    );
    bind_attribute(
        3, offset + offsetof(CopyVertex, fog), sizeof(CopyVertex), 1, GCM_VERTEX_DATA_TYPE_F32
    );
    unbind_attributes(0xFu);
    float constants[7][4];
    copy_constants(constants);
    load_program(ProgramKind::Direct, g_direct, g_copy_fragment, &constants[0][0], 7);
    Sampler sampler;
    sampler.min_filter = sampler.mag_filter = linear ? GL_LINEAR : GL_NEAREST;
    sampler.wrap_s = sampler.wrap_t = GL_CLAMP_TO_EDGE;
    load_texture(0, source, &sampler);
    ++g.copies;
    g.vertices_written = true;
    tell_vertices();
    tell_texels();
    rsxDrawVertexArray(g.context, GCM_TYPE_TRIANGLES, 0, kCopyVertices);
    mark_used(target);
}

// The colour of the read framebuffer over the draw framebuffer. Depth is not copied yet, and
// nothing is read from the screen.
void blit_framebuffer(
    GLint from_x0,
    GLint from_y0,
    GLint from_x1,
    GLint from_y1,
    GLint to_x0,
    GLint to_y0,
    GLint to_x1,
    GLint to_y1,
    GLbitfield mask,
    GLenum how
) {
    Target source;
    if ((mask & GL_COLOR_BUFFER_BIT) == 0 || !target_of(g.read_framebuffer, source)
        || source.colour == nullptr || g.read_framebuffer == g.draw_framebuffer) {
        return;
    }
    const GLint from[4] = {from_x0, from_y0, from_x1, from_y1};
    const GLint to[4] = {to_x0, to_y0, to_x1, to_y1};
    draw_copy(
        g.images[g.framebuffers[g.read_framebuffer].colour], from, to, how == GL_LINEAR, false
    );
}

// A rectangle of the read framebuffer's colour into the bound texture, as it is.
void copy_tex_sub_image(
    GLenum target, GLint level, GLint to_x, GLint to_y, GLint x, GLint y, GLsizei wide, GLsizei high
) {
    Target source;
    Image* into =
        target == GL_TEXTURE_2D && g.unit < kTextureUnits ? image(g.texture[g.unit]) : nullptr;
    if (into == nullptr || level != 0 || !target_of(g.read_framebuffer, source)
        || source.colour == nullptr || x < 0 || y < 0 || to_x < 0 || to_y < 0 || wide <= 0
        || high <= 0 || static_cast<u32>(x + wide) > source.width
        || static_cast<u32>(y + high) > source.height || static_cast<u32>(to_x + wide) > into->width
        || static_cast<u32>(to_y + high) > into->height) {
        return;
    }
    rsxSetTransferImage(
        g.context,
        GCM_TRANSFER_LOCAL_TO_LOCAL,
        into->memory.offset,
        into->pitch,
        static_cast<u32>(to_x),
        static_cast<u32>(to_y),
        source.colour->memory.offset,
        source.colour->pitch,
        static_cast<u32>(x),
        static_cast<u32>(y),
        static_cast<u32>(wide),
        static_cast<u32>(high),
        4
    );
    into->used = g.sync;
    g.texels_written = true;
}

// ---- Reading back ----

// The read framebuffer's pixels as GL_RGBA bytes or floats, the bottom row first (the port's
// screenshots, OPENRAC_SHOT). The colour is the program's own memory, read once the RSX has drawn
// everything sent; under RPCS3 that needs "Write Color Buffers", and the RSX taken off the surface
// first (park_target).
void read_pixels(
    GLint x, GLint y, GLsizei wide, GLsizei high, GLenum format, GLenum type, void* pixels
) {
    Target source;
    if (format != GL_RGBA || (type != GL_UNSIGNED_BYTE && type != GL_FLOAT)
        || !target_of(g.read_framebuffer, source) || (!source.screen && source.colour == nullptr)) {
        return;
    }
    park_target();
    wait_idle();
    const auto* picture = static_cast<const volatile u32*>(
        source.screen ? g.colour[g.drawn].address : source.colour->memory.address
    );
    const u32 pitch = source.screen ? g.colour_pitch : source.colour->pitch;
    const auto source_wide = static_cast<GLint>(source.width);
    const auto source_high = static_cast<GLint>(source.height);
    auto* bytes = static_cast<unsigned char*>(pixels);
    auto* floats = static_cast<GLfloat*>(pixels);
    for (GLsizei row = 0; row < high; ++row) {
        const GLint line = source.screen ? source_high - 1 - (y + row) : y + row;
        for (GLsizei column = 0; column < wide; ++column) {
            const GLint across = x + column;
            u32 pixel = 0;  // A8R8G8B8, read as the console's own word
            if (line >= 0 && line < source_high && across >= 0 && across < source_wide) {
                pixel = picture[static_cast<u32>(line) * (pitch / 4) + static_cast<u32>(across)];
            }
            const unsigned char rgba[4] = {
                static_cast<unsigned char>(pixel >> 16),
                static_cast<unsigned char>(pixel >> 8),
                static_cast<unsigned char>(pixel),
                source.screen ? static_cast<unsigned char>(0xFF)
                              : static_cast<unsigned char>(pixel >> 24),
            };
            const std::size_t at = (static_cast<std::size_t>(row) * static_cast<std::size_t>(wide)
                                    + static_cast<std::size_t>(column))
                                   * 4;
            for (std::size_t channel = 0; channel < 4; ++channel) {
                if (type == GL_FLOAT) {
                    floats[at + channel] = static_cast<GLfloat>(rgba[channel]) / 255.0f;
                } else {
                    bytes[at + channel] = rgba[channel];
                }
            }
        }
    }
}

// What the first draws of the bound vertex array read of its vertices, read now and in the
// caller's memory, and its indices read there from now on (gl.h). Bytes that are not a buffer's
// own size are not taken for its.
void read_vertex_array(
    const void* vertices, GLsizeiptr vertex_bytes, const void* indices, GLsizeiptr index_bytes
) {
    const auto array = g.vertex_arrays.find(g.vertex_array);
    if (array == g.vertex_arrays.end()) {
        return;
    }
    const auto filled_with = [](GLuint name, const void* bytes, GLsizeiptr size) -> Buffer* {
        const auto buffer = g.buffers.find(name);
        return bytes != nullptr && buffer != g.buffers.end()
                       && buffer->second.memory.address != nullptr && size >= 0
                       && buffer->second.size == static_cast<u32>(size)
                   ? &buffer->second
                   : nullptr;
    };
    const auto* const source = static_cast<const unsigned char*>(vertices);
    const Attribute& slot = array->second.attributes[mesh::kLightSlot];
    if (Buffer* const buffer = filled_with(slot.buffer, vertices, vertex_bytes);
        buffer != nullptr && slot.enabled && slot.type == GL_FLOAT) {
        slots_named(*buffer, slot, source);
    }
    const Attribute& joints = array->second.attributes[mesh::kJoints];
    const Attribute& weights = array->second.attributes[mesh::kWeights];
    if (Buffer* const buffer = filled_with(joints.buffer, vertices, vertex_bytes);
        buffer != nullptr && weights.buffer == joints.buffer && joints.enabled && weights.enabled
        && joints.type == GL_UNSIGNED_BYTE && joints.size == 4 && weights.type == GL_FLOAT
        && weights.size == 4) {
        joints_weighed(*buffer, *buffer, joints, weights, source, source);
    }
    if (Buffer* const elements = filled_with(array->second.elements, indices, index_bytes);
        elements != nullptr) {
        join_instances();  // a queued draw may read the copy
        std::vector<unsigned char>().swap(elements->kept);
        elements->lent = static_cast<const unsigned char*>(indices);
    }
}

void finish() {
    wait_idle();
}

}  // namespace

bool target_of(GLuint framebuffer, Target& target) {
    target = Target{};
    if (framebuffer == 0) {
        target.screen = true;
        target.width = g.width;
        target.height = g.height;
        return true;
    }
    const auto found = g.framebuffers.find(framebuffer);
    if (found == g.framebuffers.end()) {
        return false;
    }
    target.colour = image(found->second.colour);
    target.depth = image(found->second.depth);
    const Image* sized = target.colour != nullptr ? target.colour : target.depth;
    if (sized == nullptr) {
        return false;
    }
    target.width = sized->width;
    target.height = sized->height;
    return true;
}

bool prepare_programs(std::string& error) {
    g_white.width = g_white.height = 1;
    g_white.pitch = 4;
    g_white.memory = allocate(4);
    load(g_direct, programs::direct_vpo);
    load(g_sky, programs::sky_vpo);
    load(g_mesh, programs::mesh_vpo);
    load(g_moby, programs::moby_vpo);
    load(g_effect, programs::effect_vpo);
    bool loaded = g_white.memory.address != nullptr && load(g_sky_fragment, programs::sky_fpo)
                  && load(g_copy_fragment, programs::copy_fpo);
    for (u32 set = 0; set < mesh_part::kSets; ++set) {
        loaded = loaded && load(g_mesh_fragments[set], kMeshFragments[set]);
    }
    for (u32 set = 0; set < direct_part::kSets; ++set) {
        loaded = loaded && load(g_direct_fragments[set], kDirectFragments[set]);
    }
    loaded = loaded && load(g_modulate_fragments[0], programs::modulate_00_fpo)
             && load(g_modulate_fragments[1], programs::modulate_01_fpo)
             && load(g_modulate_fragments[2], programs::modulate_02_fpo)
             && load(g_modulate_fragments[3], programs::modulate_03_fpo);
    if (!loaded) {
        error = "no RSX memory for the layer's programs";
        return false;
    }
    fill_memory(g_white.memory.address, 0xFF, 4);
    return true;
}

const Entry kDrawFunctions[] = {
    OPENRAC_RSXGL_ENTRY(glEnable, gl_enable),
    OPENRAC_RSXGL_ENTRY(glDisable, gl_disable),
    OPENRAC_RSXGL_ENTRY(glViewport, gl_viewport),
    OPENRAC_RSXGL_ENTRY(glScissor, gl_scissor),
    OPENRAC_RSXGL_ENTRY(glDepthFunc, depth_function),
    OPENRAC_RSXGL_ENTRY(glDepthMask, depth_mask),
    OPENRAC_RSXGL_ENTRY(glColorMask, colour_write),
    OPENRAC_RSXGL_ENTRY(glBlendFuncSeparate, blend_function),
    OPENRAC_RSXGL_ENTRY(glBlendEquation, blend_equation),
    OPENRAC_RSXGL_ENTRY(glBlendColor, blend_colour),
    OPENRAC_RSXGL_ENTRY(glCullFace, cull_face),
    OPENRAC_RSXGL_ENTRY(glFrontFace, front_face),
    OPENRAC_RSXGL_ENTRY(glClearColor, clear_colour),
    OPENRAC_RSXGL_ENTRY(glClearDepth, clear_depth),
    OPENRAC_RSXGL_ENTRY(glClear, clear),
    OPENRAC_RSXGL_ENTRY(glDrawArrays, draw_arrays),
    OPENRAC_RSXGL_ENTRY(glDrawArraysInstanced, draw_arrays_instanced),
    OPENRAC_RSXGL_ENTRY(glDrawElements, draw_elements),
    OPENRAC_RSXGL_ENTRY(glDrawElementsInstanced, draw_elements_instanced),
    OPENRAC_RSXGL_ENTRY(glTestInstancesOPENRAC, test_instances),
    OPENRAC_RSXGL_ENTRY(glJoinInstanceTestsOPENRAC, join_tests),
    OPENRAC_RSXGL_ENTRY(glCullInstancesOPENRAC, cull_instances),
    OPENRAC_RSXGL_ENTRY(glRecordDrawsOPENRAC, record_draws),
    OPENRAC_RSXGL_ENTRY(glReplayDrawsOPENRAC, replay_draws),
    OPENRAC_RSXGL_ENTRY(glDrawArrayBatchesOPENRAC, draw_array_batches),
    OPENRAC_RSXGL_ENTRY(glDropDrawRecordsOPENRAC, drop_draw_records),
    OPENRAC_RSXGL_ENTRY(glPassTableOPENRAC, pass_table),
    OPENRAC_RSXGL_ENTRY(glReplayPassOPENRAC, replay_pass),
    OPENRAC_RSXGL_ENTRY(glPassMissingOPENRAC, pass_missing),
    OPENRAC_RSXGL_ENTRY(glBlitFramebuffer, blit_framebuffer),
    OPENRAC_RSXGL_ENTRY(glCopyTexSubImage2D, copy_tex_sub_image),
    OPENRAC_RSXGL_ENTRY(glReadPixels, read_pixels),
    OPENRAC_RSXGL_ENTRY(glReadVertexArrayOPENRAC, read_vertex_array),
    OPENRAC_RSXGL_ENTRY(glFinish, finish),
};
const std::size_t kDrawFunctionCount = std::size(kDrawFunctions);

}  // namespace openrac::rsxgl
