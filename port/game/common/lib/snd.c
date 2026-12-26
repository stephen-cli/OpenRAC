/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The sound library (989snd), replaced at its API: the cleanest cut, since
 * everything below it ran on the IOP (docs/port/RAC1_PAL_SURVEY.md, section
 * 8). Banks and sounds go to the port's sound engine (openrac/sound_engine.h);
 * the sounds a game sends in its command batch are taken by that game's flush.
 * VAG streams (music, speech) are read from the disc and played by the same
 * engine; movie sound is the movie player's. Disc reads made through the library's
 * stream-safe calls go to the disc replacement. */
#include <stdio.h>
#include <stdlib.h>

#include "openrac/disc_reads.h"
#include "openrac/game_host.h"
#include "openrac/game_lib.h"
#include "openrac/guest.h"
#include "openrac/host_env.h"
#include "openrac/sound_engine.h"

/* OPENRAC_SOUND_LOG (as the command flush, rac1/host/hand.c): the stops and the still-playing
 * questions, which go to the engine directly rather than through the batch, on stderr too. */
static int sound_log(void) {
    static int on = -1;
    if (on < 0) {
        on = openrac_env_string("OPENRAC_SOUND_LOG") != NULL;
    }
    return on;
}

int openrac_lib_snd_StartSoundSystem(void) {
    return 0;
} /* snd_StartSoundSystem */

/* The disc read of snd_StreamSafeCdRead and the callback the game gave for its end
 * (snd_StreamSafeCdCallback). The callback is called with 1 (done) at a command flush after the
 * read's end, as the IOP's answer reaches the EE after the call has returned (the game marks the
 * read as running only once it has). Where a game switches it on, the read runs in the
 * background (openrac/disc_reads.h) and the game goes on meanwhile, as on the PS2; elsewhere it
 * is done at once. */
static gaddr cd_callback;
static int cd_done_pending;
static int background_reads;
static gaddr read_into;  /* the background read's destination in game memory */
static int read_error;   /* its error, for snd_StreamSafeCdGetError */

void openrac_snd_background_reads(int on) {
    background_reads = on;
}

/* A background read's bytes into game memory, once it has ended (with `wait`, waiting for that),
 * and its callback owed. 1 while it is still reading. */
static int land_read(int wait) {
    int ok = 0;
    unsigned int size = 0;
    const unsigned char* bytes;
    if (!openrac_disc_read_active() || (!wait && openrac_disc_read_busy())) {
        return openrac_disc_read_active();
    }
    bytes = openrac_disc_read_take(&ok, &size);
    if (ok) {
        openrac_guest_import(read_into, bytes, size);
    }
    openrac_disc_read_release();
    read_error = ok ? 0 : 0x32;
    cd_done_pending = ok;
    return 0;
}

void openrac_snd_land_read(void) {
    land_read(1);
}

/* The time-remaining questions asked before the stream's header was read
 * (snd_GetVAGStreamTimeRemaining_CB): answered at a later command flush, in the order asked,
 * as the IOP's answers reach the EE after the call has returned. The header is read on the
 * stream's reader thread, and waiting for it on the game's thread was a hitch of up to a third
 * of a second. */
typedef struct {
    int stream;
    gaddr callback;
    int argument;
} RemainingQuestion;

enum { kRemainingQuestions = 128 };
static RemainingQuestion remaining_questions[kRemainingQuestions];
static int remaining_asked;

static void answer_remaining(const RemainingQuestion* q) {
    GFN(void (*)(int, long long), q->callback)(
        openrac_stream_remaining_ms((uint32_t)q->stream), (long long)q->argument
    );
}

/* The questions whose answers are known, from the first on: one that is not yet holds the
 * ones behind it. */
static void answer_known_remaining(void) {
    int answered = 0;
    while (answered < remaining_asked
           && openrac_stream_remaining_known((uint32_t)remaining_questions[answered].stream)) {
        answer_remaining(&remaining_questions[answered]);
        ++answered;
    }
    for (int i = answered; i < remaining_asked; ++i) {
        remaining_questions[i - answered] = remaining_questions[i];
    }
    remaining_asked -= answered;
}

