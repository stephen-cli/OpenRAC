// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// rsxgl.h: the display, GL's questions about the context, and the table of GL functions
// (README.md says which are carried out; rsxgl_objects.cpp and rsxgl_draw.cpp carry them out).

#include "renderer/rsx/rsxgl.h"

#include <cstddef>
#include <cstring>
#include <format>
#include <malloc.h>
#include <string_view>
#include <unistd.h>

#include "common/env.h"
#include "common/log.h"
#include "renderer/rsx/rsxgl_internal.h"
#include "renderer/rsx/rsxgl_spu.h"

#include <sys/systime.h>
#include <sysutil/video.h>

namespace openrac::rsxgl {

using namespace openrac::gl;

State g;

namespace {

// A frame's commands end with its count written to this label.
constexpr u32 kFrameLabel = 254;

// A wait's sleep. Five seconds of them are said once: a queue the RSX has stopped reading is
// otherwise a program that hangs in silence.
void wait_a_little(const char* what, u32& waited) {
    constexpr u32 kSleep = 100;  // microseconds
    usleep(kSleep);
    if (++waited == 5'000'000 / kSleep) {
        log::error("rsxgl: {} for five seconds", what);
        report_queue();
    }
}

// Room for the commands of more than a frame: the RSX stops at a flip until the vertical blank,
// and the program writes the next frame's meanwhile. In a buffer the frame does not fit, the
// program waits with it (measured on Kerwan: 512 KB cost four pictures a second).
constexpr u32 kCommandBufferSize = 0x300000;
// Main memory the RSX may read (rsxInit's, megabytes whole): the command buffer, then the words
// the buffer calls into (side_words), which the SPU writes a layer's passes in. Buffers and
// textures are in the RSX's own memory. It comes out of the 213 MB a program has.
constexpr u32 kHostSize = 5 * 1024 * 1024;

// Where the RSX reads a word of the command buffer.
u32 offset_of(const u32* word) {
    u32 offset = 0;
    gcmAddressToOffset(const_cast<u32*>(word), &offset);
    return offset;
}

// ---- The command buffer's pieces ----
//
// librsx writes commands up to the context's end and calls the context's callback from inside
// the command that no longer fits. The system's own callback hands the RSX what is written and
// goes on in the next 32 KB of the buffer: forty times a frame, and each time the layer had to
// wait for the SPU first (join_instances). The layer's callback gives a piece as long as the
// buffer has room: to the buffer's end, or to where the RSX still reads. What is written is
// handed over along the way, where no SPU job is before it (hand_over_written).
struct Pieces {
    u32* host = nullptr;   // offset 0
    u32* first = nullptr;  // the first word commands are written to
    u32* last = nullptr;   // and the last of the buffer
    opd32 callback{};
};
Pieces g_pieces;

// Words the RSX is left between where it reads and a piece's end.
constexpr std::ptrdiff_t kClearOfRsx = 1024;
// A jump to an offset (the RSX's old form of it, as the system's callback writes).
constexpr u32 kJump = 0x20000000;

s32 next_piece(gcmContextData* context, u32 count) {
    join_instances();
    gcmControlRegister* const queue = gcmGetControlRegister();
    u32* const current = context->current;
    const auto wanted = static_cast<std::ptrdiff_t>(count) + 16;
    hand_over_to(current);
    u32* begin = current;
    const bool around = g_pieces.last - current < wanted;
    if (around) {
        *current = kJump | offset_of(g_pieces.first);
        begin = g_pieces.first;
    }
    u32* end = nullptr;
    u32 waited = 0;
    for (;;) {
        // The RSX reads ahead of the piece where it has not yet come around the buffer's end;
        // at the piece's own begin it is done with all there is, unless the piece went around.
        // The RSX in words the buffer called (outside it) is in the buffer no further back
        // than where it was last seen there.
        static u32* seen = nullptr;
        u32* read = g_pieces.host + static_cast<u32>(queue->get) / 4;
        const bool called = read < g_pieces.first || read > g_pieces.last;
        if (!called) {
            seen = read;
        } else {
            read = seen != nullptr ? seen : g_pieces.first;
        }
        const bool ahead = around || called ? read >= begin : read > begin;
        end = ahead ? read - kClearOfRsx : g_pieces.last;
        if (end - begin >= wanted) {
            break;
        }
        wait_a_little("waiting for room in the command buffer", waited);
    }
    context->begin = begin;
    context->current = begin;
    context->end = end;
    g.handed = begin;
    return 0;
}

// Makes next_piece the context's callback: librsx calls it through a descriptor of two 32-bit
// words, the function's entry and its table of contents.
void own_pieces(void* host) {
    Pieces& p = g_pieces;
    p.host = static_cast<u32*>(host);
    p.first = static_cast<u32*>(g.context->begin);
    p.last = p.host + kCommandBufferSize / 4 - 1;
    g.handed = p.first;
    if (offset_of(p.host) != 0 || p.first < p.host || p.first >= p.last) {
        log::warn("rsxgl: the command buffer is not where it was asked for; the system's pieces");
        return;
    }
    const auto* const wide = reinterpret_cast<const u64*>(
        reinterpret_cast<std::uintptr_t>(&next_piece)
    );
    p.callback.func = static_cast<u32>(wide[0]);
    p.callback.rtoc = static_cast<u32>(wide[1]);
    g.context->callback =
        reinterpret_cast<gcmContextCallback>(reinterpret_cast<std::uintptr_t>(&p.callback));
    g.context->end = p.last;
}

// The words of commands around an offset the RSX reads at.
void report_words(const char* what, u32 offset) {
    void* address = nullptr;
    if (gcmIoOffsetToAddress(offset & ~3u, &address) != 0 || address == nullptr) {
        log::error("rsxgl:   {} {:#x}: not memory the RSX reads commands from", what, offset);
        return;
    }
    const u32* words = static_cast<const u32*>(address);
    for (int row = -80; row < 16; row += 8) {
        std::string line;
        for (int i = row; i < row + 8; ++i) {
            line += std::format("{}{:08x}", i == 0 ? " [" : " ", words[i]);
            line += i == 0 ? "]" : "";
        }
        log::error("rsxgl:   {} {:#x}:{}", what, offset + static_cast<u32>(row * 4), line);
    }
}

}  // namespace

void side_words(u32*& first, u32& bytes, u32& io_base) {
    first = nullptr;
    bytes = 0;
    io_base = 0;
    // Only where the command buffer is the layer's own pieces from offset 0.
    if (g_pieces.host != nullptr && g_pieces.callback.func != 0) {
        first = g_pieces.host + kCommandBufferSize / 4;
        bytes = kHostSize - kCommandBufferSize;
        io_base = static_cast<u32>(reinterpret_cast<std::uintptr_t>(g_pieces.host));
    }
}

void hand_over_to(u32* word) {
    __asm__ volatile("sync");
    gcmGetControlRegister()->put = offset_of(word);
    g.handed = word;
}

void report_queue() {
    if (!g.open) {
        return;
    }
    const gcmControlRegister* queue = gcmGetControlRegister();
    const u32 get = queue->get;
    log::error(
        "rsxgl: the RSX reads its commands at {:#x}, they are handed over to {:#x} and written to "
        "{:#x}; frame {}, the RSX has drawn {}",
        get,
        static_cast<u32>(queue->put),
        offset_of(g.context->current),
        g.frame,
        static_cast<u32>(*static_cast<vu32*>(gcmGetLabelAddress(kFrameLabel)))
    );
    report_words("at", get);
}

// The label is written at the end of the command buffer: when it reads back, the RSX has run
// everything before it, and memory GL gave up since the last wait is no longer read.
void wait_idle() {
    constexpr u32 kLabel = 255;
    join_instances();
    const u64 began = __builtin_ppc_get_timebase();
    rsxSetWriteBackendLabel(g.context, kLabel, g.label);
    hand_over_to(g.context->current);
    u32 waited = 0;
    while (*static_cast<vu32*>(gcmGetLabelAddress(kLabel)) != g.label) {
        wait_a_little("waiting for the RSX to catch up", waited);
    }
    ++g.label;
    ++g.sync;
    g.ticks_waits += __builtin_ppc_get_timebase() - began;
}

bool frame_done(u32 frame) {
    return frame <= *static_cast<vu32*>(gcmGetLabelAddress(kFrameLabel));
}

void flush() {
    if (g.open) {
        join_instances();
        hand_over_to(g.context->current);
    }
}

namespace {

constexpr u32 kHostAlignment = 1024 * 1024;

const GLubyte* get_string(GLenum name) {
    const char* text = "";
    switch (name) {
        case GL_VERSION:
            text = "4.1 OpenRAC on RSX";
            break;
        case GL_RENDERER:
            text = "RSX (PSL1GHT librsx)";
            break;
        case GL_VENDOR:
            text = "OpenRAC";
            break;
        case GL_SHADING_LANGUAGE_VERSION:
            text = "4.10";
            break;
        default:
            break;
    }
    return reinterpret_cast<const GLubyte*>(text);
}

void get_integer(GLenum name, GLint* data) {
    switch (name) {
        case GL_MAX_TEXTURE_SIZE:
            *data = 4096;
            break;  // the RSX's largest texture
        case GL_MAX_SAMPLES:
            *data = 1;
            break;
        case GL_VIEWPORT:
            std::memcpy(data, g.viewport, sizeof g.viewport);
            break;
        default:
            *data = 0;
            break;  // GL_NUM_EXTENSIONS among them: none
    }
}

void get_float(GLenum, GLfloat* data) {
    *data = 0.0f;
}

const Entry kContextFunctions[] = {
    OPENRAC_RSXGL_ENTRY(glGetString, get_string),
    OPENRAC_RSXGL_ENTRY(glGetIntegerv, get_integer),
    OPENRAC_RSXGL_ENTRY(glGetFloatv, get_float),
};

// What a GL function not carried out yet does: nothing, and answers zero (no error, no name, a
// null string).
template <typename Result, typename... Arguments>
Result OPENRAC_GLAPI nothing(Arguments...) {
    return Result();
}

// Every function gl::load asks for by name and stops without (renderer/gl/gl.h's two lists).
#define OPENRAC_RSXGL_NOTHING(ret, name, params) OPENRAC_RSXGL_ENTRY(name, nothing),
const Entry kEveryFunction[] = {OPENRAC_GL_FUNCTIONS(OPENRAC_RSXGL_NOTHING)
                                    OPENRAC_GL_DESKTOP_FUNCTIONS(OPENRAC_RSXGL_NOTHING)};
#undef OPENRAC_RSXGL_NOTHING

Proc find(const Entry* entries, std::size_t count, std::string_view wanted) {
    for (std::size_t i = 0; i < count; ++i) {
        if (entries[i].name == wanted) {
            return entries[i].function;
        }
    }
    return nullptr;
}

// The RSX's state that the renderer's GL has no say in, said once: the registers hold what the
// program before this one left in them.
void set_fixed_state() {
    rsxSetAlphaTestEnable(g.context, GCM_FALSE);
    rsxSetAlphaFunc(g.context, GCM_ALWAYS, 0);
    rsxSetStencilTestEnable(g.context, GCM_FALSE);
    rsxSetTwoSidedStencilTestEnable(g.context, GCM_FALSE);
    rsxSetLogicOpEnable(g.context, GCM_FALSE);
    rsxSetAntialiasingControl(g.context, GCM_FALSE, GCM_FALSE, GCM_FALSE, 0xFFFF);
    rsxSetTwoSideLightEnable(g.context, GCM_FALSE);
    rsxSetPolygonOffsetFillEnable(g.context, GCM_FALSE);
    rsxSetRestartIndexEnable(g.context, GCM_FALSE);
    rsxSetShadeModel(g.context, GCM_SHADE_MODEL_SMOOTH);
}

}  // namespace

bool open(std::string& error) {
    void* host = memalign(kHostAlignment, kHostSize);
    if (host == nullptr) {
        error = "no memory for the RSX's command buffer";
        return false;
    }
    rsxInit(&g.context, kCommandBufferSize, kHostSize, host);
    if (g.context == nullptr) {
        error = "the RSX could not be started";
        return false;
    }
    videoState state;
    videoResolution resolution;
    if (videoGetState(VIDEO_PRIMARY, 0, &state) != 0
        || videoGetResolution(state.displayMode.resolution, &resolution) != 0) {
        error = "the console's video mode could not be read";
        return false;
    }
    // A console set to 1080 lines shows the game at 720 where the display takes them, as most
    // of the PS3's own games do: the RSX fills a level's picture of 1440 by 1080 in some 17 ms
    // (Kerwan's city, each pixel drawn several times), which is no 60 pictures a second
    // whatever the processor does, and one of 960 by 720 in well under half of that.
    u8 mode = state.displayMode.resolution;
    videoResolution lower;
    if (resolution.height > 720
        && videoGetResolutionAvailability(VIDEO_PRIMARY, VIDEO_RESOLUTION_720, VIDEO_ASPECT_AUTO, 0)
               == 1
        && videoGetResolution(VIDEO_RESOLUTION_720, &lower) == 0) {
        mode = VIDEO_RESOLUTION_720;
        resolution = lower;
    }
    g.width = resolution.width;
    g.height = resolution.height;
    videoConfiguration video;
    std::memset(&video, 0, sizeof video);
    video.resolution = mode;
    video.format = VIDEO_BUFFER_FORMAT_XRGB;
    video.aspect = VIDEO_ASPECT_AUTO;
    // The screen's buffers are tiled regions too (rsxgl_internal.h, allocate_surface).
    const u32 tiled = surface_pitch(g.width);
    g.colour_pitch = g.depth_pitch = tiled != 0 ? tiled : g.width * 4;
    video.pitch = g.colour_pitch;
    if (videoConfigure(VIDEO_PRIMARY, &video, nullptr, 0) != 0) {
        error = "the console's video mode could not be set";
        return false;
    }
    *static_cast<vu32*>(gcmGetLabelAddress(kFrameLabel)) = 0;
    wait_idle();
    // A picture is shown whole, at a vertical blank, at any picture rate (present).
    gcmSetFlipMode(GCM_FLIP_VSYNC);

    for (u32 i = 0; i < kBuffers; ++i) {
        g.colour[i] = allocate_surface(g.colour_pitch, g.height);
        if (g.colour[i].address == nullptr) {
            error = "no RSX memory for the colour buffers";
            return false;
        }
        gcmSetDisplayBuffer(i, g.colour[i].offset, g.colour_pitch, g.width, g.height);
    }
    g.depth = allocate_surface(g.depth_pitch, g.height);
    if (g.depth.address == nullptr) {
        error = "no RSX memory for the depth buffer";
        return false;
    }
    if (!prepare_programs(error)) {
        return false;
    }
    g.drawn = 0;
    g.viewport[2] = g.scissor[2] = static_cast<GLint>(g.width);
    g.viewport[3] = g.scissor[3] = static_cast<GLint>(g.height);
    g.target_stale = true;
    set_fixed_state();
    gcmResetFlipStatus();
    g.open = true;
    own_pieces(host);
    if (env::flag(env::Var::RsxSpu)) {
        std::string why;
        if (!spu::start(why)) {
            log::warn("rsxgl: no SPU ({}); the layer writes every command itself", why);
        }
    }
    return true;
}

void close() {
    if (!g.open) {
        return;
    }
    wait_idle();
    spu::stop();
    g.open = false;
    g.flip_queued = false;
}

bool active() {
    return g.open;
}

int width() {
    return static_cast<int>(g.width);
}

int height() {
    return static_cast<int>(g.height);
}

std::string device_name() {
    return std::format("RSX, {}x{}", g.width, g.height);
}

Proc get_proc(const char* name) {
    const std::string_view wanted(name);
    for (const auto& [entries, count] : {
             std::pair{static_cast<const Entry*>(kObjectFunctions), kObjectFunctionCount},
             std::pair{static_cast<const Entry*>(kDrawFunctions), kDrawFunctionCount},
             std::pair{static_cast<const Entry*>(kContextFunctions), std::size(kContextFunctions)},
             std::pair{static_cast<const Entry*>(kEveryFunction), std::size(kEveryFunction)},
         }) {
        if (const Proc found = find(entries, count, wanted)) {
            return found;
        }
    }
    return nullptr;
}

void present() {
    if (!g.open) {
        return;
    }
    // The frame's commands are handed over and the RSX draws it; its flip is queued when the
    // flip before it has been shown (a vertical blank), so one flip waits at a time. The RSX
    // waits for none: of the three buffers the screen shows the last picture or the one before,
    // and the next frame is drawn into the third.
    join_instances();
    rsxSetWriteBackendLabel(g.context, kFrameLabel, g.frame);
    hand_over_to(g.context->current);
    u32 waited = 0;
    const u64 flip_began = __builtin_ppc_get_timebase();
    while (g.flip_queued && gcmGetFlipStatus() != 0) {
        wait_a_little("waiting for the flip", waited);
    }
    g.ticks_flip += __builtin_ppc_get_timebase() - flip_began;
    gcmResetFlipStatus();
    gcmSetFlip(g.context, static_cast<u8>(g.drawn));
    hand_over_to(g.context->current);
    g.flip_queued = true;
    passes_frame_ended();
    g.alpha_read_before = g.alpha_read;
    g.alpha_read = false;
    g.alpha_watch = false;
    g.drawn = (g.drawn + 1) % kBuffers;
    g.target_stale = true;
    // What the layer did, every two seconds of frames: a black picture with draws left out is a
    // program the layer has no RSX program for (README.md).
    constexpr u32 kFramesALine = 120;
    static const double ticks_a_ms = static_cast<double>(sysGetTimebaseFrequency()) / 1000.0;
    const auto ms_a_frame = [](u64 ticks) {
        return static_cast<double>(ticks) / ticks_a_ms / kFramesALine;
    };
    if (g.frame % kFramesALine == 0) {
        static u32 spu_before = 0;
        const u32 spu_now = spu::at_work();
        const u32 spu_took = spu_now - spu_before;
        spu_before = spu_now;
        log::verbose(
            "rsxgl: {} frames: {} draws ({} written in place, {} of them by the SPU and {} of "
            "those again) of {} asked for, {} of them from a record, {} left out, {} copies; ms a "
            "frame: {:.1f} a draw's "
            "state, {:.1f} the instances' constants, {:.1f} the draw commands, {:.1f} waiting for "
            "the RSX, {:.1f} for the flip; {:.1f} the SPU at its jobs, {:.1f} waited for; {} "
            "passes by the SPU of {} instances",
            kFramesALine,
            g.draws,
            g.draws_in_place,
            g.draws_by_spu,
            g.draws_again,
            g.draws_asked,
            g.draws_replayed,
            g.draws_left_out,
            g.copies,
            ms_a_frame(g.ticks_state),
            ms_a_frame(g.ticks_constants),
            ms_a_frame(g.ticks_commands),
            ms_a_frame(g.ticks_waits),
            ms_a_frame(g.ticks_flip),
            ms_a_frame(spu_took),
            ms_a_frame(g.ticks_spu),
            g.passes_by_spu,
            g.draws_in_passes
        );
        g.draws = g.draws_asked = g.draws_in_place = g.draws_left_out = g.copies = 0;
        g.draws_by_spu = g.draws_again = g.draws_replayed = 0;
        g.passes_by_spu = g.draws_in_passes = 0;
        g.ticks_state = g.ticks_constants = g.ticks_commands = g.ticks_waits = g.ticks_flip = 0;
        g.ticks_spu = 0;
    }
    ++g.frame;
    // What GL gave up during a frame the RSX has drawn, nothing queued reads.
    std::erase_if(g.retired, [](const State::Retired& given_up) {
        if (!frame_done(given_up.frame)) {
            return false;
        }
        u32 offset = 0;
        rsxAddressToOffset(given_up.memory, &offset);
        unbind_surface(offset);
        give_back(given_up.memory);
        return true;
    });
}

}  // namespace openrac::rsxgl
