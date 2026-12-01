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

#define TIMED(name, call)                                  \
    do {                                                   \
        const uint64_t since_ = openrac_game_part_clock(); \
        call;                                              \
        openrac_game_part(name, since_);                   \
    } while (0)

/* handle_pause_input: the update of a tick in play. */
void func_L00_00299250(void) {
    TIMED("update", func_L00_00299250__game());
}

/* update_cutscene_playback: the update of a tick in a cutscene. */
void func_L00_0029A300(void) {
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
}

/* prepare_debug_profiler_render: the draw of a tick in a cutscene. */
void func_001F45F0(void) {
    TIMED("draw", func_001F45F0__game());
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