int openrac_lib_snd_FlushSoundCommands(void) {
    land_read(0);
    if (cd_done_pending && cd_callback != 0) {
        cd_done_pending = 0;
        GFN(void (*)(int), cd_callback)(1);
    }
    answer_known_remaining();
    return 0;
} /* snd_FlushSoundCommands */

unsigned int openrac_lib_snd_BankLoadByLoc(int sector, int offset) { /* snd_BankLoadByLoc */
    return openrac_sound_load_bank_from_disc((uint32_t)sector, (uint32_t)offset);
}

/* snd_BankLoadFromEE_CB(bank, callback, argument): a bank in EE memory, loaded at once; the
 * callback is told, as the IOP's answer would: callback(handle, argument). */
#if defined(OPENRAC_MIRRORED_MEMORY)
/* The bank file at `at`, `available` bytes of memory from there on, loaded: game memory is not the
 * file's bytes in a row (guest.h), so the file is copied out, as long as its header says
 * ({u32 type, u32 count, {u32 offset, u32 size}[count]}; the engine checks the header itself). */
static unsigned int load_bank_at(gaddr at, uint32_t available) {
    uint32_t count = available >= 8 ? openrac_guest_u32(at + 4) : 0;
    if (count > 8 || available < 8 + count * 8) {
        count = 0;
    }
    uint64_t end = 8;
    for (uint32_t i = 0; i < count; i++) {
        const uint64_t part = (uint64_t)openrac_guest_u32(at + 8 + i * 8)
                              + openrac_guest_u32(at + 12 + i * 8);
        end = part > end ? part : end;
    }
    if (end > available) {
        end = available;
    }
    void* file = malloc((size_t)end);
    if (file == NULL) {
        return 0;
    }
    openrac_guest_export(file, at, (size_t)end);
    const unsigned int handle = openrac_sound_load_bank(file, (size_t)end);
    free(file);
    return handle;
}
#else
static unsigned int load_bank_at(gaddr at, uint32_t available) {
    return openrac_sound_load_bank(G(at), available);
}
#endif

void openrac_lib_snd_BankLoadFromEE_CB(int bank, int callback, long long argument) {
    const gaddr at = openrac_guest_ram_address((gaddr)bank);
    const unsigned int handle = bank != 0 && at < openrac_guest_ram_size
                                    ? load_bank_at(at, openrac_guest_ram_size - at)
                                    : 0;
    if (callback != 0) {
        GFN(void (*)(int, long long), (gaddr)callback)((int)handle, argument);
    }
} /* snd_BankLoadFromEE_CB */

void openrac_lib_snd_ResolveBankXREFS(void) {} /* snd_ResolveBankXREFS */

void openrac_lib_snd_UnloadBank(int bank) {
    openrac_sound_unload_bank((uint32_t)bank);
} /* snd_UnloadBank */

void openrac_lib_snd_SetMasterVolume(int which, int volume) {
    if (sound_log()) {
        fprintf(stderr, "[debug] sound master %d = %#x\n", which, (unsigned)volume);
    }
    openrac_sound_set_master_volume(which, volume);
} /* snd_SetMasterVolume */

void openrac_lib_snd_SetPlaybackMode(int mode) {
    (void)mode;
} /* snd_SetPlaybackMode */

void openrac_lib_snd_StopAllSounds(void) {
    openrac_sound_stop_all();
} /* snd_StopAllSounds */

void openrac_lib_snd_PauseAllSoundsInGroup(int group) {
    openrac_sound_pause_groups((uint32_t)group);
} /* snd_PauseAllSoundsInGroup */

void openrac_lib_snd_ContinueAllSoundsInGroup(int group) {
    openrac_sound_continue_groups((uint32_t)group);
} /* snd_ContinueAllSoundsInGroup */

/* snd_SoundIsStillPlaying_CB(handle, callback, argument): callback(handle) while it plays,
 * callback(0) once it has ended (a stream when stopped). */
