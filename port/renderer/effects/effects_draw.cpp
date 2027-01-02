// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// EffectRenderer's fused strip/quad recorder, preserving shared batch state and material order.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <source_location>
#include <stdexcept>
#include <unordered_set>
#include <vector>

#include "common/stats.h"
#include "renderer/direct/gs.h"
#include "renderer/effects/effects.h"
#include "renderer/gl/gl.h"
#include "renderer/settings/render_opt.h"

namespace openrac::renderer {
using namespace gl;

namespace {

// Key only the sampler and blend controls that EffectRenderer::apply reads.
void normalize_quad_state(std::uint64_t& tex1, std::uint64_t& clamp, std::uint64_t& alpha) {
    const auto filter = gs::Tex1::decode(tex1);
    const bool linear_min = filter.mmin == 1 || filter.mmin == 4 || filter.mmin == 5;
    tex1 = (std::uint64_t(filter.mmag) << 5) | (std::uint64_t(linear_min) << 6);

    const auto wrap = gs::Clamp::decode(clamp);
    clamp = std::uint64_t(wrap.wms != gs::Wrap::Repeat)
            | (std::uint64_t(wrap.wmt != gs::Wrap::Repeat) << 2);

    // FIX only participates in the blend when C selects it.
    alpha &= gs::Alpha::decode(alpha).c == 2 ? 0xFF000000FFull : 0xFFull;
}

// Whether two quads are drawn with one GS state: everything of a quad that draw_prepared makes
// its state from.
bool same_state(const EffectQuad& a, const EffectQuad& b) {
    return a.tex0 == b.tex0 && a.tex1 == b.tex1 && a.clamp == b.clamp && a.alpha == b.alpha
           && a.tbp == b.tbp && a.cbp == b.cbp && a.registers == b.registers
           && (!a.registers || (a.test == b.test && a.zbuf == b.zbuf));
}

}  // namespace

// ---- Ordered effect draws ----

void EffectRenderer::draw_prepared(
    const FrameInput& input, RenderState& state, const PreparedEffects& prepared
) {
    const bool quads = prepared.quads;
    const auto& strip_counts = prepared.strip_counts;
    const auto& material_meshes = prepared.meshes;
    const std::size_t quads_from = prepared.quads_from;
    m_texture_filter = input.texture_filter;
    const Mat4 view_projection = multiply(input.camera.projection, input.camera.view);
    use_shader(m_shader, view_projection, input.camera.view);
    glBindFramebuffer(GL_FRAMEBUFFER, state.target.framebuffer);
    glViewport(0, 0, state.target.width, state.target.height);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GEQUAL);  // reversed depth
    glDepthMask(m_part == EffectPart::Liquids || m_part == EffectPart::Opaque ? GL_TRUE : GL_FALSE);
    glBindVertexArray(m_vao);
    glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
    glActiveTexture(GL_TEXTURE0);

    static const bool& upload_reference = stats::probe(
        "OPENRAC_VK_EFFECT_UPLOAD_REUSE_OFF", "Reference: copy and hash every effect texture upload"
    );
    // The PS3 too: its render thread has no time for a copy of bytes the pool holds (50 KB of the
    // seas' textures a frame).
#if defined(__lv2ppu__)
    const bool reuse_uploads = true;
#else
    const bool reuse_uploads = gl::is_vulkan() && !upload_reference;
#endif
    std::uint64_t reused_uploads = 0, reused_bytes = 0;
    const auto upload = [&](const ImageUpload& image) {
        const profiling::Zone trace("Effects texture upload");

        // Vulkan may reuse uploads whose content already matches.
        if (reuse_uploads) {
            // Count only uploads that avoided a new transfer.
            if (state.textures.upload_cached(image)) {
                ++reused_uploads;
                reused_bytes += image.data.size();
            }
        } else {
            state.textures.upload(image);
        }
    };

