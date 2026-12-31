/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 the OpenRAC contributors */

/*
 * Ratchet & Clank (PAL): the parts of a tick timed for the profiler (game_host.h,
 * openrac_game_part; common/stats.h). The level's main loop (run_level_main_loop) runs, each
 * tick, the update of its mode (handle_pause_input in play, update_cutscene_playback in a
 * cutscene) and then the draw that fills the tick's display lists. The update runs the mobys
 * (rac1/host/crash_state.c times those), the hero, the particles, the camera, the sound, the
 * point lights, the HUD and the help messages in turn. Each of those runs here under a host
 * function that reads the clock before and after the game's C, which is unchanged; while nothing
 * measures the clock is 0 and the host function only calls the C.
 *
 * The hero's update is not timed: it is a hook point for mods with a copy in three level
 * programs (libraries.tsv, Hero_Update), which hostgen writes itself. Its time is in "update"
 * with whatever else no part here covers.
 */
#include <stdint.h>

#include "game_protos.h"
#include "openrac/game_host.h"
#include "openrac/guest.h"

#define TIMED(name, call)                                  \
    do {                                                   \
        const uint64_t since_ = openrac_game_part_clock(); \
        call;                                              \
        openrac_game_part(name, since_);                   \
    } while (0)

/*
 * The game's frame clock. The level's main loop zeroes EE timer 1 at its head and reads it after
 * the tick's update and draw: a tick in play or in a cutscene that took over one field runs its
 * update once more before the field's wait, the game's own frame skip (a console's 30 frames a
 * second at full speed). The timer counts 576,000 a second, 9,600 a field (11,520 in the 50 Hz
 * mode). The port has no timer: the register holds what the loop left in it, 0, and a late tick
 * was a slow game. (The other hosts run the game's tick in a fraction of a field and draw between
 * ticks.)
 *
 * On the PS3, where a tick with its picture can take over a field, the clock is asked after the
 * draw how long ago the tick was due to begin (openrac_game_tick_late): the update runs once more
 * when the game is a field behind, and a tick a little over a field does not make every tick a
 * double one. That update is owed to the next tick, which runs it ahead of its own and starts at
 * once to do so (openrac_game_next_tick_now), and not run after the draw as the console's loop
 * does. A tick that made up an update is two fields of the game's clock, and behind only past
 * both: held to one, the double tick of a heavy stretch (its two updates and its draw are over a
 * field there) owed another each time, three or four in a row, and the game then stood a field
 * and more waiting for its clock (Rilgar's docks: 34 double ticks in 11 runs over 1,200 ticks,
 * 22 ms of waiting after a run of three). The console showed the picture its draw had made;
 * the port's picture is read from the game's memory at the tick's end, the camera as the draw
 * used it, so an update between the two left every moby an update ahead of the camera: the hero,
 * whom the camera follows, shook against the screen on every late tick. The game's calls are in
 * the same order either way (func_00218908, then the update, each time).
 *
 * Which ticks make up an update is the console's timing, and a run's path depends on it: a recorded
 * or replayed run makes up none before control, and a replay after it those its recording did
 * (openrac_game_make_up_update, frontend/record.cpp).
 */
static int g_update_owed;
/* The tick at work ran an owed update ahead of its own. */
static int g_made_up;

static void feed_frame_clock(void) {
#ifdef __lv2ppu__
    const uint32_t field = GREF(int, 0x0015EE80u) ? 11520u : 9600u;
    const uint32_t fields = g_made_up ? 2u : 1u;
    g_made_up = 0;
    g_update_owed = openrac_game_make_up_update(openrac_game_tick_late(field) > fields * field);
    if (g_update_owed) {
        openrac_game_next_tick_now();
    }
#endif
}

/* A recorded or replayed run's random numbers (rand, func_001160D8: the state at 88 in the C
 * library's reent, 0x0012F86C) from the seed the level's loading gives them (srand(1234),
 * level_gameplay_loading), at the level's first update: the loading's own ticks follow real
 * time, and how many numbers they draw with them. */
static void seed_scripted_run(void) {
    if (openrac_game_run_is_scripted()) {
        GREF(uint32_t, GREF(uint32_t, 0x0012F86Cu) + 88u) = 1234u;
    }
}

/* The update the last tick's clock asked for, with the loop's own conditions for it. */
static int take_owed_update(void) {
    const int owed = g_update_owed;
    g_update_owed = 0;
    /* Hero.fall_fade_pending (0x0013F450 + 0x20B1): the loop is about to leave the level. */
    return owed && GREF(uint8_t, 0x00141501u) == 0;
}

