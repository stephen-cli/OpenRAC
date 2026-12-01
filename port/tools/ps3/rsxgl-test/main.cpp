// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// A console program that checks the RSX layer (renderer/rsx) by its pictures: it calls the layer's
// GL as the renderer does, draws rectangles of known colours with the direct program, reads the
// pixels back and says which were not what GL would have drawn. README.md says how it is run.
// It ends with status 0 when every check passed.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <string>
#include <vector>

#include "renderer/gl/gl.h"
#include "renderer/rsx/rsxgl.h"

using namespace openrac;
using namespace openrac::gl;

namespace {

// The layer's GL function of that name, as gl::load would have it.
#define RSXGL(name) const auto name = reinterpret_cast<PFN_##name>(rsxgl::get_proc(#name))
RSXGL(glGenTextures);
RSXGL(glBindTexture);
RSXGL(glActiveTexture);
RSXGL(glTexImage2D);
RSXGL(glGenerateMipmap);
RSXGL(glDeleteTextures);
RSXGL(glTexSubImage2D);
RSXGL(glTexParameteri);
RSXGL(glCopyTexSubImage2D);
RSXGL(glGenBuffers);
RSXGL(glBindBuffer);
RSXGL(glBufferData);
RSXGL(glGenVertexArrays);
RSXGL(glBindVertexArray);
RSXGL(glEnableVertexAttribArray);
RSXGL(glVertexAttribPointer);
RSXGL(glVertexAttribIPointer);
RSXGL(glVertexAttribDivisor);
RSXGL(glCreateShader);
RSXGL(glShaderSource);
RSXGL(glCreateProgram);
RSXGL(glAttachShader);
RSXGL(glLinkProgram);
RSXGL(glUseProgram);
RSXGL(glGetUniformLocation);
RSXGL(glUniform1i);
RSXGL(glUniform1f);
RSXGL(glUniform2f);
RSXGL(glUniform3f);
RSXGL(glUniform4f);
RSXGL(glUniform4fv);
RSXGL(glUniformMatrix4fv);
RSXGL(glGenFramebuffers);
RSXGL(glDeleteFramebuffers);
RSXGL(glBindFramebuffer);
RSXGL(glFramebufferTexture2D);
RSXGL(glBlitFramebuffer);
RSXGL(glViewport);
RSXGL(glScissor);
RSXGL(glEnable);
RSXGL(glDisable);
RSXGL(glBlendFuncSeparate);
RSXGL(glBlendEquation);
RSXGL(glDepthMask);
RSXGL(glClearDepth);
RSXGL(glDepthFunc);
RSXGL(glClearColor);
RSXGL(glClear);
RSXGL(glDrawArrays);
RSXGL(glDrawElementsInstanced);
RSXGL(glReadPixels);
#undef RSXGL

// renderer/direct/direct.h's DirectVertex.
struct Vertex {
    float x, y, z;
    float s, t, q;
    std::uint8_t rgba[4];
    float fog;
};

struct Colour {
    std::uint8_t r, g, b, a;
};

constexpr Colour kRed{255, 0, 0, 0x80};
constexpr Colour kGreen{0, 255, 0, 0x20};
constexpr Colour kBlue{0, 0, 255, 0x80};
constexpr Colour kWhite{255, 255, 255, 0x80};
constexpr Colour kGrey{128, 128, 128, 0x80};  // the chip's 1.0: a texture modulated by it is itself

int g_failed = 0;
int g_checked = 0;
GLuint g_program = 0;
GLuint g_buffer = 0;

void uniform_i(const char* name, int value) {
    glUniform1i(glGetUniformLocation(g_program, name), value);
}

void uniform_f(const char* name, float value) {
    glUniform1f(glGetUniformLocation(g_program, name), value);
}

// A rectangle in device coordinates, the texture's whole square over it.
void rectangle(float x0, float y0, float x1, float y1, Colour colour) {
    const auto corner = [&](float x, float y, float s, float t) {
        return Vertex{x, y, 0.0f, s, t, 1.0f, {colour.r, colour.g, colour.b, colour.a}, 1.0f};
    };
    const Vertex vertices[6] = {
        corner(x0, y0, 0.0f, 0.0f),
        corner(x1, y0, 1.0f, 0.0f),
        corner(x1, y1, 1.0f, 1.0f),
        corner(x0, y0, 0.0f, 0.0f),
        corner(x1, y1, 1.0f, 1.0f),
        corner(x0, y1, 0.0f, 1.0f),
    };
    glBindBuffer(GL_ARRAY_BUFFER, g_buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, 6);
}

// Where a console keeps what the program said: it has no terminal to print to.
constexpr const char* kReportPath = "/dev_hdd0/tmp/openrac-rsxgl-test.txt";
std::FILE* g_report = nullptr;

// A line of the report: printed, and written to the report's file at once, so that a program
// that hangs has left what it said before.
[[gnu::format(printf, 1, 2)]] void say(const char* format, ...) {
    std::va_list arguments;
    va_start(arguments, format);
    std::vprintf(format, arguments);
    va_end(arguments);
    if (g_report != nullptr) {
        va_start(arguments, format);
        std::vfprintf(g_report, format, arguments);
        va_end(arguments);
        std::fflush(g_report);
    }
}

// The pixel of the read framebuffer at (x, y), GL's way up, against what GL would have there.
void expect(const char* what, GLuint framebuffer, int x, int y, Colour wanted) {
    std::uint8_t got[4] = {};
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
    const auto near = [](int a, int b) {
        return std::abs(a - b) <= 3;
    };
    const bool passed = near(got[0], wanted.r) && near(got[1], wanted.g) && near(got[2], wanted.b);
    ++g_checked;
    g_failed += passed ? 0 : 1;
    say("%s %s at %d,%d: %d %d %d, wanted %d %d %d\n",
        passed ? "ok  " : "FAIL",
        what,
        x,
        y,
        got[0],
        got[1],
        got[2],
        wanted.r,
        wanted.g,
        wanted.b);
}

// The four quarters of a picture `wide` by `high`: bottom left, bottom right, top left, top right.
void expect_quarters(
    const char* what,
    GLuint framebuffer,
    int wide,
    int high,
    Colour bl,
    Colour br,
    Colour tl,
    Colour tr
) {
    const std::string name(what);
    expect((name + ", bottom left").c_str(), framebuffer, wide / 4, high / 4, bl);
    expect((name + ", bottom right").c_str(), framebuffer, wide * 3 / 4, high / 4, br);
    expect((name + ", top left").c_str(), framebuffer, wide / 4, high * 3 / 4, tl);
    expect((name + ", top right").c_str(), framebuffer, wide * 3 / 4, high * 3 / 4, tr);
}

// The layer finds its program by a line in both stages (renderer/shaders/direct.vert).
GLuint shader(GLenum type, const char* source = "// rsx-program: direct\n") {
    const GLuint made = glCreateShader(type);
    glShaderSource(made, 1, &source, nullptr);
    return made;
}

void texture_parameters() {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(GL_NEAREST));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(GL_NEAREST));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, static_cast<GLint>(GL_CLAMP_TO_EDGE));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, static_cast<GLint>(GL_CLAMP_TO_EDGE));
}

// The direct program's uniforms for a draw: untextured, or the texture as it is (decal) with its
// alpha, or modulated by the vertex colour.
enum class Mode {
    Colour,
    Decal,
    Modulate
};

void set_mode(Mode mode) {
    uniform_i("textured", mode == Mode::Colour ? 0 : 1);
    uniform_i("tcc", 1);
    uniform_i("tfx", mode == Mode::Decal ? 1 : 0);
    uniform_f("tex_alpha_scale", 1.0f);
    uniform_i("fog_enable", 0);
    glUniform3f(glGetUniformLocation(g_program, "fog_colour"), 0.0f, 0.0f, 0.0f);
    uniform_i("alpha_test", 0);
    uniform_f("alpha_ref", 0.0f);
    uniform_i("alpha_keep_failing", 0);
    uniform_i("source_scale", 0);
    uniform_f("source_fix", 0.0f);
    glUniform2f(glGetUniformLocation(g_program, "pixel_offset"), 0.0f, 0.0f);
}

void clear(float r, float g, float b) {
    glClearColor(r, g, b, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

// A measurement, not a check: what the RSX takes to fill a pixel with each length of fragment
// program (README.md, "Fragment programs by their parts" and "Tiled surfaces"). Twenty layers of
// a framebuffer of 1440 by 1080, timed from the first draw to the RSX's end of the last (a pixel
// read back waits for the RSX): the direct program with none of direct.fp's parts, then with
// the fog, the alpha test (one that keeps every pixel) and the source's weight added in turn,
// each plain, then blended with a depth test that passes, then behind what the depth buffer
// holds (a test that fails); and copies, which have copy.fp.
double milliseconds_now() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch()
    )
        .count();
}

// A measurement, not a check: what the processor takes to read and write the game's memory in
// the console's order (little-endian, runtime/include/openrac/guest.h) against the host's own.
#define KERNEL __attribute__((noinline, optimize("no-tree-vectorize")))
constexpr int kGuestCount = 4096;  // 16 KB: in the first-level cache
constexpr int kGuestRounds = 1000;
std::uintptr_t g_fold[256];

inline std::uint32_t swapped_u32(const void* at) {
    std::uint32_t word = 0;
    __builtin_memcpy(&word, at, 4);
    return __builtin_bswap32(word);
}

inline float swapped_float(const void* at) {
    const std::uint32_t word = swapped_u32(at);
    float value = 0;
    __builtin_memcpy(&value, &word, 4);
    return value;
}

inline void put_swapped_float(void* at, float value) {
    std::uint32_t word = 0;
    __builtin_memcpy(&word, &value, 4);
    word = __builtin_bswap32(word);
    __builtin_memcpy(at, &word, 4);
}

