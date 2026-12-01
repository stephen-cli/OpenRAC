/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 the OpenRAC contributors */

/* Going Commando's current body and equipped mobys for the hero shadow rig. */
#ifndef OPENRAC_RAC2_HERO_ATTACHMENTS_H
#define OPENRAC_RAC2_HERO_ATTACHMENTS_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The hero state's layout, from SpawnHeroItemMobies and update_hero_item_mobys (seen in game
 * code): the body pointer at +0x2290 ends after all of the item slots; seven 0x50-byte slots
 * start at +0x1220, each with up to three moby pointers at its start and a byte at +0x1A that
 * marks a detached item. A moby's record is 0x100 bytes and its signed state at +0x20 marks freed
 * entries. */
enum {
    RAC2_HERO_BODY = 0x2290,
    RAC2_HERO_SLOT_FIRST = 0x1220,
    RAC2_HERO_SLOT_SIZE = 0x50,
    RAC2_HERO_SLOT_DETACHED = 0x1A,
    RAC2_HERO_SLOTS = 7,
    RAC2_HERO_SLOT_MOBYS = 3,
    RAC2_HERO_MOBY_SIZE = 0x100,
    RAC2_HERO_MOBY_STATE = 0x20
};

/* What the shadow rig reads of the hero state: the body's moby and each slot's, 0 where the
 * pointer names no live moby. */
typedef struct rac2_hero_rig {
    uint32_t body;
    uint32_t mobys[RAC2_HERO_SLOTS][RAC2_HERO_SLOT_MOBYS];
    uint8_t detached[RAC2_HERO_SLOTS];
} rac2_hero_rig;

/* Whether a whole moby record at `address` lies in game memory of `size` bytes; its state may be
 * read then. */
static inline int rac2_hero_moby_whole(uint32_t address, size_t size) {
    return address && address <= size && size - address >= RAC2_HERO_MOBY_SIZE;
}

/* How many of a slot's pointers attach mobys: only the armour and pack/accessory slots attach
 * secondary ones. */
static inline unsigned rac2_hero_slot_parts(unsigned slot) {
    return slot == 1 || slot == 3 || slot == 4 ? RAC2_HERO_SLOT_MOBYS : 1;
}

/* Appends one live moby when the caller has room. */
static inline unsigned rac2_append_hero_moby(
    uint32_t address, uint32_t* addresses, unsigned count
) {
    if (!address) {
        return count;
    }

    for (unsigned i = 0; i < count; ++i) {
        /* Shared pointers in the item slots describe the same caster. */
        if (addresses[i] == address) {
            return count;
        }
    }

    addresses[count] = address;
    return count + 1;
}

/* Writes the live body first and then its attached equipment, up to capacity. */
static inline unsigned rac2_hero_attachment_list(
    const rac2_hero_rig* rig, uint32_t* addresses, unsigned capacity
) {
    if (!rig || !addresses || !capacity) {
        return 0;
    }

    unsigned count = rac2_append_hero_moby(rig->body, addresses, 0);
    /* Without a live body, an item must not become the projection's anchor. */
    if (!count) {
        return 0;
    }

    for (unsigned slot = 0; slot < RAC2_HERO_SLOTS && count < capacity; ++slot) {
        /* A thrown item stays in its slot until it returns to the hero's joint. */
        if (rig->detached[slot]) {
            continue;
        }

        const unsigned parts = rac2_hero_slot_parts(slot);
        for (unsigned part = 0; part < parts && count < capacity; ++part) {
            count = rac2_append_hero_moby(rig->mobys[slot][part], addresses, count);
        }
    }

    return count;
}

/* The moby a pointer field of memory in a row names, 0 for none that is whole and live. */
static inline uint32_t rac2_hero_moby_at(const uint8_t* ram, size_t size, size_t field) {
    uint32_t address;
    memcpy(&address, ram + field, sizeof(address));
    if (!rac2_hero_moby_whole(address, size) || ram[address + RAC2_HERO_MOBY_STATE] >= 0x80u) {
        return 0;
    }
    return address;
}

/* The same from memory in a row: `ram` is a snapshot whose words are in the host's order; `hero`
 * is the hero state's address within it. */
static inline unsigned rac2_hero_attachments(
    const uint8_t* ram, size_t size, uint32_t hero, uint32_t* addresses, unsigned capacity
) {
    if (!ram || !addresses || !capacity || !hero || hero > size
        || size - hero < RAC2_HERO_BODY + sizeof(uint32_t)) {
        return 0;
    }

    rac2_hero_rig rig;
    rig.body = rac2_hero_moby_at(ram, size, hero + RAC2_HERO_BODY);
    for (unsigned slot = 0; slot < RAC2_HERO_SLOTS; ++slot) {
        const size_t at = hero + RAC2_HERO_SLOT_FIRST + slot * RAC2_HERO_SLOT_SIZE;
        rig.detached[slot] = ram[at + RAC2_HERO_SLOT_DETACHED];
        for (unsigned part = 0; part < RAC2_HERO_SLOT_MOBYS; ++part) {
            rig.mobys[slot][part] = rac2_hero_moby_at(ram, size, at + part * sizeof(uint32_t));
        }
    }

    return rac2_hero_attachment_list(&rig, addresses, capacity);
}

#endif