    // The draw being gathered: its first vertex and count, and the GS state it was set up with.
    struct Batch {
        GLint first = 0;
        GLsizei count = 0;
    } batch;

    struct State {
        std::uint64_t tex0, tex1, clamp, alpha;
        std::uint32_t tbp, cbp, surface;
        EffectUvMotion motion{};
        bool fogged = false;
        std::array<float, 4> fog{};
        std::uint32_t fog_colour = 0;
        // A quad's TEST from the list (EffectQuad::registers; 0 none) and whether it writes Z.
        std::uint64_t test = 0;
        bool z_write = false;
        // A strip sent before the mobys that writes no Z (before_mobys_writes_z: its ZBUF masks
        // it, its TEST keeps only the colour, or its list gives no sign of a surface): colour only.
        bool z_masked = false;
        bool operator==(const State&) const = default;
    };

    // The GS fog of a strip whose program applies it (EffectStrip::fogged); none for the others.
    bool fog_on = false;
    const auto set_fog = [&](bool fogged, const std::array<float, 4>& line, std::uint32_t colour) {
        // Unfogged batches need no repeated fog uniforms.
        if (!fogged && !fog_on) {
            return;
        }

        fog_on = fogged;
        glUniform1i(m_fog_enable, fogged ? 1 : 0);
        glUniform4f(m_fog_line, line[0], line[1], line[2], line[3]);
        glUniform3f(
            m_fog_colour,
            static_cast<float>(colour & 0xFF),
            static_cast<float>((colour >> 8) & 0xFF),
            static_cast<float>((colour >> 16) & 0xFF)
        );
    };