KERNEL float float_sum_native(const float* p) {
    float sum = 0;
    for (int i = 0; i < kGuestCount; ++i) {
        sum += p[i];
    }
    return sum;
}

KERNEL float float_sum_swapped(const float* p) {
    float sum = 0;
    for (int i = 0; i < kGuestCount; ++i) {
        sum += swapped_float(p + i);
    }
    return sum;
}

KERNEL std::uint32_t int_sum_native(const std::uint32_t* p) {
    std::uint32_t sum = 0;
    for (int i = 0; i < kGuestCount; ++i) {
        sum += p[i];
    }
    return sum;
}

KERNEL std::uint32_t int_sum_swapped(const std::uint32_t* p) {
    std::uint32_t sum = 0;
    for (int i = 0; i < kGuestCount; ++i) {
        sum += swapped_u32(p + i);
    }
    return sum;
}

// As G() with the packed memory: the address's fold looked up for each read.
KERNEL std::uint32_t int_sum_folded(std::uint32_t address) {
    std::uint32_t sum = 0;
    for (int i = 0; i < kGuestCount; ++i) {
        const std::uint32_t a = address + static_cast<std::uint32_t>(i) * 4;
        sum += swapped_u32(reinterpret_cast<const void*>(g_fold[a >> 24] + a));
    }
    return sum;
}

KERNEL void float_fill_native(float* p, float step) {
    float value = 0;
    for (int i = 0; i < kGuestCount; ++i) {
        p[i] = value;
        value += step;
    }
}

KERNEL void float_fill_swapped(float* p, float step) {
    float value = 0;
    for (int i = 0; i < kGuestCount; ++i) {
        put_swapped_float(p + i, value);
        value += step;
    }
}

KERNEL void matrices_native(float* out, const float* a, const float* b) {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            float sum = 0;
            for (int k = 0; k < 4; ++k) {
                sum += a[r * 4 + k] * b[k * 4 + c];
            }
            out[r * 4 + c] = sum;
        }
    }
}

KERNEL void matrices_swapped(float* out, const float* a, const float* b) {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            float sum = 0;
            for (int k = 0; k < 4; ++k) {
                sum += swapped_float(a + r * 4 + k) * swapped_float(b + k * 4 + c);
            }
            put_swapped_float(out + r * 4 + c, sum);
        }
    }
}

void guest_order_benchmark() {
    static float floats[kGuestCount];
    static std::uint32_t words[kGuestCount];
    for (int i = 0; i < kGuestCount; ++i) {
        put_swapped_float(floats + i, 0.0f);
        words[i] = static_cast<std::uint32_t>(i);
    }
    for (auto& fold : g_fold) {
        fold = reinterpret_cast<std::uintptr_t>(words) - 0x01000000u;
    }
    volatile float sink_f = 0;
    volatile std::uint32_t sink_i = 0;
    const double each = 1.0e6 / (static_cast<double>(kGuestCount) * kGuestRounds);  // ms to ns
    const auto timed = [&](const char* what, auto&& kernel) {
        const double began = milliseconds_now();
        for (int round = 0; round < kGuestRounds; ++round) {
            kernel();
        }
        say("guest order: %s: %.2f ns each\n", what, (milliseconds_now() - began) * each);
    };
    timed("a float read, the host's order", [&] { sink_f = float_sum_native(floats); });
    timed("a float read, swapped", [&] { sink_f = float_sum_swapped(floats); });
    timed("an integer read, the host's order", [&] { sink_i = int_sum_native(words); });
    timed("an integer read, swapped", [&] { sink_i = int_sum_swapped(words); });
    timed("an integer read, swapped, its fold looked up", [&] {
        sink_i = int_sum_folded(0x01000000u);
    });
    timed("a float written, the host's order", [&] { float_fill_native(floats, 0.0f); });
    timed("a float written, swapped", [&] { float_fill_swapped(floats, 0.0f); });
    static float a[16], b[16], out[16];
    const double began_native = milliseconds_now();
    for (int i = 0; i < 1000000; ++i) {
        matrices_native(out, a, b);
    }
    const double native = milliseconds_now() - began_native;
    const double began_swapped = milliseconds_now();
    for (int i = 0; i < 1000000; ++i) {
        matrices_swapped(out, a, b);
    }
    const double swapped = milliseconds_now() - began_swapped;
    say("guest order: a 4 by 4 matrix product: %.0f ns the host's order, %.0f ns swapped\n",
        native,
        swapped);
}

void fill_benchmark() {
    constexpr int kWide = 1440;
    constexpr int kHigh = 1080;
    constexpr int kLayers = 20;
    constexpr double kMegapixels = kLayers * static_cast<double>(kWide) * kHigh / 1.0e6;
    GLuint images[3] = {};  // the picture, its depth, and what the copies are of
    glGenTextures(3, images);
    for (int i = 0; i < 3; ++i) {
        glBindTexture(GL_TEXTURE_2D, images[i]);
        glTexImage2D(
            GL_TEXTURE_2D,
            0,
            static_cast<GLint>(i == 1 ? GL_DEPTH24_STENCIL8 : GL_RGBA8),
            kWide,
            kHigh,
            0,
            i == 1 ? GL_DEPTH_STENCIL : GL_RGBA,
            i == 1 ? GL_UNSIGNED_INT_24_8 : GL_UNSIGNED_BYTE,
            nullptr
        );
        texture_parameters();
    }
    GLuint framebuffers[2] = {};
    glGenFramebuffers(2, framebuffers);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[1]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, images[2], 0);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[0]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, images[0], 0);
    glFramebufferTexture2D(
        GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, images[1], 0
    );

    GLuint texture = 0;
    glGenTextures(1, &texture);
    std::vector<Colour> texels(256 * 256);
    for (std::size_t i = 0; i < texels.size(); ++i) {
        texels[i] = Colour{static_cast<std::uint8_t>(i * 7 & 255), 64, 64, 0x40};
    }
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(
        GL_TEXTURE_2D,
        0,
        static_cast<GLint>(GL_RGBA8),
        256,
        256,
        0,
        GL_RGBA,
        GL_UNSIGNED_BYTE,
        texels.data()
    );
    texture_parameters();

    const auto corner = [](float x, float y, float s, float t) {
        return Vertex{x, y, 0.0f, s, t, 1.0f, {128, 128, 128, 0x40}, 1.0f};
    };
    const Vertex layer[6] = {
        corner(-1.0f, -1.0f, 0.0f, 0.0f),
        corner(1.0f, -1.0f, 1.0f, 0.0f),
        corner(1.0f, 1.0f, 1.0f, 1.0f),
        corner(-1.0f, -1.0f, 0.0f, 0.0f),
        corner(1.0f, 1.0f, 1.0f, 1.0f),
        corner(-1.0f, 1.0f, 0.0f, 1.0f),
    };
    glBindBuffer(GL_ARRAY_BUFFER, g_buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof layer, layer, GL_STATIC_DRAW);

    struct Case {
        const char* name;
        bool fog;
        bool alpha_test;
        bool weight;
        bool copy;
    };

    const Case cases[] = {
        {"the direct program, no part (19 instructions)", false, false, false, false},
        {"with the fog (23)", true, false, false, false},
        {"with the fog and the alpha test (32)", true, true, false, false},
        {"with every part (36)", true, true, true, false},
        {"a copy (3)", false, false, false, true},
    };
    std::uint8_t pixel[4] = {};
    for (int pass = 0; pass < 3; ++pass) {
        const bool blended = pass == 1;
        const bool hidden = pass == 2;  // behind what the depth buffer holds
        for (const Case& c : cases) {
            if (c.copy && (blended || hidden)) {
                continue;  // a copy neither blends nor tests depth
            }
            glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[0]);
            glViewport(0, 0, kWide, kHigh);
            glDepthMask(GL_TRUE);
            glClearDepth(hidden ? 1.0 : 0.0);
            clear(0.0f, 0.0f, 0.0f);
            glBindTexture(GL_TEXTURE_2D, texture);
            set_mode(Mode::Decal);
            uniform_i("fog_enable", c.fog ? 1 : 0);
            uniform_i("alpha_test", c.alpha_test ? 5 : 0);
            uniform_i("source_scale", c.weight ? 1 : 0);
            if (blended) {
                glEnable(GL_BLEND);
                glBlendEquation(GL_FUNC_ADD);
                glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
                glEnable(GL_DEPTH_TEST);
                glDepthFunc(GL_GEQUAL);
                glDepthMask(GL_FALSE);
            }
            if (hidden) {
                glEnable(GL_DEPTH_TEST);
                glDepthFunc(GL_GEQUAL);
                glDepthMask(GL_FALSE);
            }
            glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffers[0]);
            glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
            const double began = milliseconds_now();
            for (int i = 0; i < kLayers; ++i) {
                if (c.copy) {
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffers[1]);
                    glBlitFramebuffer(
                        0, 0, kWide, kHigh, 0, 0, kWide, kHigh, GL_COLOR_BUFFER_BIT, GL_NEAREST
                    );
                } else {
                    glDrawArrays(GL_TRIANGLES, 0, 6);
                }
            }
            glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffers[0]);
            glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
            const double ended = milliseconds_now();
            if (hidden && (pixel[0] | pixel[1] | pixel[2]) != 0) {
                say("fill: a layer behind what is drawn was drawn\n");
            }
            glDisable(GL_BLEND);
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_TRUE);
            say("fill %s%s: %.2f ms a million pixels\n",
                c.name,
                blended  ? ", blended with a depth test"
                : hidden ? ", behind what is drawn"
                         : "",
                (ended - began) / kMegapixels);
        }
    }
    set_mode(Mode::Colour);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteTextures(1, &texture);
    glDeleteTextures(3, images);
}

