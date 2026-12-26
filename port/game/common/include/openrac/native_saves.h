/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The console's own saved data (the PS3's save utility) for the game's saves, with no memory card
 * (game/common/program/native_saves.cpp). A save is one saved data in the XMB, whose file is the
 * game's save as its card held it. The game's host opens the system's list where the game opened a
 * card's page (Ratchet & Clank's in rac1/host/native_saves.c), builds the save's bytes with the
 * game's own functions, with the picture its save pages showed for it (the saved data's icon), and
 * loads what the list chose. Elsewhere than the console there is none of
 * it: openrac_native_saves_on says 0 and the card is the player's, as it always was.
 *
 * Every call is the game's thread's; the system's dialogs run on a thread of their own, so the
 * game goes on drawing under them. */
#ifndef OPENRAC_NATIVE_SAVES_H
#define OPENRAC_NATIVE_SAVES_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Where a choice stands. */
enum {
    OPENRAC_NATIVE_IDLE = 0,
    OPENRAC_NATIVE_BUSY,     /* the system's list is up */
    OPENRAC_NATIVE_CHOSEN,   /* a save: the saved data is chosen, and waits for its bytes */
    OPENRAC_NATIVE_DONE,     /* saved, or loaded (openrac_native_loaded) */
    OPENRAC_NATIVE_CANCELED, /* the player backed out of the list */
    OPENRAC_NATIVE_FAILED,   /* the system said why, in a dialog of its own */
    OPENRAC_NATIVE_UNSAVED,  /* a new game with no room for its save: the player plays on unsaved */
};

/* A save's picture, for its icon in the XMB: a PIF image (the menus' pictures), WAD-compressed as
 * the disc holds it, and the part of it the game shows, from its top left. The icon is that part
 * filling the icon's height, its sides cut to the icon's width. */
typedef struct openrac_native_picture {
    const uint8_t* lump;
    uint32_t size;
    uint32_t width;
    uint32_t height;
} openrac_native_picture;

/* Nonzero where the saves are the console's saved data. */
int openrac_native_saves_on(void);

/* The system's list for a save (existing saved data or new) and for a load. A choice already
 * under way is not started again. A new game's save with no room on the drive asks the player,
 * once the system has said so, whether to play without saving (UNSAVED) or go back (FAILED). */
void openrac_native_save_choose(int new_game);
void openrac_native_load_choose(void);
int openrac_native_state(void);
/* CHOSEN: the save's bytes and its picture (both copied; the picture may be NULL, the icon then
 * left as it is), which the saved data chosen then takes. */
void openrac_native_save_bytes(
    const uint8_t* bytes, uint32_t size, const openrac_native_picture* picture
);
/* The bytes of the save loaded (DONE after a load), or NULL. */
const uint8_t* openrac_native_loaded(uint32_t* size);
/* Done with the choice's outcome: back to IDLE. */
void openrac_native_end(void);
/* The game goes on without saved data (a new game played unsaved, or none after Quit Game). */
void openrac_native_forget(void);
/* Whether the game in progress has its saved data (a save, a load or a new game chose one). */
int openrac_native_in_use(void);
/* The game's later save (an autosave): its bytes and picture (copied, as openrac_native_save_bytes
 * takes them) written into the saved data in use, in the background, without a dialog unless the
 * write fails; none without one in use. */
void openrac_native_autosave(
    const uint8_t* bytes, uint32_t size, const openrac_native_picture* picture
);
/* The game's saving notice (its text at game address `game`: a sentence, the icon's bytes, a
 * sentence of the Memory Card (PS2)) with the port's sentence after the icon, which leaves the
 * card out: the game address of that text, or 0 to keep the game's (not the console's saved data,
 * or a text without the icon). */
uint32_t openrac_native_save_notice(uint32_t game);

#ifdef __cplusplus
}
#endif

#endif