    std::optional<State> set;
    bool quad_indices = false;
    const auto draw_batch = [&] {
        if (quad_indices) {
            const auto offset = static_cast<std::uintptr_t>(batch.first) * sizeof(std::uint32_t);
            glDrawElements(
                GL_TRIANGLES, batch.count, GL_UNSIGNED_INT, reinterpret_cast<const void*>(offset)
            );
        } else {
            glDrawArrays(GL_TRIANGLES, batch.first, batch.count);
        }
        state.stats.draw_calls++;
        state.stats.triangles += static_cast<std::uint64_t>(batch.count / 3);
    };
    const auto flush = [&] {
        // TEST and depth-writing batches may require separate alpha-pass and alpha-fail draws.
        if (batch.count > 0 && set && (set->test != 0 || set->z_write)) {
            // A quad drawn with the list's TEST and ZBUF, as the chip draws it: the pixels that
            // pass the alpha test with every write (Z unless ZMSK), then, as OpenGOAL does, those
            // that fail with what AFAIL still writes. Going Commando's sparks and flames: GEQUAL
            // 0x60, the failing pixels colour only.
            const profiling::Zone trace("Effects draw batch");
            const gs::Test t = gs::Test::decode(set->test);
            const auto call = [&](int test, bool keep_failing, bool colour, bool alpha, bool z) {
                glUniform1i(m_alpha_test, test);
                glUniform1f(m_alpha_ref, static_cast<float>(t.aref));
                glUniform1i(m_alpha_keep_failing, keep_failing ? 1 : 0);
                glColorMask(colour, colour, colour, alpha);
                glDepthMask(z ? GL_TRUE : GL_FALSE);
                draw_batch();
            };
            const bool fail_colour =
                t.afail == gs::AlphaFail::FbOnly || t.afail == gs::AlphaFail::RgbOnly;
            const bool fail_alpha = t.afail == gs::AlphaFail::FbOnly;
            const bool fail_z = t.afail == gs::AlphaFail::ZbOnly && set->z_write;

            // ATST NEVER needs no shader's alpha test: every pixel fails, and only what AFAIL keeps
            // is written. Going Commando's nanotech orb draws its glow and the crate's glass faces
            // so (TEST 0x53001: NEVER, RGB_ONLY, ZBUF without ZMSK): colour only, no Z. Taken as
            // passing, with Z, the glass faces hid the orb's sparks inside the crate.
            if (t.ate && t.atst == gs::AlphaTest::Never) {
                if (t.afail != gs::AlphaFail::Keep) {
                    call(0, false, fail_colour, fail_alpha, fail_z);
                }
            } else if (!t.ate || t.atst == gs::AlphaTest::Always
                       || m_active_shader != &m_test_shader) {
                // An untested shader writes every covered pixel once.
                call(0, false, true, true, set->z_write);
            } else {
                call(static_cast<int>(t.atst), false, true, true, set->z_write);

                // AFAIL preserves selected channels for pixels rejected by the alpha test.
                if (t.afail != gs::AlphaFail::Keep) {
                    call(static_cast<int>(t.atst), true, fail_colour, fail_alpha, fail_z);
                }
            }

            glUniform1i(m_alpha_test, 0);
            glUniform1i(m_alpha_keep_failing, 0);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glDepthMask(GL_FALSE);
        } else if (batch.count > 0) {
            const profiling::Zone trace("Effects draw batch");
            draw_batch();
        }

        batch.count = 0;
    };
    // Adds `count` vertices from `first` to the draw, with this state; false when the state has
    // no texture in the pool (apply).
    bool drawable = true;
    const auto add = [&](const State& wanted, GLint first, GLsizei count, bool must_have_texture) {
        // State changes flush earlier geometry before installing the next material.
        if (!set || !(*set == wanted)) {
            flush();
            // A state that differs from the one set in its blend alone keeps the rest: nothing is
            // put in the pool between the two (that clears `set`), so the texture is the one
            // bound, and the material, the fog and the depth mask are as they were set. Gaspar's
            // lava is 163 strips of one texture whose blend changes 147 times a frame.
            bool blend_alone = false;
            if (set) {
                set->alpha = wanted.alpha;
                blend_alone = *set == wanted;
            }
            if (blend_alone) {
                apply_blend(wanted.alpha);
            } else {
                drawable = apply(
                    wanted.tex0, wanted.tex1, wanted.clamp, wanted.alpha, state, wanted.tbp,
                    wanted.cbp
                );

                // Material bindings precede the shared descriptor read declaration.
                if (m_material) {
                    // Plain variants retain the original surface-zero material behavior.
                    if (m_active_shader == &m_quad_shader
                        || (m_active_shader == &m_test_shader && m_test_plain)) {
                        m_material->bind_quads(*m_active_shader, input);
                    } else {
                        m_material->bind(*m_active_shader, wanted.surface, input, wanted.motion);
                    }
                }

                prepare_colour_reads();
                set_fog(wanted.fogged, wanted.fog, wanted.fog_colour);
                if (m_part == EffectPart::Liquids) {
                    glDepthMask(wanted.z_masked ? GL_FALSE : GL_TRUE);
                }
                set = wanted;
            }
        }

        // Quads without an uploaded texture must remain absent.
        if (must_have_texture && !drawable) {
            return;
        }

        // A stream gap cannot be included in the current contiguous draw.
        if (batch.count > 0 && batch.first + batch.count != first) {
            flush();
        }

        // The first accepted range establishes the next draw offset.
        if (batch.count == 0) {
            batch.first = first;
        }

        batch.count += count;
    };

    // The strips' images this call has put in the pool, each until another covers its blocks.
    // Putting one of these there again changes nothing: the pool keeps the order of its uploads
    // only to tell apart two over the same blocks (TexturePool::upload_repeated), and no texture
    // is placed while the strips are drawn. A strip that takes only these needs neither the
    // pool's compare of their bytes nor the draw cut and the state set again: Gaspar's lava is
    // 163 strips that each take the one texture.
    struct Held {
        int upload = -1;
        std::uint32_t from = 0, to = 0;  // its blocks
    };
    std::array<Held, 8> held;
    std::size_t held_count = 0;
    const auto holds = [&](int upload) {
        for (std::size_t i = 0; i < held_count; ++i) {
            if (held[i].upload == upload) {
                return true;
            }
        }
        return false;
    };
    const auto hold = [&](int upload, const ImageUpload& image) {
        const Held added{upload, image.dbp, image.end_block()};
        std::size_t kept = 0;
        for (std::size_t i = 0; i < held_count; ++i) {
            if (held[i].to <= added.from || added.to <= held[i].from) {
                held[kept++] = held[i];
            }
        }
        // Past the list's room the oldest is forgotten: its next strip puts it there again.
        if (kept == held.size()) {
            std::copy(held.begin() + 1, held.end(), held.begin());
            --kept;
        }
        held[kept] = added;
        held_count = kept + 1;
    };