// Z-cull (rsxgl_internal.h, claim_cull): what a pixel behind a layer drawn costs, and that the
// cull hides nothing GL would draw. The layers are grey, halved by the program: the near one
// 100, the middle one 30, the far one 50.
void zcull_checks() {
    constexpr int kWide = 1440;
    constexpr int kHigh = 1080;
    constexpr int kLayers = 20;
    constexpr double kMegapixels = kLayers * static_cast<double>(kWide) * kHigh / 1.0e6;
    constexpr Colour kNear{100, 100, 100, 255};
    constexpr Colour kMiddle{30, 30, 30, 255};
    constexpr Colour kFar{50, 50, 50, 255};
    GLuint images[2] = {};
    glGenTextures(2, images);
    for (int i = 0; i < 2; ++i) {
        glBindTexture(GL_TEXTURE_2D, images[i]);
        glTexImage2D(
            GL_TEXTURE_2D,
            0,
            static_cast<GLint>(i == 1 ? GL_DEPTH24_STENCIL8 : GL_RGBA8),
            kWide,
            kHigh,
            0,
            i == 1 ? GL_DEPTH_STENCIL : GL_RGBA,
            i == 1 ? GL_UNSIGNED_INT_24_8 : GL_UNSIGNED_BYTE,
            nullptr
        );
        texture_parameters();
    }
    GLuint framebuffer = 0;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, images[0], 0);
    glFramebufferTexture2D(
        GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, images[1], 0
    );
    const auto corner = [](float x, float y, float z, std::uint8_t shade) {
        return Vertex{x, y, z, 0.0f, 0.0f, 1.0f, {shade, shade, shade, 0x40}, 1.0f};
    };
    constexpr int kNearLayer = 0;
    constexpr int kMiddleLayer = 6;
    constexpr int kFarLayer = 12;
    Vertex layers[18];
    for (int i = 0; i < 3; ++i) {
        const float z = i == 0 ? 0.5f : i == 1 ? 0.0f : -0.5f;
        const std::uint8_t shade = i == 0 ? 200 : i == 1 ? 60 : 100;
        const Vertex six[6] = {
            corner(-1.0f, -1.0f, z, shade),
            corner(1.0f, -1.0f, z, shade),
            corner(1.0f, 1.0f, z, shade),
            corner(-1.0f, -1.0f, z, shade),
            corner(1.0f, 1.0f, z, shade),
            corner(-1.0f, 1.0f, z, shade),
        };
        std::copy(std::begin(six), std::end(six), layers + i * 6);
    }
    glBindBuffer(GL_ARRAY_BUFFER, g_buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof layers, layers, GL_STATIC_DRAW);
    // The depth buffer cleared to `depth`, the layers to be compared by `function`.
    const auto begin = [&](double depth, GLenum function) {
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glViewport(0, 0, kWide, kHigh);
        glDepthMask(GL_TRUE);
        glClearDepth(depth);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        set_mode(Mode::Colour);
        uniform_i("fog_enable", 1);
        uniform_i("alpha_test", 5);
        uniform_i("source_scale", 1);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(function);
    };
    const auto layer = [](int first) {
        glDrawArrays(GL_TRIANGLES, first, 6);
    };

    // Behind a layer drawn. No read between the clear and the timed draws: a read parks the
    // target.
    begin(0.0, GL_GEQUAL);
    layer(kNearLayer);
    glDepthMask(GL_FALSE);
    std::uint8_t pixel[4] = {};
    const double began = milliseconds_now();
    for (int i = 0; i < kLayers; ++i) {
        layer(kFarLayer);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    say("fill with every part (36), behind a layer drawn: %.2f ms a million pixels\n",
        (milliseconds_now() - began) / kMegapixels);
    expect("z-cull: behind a layer drawn", framebuffer, kWide / 2, kHigh / 2, kNear);

    begin(0.0, GL_GEQUAL);
    layer(kFarLayer);
    layer(kNearLayer);
    expect("z-cull: before a layer drawn", framebuffer, kWide / 2, kHigh / 2, kNear);

    // A depth written without a comparison is one the cull memory has to follow.
    begin(0.0, GL_GEQUAL);
    layer(kNearLayer);
    glDepthFunc(GL_ALWAYS);
    layer(kFarLayer);
    glDepthFunc(GL_GEQUAL);
    layer(kMiddleLayer);
    expect(
        "z-cull: before a depth written over a nearer", framebuffer, kWide / 2, kHigh / 2, kMiddle
    );

    // The nearest depth the lesser value: the cull is not for that.
    begin(1.0, GL_LESS);
    layer(kNearLayer);
    layer(kFarLayer);
    expect("z-cull: the nearest the lesser depth", framebuffer, kWide / 2, kHigh / 2, kFar);

    // And the game's again after it, on the same depth buffer.
    begin(0.0, GL_GEQUAL);
    layer(kMiddleLayer);
    layer(kFarLayer);
    layer(kNearLayer);
    expect("z-cull: after the lesser depth's turn", framebuffer, kWide / 2, kHigh / 2, kNear);

    glDisable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glClearDepth(1.0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &framebuffer);
    glDeleteTextures(2, images);
}

// A mip chain (glGenerateMipmap), with the direct program: a texture of 512 texels a side over
// 64 pixels a side, an eighth, so each pixel is a texel of the fourth level. The texture's
// columns are three of a colour and one black, the colour red in the lower left quarter, green
// in the lower right and blue above: a level's texel from the third on is three quarters of
// its quarter's colour, where the first level alone gives a pixel the whole colour. A chain
// laid out in memory another way than the RSX reads it shows another quarter's colour or none.
void mip_checks(int wide, int high) {
    constexpr int kSide = 512;
    constexpr int kShown = 64;
    std::vector<Colour> texels(static_cast<std::size_t>(kSide) * kSide);
    for (int row = 0; row < kSide; ++row) {
        for (int column = 0; column < kSide; ++column) {
            const Colour colour = row >= kSide / 2 ? kBlue : column >= kSide / 2 ? kGreen : kRed;
            texels[static_cast<std::size_t>(row) * kSide + static_cast<std::size_t>(column)] =
                column % 4 == 3 ? Colour{0, 0, 0, 0x80}
                                : Colour{colour.r, colour.g, colour.b, 0x80};
        }
    }
    GLuint striped = 0;
    glGenTextures(1, &striped);
    glBindTexture(GL_TEXTURE_2D, striped);
    glTexImage2D(
        GL_TEXTURE_2D,
        0,
        static_cast<GLint>(GL_RGBA8),
        kSide,
        kSide,
        0,
        GL_RGBA,
        GL_UNSIGNED_BYTE,
        texels.data()
    );
    glGenerateMipmap(GL_TEXTURE_2D);
    texture_parameters();
    glTexParameteri(
        GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(GL_LINEAR_MIPMAP_LINEAR)
    );
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    clear(0.0f, 0.0f, 0.0f);
    set_mode(Mode::Decal);
    rectangle(
        -1.0f,
        -1.0f,
        -1.0f + 2.0f * kShown / static_cast<float>(wide),
        -1.0f + 2.0f * kShown / static_cast<float>(high),
        kWhite
    );
    expect("mip chain: lower left", 0, kShown / 4, kShown / 4, Colour{191, 0, 0, 255});
    expect("mip chain: lower right", 0, kShown * 3 / 4, kShown / 4, Colour{0, 191, 0, 255});
    expect("mip chain: above", 0, kShown * 3 / 4, kShown * 3 / 4, Colour{0, 0, 191, 255});
    glDeleteTextures(1, &striped);
}

// The sky program (viewer/shaders/sky.vert): a square of four vertices and six indices, moved by
// the shell's matrix and then halved by the view's, so it covers the upper right quarter of the
// screen and nothing else; the texel (the chip's 1.0, half of full) times a vertex colour above
// one, times the tint.
void sky_checks(int wide, int high) {
    struct SkyVertex {
        float position[3];
        float uv[2];
        float colour[4];
    };

    const SkyVertex vertices[4] = {
        {{-1.0f, -1.0f, 0.0f}, {0.5f, 0.5f}, {2.0f, 1.0f, 0.5f, 1.0f}},
        {{1.0f, -1.0f, 0.0f}, {0.5f, 0.5f}, {2.0f, 1.0f, 0.5f, 1.0f}},
        {{1.0f, 1.0f, 0.0f}, {0.5f, 0.5f}, {2.0f, 1.0f, 0.5f, 1.0f}},
        {{-1.0f, 1.0f, 0.0f}, {0.5f, 0.5f}, {2.0f, 1.0f, 0.5f, 1.0f}},
    };
    const std::uint32_t indices[6] = {0, 1, 2, 0, 2, 3};
    const GLuint program = glCreateProgram();
    glAttachShader(program, shader(GL_VERTEX_SHADER, "// rsx-program: sky\n"));
    glAttachShader(program, shader(GL_FRAGMENT_SHADER, "// rsx-program: sky\n"));
    glLinkProgram(program);
    glUseProgram(program);
    GLuint vertex_array = 0;
    GLuint buffers[2] = {};
    glGenVertexArrays(1, &vertex_array);
    glGenBuffers(2, buffers);
    glBindVertexArray(vertex_array);
    glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
    glBufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices, GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[1]);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof indices, indices, GL_STATIC_DRAW);
    constexpr auto stride = static_cast<GLsizei>(sizeof(SkyVertex));
    const auto at = [](std::size_t offset) {
        return reinterpret_cast<const void*>(offset);
    };
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, at(offsetof(SkyVertex, position)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride, at(offsetof(SkyVertex, uv)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, stride, at(offsetof(SkyVertex, colour)));

    GLuint grey = 0;
    glGenTextures(1, &grey);
    glBindTexture(GL_TEXTURE_2D, grey);
    glTexImage2D(
        GL_TEXTURE_2D, 0, static_cast<GLint>(GL_RGBA8), 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &kGrey
    );
    texture_parameters();

    // Columns, as GL has a matrix.
    const float halved[16] = {0.5f, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const float moved[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1, 1, 0, 1};
    glUniformMatrix4fv(glGetUniformLocation(program, "view_projection"), 1, GL_FALSE, halved);
    glUniformMatrix4fv(glGetUniformLocation(program, "shell"), 1, GL_FALSE, moved);
    glUniform3f(glGetUniformLocation(program, "sky_tint"), 1.0f, 0.5f, 1.0f);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_BLEND);
    clear(0.0f, 0.0f, 1.0f);
    glDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_INT, at(0), 1);
    // 2 x 128/255, 1 x 0.5 x 128/255, 0.5 x 128/255.
    expect("sky: indexed, two matrices", 0, wide * 5 / 8, high * 5 / 8, Colour{255, 64, 64, 255});
    expect("sky: within the quarter", 0, wide * 7 / 8, high * 7 / 8, Colour{255, 64, 64, 255});
    expect("sky: nothing left of it", 0, wide * 3 / 8, high * 5 / 8, kBlue);
    expect("sky: nothing below it", 0, wide * 5 / 8, high * 3 / 8, kBlue);
    glUseProgram(g_program);
}

