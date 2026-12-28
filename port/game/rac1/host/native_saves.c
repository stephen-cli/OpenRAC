/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * Ratchet & Clank's saves as the console's saved data (openrac/native_saves.h), with no memory card.
 * New Game, Load Game, the pause menu's Save and Challenge Mode's start each open the system's list
 * where the game opened its card's page: the card's dialog, which led to the page, is not entered
 * (Freeze_Enter), so the menu the player chose from stays where it was under the list. What the
 * list chooses is done in the menus' own frame (Pause_Update at the title, the level's
 * PauseMenu_Update in a level: rac1_native_saves_menus), with the game's own functions, as its
 * pages did:
 *   - a save is the game's whole save (memcard_MakeWholeSave, the card file's layout) written as the
 *     saved data's file;
 *   - a new game, or Challenge Mode's start, is the game's start (NewGameInit, or
 *     ResetGameKeepingProgress), saved so, then played;
 *   - a load is the file given to memcard_RestoreGame, then the level started as the Load page did.
 * While the list is up the menus' panels are not drawn (rac1_native_saves_draw_panels), so the list
 * stands over the picture behind them: the title's scene, or the level under the pause menu.
 * Backing out of the list leaves the menu as it was. The game's autosave (memcard_Save: a planet
 * reached, a gold bolt, a vendor's purchase) writes the whole save into the saved data in use, and
 * is never turned off: the card's checks, whose failures turned it off until the next save, do not
 * run. The game's saving notice is kept: it shows while saving is on (the card record's +0xFC).
 * Each save's icon in the XMB is the planet picture the save pages showed beside its slot, read
 * from the player's disc as the pages read it.
 *
 * Elsewhere than the console none of it: the wraps are the game's functions, and the card is the
 * player's, as it always was. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "openrac/disc_reads.h"
#include "openrac/game_host.h"
#include "openrac/guest.h"
#include "openrac/native_saves.h"
#include "rac1.h"

#if !RAC1_OMIT(func_0021A1A0)

/* The menus' pages: a page's focus (MenuPage +0x40); a screen's update (its first word) and its
 * flags (Challenge Mode's start: 0x2000 on New Game's page). */
#define PAGE_FOCUS 0x40
#define SCREEN_FLAGS 0x30
#define SCREEN_CHALLENGE 0x2000
/* The card's dialog, which leads to a card's page (Freeze_Enter's first argument). */
#define FREEZE_CARD 3
/* The pages' updates: the pause menu's Save, Load Game, and New Game (Challenge Mode's too). */
#define UPDATE_SAVE 0x00224040u
#define UPDATE_LOAD 0x002243E8u
#define UPDATE_NEW 0x00224728u

/* The menus' panels: whether each of the 14 is up, the title's (Menu_DrawPanels, D_001CE640) and
 * the pause menu's pages' (draw_pause_menu_pages, level 0's D_001B2740). */
#define MENU_PANELS 14
#define PANELS_SHOWN OPENRAC_DATA(RAC1_ADDR(0x001CE640u))
#define PAGES_SHOWN OPENRAC_LDATA(0, RAC1_LADDR(00, 0x001B2740u))

/* The pad as the menus read it: pressed, pressed as is, and pressed with nothing masked. */
#define PAD OPENRAC_DATA(RAC1_ADDR(0x0013CA40u))
#define PAD_WORDS 3
static const uint32_t pad_word[PAD_WORDS] = {0x1A4, 0x1B4, 0x1C4};

/* The card's record (RAC1_CARD_STATE): the card's changed and failed words. */
#define CARD OPENRAC_DATA(RAC1_CARD_STATE)
#define CARD_CHANGED 0x1C
#define CARD_FAILED 0xEC
/* The card's step (D_0015EFB0; 0x10: a card with the game's save, idle) and its flags (D_0015EFB4:
 * 1 a changed card, 2 and 4 the dialog's checks), and the failure seen (D_0015FF4C). */
#define CARD_STEP OPENRAC_DATA(RAC1_ADDR(0x0015EFB0u))
#define CARD_STEP_GOOD 0x10
#define CARD_FLAGS OPENRAC_DATA(RAC1_ADDR(0x0015EFB4u))
#define CARD_FLAGS_DIALOG 0x7
#define CARD_FAILURE OPENRAC_DATA(RAC1_ADDR(0x0015FF4Cu))

/* The game's state a save holds: the level, the visited levels' bytes, the save's date and the
 * level's sector memcard_Save reads, and the two tables of what is saved (memcard_GetDataSize's). */