    std::optional<stats::Scope> strip_timing;

    // Empty strip lists need no GPU timer.
    if (!strip_counts.empty()) {
        strip_timing.emplace("Effect strips", stats::kGpu, std::source_location::current());
    }

    GLint at = 0;
    unsigned plain_strips = 0, strip_switches = 0;
    std::size_t strip_index = 0;

    // Accepted strips retain authored draw and texture-upload order.
    for (const EffectStrip& strip : input.strips) {
        if (strip.count < 3
            || static_cast<std::size_t>(strip.first) + strip.count > input.strip_vertices.size()
            || !draws(strip, input)) {
            continue;
        }

        // An image put in the pool may replace what an earlier strip of the draw samples: that one
        // is drawn first, and the state is set again after. Not so the images the pool holds from
        // this call's strips (`held`; the reference puts every strip's there).
        bool in_pool = !upload_reference;
        for (int u = 0; in_pool && u < strip.upload_count; ++u) {
            in_pool = holds(strip.uploads + u);
        }
        if (strip.uploads >= 0 && strip.upload_count > 0 && !in_pool) {
            flush();
            set.reset();

            // Each strip may carry several texture uploads before its draw.
            for (int u = 0; u < strip.upload_count; ++u) {
                const std::size_t i = static_cast<std::size_t>(strip.uploads + u);

                // Malformed upload references cannot index beyond the captured frame.
                if (i < input.effect_uploads.size()) {
                    upload(input.effect_uploads[i]);
                    hold(strip.uploads + u, input.effect_uploads[i]);
                }
            }
        }

        const auto mesh = material_meshes[strip_index];
        const auto count = strip_counts[strip_index++];
        const bool plain_strip = !mesh && strip.surface == 0 && !strip.uv_motion.enabled
                                 && m_quad_shader.id() && m_material->plain_strips_supported()
                                 && render_opt::enabled(render_opt::Opt::EffectStripShader);
        auto& wanted_shader = plain_strip ? m_quad_shader : m_shader;

        // Shader changes flush the current batch before switching uniforms.
        if (m_active_shader != &wanted_shader) {
            flush();
            use_shader(wanted_shader, view_projection, input.camera.view);
            set.reset();
            ++strip_switches;
        }

        plain_strips += plain_strip ? 1u : 0u;

        // Keep the original strip order and texture uploads around each material draw.
        if (mesh) {
            flush();
            set.reset();
            apply(strip.tex0, strip.tex1, strip.clamp, strip.alpha, state);
            m_material->bind(m_shader, strip.surface, input, strip.uv_motion);
            prepare_colour_reads();
            set_fog(strip.fogged, strip.fog, strip.fog_colour);
            {
                const profiling::Zone trace("Effects material draw");
                m_material->draw_mesh(m_shader, *mesh);
            }
            state.stats.draw_calls += mesh->draws;
            state.stats.triangles += mesh->vertices / 3;
            glBindVertexArray(m_vao);
            glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
            continue;
        }

        add({strip.tex0,
             strip.tex1,
             strip.clamp,
             m_part == EffectPart::Opaque && strip.blend_disabled ? 0 : strip.alpha,
             0,
             0,
             strip.surface,
             strip.uv_motion,
             strip.fogged,
             strip.fog,
             strip.fog_colour,
             0,
             false,
             strip.before_mobys && !before_mobys_writes_z(strip)},
            at,
            count,
            false);
        at += count;
    }