// The mesh program (viewer/shaders/mesh.vert): one square, drawn as two instances, each with a
// matrix and a tint of its own from a buffer GL reads once an instance. The texel is the chip's
// 1.0 (half of full) with an alpha below a cutout's, and the material's colour doubles it.
void mesh_checks(int wide, int high) {
    struct MeshVertex {
        float position[3];
        float normal[3];
        float uv[2];
        float colour[4];
    };

    // scene/level_renderer.h's InstanceData, as far as the program reads it.
    struct Instance {
        float matrix[16];
        float tint[4];
    };

    const auto corner = [](float x, float y) {
        return MeshVertex{{x, y, 0.0f}, {0.0f, 0.0f, 2.0f}, {0.5f, 0.5f}, {1.0f, 1.0f, 1.0f, 1.0f}};
    };
    const MeshVertex vertices[4] =
        {corner(-1.0f, -1.0f), corner(1.0f, -1.0f), corner(1.0f, 1.0f), corner(-1.0f, 1.0f)};
    const std::uint32_t indices[6] = {0, 1, 2, 0, 2, 3};
    // Halved, to the lower left quarter in red and to the upper right in green.
    const Instance instances[2] = {
        {{0.5f, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 1, 0, -0.5f, -0.5f, 0, 1}, {1.0f, 0.0f, 0.0f, 1.0f}},
        {{0.5f, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 1, 0, 0.5f, 0.5f, 0, 1}, {0.0f, 1.0f, 0.0f, 1.0f}},
    };
    const GLuint program = glCreateProgram();
    glAttachShader(program, shader(GL_VERTEX_SHADER, "// rsx-program: mesh\n"));
    glAttachShader(program, shader(GL_FRAGMENT_SHADER, "// rsx-program: mesh\n"));
    glLinkProgram(program);
    glUseProgram(program);
    GLuint vertex_array = 0;
    GLuint buffers[3] = {};
    glGenVertexArrays(1, &vertex_array);
    glGenBuffers(3, buffers);
    glBindVertexArray(vertex_array);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[1]);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof indices, indices, GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
    glBufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices, GL_STATIC_DRAW);
    constexpr auto stride = static_cast<GLsizei>(sizeof(MeshVertex));
    const auto at = [](std::size_t offset) {
        return reinterpret_cast<const void*>(offset);
    };
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, at(offsetof(MeshVertex, position)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, at(offsetof(MeshVertex, normal)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride, at(offsetof(MeshVertex, uv)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, stride, at(offsetof(MeshVertex, colour)));
    glBindBuffer(GL_ARRAY_BUFFER, buffers[2]);
    glBufferData(GL_ARRAY_BUFFER, sizeof instances, instances, GL_STATIC_DRAW);
    constexpr auto instance_stride = static_cast<GLsizei>(sizeof(Instance));
    for (GLuint column = 0; column < 4; ++column) {
        glEnableVertexAttribArray(4 + column);
        glVertexAttribPointer(
            4 + column, 4, GL_FLOAT, GL_FALSE, instance_stride, at(column * 4 * sizeof(float))
        );
        glVertexAttribDivisor(4 + column, 1);
    }
    glEnableVertexAttribArray(8);
    glVertexAttribPointer(8, 4, GL_FLOAT, GL_FALSE, instance_stride, at(offsetof(Instance, tint)));
    glVertexAttribDivisor(8, 1);

    GLuint grey = 0;
    glGenTextures(1, &grey);
    glBindTexture(GL_TEXTURE_2D, grey);
    glTexImage2D(
        GL_TEXTURE_2D, 0, static_cast<GLint>(GL_RGBA8), 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &kGrey
    );
    texture_parameters();

    const auto uniform = [program](const char* name) {
        return glGetUniformLocation(program, name);
    };
    const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    glUniformMatrix4fv(uniform("view_projection"), 1, GL_FALSE, identity);
    glUniformMatrix4fv(uniform("view"), 1, GL_FALSE, identity);
    glUniform4f(uniform("material_colour"), 2.0f, 2.0f, 2.0f, 1.0f);
    glUniform4f(uniform("fog_colour"), 0.0f, 0.0f, 1.0f, 0.0f);
    glUniform4f(uniform("fog_params"), 0.0f, 128.0f, 0.0f, 255.0f);
    const auto draw = [&] {
        clear(0.0f, 0.0f, 0.0f);
        glDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_INT, at(0), 2);
    };
    const Colour black{0, 0, 0, 255};

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_BLEND);
    draw();
    expect_quarters(
        "mesh: two instances", 0, wide, high, kRed, black, black, Colour{0, 255, 0, 255}
    );
    // A frame of a level: more commands than the command buffer holds, before any flip.
    clear(0.0f, 0.0f, 0.0f);
    for (int i = 0; i < 10000; ++i) {
        glDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_INT, at(0), 2);
    }
    expect_quarters(
        "mesh: 20000 draws a frame", 0, wide, high, kRed, black, black, Colour{0, 255, 0, 255}
    );
    // The viewer's sun on a normal straight up, of any length: 0.55 + 0.45 x 0.80.
    glUniform1i(uniform("lighting"), 1);
    draw();
    expect("mesh: the viewer's sun", 0, wide / 4, high / 4, Colour{232, 0, 0, 255});
    glUniform1i(uniform("lighting"), 0);
    // The chip's fog, 128 of 255 of the colour kept.
    glUniform4f(uniform("fog_colour"), 0.0f, 0.0f, 1.0f, 1.0f);
    draw();
    expect("mesh: fog", 0, wide / 4, high / 4, Colour{128, 0, 127, 255});
    glUniform4f(uniform("fog_colour"), 0.0f, 0.0f, 1.0f, 0.0f);
    // A cutout's part-transparent texel: left out of the solid pass, drawn by the translucent
    // one; a material without a cutout has nothing in the translucent pass.
    glUniform1i(uniform("cutout"), 1);
    draw();
    expect("mesh: cutout, solid pass", 0, wide / 4, high / 4, black);
    glUniform1i(uniform("translucent_pass"), 1);
    draw();
    expect("mesh: cutout, translucent pass", 0, wide / 4, high / 4, kRed);
    glUniform1i(uniform("cutout"), 0);
    draw();
    expect("mesh: no cutout, translucent pass", 0, wide / 4, high / 4, black);
    glUniform1i(uniform("translucent_pass"), 0);
    glUseProgram(g_program);
}

