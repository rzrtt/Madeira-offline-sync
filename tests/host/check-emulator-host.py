#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Madeira Converter Exception: see LICENSE-EXCEPTION.md
"""The console host layer (app/Madeira/Emulators/EmulatorHost.c), on a POSIX host.

Compiles the production C with the real gamepad transport (Winios/WiniosGamepad.c)
and runs it:
  - the JIT pool allocator: 16 KB pages, first fit, the split pool's holes never
    handed out, free and release, invalidation only inside the pool; and a real
    double mapping (one memfd mapped RW and RX) where code written through the RW
    alias runs at the RX address, when the host allows executable mappings;
  - the per-screen frame mailbox, under a producer and a reader on two threads,
    with no torn frame;
  - the audio ring: 32768 Hz in, 48000 Hz out, the pitch kept, the prefill, the
    latency cap when the core runs ahead, silence (and a count) when it runs dry;
  - player 1's XInput state mapped by position for each console;
  - a whole session against a fake core: create, run on its own thread, frames,
    audio, log lines with the [console] prefix and their limit, JIT blocks,
    input sent when it changed (pad and touch), pause, states, stop, destroy;
  - the core tables: the weak stand-ins (no core: NULL), a strong definition
    replacing one, a static archive that does nothing without force-loading it
    (GNU ld's --whole-archive here, ld64's -force_load in the app), and tables
    that do not fit the host (ABI, system, entry points) rejected and logged once.

Run with python3; CC picks the compiler (cc by default).
"""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[2]
app = root / 'app/Madeira'
cc = os.environ.get('CC', 'cc')
flags = ['-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-pthread']

test = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "EmulatorHost.h"
#include "WiniosGamepad.h"

#define PAGE MADEIRA_JIT_PAGE

/* ------------------------------------------------------------------ log capture */
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static char lines[4096][256];
static int levels[4096];
static int line_count;
static void capture(int level, const char *line)
{
    pthread_mutex_lock(&log_lock);
    if (line_count < 4096) {
        snprintf(lines[line_count], sizeof lines[0], "%s", line);
        levels[line_count] = level;
        line_count++;
    }
    pthread_mutex_unlock(&log_lock);
}
static int logged(const char *needle)
{
    int found = 0;
    pthread_mutex_lock(&log_lock);
    for (int i = 0; i < line_count; i++) if (strstr(lines[i], needle)) found++;
    pthread_mutex_unlock(&log_lock);
    return found;
}
static void all_prefixed(void)
{
    pthread_mutex_lock(&log_lock);
    for (int i = 0; i < line_count; i++) assert(strncmp(lines[i], "[console] ", 10) == 0);
    pthread_mutex_unlock(&log_lock);
}

/* ------------------------------------------------------------------ JIT pool */
static void test_pool(void)
{
    size_t size = 64 * PAGE;
    uint8_t *memory = aligned_alloc(PAGE, size), *alias = aligned_alloc(PAGE, size);
    void *rw = NULL, *a, *b, *c, *d;
    madeira_jit_pool *pool;
    assert(memory && alias);
    assert(!madeira_jit_pool_create(memory + 8, alias, size));          /* misaligned */
    assert(!madeira_jit_pool_create(memory, alias, PAGE - 1));          /* smaller than a page */
    pool = madeira_jit_pool_create(memory, alias, size);
    assert(pool && madeira_jit_pool_capacity(pool) == size && madeira_jit_pool_used(pool) == 0);

    a = madeira_jit_pool_alloc(pool, 1, &rw);                          /* rounds up to a page */
    assert(a == memory && rw == alias && madeira_jit_pool_used(pool) == PAGE);
    b = madeira_jit_pool_alloc(pool, PAGE + 1, &rw);                   /* two pages, right after */
    assert(b == memory + PAGE && rw == alias + PAGE && madeira_jit_pool_used(pool) == 3 * PAGE);
    c = madeira_jit_pool_alloc(pool, 4 * PAGE, &rw);
    assert(c == memory + 3 * PAGE);
    assert(madeira_jit_pool_free(pool, b) && !madeira_jit_pool_free(pool, b));   /* only once */
    assert(!madeira_jit_pool_free(pool, (uint8_t *)c + PAGE));          /* not a block's start */
    assert(!madeira_jit_pool_free(pool, memory + size));                /* outside */
    d = madeira_jit_pool_alloc(pool, 2 * PAGE, &rw);                   /* first fit reuses b's gap */
    assert(d == b && rw == alias + PAGE);
    assert(!madeira_jit_pool_alloc(pool, size, &rw) && rw == NULL);    /* no run that large */
    assert(!madeira_jit_pool_alloc(pool, 0, &rw));

    assert(madeira_jit_pool_invalidate(pool, (uint8_t *)c + 100, 200));
    assert(!madeira_jit_pool_invalidate(pool, memory + size, 4));       /* past the end */
    assert(!madeira_jit_pool_invalidate(pool, memory + size - 4, 8));   /* runs past the end */
    assert(!madeira_jit_pool_invalidate(pool, memory - PAGE, 4));       /* before */

    assert(madeira_jit_pool_release_all(pool) == 7 * PAGE && madeira_jit_pool_used(pool) == 0);

    /* A split pool: the hole is never handed out, whatever the request. */
    madeira_jit_pool_exclude(pool, 10 * PAGE + 5, 20 * PAGE);          /* pages 10..19 */
    assert(madeira_jit_pool_capacity(pool) == size - 10 * PAGE);
    a = madeira_jit_pool_alloc(pool, 10 * PAGE, &rw);
    assert(a == memory);
    b = madeira_jit_pool_alloc(pool, PAGE, &rw);                       /* skips the hole */
    assert(b == memory + 20 * PAGE);
    c = madeira_jit_pool_alloc(pool, 44 * PAGE, &rw);                  /* exactly what is left */
    assert(!c);
    c = madeira_jit_pool_alloc(pool, 43 * PAGE, &rw);
    assert(c == memory + 21 * PAGE);
    assert(madeira_jit_pool_release_all(pool) == 54 * PAGE);
    assert(madeira_jit_pool_capacity(pool) == size - 10 * PAGE);       /* the hole stays a hole */
    for (int i = 0; i < 5; i++) {
        void *block = madeira_jit_pool_alloc(pool, 11 * PAGE, &rw);
        assert(!block || (uint8_t *)block >= memory + 20 * PAGE);      /* 11 pages never fit below it */
    }
    free(memory);
    free(alias);
    printf("PASS pool: rounding, first fit, free, holes, release, invalidation bounds\n");
}