    flush();
    strip_timing.reset();
    stats::gauge("effect plain strips", plain_strips);
    stats::gauge("effect strip shader switches", strip_switches);
    std::optional<stats::Scope> quad_timing;

    // Only nonempty quad lists contribute a timed GPU section.
    if (quads) {
        quad_timing.emplace("Effect quads", stats::kGpu, std::source_location::current());
    }

    const bool plain =
        quads && m_quad_shader.id() && render_opt::enabled(render_opt::Opt::EffectQuadShader);

    // Quad specialization selects the same source-zero material behavior.
    if (plain || (quads && m_active_shader != &m_shader)) {
        use_shader(plain ? m_quad_shader : m_shader, view_projection, input.camera.view);
    }

    stats::gauge("effect quad shader", quads && m_active_shader == &m_quad_shader ? 1 : 0);

    // Every quad's texture before any quad is drawn. A texture's upload rides on the first quad that
    // named it (frontend::particle_quads hands out the pool keys per frame, in pool order), but the
    // quads are drawn back to front: one drawn before that quad sampled what the key held last frame,
    // another texture, and the nanotech crates' orbs came out as opaque white quads.
    // Refactor note: the uploads could travel as a list of their own instead of riding on quads.
    // Only the last upload at each block is sent: all of them go in before any quad is drawn, so
    // an earlier one at the same block is replaced before anything samples it, and the last ones
    // keep their order. A field of quads paging two textures through one block in turn sent
    // (copied and hashed) one texture a quad, a thousand a frame.
    // The quads are gone through from the last, and a pair of uploads many quads name is looked
    // at once, at its last quad: at the others its blocks have been seen.
    std::vector<std::size_t> quad_uploads;  // the last at each block, the latest first
    std::vector<bool> pair_seen(input.effect_uploads.size());
    std::unordered_set<std::uint32_t> later_blocks;
    const std::span<const EffectQuad> upload_quads =
        quads && m_part != EffectPart::Opaque ? input.effects : std::span<const EffectQuad>{};
    for (std::size_t n = upload_quads.size(); n-- > 0;) {
        const EffectQuad& q = upload_quads[n];
        // The sky part sends no other quad's texture ahead of the world.
        if (m_part == EffectPart::Sky && !q.sky) {
            continue;
        }
        // A complete texture/palette pair must exist before either is uploaded.
        if (q.uploads < 0
            || static_cast<std::size_t>(q.uploads) + 1 >= input.effect_uploads.size()) {
            continue;
        }
        const auto pair = static_cast<std::size_t>(q.uploads);
        if (pair_seen[pair]) {
            continue;
        }
        pair_seen[pair] = true;
        for (const std::size_t i : {pair + 1, pair}) {
            if (later_blocks.insert(input.effect_uploads[i].dbp).second) {
                quad_uploads.push_back(i);
            }
        }
    }
    for (std::size_t i = quad_uploads.size(); i-- > 0;) {
        upload(input.effect_uploads[quad_uploads[i]]);
    }

    // Quads are not cut at the far plane (the GS has none): Drek's Fleet's backdrop lies ~7000
    // units away, past it.
    const bool clamp_quads = quads && !input.depth_clamp && gl::depth_clamp_available();
    if (clamp_quads) {
        glEnable(GL_DEPTH_CLAMP);
    }

    set.reset();
    quad_indices = quads && m_quad_indices != 0;
    if (quad_indices) {
        bind_vertex_stream(m_quad_vao, quads_from);
    }
    at = quad_indices ? 0 : static_cast<GLint>(quads_from);
    Shader* const quad_shader = m_active_shader;
    unsigned tested_quads = 0;
    unsigned texture_splits = 0, sampler_splits = 0, blend_splits = 0;