// The mesh program with `skinning` set, the live mobys' (programs/moby.vp), in the mobys' passes
// (scene/moby_passes.h): a square over the picture's left half, as one instance with the
// renderer's whole vertex and instance.
void moby_checks(int wide, int high) {
    // scene/level.h's Vertex.
    struct MobyVertex {
        float position[3];
        float normal[3];
        float uv[2];
        float colour[4];
        std::uint8_t joints[4];
        float weights[4];
        float light_slot;
    };

    // scene/level_renderer.h's InstanceData.
    struct Instance {
        float matrix[16];
        float tint[4];
        float palette;
        float lights;
        float moby_light[4];
        float moby_ambient[4];
    };

    // Half of joint 2 and half of joint 3 of the instance's palette.
    const auto corner = [](float x, float y, float slot) {
        return MobyVertex{
            {x, y, 0.0f},
            {0.0f, 0.0f, 1.0f},
            {0.5f, 0.5f},
            {1.0f, 1.0f, 1.0f, 1.0f},
            {2, 3, 0, 0},
            {0.5f, 0.5f, 0.0f, 0.0f},
            slot
        };
    };
    const auto square = [&corner](float slot) {
        return std::array<MobyVertex, 4>{
            corner(-1.0f, -1.0f, slot),
            corner(0.0f, -1.0f, slot),
            corner(0.0f, 1.0f, slot),
            corner(-1.0f, 1.0f, slot)
        };
    };
    const std::array<MobyVertex, 4> vertices = square(-1.0f);
    const std::uint32_t indices[6] = {0, 1, 2, 0, 2, 3};
    Instance instance{
        {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1},
        {1.0f, 0.0f, 0.0f, 1.0f},
        1.0f,
        -1.0f,
        {0.0f, 0.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 0.0f, 0.0f}
    };
    const GLuint program = glCreateProgram();
    glAttachShader(program, shader(GL_VERTEX_SHADER, "// rsx-program: mesh\n"));
    glAttachShader(program, shader(GL_FRAGMENT_SHADER, "// rsx-program: mesh\n"));
    glLinkProgram(program);
    glUseProgram(program);
    GLuint vertex_array = 0;
    GLuint buffers[3] = {};
    glGenVertexArrays(1, &vertex_array);
    glGenBuffers(3, buffers);
    glBindVertexArray(vertex_array);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[1]);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof indices, indices, GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
    glBufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices.data(), GL_STATIC_DRAW);
    constexpr auto stride = static_cast<GLsizei>(sizeof(MobyVertex));
    const auto at = [](std::size_t offset) {
        return reinterpret_cast<const void*>(offset);
    };
    const auto floats = [&](GLuint index, GLint size, std::size_t offset) {
        glEnableVertexAttribArray(index);
        glVertexAttribPointer(index, size, GL_FLOAT, GL_FALSE, stride, at(offset));
    };
    floats(0, 3, offsetof(MobyVertex, position));
    floats(1, 3, offsetof(MobyVertex, normal));
    floats(2, 2, offsetof(MobyVertex, uv));
    floats(3, 4, offsetof(MobyVertex, colour));
    glEnableVertexAttribArray(10);
    glVertexAttribIPointer(10, 4, GL_UNSIGNED_BYTE, stride, at(offsetof(MobyVertex, joints)));
    floats(11, 4, offsetof(MobyVertex, weights));
    floats(12, 1, offsetof(MobyVertex, light_slot));
    glBindBuffer(GL_ARRAY_BUFFER, buffers[2]);
    glBufferData(GL_ARRAY_BUFFER, sizeof instance, &instance, GL_DYNAMIC_DRAW);
    constexpr auto instance_stride = static_cast<GLsizei>(sizeof(Instance));
    const auto each = [&](GLuint index, GLint size, std::size_t offset) {
        glEnableVertexAttribArray(index);
        glVertexAttribPointer(index, size, GL_FLOAT, GL_FALSE, instance_stride, at(offset));
        glVertexAttribDivisor(index, 1);
    };
    for (GLuint column = 0; column < 4; ++column) {
        each(4 + column, 4, column * 4 * sizeof(float));
    }
    each(8, 4, offsetof(Instance, tint));
    each(9, 1, offsetof(Instance, palette));
    each(13, 1, offsetof(Instance, lights));
    each(14, 4, offsetof(Instance, moby_light));
    each(15, 4, offsetof(Instance, moby_ambient));

    // The palette texture, on the renderer's unit: four texels (columns) a matrix. The
    // instance's palette starts at matrix 1: its joint 2 moves two to the right, its joint 3
    // nowhere, and half of each is one to the right.
    std::array<float, 16 * 8> palette{};
    const auto matrix = [&palette](std::size_t index, float x) {
        const float columns[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, 0, 0, 1};
        std::copy(std::begin(columns), std::end(columns), palette.begin() + index * 16);
    };
    matrix(3, 2.0f);
    matrix(4, 0.0f);
    GLuint joints = 0;
    glGenTextures(1, &joints);
    glActiveTexture(GL_TEXTURE0 + 1);
    glBindTexture(GL_TEXTURE_2D, joints);
    glTexImage2D(
        GL_TEXTURE_2D, 0, static_cast<GLint>(GL_RGBA32F), 32, 1, 0, GL_RGBA, GL_FLOAT, nullptr
    );
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 32, 1, GL_RGBA, GL_FLOAT, palette.data());
    glActiveTexture(GL_TEXTURE0);
    GLuint grey = 0;
    glGenTextures(1, &grey);
    glBindTexture(GL_TEXTURE_2D, grey);
    glTexImage2D(
        GL_TEXTURE_2D, 0, static_cast<GLint>(GL_RGBA8), 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &kGrey
    );
    texture_parameters();

    const auto uniform = [program](const char* name) {
        return glGetUniformLocation(program, name);
    };
    const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    glUniformMatrix4fv(uniform("view_projection"), 1, GL_FALSE, identity);
    glUniformMatrix4fv(uniform("view"), 1, GL_FALSE, identity);
    glUniform4f(uniform("material_colour"), 2.0f, 2.0f, 2.0f, 1.0f);
    glUniform4f(uniform("fog_colour"), 0.0f, 0.0f, 1.0f, 0.0f);
    glUniform4f(uniform("fog_params"), 0.0f, 128.0f, 0.0f, 255.0f);
    glUniform1i(uniform("skinning"), 1);
    // Light set 1: a red light the square faces, a green one behind it that leaks half through.
    const float sets[8][4] = {
        {0, 0, 0, 0},
        {0, 0, -1, 0},
        {0, 0, 0, 0},
        {0, 0, 1, 0},
        {0.25f, 0.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, -1.0f, 0.0f},
        {0.0f, 0.5f, 0.0f, 0.5f},
        {0.0f, 0.0f, 1.0f, 0.0f},
    };
    glUniform4fv(uniform("light_sets"), 8, &sets[0][0]);
    const auto draw = [&] {
        glBufferData(GL_ARRAY_BUFFER, sizeof instance, &instance, GL_DYNAMIC_DRAW);
        clear(0.0f, 0.0f, 0.0f);
        glDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_INT, at(0), 1);
    };
    const Colour black{0, 0, 0, 255};

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_BLEND);
    draw();
    expect_quarters("moby: two joints' skin", 0, wide, high, black, kRed, black, kRed);
    instance.palette = -1.0f;
    draw();
    expect_quarters("moby: no palette, as stored", 0, wide, high, kRed, black, kRed, black);
    // Ambient 0.5, the red light full on, the green one's half leaking through from behind.
    instance.tint[1] = instance.tint[2] = 1.0f;
    instance.moby_light[0] = 1.0f;
    instance.moby_light[3] = 1.0f;
    instance.moby_ambient[0] = instance.moby_ambient[1] = instance.moby_ambient[2] = 0.5f;
    draw();
    expect("moby: MobyProc's lights", 0, wide / 4, high / 4, Colour{192, 192, 128, 255});
    // Cross-faded half way from set 0, which has the directions and no colour: half the red,
    // and of the green half the colour through half the leak.
    instance.moby_light[0] = 0.0f;
    instance.moby_light[1] = 1.0f;
    instance.moby_light[2] = 0.5f;
    draw();
    expect("moby: two light sets cross-faded", 0, wide / 4, high / 4, Colour{160, 144, 128, 255});
    // A glow packet's vertices (slot -2) of a moby with a glow colour are the glow pass's: the
    // solid pass leaves them out. Without a glow colour they are drawn as any vertex.
    const std::array<MobyVertex, 4> glowing = square(-2.0f);
    glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
    glBufferData(GL_ARRAY_BUFFER, sizeof glowing, glowing.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, buffers[2]);
    draw();
    expect(
        "moby: glow vertices, no glow colour", 0, wide / 4, high / 4, Colour{160, 144, 128, 255}
    );
    instance.moby_ambient[3] = 1.0f + 0x0000FF;
    draw();
    expect("moby: glow vertices left out of the solid pass", 0, wide / 4, high / 4, black);

    // The glow pass draws them, in the glow colour (red, the chip's 0xFF) and unlit.
    const auto at_left = [&](const char* what, Colour wanted) {
        expect(what, 0, wide / 4, high / 4, wanted);
    };
    glUniform1i(uniform("glow_pass"), 1);
    draw();
    at_left("moby: glow pass", kRed);
    // In two draws split at the alpha 0x60: the texel's is 0x80 of 0xFF, below it.
    glUniform1i(uniform("glow_split"), 1);
    draw();
    at_left("moby: glow pass, the texels from the reference", black);
    glUniform1i(uniform("glow_split"), 2);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
    draw();
    at_left("moby: glow pass, the texels below it, blended", Colour{128, 0, 0, 255});
    // The other faces are not the glow pass's.
    glUniform1i(uniform("glow_split"), 0);
    glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
    glBufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, buffers[2]);
    draw();
    at_left("moby: glow pass, no glow vertices", black);
    glUniform1i(uniform("glow_pass"), 0);

    // A blended moby: all of it, lit, at the texel's alpha times its own.
    glUniform1i(uniform("effect_pass"), 1);
    glUniform1f(uniform("effect_reference"), 96.0f / 128.0f);
    draw();
    at_left("moby: effect pass, blended", Colour{80, 72, 64, 255});
    glUniform1i(uniform("glow_split"), 1);
    draw();
    at_left("moby: effect pass, the texels from the reference", black);
    glUniform1i(uniform("glow_split"), 0);
    // An added one: its colour times its alpha, which goes past 1 as the chip's does.
    glUniform1i(uniform("effect_additive"), 1);
    glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ZERO, GL_ONE);
    instance.tint[3] = 3.0f;
    draw();
    at_left("moby: effect pass, added", Colour{241, 217, 193, 255});
    instance.tint[3] = 1.0f;
    glUniform1i(uniform("effect_additive"), 0);
    glUniform1i(uniform("effect_pass"), 0);

    // The metal packets: a sphere map read by the normal as the camera sees it (to the right
    // of the picture's middle, then to the left), times the chip's 0x70, not lit and not the
    // material's colour; its alpha the shine the moby's distance gives.
    const Colour sphere[2] = {{255, 0, 0, 255}, {0, 255, 0, 255}};
    GLuint metal = 0;
    glGenTextures(1, &metal);
    glBindTexture(GL_TEXTURE_2D, metal);
    glTexImage2D(
        GL_TEXTURE_2D, 0, static_cast<GLint>(GL_RGBA8), 2, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, sphere
    );
    texture_parameters();
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
    glUniform1i(uniform("metal_pass"), 1);
    const float right[16] = {0.8f, 0, -0.6f, 0, 0, 1, 0, 0, 0.6f, 0, 0.8f, 0, 0, 0, 0, 1};
    glUniformMatrix4fv(uniform("view"), 1, GL_FALSE, right);
    draw();
    at_left("moby: metal pass, the sphere map's right", Colour{0, 223, 0, 255});
    const float left[16] = {0.8f, 0, 0.6f, 0, 0, 1, 0, 0, -0.6f, 0, 0.8f, 0, 0, 0, 0, 1};
    glUniformMatrix4fv(uniform("view"), 1, GL_FALSE, left);
    draw();
    at_left("moby: metal pass, the sphere map's left", Colour{223, 0, 0, 255});
    // A shine distance of 8 units: half the shine at the camera.
    instance.lights = -9.0f;
    draw();
    at_left("moby: metal pass, half the shine", Colour{112, 0, 0, 255});
    glUniform1i(uniform("metal_pass"), 0);
    glDisable(GL_BLEND);
    glUseProgram(g_program);
}