#define LEVEL OPENRAC_DATA(RAC1_ADDR(0x0015EE84u))
#define VISITED OPENRAC_DATA(RAC1_ADDR(0x0013DE60u))
#define SAVE_DATE OPENRAC_DATA(RAC1_ADDR(0x0015EF98u))
#define LEVEL_SECTORS OPENRAC_DATA(RAC1_ADDR(0x00141FC0u))
#define GAME_TABLE OPENRAC_DATA(RAC1_ADDR(0x001A05C0u))
#define LEVEL_TABLE OPENRAC_DATA(RAC1_ADDR(0x001A08C0u))
#define LEVEL_PARTS 20
/* The Sound page's record and the volumes and output a load sets it from (Pause_LoadSlotInput). */
#define SOUND_PAGE OPENRAC_DATA(RAC1_ADDR(0x0013E650u))
#define SOUND_OUTPUT OPENRAC_DATA(RAC1_ADDR(0x0015EEE8u))
#define SOUND_MUSIC OPENRAC_DATA(RAC1_ADDR(0x0015EEECu))
#define SOUND_EFFECTS OPENRAC_DATA(RAC1_ADDR(0x0015EEF0u))
/* The flag the title reads as a new game started (1) or a save loaded (0). */
#define START_GAME OPENRAC_DATA(RAC1_ADDR(0x0013E15Au))

/* The save pages' planet pictures: their stream screen (StreamScreen_Update with flag 0x100: the
 * picture of the slot's level) reads entry `level` of the disc's planets table, a {sector, sectors}
 * of the table of contents the game keeps (D_00137C80 + 0x788), a WAD-compressed PIF of 512 x 128,
 * and draws its 306 x 108 from the top left (the screen's +0x38 and +0x3C). */
#define PLANET_PICTURES OPENRAC_DATA(RAC1_ADDR(0x00138408u))
#define PLANETS 19
#define PICTURE_MOST_SECTORS 64u
#define PICTURE_SHOWN_WIDTH 306u
#define PICTURE_SHOWN_HEIGHT 108u
#define SECTOR_BYTES 2048u

enum { CHOICE_NONE, CHOICE_SAVE, CHOICE_LOAD, CHOICE_NEW, CHOICE_CHALLENGE };

/* The choice under way, and whether its save's bytes went to the saved data's thread. */
static struct {
    int kind;
    int handed;
} choice;

/* Which save's page a page is (CHOICE_NONE: none). */
static int page_choice(gaddr page) {
    const gaddr screen = page != 0 ? GREF(gaddr, page + PAGE_FOCUS) : 0;
    if (screen == 0) {
        return CHOICE_NONE;
    }
    const gaddr update = GREF(gaddr, screen);
    if (update == OPENRAC_CODE(RAC1_ADDR(UPDATE_SAVE))) {
        return CHOICE_SAVE;
    }
    if (update == OPENRAC_CODE(RAC1_ADDR(UPDATE_LOAD))) {
        return CHOICE_LOAD;
    }
    if (update == OPENRAC_CODE(RAC1_ADDR(UPDATE_NEW))) {
        return (GREF(int, screen + SCREEN_FLAGS) & SCREEN_CHALLENGE) ? CHOICE_CHALLENGE : CHOICE_NEW;
    }
    return CHOICE_NONE;
}

/* The size of the game's whole save (a mod's blocks make it larger). */
static uint32_t whole_save_size(void) {
    return 8u + (uint32_t)func_0020BAD8(GAME_TABLE)
           + LEVEL_PARTS * (uint32_t)func_0020BAD8(LEVEL_TABLE);
}

/* The whole save's room in game memory, made once (again if the save grows). */
static gaddr save_room(uint32_t size) {
    static gaddr room;
    static uint32_t room_size;
    if (size > room_size) {
        room = openrac_guest_static(size);
        room_size = size;
    }
    return room;
}

/* What memcard_Save and Menu_BeginSave do before they serialise: the save's date, the level
 * objects' positions, and the level's sector. */
static void prepare_save(void) {
    func_00121A80(SAVE_DATE);
    func_0012D818(SAVE_DATE);
    func_00208FA0();
    func_00208338((int)(LEVEL_SECTORS + ((uint32_t)GREF(int, LEVEL) << 11)));
}

/* The game's whole save (memcard_MakeWholeSave), as the card file's bytes in *out; its size, 0
 * for none. */
static uint32_t whole_save(const uint8_t** out) {
    static uint8_t* bytes;
    static uint32_t bytes_size;
    const uint32_t size = whole_save_size();
    if (size > bytes_size) {
        free(bytes);
        bytes = malloc(size);
        bytes_size = bytes != NULL ? size : 0;
    }
    if (bytes == NULL) {
        return 0;
    }
    const gaddr room = save_room(size);
    func_0020BA00(room);
    openrac_guest_export(bytes, room, size);
    *out = bytes;
    return size;
}

/* The planet picture of `level` from the disc, as the save pages read it; NULL for none. Valid
 * until the next call. */
