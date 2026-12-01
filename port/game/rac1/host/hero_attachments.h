/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * RAC1 shadow-rig extraction, shared by the host callback and synthetic tests.
 * Layout comes from level_hero_attach.c, HeroAttachState and HeroAttachSlot (seen in game code).
 */
#ifndef OPENRAC_RAC1_HERO_ATTACHMENTS_H
#define OPENRAC_RAC1_HERO_ATTACHMENTS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* HeroAttachState, as offsets from the hero state (seen in game code: level_hero_attach.c): it
 * ends its body pointer at 0x2084; seven 0x50-byte slots start at 0x1070, each with a byte at
 * +0x3A that marks detached equipment and its primary, secondary and auxiliary mobys at +0x20,
 * +0x24 and +0x2C. */
enum {
    OPENRAC_RAC1_HERO_STATE_SIZE = 0x2084,
    OPENRAC_RAC1_HERO_BODY = 0x2080,
    OPENRAC_RAC1_HERO_SLOT_FIRST = 0x1070,
    OPENRAC_RAC1_HERO_SLOT_SIZE = 0x50,
    OPENRAC_RAC1_HERO_SLOT_DETACHED = 0x3A,
    OPENRAC_RAC1_HERO_SLOT_PRIMARY = 0x20,
    OPENRAC_RAC1_HERO_SLOT_SECONDARY = 0x24,
    OPENRAC_RAC1_HERO_SLOT_AUXILIARY = 0x2C,
    OPENRAC_RAC1_HERO_SLOTS = 7,
    OPENRAC_RAC1_HERO_SLOT_MOBYS = 3
};

/* What the shadow rig reads of the hero state: the body's moby and each slot's. */
typedef struct openrac_rac1_hero_rig {
    uint32_t body;
    uint32_t mobys[OPENRAC_RAC1_HERO_SLOTS][OPENRAC_RAC1_HERO_SLOT_MOBYS];
    uint8_t detached[OPENRAC_RAC1_HERO_SLOTS];
} openrac_rac1_hero_rig;

/* Writes the body first, then unique attached equipment addresses. Zero means invalid state.
 * `size` is the game memory's; detached slots and mobys out of its range are excluded. The result
 * never exceeds capacity. */
unsigned openrac_rac1_hero_attachment_list(
    const openrac_rac1_hero_rig* rig, size_t size, uint32_t* addresses, unsigned capacity
);

/* The same from memory in a row: `ram` is a stable frame snapshot whose words are in the host's
 * order; `hero` is the version's hero-state address within it. */
unsigned openrac_rac1_hero_attachments(
    const uint8_t* ram, size_t size, uint32_t hero, uint32_t* addresses, unsigned capacity
);

#ifdef __cplusplus
}
#endif
#endif