// A lit tie (mesh.vert's `lights`): a square over the picture's left half whose vertices take the
// instance's colour for light slot 2, and one over the right half whose vertices have no slot.
void tie_checks(int wide, int high) {
    // scene/level.h's Vertex, without a moby's joints.
    struct TieVertex {
        float position[3];
        float normal[3];
        float uv[2];
        float colour[4];
        float light_slot;
    };

    // scene/level_renderer.h's InstanceData, as far as the program reads it.
    struct Instance {
        float matrix[16];
        float tint[4];
        float palette;
        float lights;
    };

    const auto corner = [](float x, float y, float slot) {
        return TieVertex{
            {x, y, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.5f, 0.5f}, {0.0f, 1.0f, 0.0f, 1.0f}, slot
        };
    };
    const TieVertex vertices[8] = {
        corner(-1.0f, -1.0f, 2.0f),
        corner(0.0f, -1.0f, 2.0f),
        corner(0.0f, 1.0f, 2.0f),
        corner(-1.0f, 1.0f, 2.0f),
        corner(0.0f, -1.0f, -1.0f),
        corner(1.0f, -1.0f, -1.0f),
        corner(1.0f, 1.0f, -1.0f),
        corner(0.0f, 1.0f, -1.0f),
    };
    const std::uint32_t indices[12] = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
    // The instance's colours are from texel 1030 of the light texture, 1024 texels a row: slot 2
    // is the ninth texel of the second row.
    constexpr int kLightWidth = 1024;
    constexpr int kFirstColour = 1030;
    Instance instance{
        {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1},
        {1.0f, 1.0f, 1.0f, 1.0f},
        -1.0f,
        static_cast<float>(kFirstColour)
    };
    const GLuint program = glCreateProgram();
    glAttachShader(program, shader(GL_VERTEX_SHADER, "// rsx-program: mesh\n"));
    glAttachShader(program, shader(GL_FRAGMENT_SHADER, "// rsx-program: mesh\n"));
    glLinkProgram(program);
    glUseProgram(program);
    GLuint vertex_array = 0;
    GLuint buffers[3] = {};
    glGenVertexArrays(1, &vertex_array);
    glGenBuffers(3, buffers);
    glBindVertexArray(vertex_array);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[1]);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof indices, indices, GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
    glBufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices, GL_STATIC_DRAW);
    constexpr auto stride = static_cast<GLsizei>(sizeof(TieVertex));
    const auto at = [](std::size_t offset) {
        return reinterpret_cast<const void*>(offset);
    };
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, at(offsetof(TieVertex, position)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, at(offsetof(TieVertex, normal)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride, at(offsetof(TieVertex, uv)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, stride, at(offsetof(TieVertex, colour)));
    glEnableVertexAttribArray(12);
    glVertexAttribPointer(12, 1, GL_FLOAT, GL_FALSE, stride, at(offsetof(TieVertex, light_slot)));
    glBindBuffer(GL_ARRAY_BUFFER, buffers[2]);
    glBufferData(GL_ARRAY_BUFFER, sizeof instance, &instance, GL_STREAM_DRAW);
    constexpr auto instance_stride = static_cast<GLsizei>(sizeof(Instance));
    for (GLuint column = 0; column < 4; ++column) {
        glEnableVertexAttribArray(4 + column);
        glVertexAttribPointer(
            4 + column, 4, GL_FLOAT, GL_FALSE, instance_stride, at(column * 4 * sizeof(float))
        );
        glVertexAttribDivisor(4 + column, 1);
    }
    glEnableVertexAttribArray(8);
    glVertexAttribPointer(8, 4, GL_FLOAT, GL_FALSE, instance_stride, at(offsetof(Instance, tint)));
    glVertexAttribDivisor(8, 1);
    glEnableVertexAttribArray(13);
    glVertexAttribPointer(
        13, 1, GL_FLOAT, GL_FALSE, instance_stride, at(offsetof(Instance, lights))
    );
    glVertexAttribDivisor(13, 1);

    // The light texture, on its unit (scene/level_renderer_internal.h's kLightUnit): slot 2 is
    // magenta, 0x80 a channel being 1.
    std::vector<Colour> colours(static_cast<std::size_t>(kLightWidth) * 2, Colour{0, 0, 0, 0});
    colours[kFirstColour + 2] = Colour{0x80, 0, 0x80, 0x80};
    GLuint lights = 0;
    GLuint white = 0;
    glGenTextures(1, &lights);
    glGenTextures(1, &white);
    glActiveTexture(GL_TEXTURE0 + 2);
    glBindTexture(GL_TEXTURE_2D, lights);
    glTexImage2D(
        GL_TEXTURE_2D,
        0,
        static_cast<GLint>(GL_RGBA8),
        kLightWidth,
        2,
        0,
        GL_RGBA,
        GL_UNSIGNED_BYTE,
        colours.data()
    );
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, white);
    glTexImage2D(
        GL_TEXTURE_2D, 0, static_cast<GLint>(GL_RGBA8), 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &kWhite
    );
    texture_parameters();

    const auto uniform = [program](const char* name) {
        return glGetUniformLocation(program, name);
    };
    const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    glUniformMatrix4fv(uniform("view_projection"), 1, GL_FALSE, identity);
    glUniformMatrix4fv(uniform("view"), 1, GL_FALSE, identity);
    glUniform4f(uniform("material_colour"), 1.0f, 1.0f, 1.0f, 1.0f);
    glUniform4f(uniform("fog_colour"), 0.0f, 0.0f, 1.0f, 0.0f);
    glUniform4f(uniform("fog_params"), 0.0f, 128.0f, 0.0f, 255.0f);
    const auto draw = [&] {
        clear(0.0f, 0.0f, 0.0f);
        glDrawElementsInstanced(GL_TRIANGLES, 12, GL_UNSIGNED_INT, at(0), 1);
    };
    const int left = wide / 4;
    const int right = 3 * wide / 4;
    const Colour magenta{255, 0, 255, 255};

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    draw();
    expect("tie: a light slot's colour", 0, left, high / 2, magenta);
    expect("tie: a vertex without a slot", 0, right, high / 2, Colour{0, 255, 0, 255});
    // The viewer's sun is on what the level did not light: 0.55 + 0.45 x 0.80 of the stored colour.
    glUniform1i(uniform("lighting"), 1);
    draw();
    expect("tie: lit, no sun", 0, left, high / 2, magenta);
    expect("tie: a vertex without a slot, the sun", 0, right, high / 2, Colour{0, 232, 0, 255});
    glUniform1i(uniform("lighting"), 0);
    // The game lights an instance again: its texel written, the next draw has the new colour.
    const Colour blue{0, 0, 0x80, 0x80};
    glActiveTexture(GL_TEXTURE0 + 2);
    glTexSubImage2D(
        GL_TEXTURE_2D,
        0,
        (kFirstColour + 2) % kLightWidth,
        (kFirstColour + 2) / kLightWidth,
        1,
        1,
        GL_RGBA,
        GL_UNSIGNED_BYTE,
        &blue
    );
    glActiveTexture(GL_TEXTURE0);
    draw();
    expect("tie: a colour written again", 0, left, high / 2, Colour{0, 0, 255, 255});
    // An instance without colours keeps its vertices' own.
    instance.lights = -1.0f;
    glBindBuffer(GL_ARRAY_BUFFER, buffers[2]);
    glBufferData(GL_ARRAY_BUFFER, sizeof instance, &instance, GL_STREAM_DRAW);
    draw();
    expect("tie: an instance without colours", 0, left, high / 2, Colour{0, 255, 0, 255});
    glUseProgram(g_program);
}