static const openrac_native_picture* planet_picture(int level) {
    static uint8_t* bytes;
    static uint32_t bytes_size;
    static openrac_native_picture picture;
    if (level < 0 || level >= PLANETS) {
        return NULL;
    }
    const gaddr entry = PLANET_PICTURES + 8u * (gaddr)level;
    const uint32_t sector = GREF(uint32_t, entry);
    const uint32_t sectors = GREF(uint32_t, entry + 4);
    if (sector == 0 || sectors == 0 || sectors > PICTURE_MOST_SECTORS) {
        return NULL;
    }
    const uint32_t size = sectors * SECTOR_BYTES;
    if (size > bytes_size) {
        free(bytes);
        bytes = malloc(size);
        bytes_size = bytes != NULL ? size : 0;
    }
    /* A read in the background lands first: the disc is read by one thread at a time. */
    openrac_snd_land_read();
    if (bytes == NULL || !openrac_cdvd_read_host(sector, sectors, bytes)) {
        return NULL;
    }
    picture.lump = bytes;
    picture.size = size;
    picture.width = PICTURE_SHOWN_WIDTH;
    picture.height = PICTURE_SHOWN_HEIGHT;
    return &picture;
}

/* The save chosen, built as its page built it, for the saved data's thread. */
static void hand_save(int kind) {
    if (kind == CHOICE_NEW) {
        func_00209DC0();
        func_00121A80(SAVE_DATE);
        func_0012D818(SAVE_DATE);
    } else if (kind == CHOICE_CHALLENGE) {
        func_00227DB0(-1);
    } else {
        prepare_save();
    }
    const uint8_t* bytes = NULL;
    const uint32_t size = whole_save(&bytes);
    openrac_native_save_bytes(bytes, size, planet_picture(GREF(int, LEVEL)));
}

/* A new game (or Challenge Mode's) played, as its page started it. */
static void start_new_game(void) {
    func_0022F4A0(0);
    GREF(short, START_GAME) = 1;
}

/* The save loaded into the game and its level started, as the Load page did; 0 for a file that is
 * not this game's save (the game's restore leaves a save of other sizes unread). */
static int start_loaded(void) {
    uint32_t size = 0;
    const uint8_t* save = openrac_native_loaded(&size);
    int32_t level = 0, bolts, gold_bolts, seconds;
    if (save == NULL || size != whole_save_size() || openrac_game_play_host == NULL
        || openrac_game_play_host->save_info == NULL
        || !openrac_game_play_host->save_info(save, size, &level, &bolts, &gold_bolts, &seconds)) {
        return 0;
    }
    const gaddr room = save_room(size);
    openrac_guest_import(room, save, size);
    func_00209CE8((int)room);
    const int effects = GREF(int, SOUND_EFFECTS);
    GREF(int, SOUND_PAGE + 0x48) = effects * 8 / 10;
    GREF(int, SOUND_PAGE + 0x4C) = GREF(int, SOUND_MUSIC);
    GREF(int, SOUND_PAGE + 0x50) = effects * 8 / 10;
    GREF(int, SOUND_PAGE + 0x54) = effects * 7 / 10;
    GREF(int, SOUND_PAGE + 0x58) = effects * 7 / 10;
    GREF(int, SOUND_PAGE + 0x5C) = effects;
    func_0012E380(GREF(int, SOUND_OUTPUT) == 0);
    func_0022F4A0(GREF(int, LEVEL));
    GREF(short, START_GAME) = 0;
    return 1;
}

/* The menus' frame with no buttons in it, while the list is up or the save is made. */
static void menus_without_pad(void (*menus)(void)) {
    int kept[PAD_WORDS];
    for (int i = 0; i < PAD_WORDS; ++i) {
        kept[i] = GREF(int, PAD + pad_word[i]);
        GREF(int, PAD + pad_word[i]) = 0;
    }
    menus();
    for (int i = 0; i < PAD_WORDS; ++i) {
        GREF(int, PAD + pad_word[i]) = kept[i];
    }
}

/* Whether the system's list is up over the menus (or the save it chose is being made). */
static int list_up(void) {
    if (choice.kind == CHOICE_NONE) {
        return 0;
    }
    const int state = openrac_native_state();
    return state == OPENRAC_NATIVE_BUSY || state == OPENRAC_NATIVE_CHOSEN;
}

void rac1_native_saves_draw_panels(void (*draw)(int), int argument, int level) {
    if (!list_up()) {
        draw(argument);
        return;
    }
    /* Each panel's word of whether it is up, which every step of the draw reads: off for the draw,
     * which then draws only what is under the panels (the title's scene). */
    const gaddr shown = level ? PAGES_SHOWN : PANELS_SHOWN;
    int kept[MENU_PANELS];
    for (int i = 0; i < MENU_PANELS; ++i) {
        kept[i] = GREF(int, shown + (gaddr)i * 4u);
        GREF(int, shown + (gaddr)i * 4u) = 0;
    }
    draw(argument);
    for (int i = 0; i < MENU_PANELS; ++i) {
        GREF(int, shown + (gaddr)i * 4u) = kept[i];
    }
}