    // A layer that takes a list of batches (gl.h) is handed the quads so: a run of quads of one
    // GS state is a batch, and the list goes in one call when a quad comes that is drawn the
    // other way (a list's TEST, an off-screen target's texture) and at the end. The order of
    // the draws is the quads'.
    const bool batching =
        glDrawArrayBatchesOPENRAC != nullptr && quads && !quad_indices && !m_material;
    std::optional<State> batched;  // the state of the list's last batch
    Batched made = Batched::Made;
    // A quad of that batch, while the next quad may join it: one of the same GS state does so
    // without a State made up to be compared, a quad's longest step on the PS3 (0.4 us: what
    // is compared was just written, and the PPE waits to read it back).
    const EffectQuad* listed = nullptr;
    m_batches.clear();
    // About the target's pixels a quad covers, hidden ones too (DrawBatchOPENRAC::pixels): the
    // parallelogram of its first three corners as the camera sees it, at the first one's
    // depth. view_projection's last row is the camera's direction and where it stands along
    // it, so a corner's w is its depth and the quad's normal along that row its area seen.
    const float target_pixels =
        static_cast<float>(state.target.width) * static_cast<float>(state.target.height);
    const float ahead_x = view_projection[3];
    const float ahead_y = view_projection[7];
    const float ahead_z = view_projection[11];
    const float ahead_w = view_projection[15];
    const float ahead = std::sqrt(ahead_x * ahead_x + ahead_y * ahead_y + ahead_z * ahead_z);
    const float pixels_at_one =
        ahead == 0.0f ? 0.0f
                      : 0.25f * target_pixels
                            * std::abs(input.camera.projection[0] * input.camera.projection[5])
                            / ahead;
    const auto quad_pixels = [&](const EffectQuad& q) {
        const float* a = q.corner[0];
        const float ux = q.corner[1][0] - a[0];
        const float uy = q.corner[1][1] - a[1];
        const float uz = q.corner[1][2] - a[2];
        const float vx = q.corner[2][0] - a[0];
        const float vy = q.corner[2][1] - a[1];
        const float vz = q.corner[2][2] - a[2];
        const float seen = (uy * vz - uz * vy) * ahead_x + (uz * vx - ux * vz) * ahead_y
                           + (ux * vy - uy * vx) * ahead_z;
        const float w = ahead_x * a[0] + ahead_y * a[1] + ahead_z * a[2] + ahead_w;
        const float area = std::abs(seen) * pixels_at_one;
        // Behind the camera's plane at that corner, or over the whole target.
        return w * w * target_pixels <= area ? target_pixels : area / (w * w);
    };
    const auto draw_batches = [&] {
        batched.reset();
        listed = nullptr;
        if (m_batches.empty()) {
            return;
        }
        prepare_colour_reads();
        set_fog(false, {}, 0);
        const GLint uniforms[gl::DrawBatchOPENRAC::kValues] =
            {m_tcc, m_tfx, m_tex_alpha_scale, m_source_scale, m_source_fix};
        glDrawArrayBatchesOPENRAC(
            GL_TRIANGLES, m_batches.data(), static_cast<GLsizei>(m_batches.size()), uniforms
        );
        for (const gl::DrawBatchOPENRAC& drawn : m_batches) {
            state.stats.draw_calls++;
            state.stats.triangles += static_cast<std::uint64_t>(drawn.count / 3);
        }
        m_batches.clear();
        // The texture, the blend and those uniforms are the last batch's, not what was applied.
        m_applied = AppliedState{};
        set.reset();
    };

