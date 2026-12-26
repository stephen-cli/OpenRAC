/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * Ratchet & Clank's menus on the console take the console's confirm button
 * (openrac/console_buttons.h), as the system's own menus do: the confirm button selects and the
 * other face button goes back. Triangle, retail's back, does nothing in them but at a vendor, which
 * it still closes. The game's menus read Cross to select and Triangle to go back, so while they run
 * (the title's and the pause menu's frame, a freeze dialog's, a vendor's) the buttons pressed, as
 * the menus read them (the pad's pressed, pressed as is, and pressed unmasked words), are given to
 * them so; gameplay reads the pad as it came. Where retail put an action of its own on a face
 * button, the action moves:
 *   - a question's Yes (Circle) is the confirm button, its No (Triangle) the back button;
 *   - the map's Play Infobot (Circle), and its twin on the planet page's list, is Square;
 *   - a cycler's next and previous (Cross and Circle; the Goodies' movies) are the d-pad's Right
 *     and Left;
 *   - the hoverboard race's pause dialog (Quit Race?) quits on the confirm button and continues on
 *     the back button (Circle and Start in retail; Start still does);
 *   - a minigame's Quit? dialog exits on the confirm button (Triangle in retail) and continues on
 *     the back button (Cross in retail).
 * The end of the game's choice (Circle starts Challenge Mode, Cross goes back in time) and the
 * cheat codes (the d-pad, Circle and Square) keep retail's buttons: they read the pad as it came.
 * The menus' button prompts show what the buttons do: the select prompts and Yes the confirm
 * button's glyph, the back prompts and No the back button's, Play Infobot Square's, Next and
 * Previous (and the Epilogue's page boxes) the d-pad's arms, which the fonts have no glyph for: they
 * are drawn into the fonts' free corner when each font is first sent to the GS (the Executive
 * Edition's codes and places, 0x1B right and 0x1D left, each a pentagon pointing at the pad's
 * centre, as the game's own d-pad prompts are).
 *
 * Elsewhere than the console none of it: the wraps call the game's C as it is. */
#include <stdint.h>
#include <stdio.h>

#include "openrac/console_buttons.h"
#include "openrac/guest.h"
#include "rac1.h"

#if !RAC1_OMIT(func_0021CE60)

/* The menus' pad words (D_0013CA40): pressed, pressed as is, pressed unmasked. */
#define PAD OPENRAC_DATA(RAC1_ADDR(0x0013CA40u))
#define PAD_WORDS 3
static const uint32_t pad_word[PAD_WORDS] = {0x1A4, 0x1B4, 0x1C4};

/* The game's button bits (pad.c: the report's two bytes, a set bit a pressed button). */
#define BUTTON_TRIANGLE 0x10u
#define BUTTON_CIRCLE 0x20u
#define BUTTON_CROSS 0x40u
#define BUTTON_SQUARE 0x80u
#define BUTTON_RIGHT 0x2000u
#define BUTTON_LEFT 0x8000u
#define BUTTON_FACES (BUTTON_CROSS | BUTTON_CIRCLE)

/* The freeze dialog's record (mode_freeze_info): its kind, 0 the hoverboard race's pause, 1 and 4
 * a minigame's Quit? (the ship's, a turret's); the game's mode (D_0015F6E8), 4 while one is up. */
#define FREEZE_KIND OPENRAC_DATA(RAC1_ADDR(0x00193400u))
#define FREEZE_RACE 0
#define FREEZE_QUIT 1
#define FREEZE_QUIT_TOO 4
#define GAME_MODE OPENRAC_DATA(RAC1_ADDR(0x0015F6E8u))
#define GAME_MODE_FREEZE 4

/* What the menus are given for a button: the menus' own (select on Cross, back on Triangle); a
 * vendor's (the same, and Triangle as itself); a question's (Yes on Circle); a list's with a Circle
 * action (Square's); a cycler's (Right and Left); the race dialog's (continue on Circle); a
 * minigame's Quit? (exit on Triangle, continue on Cross); or the buttons as they came. */
enum mapping {
    MAP_MENUS,
    MAP_VENDOR,
    MAP_QUESTION,
    MAP_CIRCLE_ACTION,
    MAP_CYCLER,
    MAP_RACE,
    MAP_QUIT,
    MAP_RETAIL
};

static struct {
    int depth;                /* the frames being run with the menus' buttons (a frame in a frame) */
    enum mapping how;         /* the frame's */
    uint32_t came[PAD_WORDS]; /* the words as the pad gave them */
} menus;

static uint32_t confirm_bit(void) {
    return openrac_console_confirm_button() == OPENRAC_CONFIRM_CIRCLE ? BUTTON_CIRCLE : BUTTON_CROSS;
}

static int on(void) {
    return openrac_console_confirm_button() != OPENRAC_CONFIRM_NONE;
}

static uint32_t mapped(uint32_t came, enum mapping how) {
    const uint32_t confirm = confirm_bit();
    const uint32_t back = BUTTON_FACES & ~confirm;
    uint32_t out = came & ~(BUTTON_FACES | BUTTON_TRIANGLE);
    switch (how) {
    case MAP_VENDOR:
        out |= came & BUTTON_TRIANGLE;
        /* fall through */
    case MAP_MENUS:
    case MAP_CIRCLE_ACTION:
    case MAP_RACE:
        out |= came & confirm ? BUTTON_CROSS : 0;
        out |= came & back ? BUTTON_TRIANGLE : 0;
        if (how == MAP_CIRCLE_ACTION) {
            out |= came & BUTTON_SQUARE ? BUTTON_CIRCLE : 0;
        } else if (how == MAP_RACE) {
            out |= came & back ? BUTTON_CIRCLE : 0;
        }
        return out;
    case MAP_QUESTION:
        out |= came & confirm ? BUTTON_CIRCLE : 0;
        out |= came & back ? BUTTON_TRIANGLE : 0;
        return out;
    case MAP_QUIT:
        out |= came & confirm ? BUTTON_TRIANGLE : 0;
        out |= came & back ? BUTTON_CROSS : 0;
        return out;
    case MAP_CYCLER:
        out |= came & BUTTON_RIGHT ? BUTTON_CROSS : 0;
        out |= came & BUTTON_LEFT ? BUTTON_CIRCLE : 0;
        out |= came & back ? BUTTON_TRIANGLE : 0;
        return out;
    case MAP_RETAIL:
        break;
    }
    return came;
}

static void begin(enum mapping how) {
    if (!on()) {
        return;
    }
    if (menus.depth++ > 0) {
        return;
    }
    menus.how = how;
    for (int i = 0; i < PAD_WORDS; ++i) {
        menus.came[i] = GREF(uint32_t, PAD + pad_word[i]);
        GREF(uint32_t, PAD + pad_word[i]) = mapped(menus.came[i], how);
    }
}

static void end(void) {
    if (!on() || menus.depth == 0 || --menus.depth > 0) {
        return;
    }
    for (int i = 0; i < PAD_WORDS; ++i) {
        GREF(uint32_t, PAD + pad_word[i]) = menus.came[i];
    }
}

/* One of the menus' screens with buttons of its own: its words are the mapping's, for its call. A
 * word the frame has changed since (the native saves' list up: no buttons) stays as it is. */
typedef struct {
    uint32_t were[PAD_WORDS];
} Held;

static Held hold(enum mapping how) {
    Held held;
    for (int i = 0; i < PAD_WORDS; ++i) {
        held.were[i] = GREF(uint32_t, PAD + pad_word[i]);
        if (menus.depth > 0 && held.were[i] == mapped(menus.came[i], menus.how)) {
            GREF(uint32_t, PAD + pad_word[i]) = mapped(menus.came[i], how);
        }
    }
    return held;
}

static void let_go(const Held* held) {
    for (int i = 0; i < PAD_WORDS; ++i) {
        GREF(uint32_t, PAD + pad_word[i]) = held->were[i];
    }
}

void rac1_menu_buttons_begin(void) {
    begin(MAP_MENUS);
}

void rac1_menu_buttons_end(void) {
    end();
}

/* Whether the freeze dialog up is a minigame's Quit?. */
static int quit_dialog(void) {
    const int kind = GREF(int, FREEZE_KIND);
    return GREF(int, GAME_MODE) == GAME_MODE_FREEZE && (kind == FREEZE_QUIT || kind == FREEZE_QUIT_TOO);
}

void rac1_menu_buttons_freeze_begin(void) {
    const int kind = GREF(int, FREEZE_KIND);
    begin(kind == FREEZE_RACE ? MAP_RACE : quit_dialog() ? MAP_QUIT : MAP_MENUS);
}

/* The menus' screens with buttons of their own. */
#define SCREEN_WITH(mapping, call)                                                                 \
    do {                                                                                           \
        Held held = hold(mapping);                                                                 \
        const int r = call;                                                                        \
        let_go(&held);                                                                             \
        return r;                                                                                  \
    } while (0)

/* DrawMapScreen: Circle plays the planet's Infobot. */
int func_0021CE60(gaddr screen) {
    SCREEN_WITH(MAP_CIRCLE_ACTION, func_0021CE60__game(screen));
}

/* handle_menu_action_buttons, the map's list of a planet: Circle plays its Infobot too. */
int func_002229B0(gaddr screen) {
    SCREEN_WITH(MAP_CIRCLE_ACTION, func_002229B0__game(screen));
}

/* Menu_BackInput, Quit Game's question at the title: Circle is Yes. */
int func_0021F7D0(gaddr screen) {
    SCREEN_WITH(MAP_QUESTION, func_0021F7D0__game(screen));
}

/* Menu_ConfirmPromptInput, a question's page: Circle is Yes. */
int func_00222B00(void) {
    SCREEN_WITH(MAP_QUESTION, func_00222B00__game());
}

/* handle_cyclic_menu_selection_input and update_menu_cycle_selection: Cross next, Circle back. */
int func_00222DB0(gaddr screen) {
    SCREEN_WITH(MAP_CYCLER, func_00222DB0__game(screen));
}

int func_00222E98(gaddr screen) {
    SCREEN_WITH(MAP_CYCLER, func_00222E98__game(screen));
}

/* process_global_state_flags, the end of the game's choice: Circle and Cross are two answers. */
int func_002232E0(void) {
    SCREEN_WITH(MAP_RETAIL, func_002232E0__game());
}

/* The level's pause menu's copies: pause_menu_entry_input (Quit Game's question) and the
 * question pages' Menu_GoBackWithFlag and Menu_GoNextWithFlag, Circle Yes in each; and the cheat
 * codes' entry (process_unlock_code_input), which reads Circle and Square as themselves. */
int func_L00_0027D3D8(gaddr screen) {
    SCREEN_WITH(MAP_QUESTION, func_L00_0027D3D8__game(screen));
}

int func_L00_00280708(void) {
    SCREEN_WITH(MAP_QUESTION, func_L00_00280708__game());
}

int func_L00_00280740(void) {
    SCREEN_WITH(MAP_QUESTION, func_L00_00280740__game());
}

void func_L00_00284410(void) {
    Held held = hold(MAP_RETAIL);
    func_L00_00284410__game();
    let_go(&held);
}

/* update_vendor_menu: a vendor's screens, buying with Cross, closing with Triangle. */
void func_L00_0029D988(void) {
    begin(MAP_VENDOR);
    func_L00_0029D988__game();
    end();
}

/* The prompts: the glyph each shows of a button, and what it becomes. */
#define GLYPH_CROSS 0x10u
#define GLYPH_CIRCLE 0x11u
#define GLYPH_TRIANGLE 0x12u
#define GLYPH_SQUARE 0x13u
#define GLYPH_RIGHT 0x1Bu
#define GLYPH_LEFT 0x1Du

enum becomes { TO_CONFIRM, TO_BACK, TO_SQUARE, TO_RIGHT, TO_LEFT };

static const struct {
    int id;
    uint8_t glyph;
    uint8_t becomes;
} prompts[] = {
    {0x4EDF, GLYPH_CROSS, TO_CONFIRM},  /* Toggle (the cheats) */
    {0x4EE0, GLYPH_TRIANGLE, TO_BACK},  /* Exit (the map's pages; a minigame's Quit?: Yes) */
    {0x4EEC, GLYPH_CROSS, TO_CONFIRM},  /* Equip */
    {0x4EEE, GLYPH_CROSS, TO_CONFIRM},  /* View Missions (the map) */
    {0x4EEF, GLYPH_CIRCLE, TO_SQUARE},  /* Play Infobot (the map) */
    {0x4F05, GLYPH_CROSS, TO_CONFIRM},  /* Select */
    {0x4F27, GLYPH_CROSS, TO_CONFIRM},  /* Select file */
    {0x4F58, GLYPH_CROSS, TO_CONFIRM},  /* to view missions */
    {0x4F70, GLYPH_TRIANGLE, TO_BACK},  /* Local Map */
    {0x4F71, GLYPH_CROSS, TO_CONFIRM},  /* Blast Off (the ship's map) */
    {0x4FA8, GLYPH_TRIANGLE, TO_BACK},  /* Go back? */
    {0x5089, GLYPH_CROSS, TO_CONFIRM},  /* Play Movie (the Goodies) */
    {0x508A, GLYPH_CROSS, TO_RIGHT},    /* Next (the Goodies' movies) */
    {0x508B, GLYPH_CIRCLE, TO_LEFT},    /* Previous */
    {0x5091, GLYPH_CROSS, TO_CONFIRM},  /* Play Ad */
    {0x5238, GLYPH_TRIANGLE, TO_BACK},  /* Back (a vendor) */
    {0x5239, GLYPH_CROSS, TO_CONFIRM},  /* Buy (a vendor) */
    {0x524D, GLYPH_CROSS, TO_CONFIRM},  /* Quit (the race's pause) */
    {0x524E, GLYPH_CIRCLE, TO_BACK},    /* Continue (the race's pause) */
    {0x524F, GLYPH_CROSS, TO_CONFIRM},  /* Continue (a freeze dialog; a minigame's Quit?: No) */
    {0x5250, GLYPH_TRIANGLE, TO_BACK},  /* No */
    {0x5253, GLYPH_CROSS, TO_CONFIRM},  /* Yes */
    {0x5254, GLYPH_CIRCLE, TO_CONFIRM}, /* Yes */
};
#define PROMPTS ((int)(sizeof prompts / sizeof prompts[0]))
/* A prompt's copy, with its glyphs changed: the game's text, and the copy made of it. */
#define PROMPT_ROOM 0x100u
static struct {
    gaddr text;
    gaddr copy;
    int quit; /* made for a minigame's Quit? */
} copies[sizeof prompts / sizeof prompts[0]];

static uint8_t glyph_for(uint8_t becomes) {
    const int circle = openrac_console_confirm_button() == OPENRAC_CONFIRM_CIRCLE;
    switch (becomes) {
    case TO_CONFIRM:
        return circle ? GLYPH_CIRCLE : GLYPH_CROSS;
    case TO_BACK:
        return circle ? GLYPH_CROSS : GLYPH_CIRCLE;
    case TO_SQUARE:
        return GLYPH_SQUARE;
    case TO_RIGHT:
        return GLYPH_RIGHT;
    default:
        return GLYPH_LEFT;
    }
}

gaddr rac1_menu_buttons_text(int id, gaddr text) {
    if (!on() || text == 0) {
        return text;
    }
    for (int n = 0; n < PROMPTS; ++n) {
        if (prompts[n].id != id) {
            continue;
        }
        const int quit = quit_dialog() && (id == 0x4EE0 || id == 0x524F);
        if (copies[n].text == text && copies[n].quit == quit && copies[n].copy != 0) {
            return copies[n].copy; /* the language's text it was made of */
        }
        uint32_t length = 0;
        while (length < PROMPT_ROOM && GREF(uint8_t, text + length) != 0) {
            ++length;
        }
        if (length >= PROMPT_ROOM) {
            return text;
        }
        if (copies[n].copy == 0) {
            copies[n].copy = openrac_guest_static(PROMPT_ROOM);
        }
        uint8_t becomes = prompts[n].becomes;
        if (quit) {
            becomes = id == 0x4EE0 ? TO_CONFIRM : TO_BACK; /* Exit is the Yes, Continue the No */
        }
        const uint8_t to = glyph_for(becomes);
        for (uint32_t i = 0; i <= length; ++i) {
            const uint8_t c = GREF(uint8_t, text + i);
            GREF(uint8_t, copies[n].copy + i) = c == prompts[n].glyph ? to : c;
        }
        copies[n].text = text;
        copies[n].quit = quit;
        return copies[n].copy;
    }
    return text;
}

/* The Epilogue's page boxes (func_00222FA8) print a glyph by their arrow, from 2-byte strings of
 * the game's: Cross by the next page's, Circle by the previous page's. They show the d-pad's arms
 * for the call. */
#define PAGE_GLYPH_NEXT OPENRAC_DATA(RAC1_ADDR(0x001603F0u))
#define PAGE_GLYPH_PREVIOUS OPENRAC_DATA(RAC1_ADDR(0x001603F8u))

int func_00222FA8(gaddr box) {
    if (!on()) {
        return func_00222FA8__game(box);
    }
    const uint8_t next = GREF(uint8_t, PAGE_GLYPH_NEXT);
    const uint8_t previous = GREF(uint8_t, PAGE_GLYPH_PREVIOUS);
    GREF(uint8_t, PAGE_GLYPH_NEXT) = GLYPH_RIGHT;
    GREF(uint8_t, PAGE_GLYPH_PREVIOUS) = GLYPH_LEFT;
    const int r = func_00222FA8__game(box);
    GREF(uint8_t, PAGE_GLYPH_NEXT) = next;
    GREF(uint8_t, PAGE_GLYPH_PREVIOUS) = previous;
    return r;
}

/* The d-pad's arms in the menu fonts (effect textures 1 normal, 2 small, 3 large: 256 x 128, 8-bit,
 * one 24 x 16 cell a glyph), in the style of the game's own button glyphs: a pentagon whose point
 * faces the pad's centre, a dark face with a rim lit from the top left. The fonts' corner at u
 * 0xD0-0xFF, v 0x00-0x4F is unused and transparent, and codes 0x1A-0x1F have no glyph. */
#define EFFECT_DEFINITIONS OPENRAC_DATA(RAC1_ADDR(0x0018D540u)) /* {tex0, texels, palette, w, h} */
#define EFFECT_PAYLOAD GREF(uint32_t, OPENRAC_DATA(RAC1_ADDR(0x0015F560u)))
#define FONT_FIRST 1
#define FONT_LAST 3
#define FONT_WIDTH_LOG2 8
#define FONT_HEIGHT_LOG2 7
#define FONT_WIDTH 256
static const gaddr font_metrics[3] = {RAC1_ADDR(0x001DF3D0u), RAC1_ADDR(0x001DF770u),
                                      RAC1_ADDR(0x001DFB10u)};
#define CELL_W 24
#define CELL_H 16
/* The arm's box, at ARM_X, ARM_Y in the cell: centred on the face buttons' ink (x 2..17 of their
 * cells), so an arm takes a face button's place in a prompt, with its advance and top. */
#define ARM 13
#define ARM_X 3
#define ARM_Y 1
enum { ARM_UP, ARM_RIGHT, ARM_DOWN, ARM_LEFT };
static const struct {
    uint8_t code, u, v, arm;
} arms[] = {{GLYPH_RIGHT, 0xE8, 0x00, ARM_RIGHT}, {GLYPH_LEFT, 0xE8, 0x10, ARM_LEFT}};

/* Whether (x, y) of the arm's box is the arm: the down arm is a square with a roof pointing up,
 * and the others are it turned. */
static int in_arm(int arm, int x, int y) {
    const int last = ARM - 1;
    if (x < 0 || y < 0 || x > last || y > last) {
        return 0;
    }
    int dx = x, dy = y; /* the point of the down arm */
    if (arm == ARM_UP) {
        dy = last - y;
    } else if (arm == ARM_RIGHT) {
        dx = y;
        dy = x;
    } else if (arm == ARM_LEFT) {
        dx = y;
        dy = last - x;
    }
    const int half = ARM / 2;
    return dy > half || (dx > half ? dx - half : half - dx) <= dy;
}

/* The palette's opaque grey nearest LEVEL (the GS reads the 8-bit palette with bits 3 and 4 of the
 * index swapped: CSM1). */
static uint8_t nearest_grey(gaddr palette, int level) {
    int best = 0;
    int best_d = -1;
    for (int i = 0; i < 256; ++i) {
        const int slot = (i & 0xE7) | ((i & 0x08) << 1) | ((i & 0x10) >> 1);
        const gaddr c = palette + 4u * (uint32_t)slot;
        const int r = GREF(uint8_t, c), g = GREF(uint8_t, c + 1), b = GREF(uint8_t, c + 2);
        const int max = r > g ? (r > b ? r : b) : (g > b ? g : b);
        const int min = r < g ? (r < b ? r : b) : (g < b ? g : b);
        if (GREF(uint8_t, c + 3) < 0x70 || max - min > 4) {
            continue;
        }
        const int d = (r - level) * (r - level) + (g - level) * (g - level) + (b - level) * (b - level);
        if (best_d < 0 || d < best_d) {
            best = i;
            best_d = d;
        }
    }
    return (uint8_t)best;
}

static void draw_arm(gaddr texels, gaddr palette, int n) {
    /* The face buttons' own levels: the face, its light and shade, the rim lit and dark. */
    const uint8_t face = nearest_grey(palette, 46), light = nearest_grey(palette, 75),
                  shade = nearest_grey(palette, 32), rim_lit = nearest_grey(palette, 100),
                  rim_dark = nearest_grey(palette, 22);
    const int arm = arms[n].arm;
    for (int y = 0; y < ARM; ++y) {
        for (int x = 0; x < ARM; ++x) {
            if (!in_arm(arm, x, y)) {
                continue;
            }
            uint8_t colour = face;
            if (!in_arm(arm, x - 1, y) || !in_arm(arm, x, y - 1)) {
                colour = rim_lit;
            } else if (!in_arm(arm, x + 1, y) || !in_arm(arm, x, y + 1)) {
                colour = rim_dark;
            } else if (!in_arm(arm, x - 1, y - 1) || !in_arm(arm, x - 2, y) || !in_arm(arm, x, y - 2)) {
                colour = light;
            } else if (!in_arm(arm, x + 1, y + 1) || !in_arm(arm, x + 2, y) || !in_arm(arm, x, y + 2)) {
                colour = shade;
            }
            const uint32_t u = arms[n].u + ARM_X + (uint32_t)x, v = arms[n].v + ARM_Y + (uint32_t)y;
            GREF(uint8_t, texels + v * FONT_WIDTH + u) = colour;
        }
    }
}

static void draw_arms(int font) {
    const gaddr definition = EFFECT_DEFINITIONS + 16u * (uint32_t)font;
    if (GREF(int16_t, definition + 12) != FONT_WIDTH_LOG2 ||
        GREF(int16_t, definition + 14) != FONT_HEIGHT_LOG2) {
        return;
    }
    const gaddr texels = EFFECT_PAYLOAD + 16u * GREF(uint16_t, definition + 8);
    const gaddr palette = EFFECT_PAYLOAD + 16u * GREF(uint16_t, definition + 10);
    const gaddr metrics = OPENRAC_DATA(font_metrics[font - FONT_FIRST]);
    const uint8_t blank = GREF(uint8_t, texels + FONT_WIDTH - 1);
    for (int n = 0; n < (int)(sizeof arms / sizeof arms[0]); ++n) {
        int empty = 1;
        for (int y = 0; y < CELL_H && empty; ++y) {
            for (int x = 0; x < CELL_W; ++x) {
                const uint32_t at = (arms[n].v + (uint32_t)y) * FONT_WIDTH + arms[n].u + (uint32_t)x;
                if (GREF(uint8_t, texels + at) != blank) {
                    empty = 0;
                    break;
                }
            }
        }
        if (!empty) {
            fprintf(stderr, "[warn] menu buttons: font %d has a glyph where the d-pad's goes\n", font);
            continue;
        }
        draw_arm(texels, palette, n);
        const gaddr glyph = metrics + 4u * arms[n].code;
        const gaddr cross = metrics + 4u * GLYPH_CROSS;
        GREF(uint8_t, glyph) = arms[n].u;
        GREF(uint8_t, glyph + 1) = arms[n].v;
        GREF(uint8_t, glyph + 2) = GREF(uint8_t, cross + 2);
        GREF(uint8_t, glyph + 3) = GREF(uint8_t, cross + 3);
    }
}

/* GetEffectTex: a menu font is sent to the GS the first time it is asked for (its TEX0 is still 0),
 * from the level's or the title's texture payload; the arms go into it first. */
unsigned long long func_001F4868(int index) {
    if (on() && index >= FONT_FIRST && index <= FONT_LAST &&
        GREF(uint64_t, EFFECT_DEFINITIONS + 16u * (uint32_t)index) == 0) {
        draw_arms(index);
    }
    return func_001F4868__game(index);
}

#else

void rac1_menu_buttons_begin(void) {}
void rac1_menu_buttons_end(void) {}
void rac1_menu_buttons_freeze_begin(void) {}
gaddr rac1_menu_buttons_text(int id, gaddr text) {
    (void)id;
    return text;
}

#endif /* !RAC1_OMIT(func_0021CE60) */