void rac1_native_saves_menus(void (*menus)(void)) {
    if (choice.kind == CHOICE_NONE) {
        menus();
        return;
    }
    switch (openrac_native_state()) {
    case OPENRAC_NATIVE_BUSY:
        menus_without_pad(menus);
        return;
    case OPENRAC_NATIVE_CHOSEN:
        if (!choice.handed) {
            choice.handed = 1;
            hand_save(choice.kind);
        }
        menus_without_pad(menus);
        return;
    case OPENRAC_NATIVE_DONE:
        if (choice.kind == CHOICE_NEW || choice.kind == CHOICE_CHALLENGE) {
            start_new_game();
        } else if (choice.kind == CHOICE_LOAD && !start_loaded()) {
            fprintf(stderr, "[warn] saved data: the file loaded is not a save of this game\n");
            openrac_native_forget();
        }
        break;
    case OPENRAC_NATIVE_UNSAVED:
        /* No room for the new game's save, and the player plays on without it. */
        openrac_native_forget();
        start_new_game();
        break;
    default:
        /* Backed out of, or failed (the system said why): the menu as it was. */
        break;
    }
    openrac_native_end();
    choice.kind = CHOICE_NONE;
    choice.handed = 0;
    menus();
}

/* Pause_Update: the title's menus. */
void func_0021A1A0(void) {
    rac1_menu_buttons_begin();
    rac1_native_saves_menus(func_0021A1A0__game);
    rac1_menu_buttons_end();
}

/* Freeze_Enter: the card's dialog on its way to a save's page opens the system's list instead.
 * The flags the dialog's checks set are cleared, as its end cleared them. */
void func_001FBC80(int kind, int page, int value) {
    const int which = kind == FREEZE_CARD && openrac_native_saves_on() ? page_choice((gaddr)page)
                                                                       : CHOICE_NONE;
    if (which == CHOICE_NONE) {
        func_001FBC80__game(kind, page, value);
        return;
    }
    GREF(int, CARD_FLAGS) &= ~CARD_FLAGS_DIALOG;
    if (choice.kind != CHOICE_NONE) {
        return;
    }
    choice.kind = which;
    choice.handed = 0;
    if (which == CHOICE_LOAD) {
        openrac_native_load_choose();
    } else {
        openrac_native_save_choose(which == CHOICE_NEW || which == CHOICE_CHALLENGE);
    }
}

/* Menu_RunStateHandler: the card's checks and their dialogs. On the console there is no card: the
 * step stays at a good card's, no card is in use (memcard_Save then writes nothing to one), and
 * saving is on while the game in progress has its saved data. */
void func_00209070(void) {
    if (!openrac_native_saves_on()) {
        func_00209070__game();
        return;
    }
    const gaddr card = CARD;
    GREF(int, CARD_STEP) = CARD_STEP_GOOD;
    GREF(int, CARD_FLAGS) &= ~CARD_FLAGS_DIALOG;
    GREF(int, CARD_FAILURE) = 0;
    GREF(int, card + CARD_CHANGED) = 0;
    GREF(int, card + CARD_FAILED) = 0;
    GREF(int, card + RAC1_CARD_ACTIVE) = -1;
    GREF(int, card + RAC1_CARD_SAVING) = openrac_native_in_use();
}

/* memcard_Save: the game's autosave. Its own steps run (with no card in use they stop short of
 * one), then the whole save goes to the saved data in use. `level`, when given, is the level the
 * save is for (the ship's destination): the game's part says so, and has it visited. */
int func_0020BFC8(int slot, int level) {
    const int r = func_0020BFC8__hooked(slot, level);
    if (!openrac_native_saves_on() || !openrac_native_in_use()) {
        return r;
    }
    const int here = GREF(int, LEVEL);
    uint8_t visited = 0;
    if (level >= 0) {
        GREF(int, LEVEL) = level;
        visited = GREF(uint8_t, VISITED + (gaddr)level);
        GREF(uint8_t, VISITED + (gaddr)level) = 1;
    }
    const uint8_t* bytes = NULL;
    const uint32_t size = whole_save(&bytes);
    if (level >= 0) {
        GREF(uint8_t, VISITED + (gaddr)level) = visited;
        GREF(int, LEVEL) = here;
    }
    openrac_native_autosave(bytes, size, planet_picture(level >= 0 ? level : here));
    return r;
}

#else

void rac1_native_saves_draw_panels(void (*draw)(int), int argument, int level) {
    (void)level;
    draw(argument);
}

void rac1_native_saves_menus(void (*menus)(void)) {
    menus();
}

#endif /* !RAC1_OMIT(func_0021A1A0) */