/* handle_pause_input: the update of a tick in play. */
void func_L00_00299250(void) {
    static int seeded;
    if (!seeded) {
        seeded = 1;
        seed_scripted_run();
    }
    if (take_owed_update()) {
        g_made_up = 1;
        openrac_game_update_made_up();
        openrac_game_update_ran();
        TIMED("update", func_L00_00299250__game());
        func_00218908();
    }
    openrac_game_update_ran();
    TIMED("update", func_L00_00299250__game());
}

/* update_cutscene_playback: the update of a tick in a cutscene. */
void func_L00_0029A300(void) {
    if (take_owed_update() && GREF(int16_t, OPENRAC_LDATA(0, 0x0016C9B0u)) == 0) {
        g_made_up = 1;
        openrac_game_update_made_up();
        openrac_game_update_ran();
        TIMED("update", func_L00_0029A300__game());
        func_00218908();
    }
    openrac_game_update_ran();
    TIMED("update", func_L00_0029A300__game());
}

/* UpdateParts. */
void func_00218A80(void) {
    TIMED("particles", func_00218A80__game());
}

/* Camera_UpdateFrame. */
void func_L00_001ED428(void) {
    TIMED("camera", func_L00_001ED428__game());
}

/* sound_update. */
int func_0022DD68(void) {
    int result;
    TIMED("sound", result = func_0022DD68__game());
    return result;
}

/* UpdateAllPointLights. */
void func_00202260(void) {
    TIMED("point lights", func_00202260__game());
}

/* update_hud_elements. */
int func_L00_0023B610(int a0) {
    int result;
    TIMED("hud", result = func_L00_0023B610__game(a0));
    return result;
}

/* Help_Update. */
void func_001FE6C0(void) {
    TIMED("help", func_001FE6C0__game());
}

/* draw_debug_profiler_if_enabled: the draw of a tick in play, its display lists. */
void func_L00_001F91B0(void) {
    TIMED("draw", func_L00_001F91B0__game());
    feed_frame_clock();
}

/* prepare_debug_profiler_render: the draw of a tick in a cutscene. */
void func_001F45F0(void) {
    TIMED("draw", func_001F45F0__game());
    feed_frame_clock();
}

/* A cutscene's update: its mobys' animation and matrices, its script's step, its effects, and the
 * streamed audio. */
void func_0020D6D0(gaddr a0) {
    TIMED("scene mobys animation", func_0020D6D0__game(a0));
}

void func_L00_00251E30(gaddr a0) {
    TIMED("moby matrix", func_L00_00251E30__game(a0));
}

short func_00217748(int a0) {
    short result;
    TIMED("audio stream", result = func_00217748__game(a0));
    return result;
}

int func_00216960(void) {
    int result;
    TIMED("audio stream", result = func_00216960__game());
    return result;
}

unsigned char func_L00_0029A158(void) {
    unsigned char result;
    TIMED("scene step", result = func_L00_0029A158__game());
    return result;
}

void func_L00_0023EC00(void) {
    TIMED("scene effects", func_L00_0023EC00__game());
}

/* The frame's draw (DrawDebugProfiler), part by part: what the game's C still does of each world
 * layer (its lists and tests; the console's renderers under it are the port's, render_native.c). */

/* DrawTfrag. */
void func_002346C0(void) {
    TIMED("draw terrain", func_002346C0__game());
}

/* DrawTies_2. */
void func_00236CA8(void) {
    TIMED("draw ties", func_00236CA8__game());
}

/* DrawShrubs. */
void func_00229E50(void) {
    TIMED("draw shrubs", func_00229E50__game());
}

/* DrawMobys. */
void func_0020E2B0(void) {
    TIMED("draw mobys", func_0020E2B0__game());
}

/* UpdateOcclusion. */
void func_001F2FB8(void) {
    TIMED("draw occlusion", func_001F2FB8__game());
}

/* prune_moby_references. */
void func_0020DAB0(void) {
    TIMED("draw moby references", func_0020DAB0__game());
}

/* draw_help. */
void func_001FF1B0(void) {
    TIMED("draw help", func_001FF1B0__game());
}

/* register_entity_render_resources. */
void func_00236BB0(void) {
    TIMED("draw tie lights", func_00236BB0__game());
}

/* copy_render_buffer_pair. */
void func_00236B58(void) {
    TIMED("draw tie patch", func_00236B58__game());
}

/* render_queued_rotated_sprites. */
void func_001EE6E0(void) {
    TIMED("draw sprites", func_001EE6E0__game());
}

/* draw_lens_flare. */
void func_001EDFF8(void) {
    TIMED("draw lens flare", func_001EDFF8__game());
}

/* draw_light_quads. */
void func_001F4C30(void) {
    TIMED("draw light quads", func_001F4C30__game());
}

/* append_billboard_batch. */
void func_001F9478(void) {
    TIMED("draw billboards", func_001F9478__game());
}
