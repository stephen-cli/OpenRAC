/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The console's own setting for the face button that confirms in menus (the system's Enter Button
 * Assignment: Cross in most of the world, Circle in Japan or as the player sets it), for a game's
 * menus to follow as the system's own do (game/common/program/console_buttons.cpp). Elsewhere than
 * the console there is no such setting, and the games' menus keep their own buttons. */
#ifndef OPENRAC_CONSOLE_BUTTONS_H
#define OPENRAC_CONSOLE_BUTTONS_H

#ifdef __cplusplus
extern "C" {
#endif

enum {
    OPENRAC_CONFIRM_NONE = 0, /* not the console: the game's own buttons */
    OPENRAC_CONFIRM_CROSS,
    OPENRAC_CONFIRM_CIRCLE,
};

/* The face button that confirms, read from the system once (it cannot change while a game runs),
 * or the one a replay was recorded with. */
int openrac_console_confirm_button(void);

/* A replay's (OPENRAC_REPLAY): the menus take the buttons its pad was recorded with, so that its
 * presses do in them what they did (frontend/record.cpp). */
void openrac_console_confirm_as_recorded(int confirm);

#ifdef __cplusplus
}
#endif

#endif /* OPENRAC_CONSOLE_BUTTONS_H */