// The effect renderer's program (renderer/shaders/effect.vert with direct.frag): a square in the
// world, through a camera that puts it over the picture's bottom left quarter, a quarter of a
// unit before the camera.
void effect_checks(int wide, int high) {
    // renderer/effects/effects.h's vertex.
    struct EffectVertex {
        float x, y, z;
        float s, t;
        std::uint8_t rgba[4];
    };

    const auto corner = [](float x, float y) {
        return EffectVertex{x, y, -0.25f, 0.5f, 0.5f, {255, 0, 0, 0x80}};
    };
    const EffectVertex vertices[6] = {
        corner(-1.0f, -1.0f),
        corner(1.0f, -1.0f),
        corner(1.0f, 1.0f),
        corner(-1.0f, -1.0f),
        corner(1.0f, 1.0f),
        corner(-1.0f, 1.0f),
    };
    const GLuint program = glCreateProgram();
    glAttachShader(program, shader(GL_VERTEX_SHADER, "// rsx-program: effect\n"));
    glAttachShader(program, shader(GL_FRAGMENT_SHADER));
    glLinkProgram(program);
    glUseProgram(program);
    GLuint vertex_array = 0;
    GLuint buffer = 0;
    glGenVertexArrays(1, &vertex_array);
    glGenBuffers(1, &buffer);
    glBindVertexArray(vertex_array);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices, GL_STATIC_DRAW);
    constexpr auto stride = static_cast<GLsizei>(sizeof(EffectVertex));
    const auto at = [](std::size_t offset) {
        return reinterpret_cast<const void*>(offset);
    };
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, at(offsetof(EffectVertex, x)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, stride, at(offsetof(EffectVertex, s)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(
        2, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, at(offsetof(EffectVertex, rgba))
    );

    const auto uniform = [program](const char* name) {
        return glGetUniformLocation(program, name);
    };
    const float quarter[16] = {0.5f, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 1, 0, -0.5f, -0.5f, 0, 1};
    const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    glUniformMatrix4fv(uniform("view_projection"), 1, GL_FALSE, quarter);
    glUniformMatrix4fv(uniform("view"), 1, GL_FALSE, identity);
    glUniform1i(uniform("textured"), 0);
    glUniform1i(uniform("tcc"), 1);
    glUniform1i(uniform("tfx"), 0);
    glUniform1f(uniform("tex_alpha_scale"), 1.0f);
    glUniform1i(uniform("fog_enable"), 0);
    glUniform3f(uniform("fog_colour"), 0.0f, 0.0f, 255.0f);
    glUniform4f(uniform("fog_line"), 0.0f, 128.0f, 0.0f, 255.0f);
    const auto draw = [&] {
        clear(0.0f, 0.0f, 0.0f);
        glDrawArrays(GL_TRIANGLES, 0, 6);
    };
    const Colour black{0, 0, 0, 255};

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    draw();
    expect_quarters("effect: through the camera", 0, wide, high, kRed, black, black, black);
    // The strip's fog line: its offset alone, 128 of 255 of the colour kept; then the slope on
    // the depth in the game's raw units (256), a quarter kept; then the lower bound.
    glUniform1i(uniform("fog_enable"), 1);
    draw();
    expect("effect: fog, the line's offset", 0, wide / 4, high / 4, Colour{128, 0, 127, 255});
    glUniform4f(uniform("fog_line"), 0.25f, 0.0f, 0.0f, 255.0f);
    draw();
    expect("effect: fog, the line's slope", 0, wide / 4, high / 4, Colour{64, 0, 191, 255});
    glUniform4f(uniform("fog_line"), 0.25f, 0.0f, 255.0f, 100.0f);
    draw();
    expect("effect: fog, the line's bounds", 0, wide / 4, high / 4, Colour{100, 0, 155, 255});
    // Textured, as the strips and quads are: the texel at the vertices' coordinates times the
    // colour, the chip's 0x80 being one.
    const Colour texels[4] = {
        Colour{0x80, 0x80, 0x80, 0x80},
        Colour{0, 0x80, 0, 0x80},
        Colour{0, 0x80, 0, 0x80},
        Colour{0, 0x80, 0, 0x80},
    };
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(
        GL_TEXTURE_2D, 0, static_cast<GLint>(GL_RGBA8), 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels
    );
    texture_parameters();
    EffectVertex textured[6];
    for (int i = 0; i < 6; ++i) {
        textured[i] = vertices[i];
        textured[i].s = textured[i].t = 0.25f;
    }
    glBufferData(GL_ARRAY_BUFFER, sizeof textured, textured, GL_STATIC_DRAW);
    glUniform1i(uniform("fog_enable"), 0);
    glUniform1i(uniform("textured"), 1);
    draw();
    expect("effect: textured", 0, wide / 4, high / 4, kRed);
    // An added strip, as the game draws its fire: the colour weighed by the alpha in the program
    // (source_scale 1), ONE and ONE in the blend.
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ZERO);
    glUniform1i(uniform("source_scale"), 1);
    draw();
    expect("effect: added, weighed by its alpha", 0, wide / 4, high / 4, kRed);
    // Under the reversed depth test, nearer than a cleared depth of nothing, no depth written.
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GEQUAL);
    glClearDepth(0.0);
    clear(0.0f, 0.0f, 0.0f);
    glDepthMask(GL_FALSE);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    expect("effect: added, under the depth test", 0, wide / 4, high / 4, kRed);
    glClearDepth(1.0);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_LESS);
    glDisable(GL_DEPTH_TEST);
    glUniform1i(uniform("source_scale"), 0);
    glDisable(GL_BLEND);
    // Texture coordinates that differ from vertex to vertex, over the quarter the square covers:
    // its lower left has the first texel, the rest the others'. With the fog line's result
    // above nothing, and at nothing (a strip that is not fogged has a line of zeros).
    for (int i = 0; i < 6; ++i) {
        textured[i].s = vertices[i].x * 0.5f + 0.5f;
        textured[i].t = vertices[i].y * 0.5f + 0.5f;
    }
    glBufferData(GL_ARRAY_BUFFER, sizeof textured, textured, GL_STATIC_DRAW);
    draw();
    expect("effect: coordinates across a square, first texel", 0, wide / 8, high / 8, kRed);
    expect("effect: coordinates across a square, another", 0, 3 * wide / 8, 3 * high / 8, black);
    glUniform4f(uniform("fog_line"), 0.0f, 0.0f, 0.0f, 0.0f);
    draw();
    expect("effect: no fog line, first texel", 0, wide / 8, high / 8, kRed);
    expect("effect: no fog line, another", 0, 3 * wide / 8, 3 * high / 8, black);
    // Through a camera with perspective: w grows to the right, from 0.75 to 1.25 over the square.
    const float perspective[16] =
        {0.5f, 0, 0, 0.25f, 0, 0.5f, 0, 0, 0, 0, 1, 0, -0.5f, -0.5f, 0, 1};
    glUniformMatrix4fv(uniform("view_projection"), 1, GL_FALSE, perspective);
    draw();
    expect("effect: perspective, first texel", 0, wide / 8, high / 8, kRed);
    expect("effect: perspective, another", 0, 3 * wide / 8, 3 * high / 8, black);
    // From far away: w is 16 over the whole square. Coordinates that reached the texture
    // without their perspective correction would be a sixteenth of themselves: the first texel
    // everywhere.
    const float far_away[16] = {8, 0, 0, 0, 0, 8, 0, 0, 0, 0, 16, 0, -8, -8, 0, 16};
    glUniformMatrix4fv(uniform("view_projection"), 1, GL_FALSE, far_away);
    draw();
    expect("effect: from far away, first texel", 0, wide / 8, high / 8, kRed);
    expect("effect: from far away, another", 0, 3 * wide / 8, 3 * high / 8, black);
    glUniformMatrix4fv(uniform("view_projection"), 1, GL_FALSE, quarter);
    // The game's smoke: a 64 by 64 texture of one colour, filtered and repeated, under a grey
    // vertex colour of alpha 77, blended by the alpha: the colours' product over 128, times
    // 77 / 128.
    {
        std::vector<Colour> smoke(64 * 64, Colour{160, 168, 191, 128});
        GLuint smoke_texture = 0;
        glGenTextures(1, &smoke_texture);
        glBindTexture(GL_TEXTURE_2D, smoke_texture);
        glTexImage2D(
            GL_TEXTURE_2D,
            0,
            static_cast<GLint>(GL_RGBA8),
            64,
            64,
            0,
            GL_RGBA,
            GL_UNSIGNED_BYTE,
            smoke.data()
        );
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(GL_LINEAR));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(GL_LINEAR));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, static_cast<GLint>(GL_REPEAT));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, static_cast<GLint>(GL_REPEAT));
        for (int i = 0; i < 6; ++i) {
            textured[i].rgba[0] = 125;
            textured[i].rgba[1] = 121;
            textured[i].rgba[2] = 144;
            textured[i].rgba[3] = 77;
        }
        glBufferData(GL_ARRAY_BUFFER, sizeof textured, textured, GL_STATIC_DRAW);
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
        draw();
        expect("effect: the game's smoke", 0, wide / 4, high / 4, Colour{94, 96, 129, 255});
        // The game's fire: a white sprite of 32 by 32 whose alpha is its shape (124 in the middle,
        // nothing at the edges), clamped, under an orange vertex colour of alpha 114, added with
        // the colour weighed by the alpha: twice the colour, times 114 x 124 / 128 / 128.
        std::vector<Colour> fire(32 * 32, Colour{255, 255, 255, 0});
        for (int y = 8; y < 24; ++y) {
            for (int x = 8; x < 24; ++x) {
                fire[static_cast<std::size_t>(y * 32 + x)].a = 124;
            }
        }
        GLuint fire_texture = 0;
        glGenTextures(1, &fire_texture);
        glBindTexture(GL_TEXTURE_2D, fire_texture);
        glTexImage2D(
            GL_TEXTURE_2D,
            0,
            static_cast<GLint>(GL_RGBA8),
            32,
            32,
            0,
            GL_RGBA,
            GL_UNSIGNED_BYTE,
            fire.data()
        );
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(GL_LINEAR));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(GL_LINEAR));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, static_cast<GLint>(GL_CLAMP_TO_EDGE));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, static_cast<GLint>(GL_CLAMP_TO_EDGE));
        for (int i = 0; i < 6; ++i) {
            textured[i].rgba[0] = 128;
            textured[i].rgba[1] = 64;
            textured[i].rgba[2] = 32;
            textured[i].rgba[3] = 114;
        }
        glBufferData(GL_ARRAY_BUFFER, sizeof textured, textured, GL_STATIC_DRAW);
        glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ZERO);
        glUniform1i(uniform("source_scale"), 1);
        draw();
        expect(
            "effect: the game's fire, its middle", 0, wide / 4, high / 4, Colour{220, 110, 55, 255}
        );
        expect("effect: the game's fire, its edge", 0, wide / 32, high / 32, black);
        glUniform1i(uniform("source_scale"), 0);
        glDisable(GL_BLEND);
    }
    glUseProgram(g_program);
}

