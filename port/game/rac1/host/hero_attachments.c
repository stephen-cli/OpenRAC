/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * RAC1 body and equipped mobys for the separate hero shadow map.
 */
#include "hero_attachments.h"

#include <string.h>

/* Reads a game pointer without alignment assumptions; callers validate the complete hero state. */
static uint32_t address_at(const uint8_t* ram, size_t offset) {
    uint32_t address;
    memcpy(&address, ram + offset, sizeof(address));
    return address;
}

/* Appends a unique, complete moby record while retaining body-first order. */
static unsigned append(
    uint32_t* addresses, unsigned count, unsigned capacity, uint32_t address, size_t size
) {
    /* A moby record occupies 0x100 bytes (seen in game code: HeroAttachMoby). */
    if (!address || address > size || size - address < 0x100 || count >= capacity) {
        return count;
    }

    for (unsigned i = 0; i < count; ++i) {
        /* Reused slot pointers must not submit a caster twice. */
        if (addresses[i] == address) {
            return count;
        }
    }

    addresses[count] = address;
    return count + 1;
}

unsigned openrac_rac1_hero_attachment_list(
    const openrac_rac1_hero_rig* rig, size_t size, uint32_t* addresses, unsigned capacity
) {
    if (!rig || !addresses || !capacity) {
        return 0;
    }

    unsigned count = append(addresses, 0, capacity, rig->body, size);
    /* Equipment without a live hero must not move the shadow projection to an unrelated object. */
    if (!count) {
        return 0;
    }

    for (unsigned slot = 0; slot < OPENRAC_RAC1_HERO_SLOTS; ++slot) {
        /* Thrown equipment resumes independent world casting until attached again. */
        if (rig->detached[slot]) {
            continue;
        }

        for (unsigned i = 0; i < OPENRAC_RAC1_HERO_SLOT_MOBYS; ++i) {
            count = append(addresses, count, capacity, rig->mobys[slot][i], size);
        }
    }

    return count;
}

unsigned openrac_rac1_hero_attachments(
    const uint8_t* ram, size_t size, uint32_t hero, uint32_t* addresses, unsigned capacity
) {
    if (!ram || !addresses || !capacity || !hero || hero > size
        || size - hero < OPENRAC_RAC1_HERO_STATE_SIZE) {
        return 0;
    }

    static const unsigned mobys[OPENRAC_RAC1_HERO_SLOT_MOBYS] = {
        OPENRAC_RAC1_HERO_SLOT_PRIMARY,
        OPENRAC_RAC1_HERO_SLOT_SECONDARY,
        OPENRAC_RAC1_HERO_SLOT_AUXILIARY
    };
    openrac_rac1_hero_rig rig;
    rig.body = address_at(ram, hero + OPENRAC_RAC1_HERO_BODY);
    for (unsigned slot = 0; slot < OPENRAC_RAC1_HERO_SLOTS; ++slot) {
        const size_t at = hero + OPENRAC_RAC1_HERO_SLOT_FIRST + slot * OPENRAC_RAC1_HERO_SLOT_SIZE;
        rig.detached[slot] = ram[at + OPENRAC_RAC1_HERO_SLOT_DETACHED];
        for (unsigned i = 0; i < OPENRAC_RAC1_HERO_SLOT_MOBYS; ++i) {
            rig.mobys[slot][i] = address_at(ram, at + mobys[i]);
        }
    }

    return openrac_rac1_hero_attachment_list(&rig, size, addresses, capacity);
}