void openrac_lib_snd_SoundIsStillPlaying_CB(int a, int b, int c) {
    if (b != 0) {
        const int live = openrac_stream_live((uint32_t)a) || openrac_sound_playing((uint32_t)a);
        if (sound_log()) {
            fprintf(stderr, "[debug] sound still playing %#x -> %d\n", (unsigned)a, live);
        }
        GFN(void (*)(int, long long), (gaddr)b)(live ? a : 0, (long long)c);
    }
} /* snd_SoundIsStillPlaying_CB */

void openrac_lib_snd_reset_state_and_flush_commands(void) {
} /* snd_reset_state_and_flush_commands */

int openrac_lib_snd_InitVAGStreamingEx(int a, int b, int c, int d) {
    (void)a;
    (void)b;
    (void)c;
    (void)d;
    /* Native streams allocate their buffers when played. Report readiness
     * so the game installs its stream-safe CD completion callback. */
    return 1;
} /* snd_InitVAGStreamingEx */

void openrac_lib_snd_StopAllStreams(void) {
    openrac_stream_stop(0);
} /* snd_StopAllStreams */

/* snd_StopSound(handle): a sound or a stream ends. */
void openrac_lib_snd_StopSound(int handle) {
    if (sound_log()) {
        fprintf(stderr, "[debug] sound stop %#x (%s)\n", (unsigned)handle,
                handle == 0 ? "none" : openrac_sound_playing((uint32_t)handle) ? "playing" : "not playing");
    }
    if (handle != 0) {
        if (openrac_stream_live((uint32_t)handle)) {
            openrac_stream_stop((uint32_t)handle);
        } else {
            openrac_sound_stop((uint32_t)handle);
        }
    }
} /* snd_StopSound */

/* snd_PlayVAGStreamByLocEx_CB(sector, 0, 0, 0, volume, pan, group, queue on, flags, callback,
 * argument), as RAC1's music and speech call it: a stream starts (or is queued behind the live
 * stream `queue on`); the callback gets its handle, as the IOP's answer would. Flags: 1 paused,
 * 4 loop. */
void openrac_lib_snd_PlayVAGStreamByLocEx_CB(
    int a, int b, int c, int d, int e, int f, int g, int h, int i, int j, long long k
) {
    (void)b;
    (void)c;
    (void)d;
    (void)f;
    const uint32_t handle = openrac_stream_play((uint32_t)a, e, g, (uint32_t)h, (uint32_t)i);
    if (sound_log()) {
        fprintf(
            stderr,
            "[debug] sound stream %#x: sector %#x volume %#x group %d after %#x flags %#x\n",
            handle,
            (unsigned)a,
            (unsigned)e,
            g,
            (unsigned)h,
            (unsigned)i
        );
    }
    if (j != 0) {
        GFN(void (*)(int, long long), (gaddr)j)((int)handle, k);
    }
} /* snd_PlayVAGStreamByLocEx_CB */

/* A stream of two mono files: the right channel's and the left's (Going Commando's music). */
void openrac_lib_snd_PlayVAGStreamStereo_CB(
    int right,
    int left,
    int volume,
    int group,
    int queue_on,
    int flags,
    int callback,
    long long argument
) {
    const uint32_t handle = openrac_stream_play_stereo(
        (uint32_t)right, (uint32_t)left, volume, group, (uint32_t)queue_on, (uint32_t)flags
    );
    if (sound_log()) {
        fprintf(
            stderr,
            "[debug] sound stream %#x: sectors %#x %#x volume %#x group %d after %#x flags %#x\n",
            handle,
            (unsigned)right,
            (unsigned)left,
            (unsigned)volume,
            group,
            (unsigned)queue_on,
            (unsigned)flags
        );
    }
    if (callback != 0) {
        GFN(void (*)(int, long long), (gaddr)callback)((int)handle, argument);
    }
}

void openrac_lib_snd_PauseVAGStream(int stream) {
    openrac_stream_pause((uint32_t)stream, 1);
} /* snd_PauseVAGStream */

void openrac_lib_snd_ContinueVAGStream(int stream) {
    openrac_stream_pause((uint32_t)stream, 0);
} /* snd_ContinueVAGStream */

/* snd_GetVAGStreamTimeRemaining_CB(handle, callback, argument): milliseconds left in the part
 * playing (the game only compares them with each other). Before the stream's header is read,
 * at a later flush (remaining_questions); a full list waits for the header here. */