// The checks. Within the namespace, so that the names above are the layer's functions and not
// renderer/gl/gl.h's pointers of the same names.
int run() {
    g_report = std::fopen(kReportPath, "w");
    std::string error;
    if (!rsxgl::open(rsxgl::Config{}, error)) {
        say("FAIL the RSX: %s\n", error.c_str());
        return 2;
    }
    const int wide = rsxgl::width();
    const int high = rsxgl::height();
    say("rsxgl-test: %s\n", rsxgl::device_name().c_str());

    g_program = glCreateProgram();
    glAttachShader(g_program, shader(GL_VERTEX_SHADER));
    glAttachShader(g_program, shader(GL_FRAGMENT_SHADER));
    glLinkProgram(g_program);
    glUseProgram(g_program);

    GLuint vertex_array = 0;
    glGenVertexArrays(1, &vertex_array);
    glGenBuffers(1, &g_buffer);
    glBindVertexArray(vertex_array);
    glBindBuffer(GL_ARRAY_BUFFER, g_buffer);
    constexpr auto stride = static_cast<GLsizei>(sizeof(Vertex));
    const auto at = [](std::size_t offset) {
        return reinterpret_cast<const void*>(offset);
    };
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, at(offsetof(Vertex, x)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, at(offsetof(Vertex, s)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, at(offsetof(Vertex, rgba)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, stride, at(offsetof(Vertex, fog)));

    // Two by two texels: red and green in the first row (t = 0), blue and white in the second.
    const Colour texels[4] = {kRed, kGreen, kBlue, kWhite};
    GLuint squares = 0;
    glGenTextures(1, &squares);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, squares);
    glTexImage2D(
        GL_TEXTURE_2D, 0, static_cast<GLint>(GL_RGBA8), 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels
    );
    texture_parameters();

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, wide, high);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);

    // The clear, and the scissor within it.
    const Colour cleared{64, 128, 191, 255};
    clear(0.25f, 0.5f, 0.75f);
    expect("clear", 0, wide / 2, high / 2, cleared);
    clear(0.25f, 0.5f, 0.75f);
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, wide / 2, high / 2);
    clear(0.0f, 0.0f, 1.0f);
    glDisable(GL_SCISSOR_TEST);
    expect_quarters("scissored clear", 0, wide, high, kBlue, cleared, cleared, cleared);

    // The scissor around a draw: the top right quarter of a rectangle over everything.
    clear(0.25f, 0.5f, 0.75f);
    set_mode(Mode::Colour);
    glEnable(GL_SCISSOR_TEST);
    glScissor(wide / 2, high / 2, wide / 2, high / 2);
    rectangle(-1.0f, -1.0f, 1.0f, 1.0f, kRed);
    glDisable(GL_SCISSOR_TEST);
    expect_quarters("scissored draw", 0, wide, high, cleared, cleared, cleared, kRed);

    // Each of the fragment program's inputs by itself. The blend's weight of 0.5 as the colour
    // (source_scale 4): the picture is grey whatever the vertex and the texture are.
    clear(0.25f, 0.5f, 0.75f);
    set_mode(Mode::Colour);
    uniform_i("source_scale", 4);
    uniform_f("source_fix", 0.5f);
    rectangle(-1.0f, -1.0f, 1.0f, 1.0f, kRed);
    expect("constant weight", 0, wide / 2, high / 2, Colour{128, 128, 128, 255});
    // All fog (the vertices' fog is 1, none of it; a weight of 0 on it would be all): the fog's
    // colour through the vertex colour's place.
    clear(0.25f, 0.5f, 0.75f);
    set_mode(Mode::Colour);
    uniform_i("fog_enable", 1);
    glUniform3f(glGetUniformLocation(g_program, "fog_colour"), 10.0f, 200.0f, 30.0f);
    rectangle(-1.0f, -1.0f, 1.0f, 1.0f, kRed);
    expect("no fog on a fogged draw", 0, wide / 2, high / 2, Colour{255, 0, 0, 255});

    // The vertex colour alone, in the bottom left quarter: which way is up, the bytes' order.
    clear(0.25f, 0.5f, 0.75f);
    set_mode(Mode::Colour);
    const Colour orange{200, 100, 50, 0x80};
    rectangle(-1.0f, -1.0f, 0.0f, 0.0f, orange);
    expect_quarters("vertex colour", 0, wide, high, orange, cleared, cleared, cleared);

    // The texture as it is, then modulated by the chip's 1.0.
    set_mode(Mode::Decal);
    rectangle(-1.0f, -1.0f, 1.0f, 1.0f, kWhite);
    expect_quarters("texture", 0, wide, high, kRed, kGreen, kBlue, kWhite);
    clear(0.25f, 0.5f, 0.75f);
    set_mode(Mode::Modulate);
    rectangle(-1.0f, -1.0f, 1.0f, 1.0f, kGrey);
    expect_quarters("texture modulated", 0, wide, high, kRed, kGreen, kBlue, kWhite);

    // The alpha test: greater than 0x40 keeps all but the green texel (alpha 0x20).
    clear(0.25f, 0.5f, 0.75f);
    set_mode(Mode::Decal);
    uniform_i("alpha_test", 6);
    uniform_f("alpha_ref", 64.0f);
    rectangle(-1.0f, -1.0f, 1.0f, 1.0f, kWhite);
    expect_quarters("alpha test", 0, wide, high, kRed, cleared, kBlue, kWhite);
    // And the pass that keeps what the test fails.
    clear(0.25f, 0.5f, 0.75f);
    uniform_i("alpha_keep_failing", 1);
    rectangle(-1.0f, -1.0f, 1.0f, 1.0f, kWhite);
    expect_quarters("alpha test's failures", 0, wide, high, cleared, kGreen, cleared, cleared);

    // The vertex colour's alpha, through the alpha test: 0x40 is greater than 0x30 and not than 0x50.
    clear(0.25f, 0.5f, 0.75f);
    set_mode(Mode::Colour);
    uniform_i("alpha_test", 6);
    uniform_f("alpha_ref", 48.0f);
    rectangle(-1.0f, -1.0f, 1.0f, 1.0f, Colour{255, 255, 255, 0x40});
    expect("vertex alpha above the reference", 0, wide / 2, high / 2, kWhite);
    clear(0.25f, 0.5f, 0.75f);
    uniform_f("alpha_ref", 80.0f);
    rectangle(-1.0f, -1.0f, 1.0f, 1.0f, Colour{255, 255, 255, 0x40});
    expect("vertex alpha below the reference", 0, wide / 2, high / 2, cleared);

    // Blending. One and one: a quarter grey added to a quarter grey.
    clear(0.25f, 0.25f, 0.25f);
    set_mode(Mode::Colour);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ZERO);
    rectangle(-1.0f, -1.0f, 1.0f, 1.0f, Colour{64, 64, 64, 0x80});
    glDisable(GL_BLEND);
    expect("blend, added", 0, wide / 2, high / 2, Colour{128, 128, 128, 255});

    // White of alpha 0x40, a half, over black.
    clear(0.0f, 0.0f, 0.0f);
    set_mode(Mode::Colour);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
    rectangle(-1.0f, -1.0f, 1.0f, 1.0f, Colour{255, 255, 255, 0x40});
    glDisable(GL_BLEND);
    expect("blend", 0, wide / 2, high / 2, Colour{128, 128, 128, 255});

    // A framebuffer of its own: green, with red drawn into its bottom left quarter.
    constexpr int side = 64;
    GLuint picture = 0;
    GLuint framebuffer = 0;
    glGenTextures(1, &picture);
    glBindTexture(GL_TEXTURE_2D, picture);
    glTexImage2D(
        GL_TEXTURE_2D,
        0,
        static_cast<GLint>(GL_RGBA8),
        side,
        side,
        0,
        GL_RGBA,
        GL_UNSIGNED_BYTE,
        nullptr
    );
    texture_parameters();
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, picture, 0);
    glViewport(0, 0, side, side);
    clear(0.0f, 1.0f, 0.0f);
    set_mode(Mode::Colour);
    rectangle(-1.0f, -1.0f, 0.0f, 0.0f, kRed);
    const Colour green{0, 255, 0, 255};
    expect_quarters("framebuffer", framebuffer, side, side, kRed, green, green, green);

    // Copied to the screen, sampled as a texture, and copied into another texture.
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glViewport(0, 0, wide, high);
    clear(0.0f, 0.0f, 0.0f);
    glBlitFramebuffer(0, 0, side, side, 0, 0, wide, high, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    expect_quarters("blit to the screen", 0, wide, high, kRed, green, green, green);

    clear(0.0f, 0.0f, 0.0f);
    set_mode(Mode::Decal);
    rectangle(-1.0f, -1.0f, 1.0f, 1.0f, kWhite);
    expect_quarters("framebuffer as a texture", 0, wide, high, kRed, green, green, green);

    GLuint copied = 0;
    glGenTextures(1, &copied);
    glBindTexture(GL_TEXTURE_2D, copied);
    glTexImage2D(
        GL_TEXTURE_2D,
        0,
        static_cast<GLint>(GL_RGBA8),
        side,
        side,
        0,
        GL_RGBA,
        GL_UNSIGNED_BYTE,
        nullptr
    );
    texture_parameters();
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, side, side);
    clear(0.0f, 0.0f, 0.0f);
    rectangle(-1.0f, -1.0f, 1.0f, 1.0f, kWhite);
    expect_quarters("copied texture", 0, wide, high, kRed, green, green, green);

    guest_order_benchmark();
    zcull_checks();
    fill_benchmark();
    glViewport(0, 0, wide, high);
    mip_checks(wide, high);
    sky_checks(wide, high);
    mesh_checks(wide, high);
    moby_checks(wide, high);
    tie_checks(wide, high);
    effect_checks(wide, high);
    glBindVertexArray(vertex_array);

    // Many frames: the command buffer wraps and the flips keep coming.
    for (int frame = 0; frame < 300; ++frame) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        clear(0.0f, 0.0f, 0.0f);
        glBindTexture(GL_TEXTURE_2D, squares);
        set_mode(Mode::Decal);
        for (int i = 0; i < 100; ++i) {
            rectangle(-1.0f, -1.0f, 1.0f, 1.0f, kWhite);
        }
        if (frame == 299) {
            expect_quarters("frame 300", 0, wide, high, kRed, kGreen, kBlue, kWhite);
        }
        rsxgl::present();
        if (frame % 50 == 0) {
            say("frame %d shown\n", frame);
        }
    }

    rsxgl::close();
    say("rsxgl-test: %d of %d checks failed\n", g_failed, g_checked);
    return g_failed == 0 ? 0 : 1;
}

}  // namespace

int main() {
    return run();
}