    // Captured quad order preserves back-to-front blending across shader switches.
    for (const EffectQuad& q : quads ? input.effects : std::span<const EffectQuad>{}) {
        if (!draws(q, input)) {
            continue;
        }
        if (listed != nullptr && same_state(q, *listed)) {
            if (made == Batched::Made) {
                m_batches.back().count += 6;
                m_batches.back().pixels += quad_pixels(q);
            }
            at += 6;
            continue;
        }
        State wanted{q.tex0, q.tex1, q.clamp, q.alpha, q.tbp, q.cbp, 0};
        if (quad_indices) {
            normalize_quad_state(wanted.tex1, wanted.clamp, wanted.alpha);
        }
        Shader* shader = quad_shader;

        // Captured list registers override quad alpha testing and depth writes.
        if (q.registers && m_part != EffectPart::Opaque) {
            // The list's TEST and ZBUF (EffectQuad::test, zbuf). An alpha test needs the shader
            // that keeps it; without that shader the quad is drawn as before, every pixel, no Z.
            const gs::Test t = gs::Test::decode(q.test);
            const bool testing =
                t.ate && t.atst != gs::AlphaTest::Always && t.atst != gs::AlphaTest::Never;

            // Missing optional test shaders retain the original untested path.
            if (!testing || m_test_shader.id()) {
                wanted.test = q.test;
                wanted.z_write = !gs::Zbuf::decode(q.zbuf).zmsk;

                // Only nontrivial alpha tests need the dedicated tested variant.
                if (testing) {
                    shader = &m_test_shader;
                    ++tested_quads;
                }
            }
        }

        const bool in_list =
            batching && shader == quad_shader && wanted.test == 0 && !wanted.z_write;
        if (!in_list) {
            draw_batches();
        }

        // List TEST changes must finish the preceding quad batch first.
        if (m_active_shader != shader) {
            flush();
            use_shader(*shader, view_projection, input.camera.view);
            set.reset();
        }

        if (in_list) {
            if (!batched || !(*batched == wanted)) {
                gl::DrawBatchOPENRAC batch;
                made = make_batch(
                    wanted.tex0,
                    wanted.tex1,
                    wanted.clamp,
                    wanted.alpha,
                    state,
                    wanted.tbp,
                    wanted.cbp,
                    batch
                );
                if (made == Batched::Apart) {
                    draw_batches();
                } else {
                    batched = wanted;
                    if (made == Batched::Made) {
                        flush();
                        m_batches.push_back(batch);
                    }
                }
            }
            if (made != Batched::Apart) {
                // A quad the pool has no texture for stays absent; its vertices are a gap in
                // the stream, which the next batch begins after.
                if (made == Batched::Made) {
                    gl::DrawBatchOPENRAC& last = m_batches.back();
                    if (last.count != 0 && last.first + last.count != at) {
                        m_batches.push_back(last);
                        m_batches.back().count = 0;
                        m_batches.back().pixels = 0.0f;
                    }
                    gl::DrawBatchOPENRAC& open = m_batches.back();
                    if (open.count == 0) {
                        open.first = at;
                    }
                    open.count += 6;
                    open.pixels += quad_pixels(q);
                }
                listed = &q;
                at += 6;
                continue;
            }
        }

        if (batch.count > 0 && set) {
            texture_splits +=
                wanted.tex0 != set->tex0 || wanted.tbp != set->tbp || wanted.cbp != set->cbp;
            sampler_splits += wanted.tex1 != set->tex1 || wanted.clamp != set->clamp;
            blend_splits += wanted.alpha != set->alpha;
        }
        add(wanted, at, 6, true);
        at += 6;
    }

    draw_batches();
    flush();
    if (clamp_quads) {
        glDisable(GL_DEPTH_CLAMP);
    }
    stats::gauge("effect quads alpha tested", tested_quads);
    if (quads && gl::is_vulkan()) {
        stats::gauge("effect quad texture splits", texture_splits);
        stats::gauge("effect quad sampler splits", sampler_splits);
        stats::gauge("effect quad blend splits", blend_splits);
    }
    stats::gauge("effects uploads reused", double(reused_uploads));

    // The material publishes counters after its final draw.
    if (m_material) {
        m_material->finish_pass();
    }

    stats::gauge("effects upload bytes reused", double(reused_bytes));
    glBindVertexArray(0);
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
}

}  // namespace openrac::renderer