void openrac_lib_snd_GetVAGStreamTimeRemaining_CB(int a, int b, int c) {
    if (b == 0) {
        return;
    }
    const RemainingQuestion q = {a, (gaddr)b, c};

    if (remaining_asked == 0 && openrac_stream_remaining_known((uint32_t)a)) {
        answer_remaining(&q);
    } else if (remaining_asked < kRemainingQuestions) {
        remaining_questions[remaining_asked++] = q;
    } else {
        answer_known_remaining();
        if (remaining_asked < kRemainingQuestions) {
            remaining_questions[remaining_asked++] = q;
        } else {
            answer_remaining(&q);
        }
    }
} /* snd_GetVAGStreamTimeRemaining_CB */

/* snd_IsVAGStreamBuffered_CB(handle, callback, argument): once its first part is decoded. */
void openrac_lib_snd_IsVAGStreamBuffered_CB(int a, int b, int c) {
    if (b != 0) {
        GFN(void (*)(int, long long), (gaddr)b)(openrac_stream_buffered((uint32_t)a), (long long)c);
    }
} /* snd_IsVAGStreamBuffered_CB */

void openrac_lib_snd_StreamSafeCheckCDIdle(int a) {
    (void)a;
} /* snd_StreamSafeCheckCDIdle */

int openrac_lib_snd_StreamSafeCdRead(int sector, int count, int buffer) { /* snd_StreamSafeCdRead */
    land_read(1);
    read_error = 0;
    if (background_reads && openrac_disc_read_start((unsigned int)sector, (unsigned int)count)) {
        read_into = (gaddr)buffer;
        return 1;
    }
    const int ok = openrac_lib_sceCdRead((unsigned int)sector, (unsigned int)count, (gaddr)buffer, 0);
    cd_done_pending = ok != 0;
    return ok;
}

/* 1 while a read runs (mode 1 asks; mode 0 waits for its end). */
int openrac_lib_snd_StreamSafeCdSync(int mode) {
    if (land_read(mode == 0)) {
        return 1;
    }
    return openrac_lib_sceCdSync(mode);
} /* snd_StreamSafeCdSync */

/* A background read broken off: its bytes are not written, and no callback follows. */
int openrac_lib_snd_StreamSafeCdBreak(void) {
    if (openrac_disc_read_active()) {
        int ok = 0;
        unsigned int size = 0;
        openrac_disc_read_take(&ok, &size);
        openrac_disc_read_release();
        cd_done_pending = 0;
    }
    return openrac_lib_sceCdBreak();
} /* snd_StreamSafeCdBreak */

int openrac_lib_snd_StreamSafeCdGetError(void) {
    return read_error != 0 ? read_error : openrac_lib_sceCdGetError();
} /* snd_StreamSafeCdGetError */

int openrac_lib_snd_StreamSafeCdCallback(int callback) {
    const gaddr old = cd_callback;
    cd_callback = (gaddr)callback;
    return (int)old;
} /* snd_StreamSafeCdCallback */

void openrac_lib_snd_PreAllocReverbWorkArea(int a, int b) {
    (void)a;
    (void)b;
} /* snd_PreAllocReverbWorkArea */

void openrac_lib_snd_AutoReverb(int a, int b, int c, int d) {
    (void)a;
    (void)b;
    (void)c;
    (void)d;
} /* snd_AutoReverb */

void openrac_lib_snd_ResetMovieSound(void) {} /* snd_ResetMovieSound */

void openrac_lib_snd_StartMovieSound(int a, int b, int c, int d, int e) {
    (void)a;
    (void)b;
    (void)c;
    (void)d;
    (void)e;
} /* snd_StartMovieSound */

int openrac_lib_snd_UpdateMovieADPCM(int a, int b) {
    (void)a;
    (void)b;
    return 0;
} /* snd_UpdateMovieADPCM */

int openrac_lib_snd_GetMovieNAX(void) {
    return 0;
} /* snd_GetMovieNAX */

int openrac_lib_snd_GetDopplerPitchMod(int a) {
    (void)a;
    return 0;
} /* snd_GetDopplerPitchMod */