static void *aligned_view(int fd, size_t size, int protection)
{
    uint8_t *reserve = mmap(NULL, size + PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *at;
    if (reserve == MAP_FAILED) return MAP_FAILED;
    at = (uint8_t *)(((uintptr_t)reserve + PAGE - 1) & ~(uintptr_t)(PAGE - 1));
    return mmap(at, size, protection, MAP_SHARED | MAP_FIXED, fd, 0);
}

/* Code written through the RW view runs at the RX view: the pool's contract. */
static void test_double_mapping(void)
{
#if defined(__x86_64__)
    static const unsigned char code[] = { 0xb8, 0x2a, 0x00, 0x00, 0x00, 0xc3 };            /* mov eax, 42; ret */
#elif defined(__aarch64__)
    static const unsigned char code[] = { 0x40, 0x05, 0x80, 0x52, 0xc0, 0x03, 0x5f, 0xd6 }; /* mov w0, #42; ret */
#else
    printf("SKIP double mapping: no test code for this architecture\n");
    return;
#endif
#if defined(__x86_64__) || defined(__aarch64__)
    size_t size = 8 * PAGE;
    int fd = memfd_create("madeira-jit-test", 0);
    void *rw = MAP_FAILED, *rx = MAP_FAILED, *block_rw = NULL;
    madeira_jit_pool *pool;
    int (*function)(void);
    if (fd < 0 || ftruncate(fd, (off_t)size) != 0) { printf("SKIP double mapping: no memfd\n"); return; }
    /* Two views of the file, each at a 16 KB boundary (the host's pages may be 4 KB). */
    rw = aligned_view(fd, size, PROT_READ | PROT_WRITE);
    rx = aligned_view(fd, size, PROT_READ | PROT_EXEC);
    if (rw == MAP_FAILED || rx == MAP_FAILED) {
        printf("SKIP double mapping: the host refuses an executable shared mapping\n");
        close(fd);
        return;
    }
    pool = madeira_jit_pool_create(rx, rw, size);
    assert(pool);
    madeira_jit_pool_alloc(pool, PAGE, &block_rw);                       /* the first block */
    void *block_rx = madeira_jit_pool_alloc(pool, sizeof code, &block_rw);
    assert(block_rx == (uint8_t *)rx + PAGE && block_rw == (uint8_t *)rw + PAGE);
    memcpy(block_rw, code, sizeof code);
    assert(madeira_jit_pool_invalidate(pool, block_rx, sizeof code));
    function = (int (*)(void))block_rx;
    assert(function() == 42);
    munmap(rw, size);
    munmap(rx, size);
    close(fd);
    printf("PASS pool: code written through the RW alias returns 42 at the RX address\n");
#endif
}

/* ------------------------------------------------------------------ pad mapping */
static void test_pad(void)
{
    madeira_emu_input in;
    /* XInput A/B/X/Y (bottom, right, left, top) are the console's B/A/Y/X. */
    madeira_console_map_pad(MADEIRA_EMU_SYSTEM_SWITCH, 0x1000, 0, 0, 0, 0, 0, 0, &in);
    assert(in.buttons == MADEIRA_EMU_BUTTON_B);
    madeira_console_map_pad(MADEIRA_EMU_SYSTEM_SWITCH, 0x2000, 0, 0, 0, 0, 0, 0, &in);
    assert(in.buttons == MADEIRA_EMU_BUTTON_A);
    madeira_console_map_pad(MADEIRA_EMU_SYSTEM_SWITCH, 0x4000, 0, 0, 0, 0, 0, 0, &in);
    assert(in.buttons == MADEIRA_EMU_BUTTON_Y);
    madeira_console_map_pad(MADEIRA_EMU_SYSTEM_SWITCH, 0x8000, 0, 0, 0, 0, 0, 0, &in);
    assert(in.buttons == MADEIRA_EMU_BUTTON_X);
    madeira_console_map_pad(MADEIRA_EMU_SYSTEM_3DS, 0x0100 | 0x0200 | 0x0010 | 0x0020 | 0x0400, 0, 0, 0, 0, 0, 0, &in);
    assert(in.buttons == (MADEIRA_EMU_BUTTON_L | MADEIRA_EMU_BUTTON_R | MADEIRA_EMU_BUTTON_START |
                          MADEIRA_EMU_BUTTON_SELECT | MADEIRA_EMU_BUTTON_HOME));
    madeira_console_map_pad(MADEIRA_EMU_SYSTEM_3DS, 0x000f, 29, 30, 0, 0, 0, 0, &in);   /* threshold 30 */
    assert(in.buttons == (MADEIRA_EMU_BUTTON_UP | MADEIRA_EMU_BUTTON_DOWN | MADEIRA_EMU_BUTTON_LEFT |
                          MADEIRA_EMU_BUTTON_RIGHT | MADEIRA_EMU_BUTTON_ZR));
    madeira_console_map_pad(MADEIRA_EMU_SYSTEM_SWITCH, 0x0040 | 0x0080, 0, 0, -32768, 32767, 16384, -16384, &in);
    assert(in.buttons == (MADEIRA_EMU_BUTTON_LSTICK | MADEIRA_EMU_BUTTON_RSTICK));
    assert(in.left_x == -1.0f && in.left_y == 1.0f && fabsf(in.right_x - 0.5f) < 1e-3f && fabsf(in.right_y + 0.5f) < 1e-3f);
    assert(!in.touching && in.touch_x == 0 && in.touch_y == 0);
    /* A DS: the triggers are its shoulders and the stick its D-pad, past half way only. */
    madeira_console_map_pad(MADEIRA_EMU_SYSTEM_NDS, 0, 255, 255, 0, 0, 0, 0, &in);
    assert((in.buttons & (MADEIRA_EMU_BUTTON_L | MADEIRA_EMU_BUTTON_R)) == (MADEIRA_EMU_BUTTON_L | MADEIRA_EMU_BUTTON_R));
    madeira_console_map_pad(MADEIRA_EMU_SYSTEM_NDS, 0, 0, 0, -20000, 20000, 0, 0, &in);
    assert(in.buttons == (MADEIRA_EMU_BUTTON_LEFT | MADEIRA_EMU_BUTTON_UP));
    madeira_console_map_pad(MADEIRA_EMU_SYSTEM_NDS, 0, 0, 0, 10000, -10000, 0, 0, &in);
    assert(in.buttons == 0);
    madeira_console_map_pad(MADEIRA_EMU_SYSTEM_3DS, 0, 0, 0, -20000, 20000, 0, 0, &in);
    assert(in.buttons == 0);                                           /* the 3DS has a circle pad */
    printf("PASS pad: positional face buttons, shoulders, triggers at 30, sticks, DS D-pad from the stick\n");
}

/* ------------------------------------------------------------------ the fake core */
typedef struct madeira_emu {
    const madeira_emu_host *host;
    atomic_int stop, paused, inputs, ran;
    madeira_emu_input last;
    pthread_mutex_t lock;
    char rom[256], data[256], cache[256], config[256];
    void *code_rx, *code_rw;
    int saved, loaded;
    int fail;
} fake_emu;

static atomic_int fake_destroyed;
static const char *const fake_extensions[] = { "nds", "dsi", NULL };

static madeira_emu *fake_create(const madeira_emu_host *host, const madeira_emu_start *start, char *error, size_t size)
{
    fake_emu *emu;
    if (strstr(start->rom_path, "missing")) { snprintf(error, size, "The BIOS files are missing."); return NULL; }
    emu = calloc(1, sizeof *emu);
    emu->host = host;
    pthread_mutex_init(&emu->lock, NULL);
    snprintf(emu->rom, sizeof emu->rom, "%s", start->rom_path);
    snprintf(emu->data, sizeof emu->data, "%s", start->data_dir);
    snprintf(emu->cache, sizeof emu->cache, "%s", start->cache_dir);
    snprintf(emu->config, sizeof emu->config, "%s", start->config ? start->config : "");
    emu->code_rx = host->jit_alloc(host->user, 3 * PAGE, &emu->code_rw);
    host->log(host->user, 0, "created\n");
    return emu;
}

static int fake_run(madeira_emu *emu)
{
    uint32_t top[192][256], bottom[192][256];
    int16_t audio[2 * 548];
    int frame = 0;
    atomic_store(&emu->ran, 1);
    while (!atomic_load(&emu->stop)) {
        if (atomic_load(&emu->paused)) { usleep(1000); continue; }
        for (int y = 0; y < 192; y++)
            for (int x = 0; x < 256; x++) { top[y][x] = 0xff000000u | (uint32_t)frame; bottom[y][x] = 0xff000000u | (uint32_t)frame; }
        emu->host->video_frame(emu->host->user, 0, top, 256, 192, sizeof top[0]);
        emu->host->video_frame(emu->host->user, 1, bottom, 256, 192, sizeof bottom[0]);
        for (int i = 0; i < 548; i++) { audio[2 * i] = 1000; audio[2 * i + 1] = -1000; }
        emu->host->audio(emu->host->user, audio, 548, 32768);
        if (emu->code_rx) {
            memset(emu->code_rw, 0xd5, 64);
            emu->host->jit_invalidate(emu->host->user, emu->code_rx, 64);
        }
        frame++;
        usleep(2000);
    }
    return emu->fail;
}
static void fake_stop(madeira_emu *emu) { atomic_store(&emu->stop, 1); }
static void fake_pause(madeira_emu *emu, bool paused) { atomic_store(&emu->paused, paused); }
static void fake_set_input(madeira_emu *emu, const madeira_emu_input *input)
{
    pthread_mutex_lock(&emu->lock);
    emu->last = *input;
    pthread_mutex_unlock(&emu->lock);
    atomic_fetch_add(&emu->inputs, 1);
}
static bool fake_touch_rect(madeira_emu *emu, float rect[4]) { (void)emu; rect[0] = 0.25f; rect[1] = 0.5f; rect[2] = 0.5f; rect[3] = 0.5f; return true; }
static bool fake_save(madeira_emu *emu, const char *path) { emu->saved++; return strstr(path, "states/") != NULL; }
static bool fake_load(madeira_emu *emu, const char *path) { emu->loaded++; return strstr(path, "states/") != NULL; }
static void fake_destroy(madeira_emu *emu)
{
    if (emu->code_rx) emu->host->jit_free(emu->host->user, emu->code_rx, 3 * PAGE);
    pthread_mutex_destroy(&emu->lock);
    free(emu);
    atomic_fetch_add(&fake_destroyed, 1);
}

madeira_emu_core fake_core = {
    MADEIRA_EMU_ABI, MADEIRA_EMU_SYSTEM_NDS, "fakeDS", "1.0 (test)", fake_extensions, true,
    fake_create, fake_run, fake_stop, fake_pause, fake_set_input, NULL, fake_touch_rect,
    fake_save, fake_load, fake_destroy,
};

#ifdef STRONG_MELONDS
const madeira_emu_core *madeira_emu_melonds(void) { return &fake_core; }
#endif

/* ------------------------------------------------------------------ frames */
static void test_frames_alone(void)
{
    madeira_console *console = madeira_console_create(MADEIRA_EMU_SYSTEM_NDS, NULL);
    madeira_console_frame frame;
    assert(console);
    assert(!madeira_console_take_frame(console, 0, &frame));
    assert(!madeira_console_take_frame(console, 2, &frame));
    madeira_console_destroy(console);
    printf("PASS frames: nothing before the first frame, no third screen\n");
}

/* ------------------------------------------------------------------ audio */
/* host->audio as a core calls it, through a session whose core only keeps the host. */
static const madeira_emu_host *audio_host;
static madeira_emu *audio_create(const madeira_emu_host *host, const madeira_emu_start *start, char *error, size_t size)
{
    (void)start; (void)error; (void)size;
    audio_host = host;
    return (madeira_emu *)calloc(1, sizeof(fake_emu));
}
static void audio_destroy(madeira_emu *emu) { free(emu); }

static unsigned long long ended_value(const char *field)
{
    /* "... audio U underruns, S frames skipped, D dropped" from the last session's end line */
    unsigned long long frames = 0, underruns = 0, skipped = 0, dropped = 0;
    const char *line = NULL;
    pthread_mutex_lock(&log_lock);
    for (int i = 0; i < line_count; i++) if (strstr(lines[i], "session ended:")) line = lines[i];
    pthread_mutex_unlock(&log_lock);
    assert(line);
    line = strstr(line, "session ended:");
    assert(sscanf(line, "session ended: %llu frames; audio %llu underruns, %llu frames skipped, %llu dropped",
                  &frames, &underruns, &skipped, &dropped) == 4);
    return !strcmp(field, "underruns") ? underruns : !strcmp(field, "skipped") ? skipped : dropped;
}

static void test_audio(void)
{
    static int16_t input[32768 * 2];
    static float left[64 * 750], right[64 * 750];
    madeira_emu_core saved = fake_core;
    madeira_console *console;
    char error[64];
    int first = -1, crossings = 0, run = 0, longest = 0, total = 64 * 750, remaining = 0;
    fake_core.create = audio_create;
    fake_core.destroy = audio_destroy;
    console = madeira_console_create(MADEIRA_EMU_SYSTEM_NDS, NULL);
    assert(console && madeira_console_open(console, "/a.nds", "/d", "/c", NULL, error, sizeof error));
    madeira_console_set_audio_rate(console, 48000);
    /* Before anything arrives: silence. */
    madeira_console_audio_pull(console, left, right, 256);
    for (int i = 0; i < 256; i++) assert(left[i] == 0 && right[i] == 0);
    /* One second of 440 Hz at 32768 Hz in 512-frame slices; after each, the output
     * takes the same time's worth at 48000 Hz (750 frames), as in real time. */
    for (int i = 0; i < 32768; i++) {
        double v = sin(2.0 * M_PI * 440.0 * i / 32768.0);
        input[2 * i] = (int16_t)lround(v * 16000);
        input[2 * i + 1] = (int16_t)lround(-v * 16000);
    }
    for (int slice = 0; slice < 64; slice++) {
        audio_host->audio(audio_host->user, input + slice * 1024, 512, 32768);
        madeira_console_audio_pull(console, left + slice * 750, right + slice * 750, 750);
    }
    for (int i = 0; i < total; i++) {
        assert(isfinite(left[i]) && fabsf(left[i]) <= 0.5f && fabsf(left[i] + right[i]) < 1e-6f);
        if (first < 0 && left[i] != 0) first = i;
    }
    /* 40 ms of prefill: two periods of silence (1500 frames), then sound with no gap. */
    assert(first >= 1500 && first <= 1502);
    for (int i = first + 1; i < total; i++) {
        if ((left[i - 1] < 0) != (left[i] < 0)) crossings++;
        run = left[i] == 0 ? run + 1 : 0;
        if (run > longest) longest = run;
    }
    assert(longest < 2);
    double seconds = (total - first) / 48000.0;
    assert(fabs(crossings / seconds - 880.0) < 880.0 * 0.02);   /* 440 Hz: 880 sign changes a second */
    /* The core runs ahead by more than the ring holds: what does not fit is dropped,
     * and the next period plays from 60 ms behind the newest frame. */
    for (int i = 0; i < 16; i++) audio_host->audio(audio_host->user, input, 2048, 32768);
    madeira_console_audio_pull(console, left, right, 1);
    for (;;) {
        int sound = 0;
        madeira_console_audio_pull(console, left, right, 64);
        for (int i = 0; i < 64; i++) if (left[i] != 0) sound++;
        if (!sound) break;
        remaining += sound;
    }
    assert(remaining > 2880 - 64 && remaining < 2880 + 64);
    madeira_console_destroy(console);
    assert(ended_value("dropped") > 0 && ended_value("skipped") > 20000 && ended_value("underruns") == 1);
    fake_core = saved;
    printf("PASS audio: 32768 -> 48000 Hz keeps 440 Hz (%.1f sign changes/s), 40 ms prefill, no gap, "
           "running ahead dropped and cut to 60 ms\n", crossings / seconds);
}

/* ------------------------------------------------------------------ frames under load */
static atomic_int producing;
static void *produce_frames(void *argument)
{
    static uint32_t pixels[240][400];
    int screen = (int)(intptr_t)argument;
    for (uint32_t n = 1; atomic_load(&producing); n++) {
        for (int y = 0; y < 240; y++)
            for (int x = 0; x < 400; x++) pixels[y][x] = n;
        /* A stride wider than the rows, as a core with padded lines sends them. */
        audio_host->video_frame(audio_host->user, screen, pixels, screen ? 320 : 400, 240, sizeof pixels[0]);
    }
    return NULL;
}

static void test_frames_under_load(void)
{
    madeira_emu_core saved = fake_core;
    madeira_console *console;
    madeira_console_frame frame;
    pthread_t producer;
    char error[64];
    uint64_t last = 0;
    int taken = 0, changed = 0;
    fake_core.create = audio_create;
    fake_core.destroy = audio_destroy;
    console = madeira_console_create(MADEIRA_EMU_SYSTEM_3DS - 1, NULL);   /* the linked fake is a DS */
    assert(console && madeira_console_open(console, "/a.nds", "/d", "/c", NULL, error, sizeof error));
    atomic_store(&producing, 1);
    pthread_create(&producer, NULL, produce_frames, (void *)(intptr_t)1);
    for (int i = 0; i < 2000000 && changed < 300; i++) {
        if (!madeira_console_take_frame(console, 1, &frame)) continue;
        const uint32_t *p = frame.pixels;
        assert(frame.width == 320 && frame.height == 240 && frame.stride == 320 * 4);
        for (int y = 0; y < 240; y += 7)
            for (int x = 0; x < 320; x += 5) assert(p[y * 320 + x] == p[0]);   /* never torn */
        assert(frame.seq >= last);
        if (frame.seq != last) changed++;
        last = frame.seq;
        taken++;
    }
    atomic_store(&producing, 0);
    pthread_join(producer, NULL);
    assert(taken > 0 && changed > 10);
    assert(!madeira_console_take_frame(console, 0, &frame));             /* the other screen had none */
    madeira_console_destroy(console);
    fake_core = saved;
    printf("PASS frames: %d reads against a producer at full speed, %d new frames, none torn\n", taken, changed);
}

/* ------------------------------------------------------------------ session */
static fake_emu *last_emu;
static madeira_emu *(*real_create)(const madeira_emu_host *, const madeira_emu_start *, char *, size_t);
static madeira_emu *spy_create(const madeira_emu_host *host, const madeira_emu_start *start, char *error, size_t size)
{
    madeira_emu *emu = real_create(host, start, error, size);
    last_emu = emu;
    return emu;
}

static void wait_for(atomic_int *flag, const char *what)
{
    for (int i = 0; i < 4000 && !atomic_load(flag); i++) usleep(1000);
    if (!atomic_load(flag)) { fprintf(stderr, "timed out waiting for %s\n", what); abort(); }
}

static void test_session(void)
{
    size_t size = 32 * PAGE;
    uint8_t *memory = aligned_alloc(PAGE, size);
    madeira_jit_pool *pool = madeira_jit_pool_create(memory, memory, size);
    madeira_console *console;
    madeira_console_frame top, bottom;
    char error[256];
    int result = -1;
    struct winios_gamepad pad = { 0 };
    float rect[4];

    real_create = fake_core.create;
    fake_core.create = spy_create;
    madeira_jit_pool_exclude(pool, 0, PAGE);   /* a hole at the start */

    /* create() refuses: the reason reaches the caller and the log. */
    console = madeira_console_create(MADEIRA_EMU_SYSTEM_NDS, pool);
    assert(!madeira_console_open(console, "/games/missing.nds", "/data", "/cache", NULL, error, sizeof error));
    assert(strcmp(error, "The BIOS files are missing.") == 0 && logged("fakeDS: create failed: The BIOS files are missing."));
    assert(!madeira_console_run(console));
    madeira_console_destroy(console);

    console = madeira_console_create(MADEIRA_EMU_SYSTEM_NDS, pool);
    assert(madeira_console_open(console, "/games/Game.nds", "/data/nds", "/cache/nds", "jit = 1", error, sizeof error));
    assert(error[0] == 0 && last_emu && strcmp(last_emu->rom, "/games/Game.nds") == 0);
    assert(strcmp(last_emu->data, "/data/nds") == 0 && strcmp(last_emu->cache, "/cache/nds") == 0 && strcmp(last_emu->config, "jit = 1") == 0);
    assert(last_emu->code_rx == memory + PAGE);                         /* after the hole */
    assert(madeira_jit_pool_used(pool) == 3 * PAGE);
    assert(logged("[console] fakeDS 1.0 (test): starting Game.nds (JIT pool 0 MB, software video)"));
    assert(logged("[console] fakeDS: created") && !logged("created\n"));  /* the newline is trimmed */
    assert(logged("[console] fakeDS: JIT block of 48 KB at"));
    assert(madeira_console_touch_rect(console, rect) == 0);             /* software video: the host lays out */

    winios_gamepad_set_state(0, NULL);
    assert(madeira_console_run(console));
    assert(!madeira_console_run(console));                              /* once */
    wait_for(&last_emu->ran, "run()");
    for (int i = 0; i < 2000 && madeira_console_frame_count(console) < 20; i++) usleep(1000);
    assert(madeira_console_take_frame(console, 0, &top) && madeira_console_take_frame(console, 1, &bottom));
    assert(top.width == 256 && top.height == 192 && top.stride == 1024 && top.seq > 0);
    {   /* The frame the reader holds is whole and stays put while the core goes on. */
        const uint32_t *p = top.pixels;
        uint32_t first = p[0];
        for (int i = 0; i < 256 * 192; i++) assert(p[i] == first);
        usleep(20000);
        for (int i = 0; i < 256 * 192; i++) assert(p[i] == first);
        madeira_console_frame newer;
        assert(madeira_console_take_frame(console, 0, &newer) && newer.seq > top.seq);
    }

    /* Input: the first poll sends the state at rest; nothing again until it changes. */
    for (int i = 0; i < 1000 && atomic_load(&last_emu->inputs) < 1; i++) usleep(1000);
    int sent = atomic_load(&last_emu->inputs);
    assert(sent >= 1 && last_emu->last.buttons == 0);
    usleep(30000);
    assert(atomic_load(&last_emu->inputs) == sent);
    pad.connected = 1;
    pad.buttons = 0x1000 | 0x0010;                                      /* A + Menu */
    pad.lx = -32768;
    winios_gamepad_set_state(0, &pad);
    for (int i = 0; i < 1000 && atomic_load(&last_emu->inputs) == sent; i++) usleep(1000);
    pthread_mutex_lock(&last_emu->lock);
    assert(last_emu->last.buttons == (MADEIRA_EMU_BUTTON_B | MADEIRA_EMU_BUTTON_START | MADEIRA_EMU_BUTTON_LEFT));
    assert(last_emu->last.left_x == -1.0f);
    pthread_mutex_unlock(&last_emu->lock);
    sent = atomic_load(&last_emu->inputs);
    madeira_console_set_touch(console, 1, 0.25f, 1.5f);                 /* sent at once, clamped */
    assert(atomic_load(&last_emu->inputs) == sent + 1);
    pthread_mutex_lock(&last_emu->lock);
    assert(last_emu->last.touching && last_emu->last.touch_x == 0.25f && last_emu->last.touch_y == 1.0f);
    assert(last_emu->last.buttons & MADEIRA_EMU_BUTTON_B);              /* with the pad as it is */
    pthread_mutex_unlock(&last_emu->lock);
    madeira_console_set_touch(console, 1, 0.25f, 1.5f);                 /* unchanged: not sent */
    assert(atomic_load(&last_emu->inputs) == sent + 1);
    madeira_console_set_touch(console, 0, 0.9f, 0.9f);
    pthread_mutex_lock(&last_emu->lock);
    assert(!last_emu->last.touching && last_emu->last.touch_x == 0 && last_emu->last.touch_y == 0);
    pthread_mutex_unlock(&last_emu->lock);
    winios_gamepad_set_state(0, NULL);

    madeira_console_pause(console, 1);
    assert(atomic_load(&last_emu->paused));
    madeira_console_pause(console, 0);
    assert(!atomic_load(&last_emu->paused));
    assert(madeira_console_save_state(console, "/data/nds/states/Game.1.state"));
    assert(!madeira_console_load_state(console, "/elsewhere/Game.1.state"));
    assert(last_emu->saved == 1 && last_emu->loaded == 1 && logged("fakeDS: save state written") && logged("fakeDS: load state failed"));

    assert(!madeira_console_ended(console, &result));
    madeira_console_stop(console);
    for (int i = 0; i < 2000 && !madeira_console_ended(console, &result); i++) usleep(1000);
    assert(madeira_console_ended(console, &result) && result == 0 && logged("fakeDS: run() returned 0"));
    madeira_console_destroy(console);
    assert(atomic_load(&fake_destroyed) == 1 && madeira_jit_pool_used(pool) == 0);
    assert(logged("fakeDS: session ended:"));
    assert(!logged("jit_free(") && !logged("outside the JIT pool"));

    /* A core that leaves its blocks: the session's end releases them. */
    console = madeira_console_create(MADEIRA_EMU_SYSTEM_NDS, pool);
    assert(madeira_console_open(console, "/games/Game.nds", "/d", "/c", NULL, error, sizeof error));
    last_emu->code_rx = NULL;                                          /* "forgets" its block */
    madeira_console_destroy(console);                                   /* never ran: destroy alone */
    assert(madeira_jit_pool_used(pool) == 0 && logged("JIT blocks the core left allocated were released"));

    /* No pool: jit_alloc says no, the core runs its interpreter. */
    console = madeira_console_create(MADEIRA_EMU_SYSTEM_NDS, NULL);
    assert(madeira_console_open(console, "/games/Game.nds", "/d", "/c", NULL, error, sizeof error));
    assert(last_emu->code_rx == NULL && logged("this session has no JIT pool"));
    madeira_console_destroy(console);

    /* The log limit: a burst of 200, then a count of what was left out. */
    console = madeira_console_create(MADEIRA_EMU_SYSTEM_NDS, NULL);
    assert(madeira_console_open(console, "/games/Game.nds", "/d", "/c", NULL, error, sizeof error));
    int before = logged("fakeDS: spam");
    for (int i = 0; i < 1000; i++) last_emu->host->log(last_emu->host->user, 0, "spam");
    int shown = logged("fakeDS: spam") - before;
    assert(shown >= 190 && shown <= 210);
    usleep(100000);
    last_emu->host->log(last_emu->host->user, 0, "spam");
    assert(logged("log lines left out (more than 50 a second)"));
    /* Frames the host cannot take are refused and reported once. */
    uint32_t pixel = 0;
    last_emu->host->video_frame(last_emu->host->user, 2, &pixel, 1, 1, 4);
    last_emu->host->video_frame(last_emu->host->user, 0, &pixel, 1, 1, 2);
    assert(logged("frame refused: screen 2") == 1 && logged("frame refused") == 1);
    madeira_console_destroy(console);

    fake_core.create = real_create;
    free(memory);
    all_prefixed();
    printf("PASS session: create (and its refusal), run thread, frames, input on change (pad, touch), "
           "pause, states, stop, destroy, JIT blocks released, log prefix and limit\n");
}

static void test_tables(void)
{
    madeira_emu_core saved = fake_core;
    assert(madeira_console_linked(MADEIRA_EMU_SYSTEM_NDS));
    assert(!madeira_console_linked(MADEIRA_EMU_SYSTEM_3DS) && !madeira_console_linked(MADEIRA_EMU_SYSTEM_SWITCH));
    assert(!madeira_console_linked(0) && !madeira_console_linked(4));
    assert(strcmp(madeira_console_core_name(MADEIRA_EMU_SYSTEM_NDS), "fakeDS") == 0);
    assert(strcmp(madeira_console_core_version(MADEIRA_EMU_SYSTEM_NDS), "1.0 (test)") == 0);
    assert(strcmp(madeira_console_core_name(MADEIRA_EMU_SYSTEM_3DS), "") == 0);
    assert(madeira_console_extension_count(MADEIRA_EMU_SYSTEM_NDS) == 2);
    assert(strcmp(madeira_console_extension(MADEIRA_EMU_SYSTEM_NDS, 1), "dsi") == 0);
    assert(!madeira_console_extension(MADEIRA_EMU_SYSTEM_NDS, 2) && !madeira_console_extension(MADEIRA_EMU_SYSTEM_3DS, 0));
    assert(madeira_console_software_video(MADEIRA_EMU_SYSTEM_NDS) == 1);
    assert(!madeira_console_create(MADEIRA_EMU_SYSTEM_3DS, NULL));
    fake_core.abi = MADEIRA_EMU_ABI + 1;
    assert(!madeira_console_linked(MADEIRA_EMU_SYSTEM_NDS) && !madeira_console_linked(MADEIRA_EMU_SYSTEM_NDS));
    assert(logged("is not used: it was built for another ABI") == 1);     /* logged once */
    fake_core = saved;
    fake_core.run = NULL;
    assert(!madeira_console_linked(MADEIRA_EMU_SYSTEM_NDS));
    fake_core = saved;
    fake_core.system = MADEIRA_EMU_SYSTEM_3DS;
    assert(!madeira_console_linked(MADEIRA_EMU_SYSTEM_NDS));
    fake_core = saved;
    assert(madeira_console_linked(MADEIRA_EMU_SYSTEM_NDS));
    printf("PASS tables: linked core found, others NULL, extensions, mismatches rejected and logged once\n");
}

int main(void)
{
    madeira_console_set_logger(capture);
#ifdef STRONG_MELONDS
    test_pool();
    test_double_mapping();
    test_pad();
    test_tables();
    test_frames_alone();
    test_session();
    test_audio();
    test_frames_under_load();
#else
    assert(!madeira_emu_melonds() && !madeira_emu_azahar() && !madeira_emu_eden());
    for (int system = 0; system < 5; system++) {
        assert(!madeira_console_linked(system) && !madeira_console_create(system, NULL));
        assert(madeira_console_extension_count(system) == 0 && strcmp(madeira_console_core_name(system), "") == 0);
    }
    printf("%s\n", getenv("MADEIRA_LINK_NOTE") ? getenv("MADEIRA_LINK_NOTE") : "PASS no core");
    (void)fake_core; (void)test_audio; (void)test_frames_under_load; (void)test_session; (void)test_tables; (void)test_pad;
    (void)test_pool; (void)test_double_mapping; (void)test_frames_alone;
#endif
    return 0;
}
'''

# A core library as CI builds one: a static archive whose member defines the table.
archive_core = r'''
#include "madeira_emu.h"
extern madeira_emu_core fake_core;
const madeira_emu_core *madeira_emu_melonds(void) { return &fake_core; }
'''

with tempfile.TemporaryDirectory(prefix='madeira-emulator-host-') as tmp:
    tmp = Path(tmp)
    (tmp / 'test.c').write_text(test)
    (tmp / 'core.c').write_text(archive_core)
    include = ['-I', str(app / 'Emulators'), '-I', str(app / 'Winios')]
    sources = [str(app / 'Emulators/EmulatorHost.c'), str(app / 'Emulators/EmulatorCores.c'),
               str(app / 'Winios/WiniosGamepad.c')]

    def build(name, extra, objects=()):
        exe = tmp / name
        subprocess.run([cc] + flags + include + extra + [str(tmp / 'test.c')] + sources + list(objects)
                       + ['-o', str(exe), '-lm'], check=True)
        return exe

    # A core linked with a strong definition: the whole suite.
    subprocess.run([str(build('strong', ['-DSTRONG_MELONDS']))], check=True)
    # No core: the weak stand-ins answer NULL.
    subprocess.run([str(build('none', []))], check=True,
                   env=dict(os.environ, MADEIRA_LINK_NOTE='PASS no core linked: every table NULL, nothing offered'))
    # The core as a static archive: not loaded without force-loading, loaded with it.
    subprocess.run([cc] + flags + include + ['-c', str(tmp / 'core.c'), '-o', str(tmp / 'core.o')], check=True)
    subprocess.run(['ar', 'rcs', str(tmp / 'libfakecore.a'), str(tmp / 'core.o')], check=True)
    plain = build('archive', [], [str(tmp / 'libfakecore.a')])
    subprocess.run([str(plain)], check=True,
                   env=dict(os.environ, MADEIRA_LINK_NOTE='PASS archive without force-load: the weak stand-in stays (NULL)'))
    # --whole-archive is GNU ld's -force_load: the archive's strong definition replaces the stand-in.
    forced = tmp / 'forced'
    probe = tmp / 'probe.c'
    probe.write_text(r'''
#include <assert.h>
#include <stdio.h>
#include "EmulatorHost.h"
static const char *const ext[] = { "nds", NULL };
static madeira_emu *create(const madeira_emu_host *h, const madeira_emu_start *s, char *e, size_t n) { (void)h; (void)s; (void)e; (void)n; return NULL; }
static int run(madeira_emu *m) { (void)m; return 0; }
static void stop(madeira_emu *m) { (void)m; }
static void destroy(madeira_emu *m) { (void)m; }
madeira_emu_core fake_core = { MADEIRA_EMU_ABI, MADEIRA_EMU_SYSTEM_NDS, "archived", "1", ext, true,
                               create, run, stop, NULL, NULL, NULL, NULL, NULL, NULL, destroy };
int main(void)
{
    assert(madeira_console_linked(MADEIRA_EMU_SYSTEM_NDS));
    printf("PASS archive force-loaded: its strong table replaces the weak stand-in (%s)\n",
           madeira_console_core_name(MADEIRA_EMU_SYSTEM_NDS));
    return 0;
}
''')
    subprocess.run([cc] + flags + include + [str(probe)] + sources
                   + ['-Wl,--whole-archive', str(tmp / 'libfakecore.a'), '-Wl,--no-whole-archive',
                      '-o', str(forced), '-lm'], check=True)
    subprocess.run([str(forced)], check=True)

    # The Apple branches (sys_icache_invalidate, QoS, thread names) against their SDK
    # declarations, transcribed: a syntax check, as no SDK is here.
    stub = tmp / 'apple'
    (stub / 'libkern').mkdir(parents=True)
    (stub / 'pthread').mkdir()
    (stub / 'libkern/OSCacheControl.h').write_text('#include <stddef.h>\nvoid sys_icache_invalidate(void *start, size_t len);\n')
    (stub / 'pthread/qos.h').write_text(
        '#include <pthread.h>\ntypedef unsigned int qos_class_t;\n#define QOS_CLASS_USER_INTERACTIVE 0x21u\n'
        'int pthread_attr_set_qos_class_np(pthread_attr_t *attr, qos_class_t qos_class, int relative_priority);\n'
        '#define pthread_setname_np(name) madeira_darwin_setname(name)\nint madeira_darwin_setname(const char *name);\n')
    # (-D_DEFAULT_SOURCE: glibc's usleep and clock_gettime, which Darwin declares by default.)
    subprocess.run([cc] + flags + ['-fsyntax-only', '-D__APPLE__', '-D_DEFAULT_SOURCE', '-I', str(stub)] + include
                   + [str(app / 'Emulators/EmulatorHost.c')], check=True)
    print('PASS Apple branches: sys_icache_invalidate, QoS class and thread name compile against their declarations')

print('check-emulator-host: PASS')
