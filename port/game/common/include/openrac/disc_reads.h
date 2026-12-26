/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * A disc read made in the background (lib/disc_reads.cpp), for the sound library's stream-safe
 * reads (lib/snd.c): on the PS2 the IOP reads while the game goes on, and a game waits for the
 * read's end across frames (R&C1's vendor opens over the read of its models). Made on the game's
 * thread, the read stood the game still for its whole length (a vendor's first opening: 0.12 s
 * of disc on the console, more with streams reading). One read at a time; game memory is written
 * on the game's thread only, when the read is taken. */
#ifndef OPENRAC_DISC_READS_H
#define OPENRAC_DISC_READS_H

#ifdef __cplusplus
extern "C" {
#endif

/* COUNT sectors from SECTOR on into host memory, as sceCdRead reads them (patches and mods'
 * sectors included): lib/cdvd.c. 1 when read. One thread at a time: the game's thread waits for
 * a read in the background before its own (openrac_snd_land_read). */
int openrac_cdvd_read_host(unsigned int sector, unsigned int count, unsigned char* out);

/* Starts reading COUNT sectors from SECTOR on in the background. 0 when it cannot (a read is
 * running, or no memory): the caller reads at once instead. */
int openrac_disc_read_start(unsigned int sector, unsigned int count);

/* Whether a read was started and not yet taken, and whether it is still reading. */
int openrac_disc_read_active(void);
int openrac_disc_read_busy(void);

/* The read's bytes (waiting for its end), with whether it read and how many bytes; NULL when no
 * read was started. Valid until openrac_disc_read_release. */
const unsigned char* openrac_disc_read_take(int* ok, unsigned int* size);

/* Gives the taken read's memory back. */
void openrac_disc_read_release(void);

/* Whether the sound library's stream-safe reads go to the background (lib/snd.c): switched on by a
 * game whose callers all wait for the read's end (R&C1: rac1/host/boot.c). */
void openrac_snd_background_reads(int on);

/* A read in the background brought to its end: its bytes into game memory and its callback owed
 * (lib/snd.c). Called before any other disc read (lib/cdvd.c). */
void openrac_snd_land_read(void);

#ifdef __cplusplus
}
#endif

#endif
