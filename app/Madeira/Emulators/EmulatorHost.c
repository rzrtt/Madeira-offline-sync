// SPDX-License-Identifier: GPL-3.0-or-later
// Madeira Converter Exception: see LICENSE-EXCEPTION.md
//
// The host side of a console session; EmulatorHost.h says what each part is
// for. tests/host/check-emulator-host.py compiles this file on the host and
// runs the allocator, the mailboxes, the resampler, the pad mapping and a
// whole session against a fake core.
#if !defined(__APPLE__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   // the host tests: pthread_setname_np, usleep and clock_gettime under -std=c11
#endif
#include "EmulatorHost.h"
#include "../Winios/WiniosGamepad.h"

#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#include <pthread/qos.h>
#endif

// MARK: - Log

static _Atomic(madeira_console_log_fn) console_logger;

void madeira_console_set_logger(madeira_console_log_fn log) { atomic_store(&console_logger, log); }

static void emit(int level, const char *line)
{
    madeira_console_log_fn log = atomic_load(&console_logger);
    if (log) log(level, line);
    else fprintf(stderr, "%s\n", line);
}

void madeira_console_log(int level, const char *text)
{
    char line[1200];
    snprintf(line, sizeof line, "[console] %s", text ? text : "");
    emit(level, line);
}

static void logf_console(int level, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void logf_console(int level, const char *format, ...)
{
    char text[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    madeira_console_log(level, text);
}

static double monotonic_seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

// A core that logs every frame would otherwise fill madeira-log.txt (every line
// is a file write) and slow the very thread it reports on: a burst of 200
// lines, then 50 a second, and a count of what was left out.
typedef struct {
    pthread_mutex_t lock;
    double tokens, last;
    uint64_t dropped;
} log_bucket;

static int bucket_take(log_bucket *bucket, uint64_t *dropped)
{
    double now = monotonic_seconds();
    int ok;
    pthread_mutex_lock(&bucket->lock);
    bucket->tokens += (now - bucket->last) * 50.0;
    if (bucket->tokens > 200.0) bucket->tokens = 200.0;
    bucket->last = now;
    ok = bucket->tokens >= 1.0;
    if (ok) {
        bucket->tokens -= 1.0;
        *dropped = bucket->dropped;
        bucket->dropped = 0;
    } else {
        bucket->dropped++;
    }
    pthread_mutex_unlock(&bucket->lock);
    return ok;
}

// MARK: - Cores

static const madeira_emu_core *core_table(int system)
{
    switch (system) {
    case MADEIRA_EMU_SYSTEM_NDS: return madeira_emu_melonds();
    case MADEIRA_EMU_SYSTEM_3DS: return madeira_emu_azahar();
    case MADEIRA_EMU_SYSTEM_SWITCH: return madeira_emu_eden();
    default: return NULL;
    }
}

static atomic_int rejection_logged[4];

const madeira_emu_core *madeira_console_core(int system)
{
    const madeira_emu_core *core = core_table(system);
    const char *why = NULL;
    if (!core) return NULL;
    if (core->abi != MADEIRA_EMU_ABI) why = "it was built for another ABI";
    else if ((int)core->system != system) why = "its table names another system";
    else if (!core->create || !core->run || !core->stop || !core->destroy) why = "a required entry point is missing";
    else if (!core->extensions || !core->extensions[0]) why = "it lists no file extensions";
    if (!why) return core;
    if (system > 0 && system < 4 && !atomic_exchange(&rejection_logged[system], 1))
        logf_console(2, "the core linked for system %d is not used: %s (core ABI %u, host ABI %d)",
                     system, why, (unsigned)core->abi, MADEIRA_EMU_ABI);
    return NULL;
}

int madeira_console_linked(int system) { return madeira_console_core(system) != NULL; }

const char *madeira_console_core_name(int system)
{
    const madeira_emu_core *core = madeira_console_core(system);
    return core && core->name ? core->name : "";
}

const char *madeira_console_core_version(int system)
{
    const madeira_emu_core *core = madeira_console_core(system);
    return core && core->version ? core->version : "";
}

int madeira_console_extension_count(int system)
{
    const madeira_emu_core *core = madeira_console_core(system);
    int count = 0;
    if (!core) return 0;
    while (count < 64 && core->extensions[count]) count++;
    return count;
}

const char *madeira_console_extension(int system, int index)
{
    if (index < 0 || index >= madeira_console_extension_count(system)) return NULL;
    return madeira_console_core(system)->extensions[index];
}

int madeira_console_software_video(int system)
{
    const madeira_emu_core *core = madeira_console_core(system);
    return core && core->software_video;
}

// MARK: - JIT pool

enum { PAGE_FREE = 0, PAGE_USED = 1, PAGE_HOLE = 2 };

struct madeira_jit_pool {
    pthread_mutex_t lock;
    uint8_t *rx, *rw;
    size_t pages;
    uint8_t *state;       // per page: PAGE_FREE, PAGE_USED or PAGE_HOLE
    uint32_t *length;     // a block's length in pages, at its first page; 0 elsewhere
    size_t used, holes;   // pages
};

madeira_jit_pool *madeira_jit_pool_create(void *rx, void *rw, size_t size)
{
    madeira_jit_pool *pool;
    if (!rx || !rw || (uintptr_t)rx % MADEIRA_JIT_PAGE || (uintptr_t)rw % MADEIRA_JIT_PAGE ||
        size < MADEIRA_JIT_PAGE || size / MADEIRA_JIT_PAGE > UINT32_MAX)
        return NULL;
    pool = calloc(1, sizeof *pool);
    if (!pool) return NULL;
    pool->pages = size / MADEIRA_JIT_PAGE;
    pool->state = calloc(pool->pages, 1);
    pool->length = calloc(pool->pages, sizeof *pool->length);
    if (!pool->state || !pool->length) {
        free(pool->state);
        free(pool->length);
        free(pool);
        return NULL;
    }
    pool->rx = rx;
    pool->rw = rw;
    pthread_mutex_init(&pool->lock, NULL);
    return pool;
}

void madeira_jit_pool_exclude(madeira_jit_pool *pool, size_t offset, size_t end)
{
    size_t first, last, page;
    if (!pool || end <= offset) return;
    first = offset / MADEIRA_JIT_PAGE;
    last = end / MADEIRA_JIT_PAGE + (end % MADEIRA_JIT_PAGE != 0);   // every page the range touches
    if (last > pool->pages) last = pool->pages;
    pthread_mutex_lock(&pool->lock);
    for (page = first; page < last; page++) {
        if (pool->state[page] != PAGE_FREE) continue;
        pool->state[page] = PAGE_HOLE;
        pool->holes++;
    }
    pthread_mutex_unlock(&pool->lock);
}

void *madeira_jit_pool_alloc(madeira_jit_pool *pool, size_t size, void **rw)
{
    size_t need, run = 0, start = 0, page;
    if (rw) *rw = NULL;
    if (!pool || !size || size > pool->pages * MADEIRA_JIT_PAGE) return NULL;
    need = size / MADEIRA_JIT_PAGE + (size % MADEIRA_JIT_PAGE != 0);
    pthread_mutex_lock(&pool->lock);
    for (page = 0; page < pool->pages && run < need; page++) {
        if (pool->state[page] != PAGE_FREE) { run = 0; continue; }
        if (!run) start = page;
        run++;
    }
    if (run < need) {
        pthread_mutex_unlock(&pool->lock);
        return NULL;
    }
    memset(pool->state + start, PAGE_USED, need);
    pool->length[start] = (uint32_t)need;
    pool->used += need;
    pthread_mutex_unlock(&pool->lock);
    if (rw) *rw = pool->rw + start * MADEIRA_JIT_PAGE;
    return pool->rx + start * MADEIRA_JIT_PAGE;
}

static int pool_page(madeira_jit_pool *pool, const void *rx, size_t *page)
{
    uintptr_t address = (uintptr_t)rx, base = (uintptr_t)pool->rx;
    if (address < base || address - base >= pool->pages * MADEIRA_JIT_PAGE) return 0;
    if ((address - base) % MADEIRA_JIT_PAGE) return 0;
    *page = (address - base) / MADEIRA_JIT_PAGE;
    return 1;
}

int madeira_jit_pool_free(madeira_jit_pool *pool, void *rx)
{
    size_t page, count;
    if (!pool || !rx || !pool_page(pool, rx, &page)) return 0;
    pthread_mutex_lock(&pool->lock);
    count = pool->length[page];
    if (count) {
        memset(pool->state + page, PAGE_FREE, count);
        pool->length[page] = 0;
        pool->used -= count;
    }
    pthread_mutex_unlock(&pool->lock);
    return count != 0;
}

int madeira_jit_pool_invalidate(madeira_jit_pool *pool, void *rx, size_t size)
{
    uintptr_t address = (uintptr_t)rx, base, end;
    if (!pool || !rx || !size) return 0;
    base = (uintptr_t)pool->rx;
    end = base + pool->pages * MADEIRA_JIT_PAGE;
    if (address < base || address >= end || size > end - address) return 0;
#ifdef __APPLE__
    // The RX view: the data cache is physically tagged, so the lines written
    // through the RW alias are the ones cleaned here (JITAllocator.c does the same).
    sys_icache_invalidate(rx, size);
#else
    __builtin___clear_cache((char *)rx, (char *)rx + size);
#endif
    return 1;
}

size_t madeira_jit_pool_used(madeira_jit_pool *pool)
{
    size_t used;
    if (!pool) return 0;
    pthread_mutex_lock(&pool->lock);
    used = pool->used * MADEIRA_JIT_PAGE;
    pthread_mutex_unlock(&pool->lock);
    return used;
}

size_t madeira_jit_pool_capacity(madeira_jit_pool *pool)
{
    size_t capacity;
    if (!pool) return 0;
    pthread_mutex_lock(&pool->lock);
    capacity = (pool->pages - pool->holes) * MADEIRA_JIT_PAGE;
    pthread_mutex_unlock(&pool->lock);
    return capacity;
}

size_t madeira_jit_pool_release_all(madeira_jit_pool *pool)
{
    size_t page, released;
    if (!pool) return 0;
    pthread_mutex_lock(&pool->lock);
    released = pool->used * MADEIRA_JIT_PAGE;
    for (page = 0; page < pool->pages; page++) {
        if (pool->state[page] == PAGE_USED) pool->state[page] = PAGE_FREE;
        pool->length[page] = 0;
    }
    pool->used = 0;
    pthread_mutex_unlock(&pool->lock);
    return released;
}

// MARK: - Frames

// Three slots per screen. The core's thread copies a frame into `write` and
// swaps it with `ready`; the renderer swaps `ready` with `read` and uploads
// from `read`, which nobody else touches. Only the swaps hold `swap`, so the
// renderer (main thread) never waits for a copy and the core never waits for
// an upload.
typedef struct {
    uint8_t *pixels;
    size_t capacity;
    int width, height;
    size_t stride;
    uint64_t seq;
} frame_slot;

typedef struct {
    pthread_mutex_t producer;
    pthread_mutex_t swap;
    frame_slot slot[3];
    int write, ready, read;
    int fresh, have;
    uint64_t seq;
} frame_box;

static void box_init(frame_box *box)
{
    memset(box, 0, sizeof *box);
    pthread_mutex_init(&box->producer, NULL);
    pthread_mutex_init(&box->swap, NULL);
    box->write = 0;
    box->ready = 1;
    box->read = 2;
}

static void box_free(frame_box *box)
{
    for (int i = 0; i < 3; i++) free(box->slot[i].pixels);
    pthread_mutex_destroy(&box->producer);
    pthread_mutex_destroy(&box->swap);
}

static int box_put(frame_box *box, const void *pixels, int width, int height, size_t stride)
{
    size_t row, need;
    frame_slot *slot;
    int spare;
    if (!pixels || width <= 0 || height <= 0 || width > 8192 || height > 8192) return 0;
    row = (size_t)width * 4;
    if (stride < row) return 0;
    need = row * (size_t)height;
    pthread_mutex_lock(&box->producer);
    slot = &box->slot[box->write];
    if (slot->capacity < need) {
        uint8_t *grown = realloc(slot->pixels, need);
        if (!grown) {
            pthread_mutex_unlock(&box->producer);
            return 0;
        }
        slot->pixels = grown;
        slot->capacity = need;
    }
    if (stride == row) {
        memcpy(slot->pixels, pixels, need);
    } else {
        for (int y = 0; y < height; y++)
            memcpy(slot->pixels + (size_t)y * row, (const uint8_t *)pixels + (size_t)y * stride, row);
    }
    slot->width = width;
    slot->height = height;
    slot->stride = row;
    pthread_mutex_lock(&box->swap);
    slot->seq = ++box->seq;
    spare = box->ready;
    box->ready = box->write;
    box->write = spare;
    box->fresh = 1;
    pthread_mutex_unlock(&box->swap);
    pthread_mutex_unlock(&box->producer);
    return 1;
}

static int box_take(frame_box *box, madeira_console_frame *frame)
{
    frame_slot *slot;
    int have;
    pthread_mutex_lock(&box->swap);
    if (box->fresh) {
        int spare = box->read;
        box->read = box->ready;
        box->ready = spare;
        box->fresh = 0;
        box->have = 1;
    }
    have = box->have;
    pthread_mutex_unlock(&box->swap);
    if (!have) return 0;
    slot = &box->slot[box->read];
    frame->pixels = slot->pixels;
    frame->width = slot->width;
    frame->height = slot->height;
    frame->stride = slot->stride;
    frame->seq = slot->seq;
    return 1;
}

// MARK: - Audio

// Stereo float frames at the output rate. One producer at a time (the core's
// audio thread, under `producer`), one consumer (the render callback, no
// lock). The producer converts the core's rate with linear interpolation; the
// consumer keeps the latency between 40 and 150 ms: it waits for 40 ms before
// it plays (again, after running dry) and skips to 60 ms when the core ran
// ahead (a core paced by its own clock drifts against the output's).
#define AUDIO_CAPACITY 32768u   // frames, a power of two

typedef struct {
    float *data;
    _Atomic uint64_t written, read;
    atomic_uint rate;            // output Hz
    pthread_mutex_t producer;
    double phase;
    float last_left, last_right;
    int have_last;
    int primed;                  // consumer only
    atomic_uint_fast64_t underruns, skipped, dropped;
} audio_ring;

static int ring_init(audio_ring *ring)
{
    memset(ring, 0, sizeof *ring);
    ring->data = calloc((size_t)AUDIO_CAPACITY * 2, sizeof(float));
    if (!ring->data) return 0;
    atomic_init(&ring->written, 0);
    atomic_init(&ring->read, 0);
    atomic_init(&ring->rate, 48000);
    pthread_mutex_init(&ring->producer, NULL);
    return 1;
}

static void ring_free(audio_ring *ring)
{
    free(ring->data);
    pthread_mutex_destroy(&ring->producer);
}

static void ring_push(audio_ring *ring, const int16_t *samples, size_t frames, int rate)
{
    unsigned out_rate = atomic_load(&ring->rate);
    uint64_t written, space, dropped = 0;
    double step, t;
    float left, right;
    if (!samples || !frames || rate < 1000 || rate > 384000 || !out_rate) return;
    step = (double)rate / (double)out_rate;
    pthread_mutex_lock(&ring->producer);
    written = atomic_load_explicit(&ring->written, memory_order_relaxed);
    space = AUDIO_CAPACITY - (written - atomic_load_explicit(&ring->read, memory_order_acquire));
    if (!ring->have_last) {
        ring->last_left = samples[0] / 32768.0f;
        ring->last_right = samples[1] / 32768.0f;
        ring->phase = 0;
        ring->have_last = 1;
    }
    t = ring->phase;
    left = ring->last_left;
    right = ring->last_right;
    for (size_t i = 0; i < frames; i++) {
        float next_left = samples[2 * i] / 32768.0f, next_right = samples[2 * i + 1] / 32768.0f;
        // Output frames between the previous input frame (t = 0) and this one (t = 1).
        while (t < 1.0) {
            if (space) {
                size_t at = (size_t)(written & (AUDIO_CAPACITY - 1)) * 2;
                float f = (float)t;
                ring->data[at] = left + (next_left - left) * f;
                ring->data[at + 1] = right + (next_right - right) * f;
                written++;
                space--;
            } else {
                dropped++;
            }
            t += step;
        }
        t -= 1.0;
        left = next_left;
        right = next_right;
    }
    ring->phase = t;
    ring->last_left = left;
    ring->last_right = right;
    atomic_store_explicit(&ring->written, written, memory_order_release);
    pthread_mutex_unlock(&ring->producer);
    if (dropped) atomic_fetch_add(&ring->dropped, dropped);
}

static void ring_pull(audio_ring *ring, float *left, float *right, uint32_t frames)
{
    uint64_t rate = atomic_load(&ring->rate);
    uint64_t written = atomic_load_explicit(&ring->written, memory_order_acquire);
    uint64_t read = atomic_load_explicit(&ring->read, memory_order_relaxed);
    uint64_t available = written - read;
    uint64_t prefill = rate * 40 / 1000, target = rate * 60 / 1000, high = rate * 150 / 1000;
    uint32_t n = 0;
    if (high > AUDIO_CAPACITY - 1) high = AUDIO_CAPACITY - 1;
    if (available > high) {
        uint64_t skip = available - target;
        read += skip;
        available -= skip;
        atomic_fetch_add(&ring->skipped, skip);
    }
    if (!ring->primed && available >= prefill) ring->primed = 1;
    if (ring->primed) {
        n = available < frames ? (uint32_t)available : frames;
        for (uint32_t i = 0; i < n; i++) {
            size_t at = (size_t)((read + i) & (AUDIO_CAPACITY - 1)) * 2;
            if (left) left[i] = ring->data[at];
            if (right) right[i] = ring->data[at + 1];
        }
        if (n < frames) {
            ring->primed = 0;
            atomic_fetch_add(&ring->underruns, 1);
        }
    }
    for (uint32_t i = n; i < frames; i++) {
        if (left) left[i] = 0;
        if (right) right[i] = 0;
    }
    atomic_store_explicit(&ring->read, read + n, memory_order_release);
}

// MARK: - Input

#define XI_DPAD_UP 0x0001
#define XI_DPAD_DOWN 0x0002
#define XI_DPAD_LEFT 0x0004
#define XI_DPAD_RIGHT 0x0008
#define XI_START 0x0010
#define XI_BACK 0x0020
#define XI_LEFT_THUMB 0x0040
#define XI_RIGHT_THUMB 0x0080
#define XI_LEFT_SHOULDER 0x0100
#define XI_RIGHT_SHOULDER 0x0200
#define XI_GUIDE 0x0400
#define XI_A 0x1000
#define XI_B 0x2000
#define XI_X 0x4000
#define XI_Y 0x8000
#define XI_TRIGGER_THRESHOLD 30   // XINPUT_GAMEPAD_TRIGGER_THRESHOLD

static float stick_axis(int16_t value) { return value < 0 ? value / 32768.0f : value / 32767.0f; }

void madeira_console_map_pad(int system, uint16_t buttons, uint8_t left_trigger, uint8_t right_trigger,
                             int16_t lx, int16_t ly, int16_t rx, int16_t ry, madeira_emu_input *out)
{
    static const struct { uint16_t xinput; uint32_t console; } table[] = {
        { XI_A, MADEIRA_EMU_BUTTON_B }, { XI_B, MADEIRA_EMU_BUTTON_A },
        { XI_X, MADEIRA_EMU_BUTTON_Y }, { XI_Y, MADEIRA_EMU_BUTTON_X },
        { XI_LEFT_SHOULDER, MADEIRA_EMU_BUTTON_L }, { XI_RIGHT_SHOULDER, MADEIRA_EMU_BUTTON_R },
        { XI_START, MADEIRA_EMU_BUTTON_START }, { XI_BACK, MADEIRA_EMU_BUTTON_SELECT },
        { XI_DPAD_UP, MADEIRA_EMU_BUTTON_UP }, { XI_DPAD_DOWN, MADEIRA_EMU_BUTTON_DOWN },
        { XI_DPAD_LEFT, MADEIRA_EMU_BUTTON_LEFT }, { XI_DPAD_RIGHT, MADEIRA_EMU_BUTTON_RIGHT },
        { XI_GUIDE, MADEIRA_EMU_BUTTON_HOME },
        { XI_LEFT_THUMB, MADEIRA_EMU_BUTTON_LSTICK }, { XI_RIGHT_THUMB, MADEIRA_EMU_BUTTON_RSTICK },
    };
    uint32_t held = 0;
    if (!out) return;
    memset(out, 0, sizeof *out);
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++)
        if (buttons & table[i].xinput) held |= table[i].console;
    if (left_trigger >= XI_TRIGGER_THRESHOLD) held |= MADEIRA_EMU_BUTTON_ZL;
    if (right_trigger >= XI_TRIGGER_THRESHOLD) held |= MADEIRA_EMU_BUTTON_ZR;
    out->left_x = stick_axis(lx);
    out->left_y = stick_axis(ly);
    out->right_x = stick_axis(rx);
    out->right_y = stick_axis(ry);
    if (system == MADEIRA_EMU_SYSTEM_NDS) {
        // No triggers and no stick on a DS: the triggers are its shoulders too,
        // and the left stick past half way presses the D-pad.
        if (held & MADEIRA_EMU_BUTTON_ZL) held |= MADEIRA_EMU_BUTTON_L;
        if (held & MADEIRA_EMU_BUTTON_ZR) held |= MADEIRA_EMU_BUTTON_R;
        if (out->left_x <= -0.5f) held |= MADEIRA_EMU_BUTTON_LEFT;
        if (out->left_x >= 0.5f) held |= MADEIRA_EMU_BUTTON_RIGHT;
        if (out->left_y >= 0.5f) held |= MADEIRA_EMU_BUTTON_UP;
        if (out->left_y <= -0.5f) held |= MADEIRA_EMU_BUTTON_DOWN;
    }
    out->buttons = held;
}

static int input_equal(const madeira_emu_input *a, const madeira_emu_input *b)
{
    return a->buttons == b->buttons && a->left_x == b->left_x && a->left_y == b->left_y &&
           a->right_x == b->right_x && a->right_y == b->right_y && a->touching == b->touching &&
           a->touch_x == b->touch_x && a->touch_y == b->touch_y;
}

// MARK: - Session

struct madeira_console {
    int system;
    const madeira_emu_core *core;
    madeira_emu *emu;
    madeira_jit_pool *pool;
    madeira_emu_host host;
    char name[64];
    _Atomic(void *) layer;

    frame_box screens[2];
    atomic_uint_fast64_t frames;
    audio_ring audio;

    pthread_mutex_t input_lock;     // the touch state, what was sent, and set_input itself
    madeira_emu_input sent;
    int sent_valid;
    int touching;
    float touch_x, touch_y;

    pthread_t run_thread, input_thread;
    int run_started, input_started;
    atomic_int ended, result, stopping, input_quit;
    atomic_int refused_frame, refused_invalidate, refused_free, blocks_logged;

    log_bucket log;
};

static void *host_jit_alloc(void *user, size_t size, void **rw)
{
    madeira_console *console = user;
    void *rx = console->pool ? madeira_jit_pool_alloc(console->pool, size, rw) : NULL;
    if (rx) {
        // Cores take a code cache or a few; the first 16 blocks are enough to see how.
        if (atomic_fetch_add(&console->blocks_logged, 1) < 16)
            logf_console(0, "%s: JIT block of %zu KB at %p (%zu of %zu MB in use)", console->name, size >> 10, rx,
                         madeira_jit_pool_used(console->pool) >> 20, madeira_jit_pool_capacity(console->pool) >> 20);
    } else {
        if (rw) *rw = NULL;
        logf_console(1, "%s: JIT block of %zu KB refused: %s", console->name, size >> 10,
                     console->pool ? "the pool has no free run that large" : "this session has no JIT pool");
    }
    return rx;
}

static void host_jit_free(void *user, void *rx, size_t size)
{
    madeira_console *console = user;
    (void)size;
    if (!rx) return;
    if ((!console->pool || !madeira_jit_pool_free(console->pool, rx)) && !atomic_exchange(&console->refused_free, 1))
        logf_console(1, "%s: jit_free(%p) does not name a block; ignored (reported once)", console->name, rx);
}

static void host_jit_invalidate(void *user, void *rx, size_t size)
{
    madeira_console *console = user;
    if ((!console->pool || !madeira_jit_pool_invalidate(console->pool, rx, size)) &&
        !atomic_exchange(&console->refused_invalidate, 1))
        logf_console(1, "%s: jit_invalidate(%p, %zu) is outside the JIT pool; ignored (reported once)",
                     console->name, rx, size);
}

static void host_video_frame(void *user, int screen, const void *pixels, int width, int height, size_t stride)
{
    madeira_console *console = user;
    if (screen >= 0 && screen < 2 && box_put(&console->screens[screen], pixels, width, height, stride)) {
        atomic_fetch_add(&console->frames, 1);
    } else if (!atomic_exchange(&console->refused_frame, 1)) {
        logf_console(1, "%s: frame refused: screen %d, %dx%d, stride %zu (reported once)",
                     console->name, screen, width, height, stride);
    }
}

static void *host_metal_layer(void *user)
{
    madeira_console *console = user;
    return atomic_load(&console->layer);
}

static void host_audio(void *user, const int16_t *samples, size_t frames, int sample_rate)
{
    madeira_console *console = user;
    ring_push(&console->audio, samples, frames, sample_rate);
}

static void host_log(void *user, int level, const char *line)
{
    madeira_console *console = user;
    uint64_t dropped = 0;
    char text[1024];
    size_t length;
    if (!line || !bucket_take(&console->log, &dropped)) return;
    if (dropped)
        logf_console(1, "%s: %llu log lines left out (more than 50 a second)", console->name,
                     (unsigned long long)dropped);
    snprintf(text, sizeof text, "%s: %s", console->name, line);
    length = strlen(text);
    while (length && (text[length - 1] == '\n' || text[length - 1] == '\r')) text[--length] = 0;
    madeira_console_log(level < 0 ? 0 : level > 2 ? 2 : level, text);
}

madeira_console *madeira_console_create(int system, madeira_jit_pool *pool)
{
    const madeira_emu_core *core = madeira_console_core(system);
    madeira_console *console;
    if (!core) return NULL;
    console = calloc(1, sizeof *console);
    if (!console) return NULL;
    if (!ring_init(&console->audio)) {
        free(console);
        return NULL;
    }
    console->system = system;
    console->core = core;
    console->pool = pool;
    snprintf(console->name, sizeof console->name, "%s", core->name && core->name[0] ? core->name : "core");
    box_init(&console->screens[0]);
    box_init(&console->screens[1]);
    pthread_mutex_init(&console->input_lock, NULL);
    pthread_mutex_init(&console->log.lock, NULL);
    console->log.tokens = 200.0;
    console->log.last = monotonic_seconds();
    console->host.user = console;
    console->host.jit_alloc = host_jit_alloc;
    console->host.jit_free = host_jit_free;
    console->host.jit_invalidate = host_jit_invalidate;
    console->host.video_frame = host_video_frame;
    console->host.metal_layer = host_metal_layer;
    console->host.audio = host_audio;
    console->host.log = host_log;
    return console;
}

void madeira_console_set_metal_layer(madeira_console *console, void *layer)
{
    if (console) atomic_store(&console->layer, layer);
}

void madeira_console_set_audio_rate(madeira_console *console, double rate)
{
    if (console && rate >= 8000 && rate <= 384000) atomic_store(&console->audio.rate, (unsigned)lround(rate));
}

static void set_error(char *error, size_t size, const char *text)
{
    if (error && size) snprintf(error, size, "%s", text);
}

int madeira_console_open(madeira_console *console, const char *rom_path, const char *data_dir,
                         const char *cache_dir, const char *config, char *error, size_t error_size)
{
    madeira_emu_start start = { rom_path, data_dir, cache_dir, config };
    char why[512] = { 0 };
    const char *file;
    madeira_emu *emu;
    set_error(error, error_size, "");
    if (!console || console->emu || !rom_path) {
        set_error(error, error_size, "The session was not set up.");
        return 0;
    }
    file = strrchr(rom_path, '/');
    logf_console(0, "%s %s: starting %s (JIT pool %zu MB, %s video)", console->name,
                 console->core->version ? console->core->version : "", file ? file + 1 : rom_path,
                 madeira_jit_pool_capacity(console->pool) >> 20, console->core->software_video ? "software" : "Vulkan");
    emu = console->core->create(&console->host, &start, why, sizeof why);
    why[sizeof why - 1] = 0;
    if (!emu) {
        if (!why[0]) snprintf(why, sizeof why, "%s could not start this game.", console->name);
        logf_console(2, "%s: create failed: %s", console->name, why);
        set_error(error, error_size, why);
        return 0;
    }
    console->emu = emu;
    pthread_mutex_lock(&console->input_lock);
    console->sent_valid = 0;   // the first poll sends the state as it is
    pthread_mutex_unlock(&console->input_lock);
    return 1;
}

static void name_thread(const char *name)
{
#ifdef __APPLE__
    pthread_setname_np(name);
#else
    pthread_setname_np(pthread_self(), name);
#endif
}

static void *run_main(void *argument)
{
    madeira_console *console = argument;
    int result;
    name_thread("madeira.console");
    logf_console(0, "%s: running", console->name);
    result = console->core->run(console->emu);
    atomic_store(&console->result, result);
    atomic_store(&console->ended, 1);
    logf_console(result ? 2 : 0, "%s: run() returned %d", console->name, result);
    return NULL;
}

static void *input_main(void *argument)
{
    madeira_console *console = argument;
    name_thread("madeira.console.input");
    while (!atomic_load(&console->input_quit)) {
        madeira_console_poll_input(console);
        usleep(4000);
    }
    return NULL;
}

static void thread_attributes(pthread_attr_t *attributes, size_t stack)
{
    pthread_attr_init(attributes);
    if (stack) pthread_attr_setstacksize(attributes, stack);
#ifdef __APPLE__
    pthread_attr_set_qos_class_np(attributes, QOS_CLASS_USER_INTERACTIVE, 0);
#endif
}

int madeira_console_run(madeira_console *console)
{
    pthread_attr_t attributes;
    int failed;
    if (!console || !console->emu || console->run_started) return 0;
    // Recompilers and their interpreters recurse deeply; 16 MB is what a main thread
    // gets on macOS, where these cores are developed.
    thread_attributes(&attributes, (size_t)16 << 20);
    failed = pthread_create(&console->run_thread, &attributes, run_main, console);
    pthread_attr_destroy(&attributes);
    if (failed) {
        logf_console(2, "%s: the emulation thread could not start (%d)", console->name, failed);
        return 0;
    }
    console->run_started = 1;
    thread_attributes(&attributes, 0);
    failed = pthread_create(&console->input_thread, &attributes, input_main, console);
    pthread_attr_destroy(&attributes);
    if (failed) logf_console(1, "%s: the input thread could not start (%d); controllers will not reach the game",
                             console->name, failed);
    else console->input_started = 1;
    return 1;
}

void madeira_console_stop(madeira_console *console)
{
    if (!console || !console->emu || atomic_exchange(&console->stopping, 1)) return;
    if (!atomic_load(&console->ended)) {
        logf_console(0, "%s: stop requested", console->name);
        console->core->stop(console->emu);
    }
}

int madeira_console_ended(madeira_console *console, int *result)
{
    if (!console || !atomic_load(&console->ended)) return 0;
    if (result) *result = atomic_load(&console->result);
    return 1;
}

void madeira_console_pause(madeira_console *console, int paused)
{
    if (console && console->emu && console->core->pause && !atomic_load(&console->ended))
        console->core->pause(console->emu, paused != 0);
}

static int send_input_locked(madeira_console *console, const madeira_emu_input *pad)
{
    madeira_emu_input input = *pad;
    input.touching = console->touching != 0;
    input.touch_x = console->touching ? console->touch_x : 0;
    input.touch_y = console->touching ? console->touch_y : 0;
    if (console->sent_valid && input_equal(&input, &console->sent)) return 0;
    console->sent = input;
    console->sent_valid = 1;
    if (console->emu && console->core->set_input && !atomic_load(&console->ended))
        console->core->set_input(console->emu, &input);
    return 1;
}

static void read_pad(madeira_console *console, madeira_emu_input *out)
{
    struct winios_gamepad pad;
    if (!winios_gamepad_get_state(0, &pad)) memset(&pad, 0, sizeof pad);
    madeira_console_map_pad(console->system, pad.buttons, pad.left_trigger, pad.right_trigger,
                            pad.lx, pad.ly, pad.rx, pad.ry, out);
}

int madeira_console_poll_input(madeira_console *console)
{
    madeira_emu_input pad;
    int sent;
    if (!console) return 0;
    read_pad(console, &pad);
    pthread_mutex_lock(&console->input_lock);
    sent = send_input_locked(console, &pad);
    pthread_mutex_unlock(&console->input_lock);
    return sent;
}

static float unit(float value)
{
    if (!(value >= 0.0f)) return 0.0f;   // also NaN
    return value > 1.0f ? 1.0f : value;
}

void madeira_console_set_touch(madeira_console *console, int touching, float x, float y)
{
    madeira_emu_input pad;
    if (!console) return;
    read_pad(console, &pad);
    pthread_mutex_lock(&console->input_lock);
    console->touching = touching != 0;
    console->touch_x = unit(x);
    console->touch_y = unit(y);
    send_input_locked(console, &pad);
    pthread_mutex_unlock(&console->input_lock);
}

void madeira_console_surface_resized(madeira_console *console, int width, int height)
{
    if (console && console->emu && console->core->surface_resized && width > 0 && height > 0 &&
        !atomic_load(&console->ended))
        console->core->surface_resized(console->emu, width, height);
}

int madeira_console_touch_rect(madeira_console *console, float rect[4])
{
    float r[4] = { 0, 0, 0, 0 };
    if (!console || !console->emu || console->core->software_video || !console->core->touch_screen_rect || !rect)
        return 0;
    if (!console->core->touch_screen_rect(console->emu, r)) return 0;
    for (int i = 0; i < 4; i++)
        if (!isfinite(r[i])) return 0;
    if (r[2] <= 0 || r[3] <= 0) return 0;
    memcpy(rect, r, sizeof r);
    return 1;
}

int madeira_console_save_state(madeira_console *console, const char *path)
{
    int ok;
    if (!console || !console->emu || !path || !console->core->save_state) return 0;
    ok = console->core->save_state(console->emu, path);
    logf_console(ok ? 0 : 2, "%s: save state %s", console->name, ok ? "written" : "failed");
    return ok;
}

int madeira_console_load_state(madeira_console *console, const char *path)
{
    int ok;
    if (!console || !console->emu || !path || !console->core->load_state) return 0;
    ok = console->core->load_state(console->emu, path);
    logf_console(ok ? 0 : 2, "%s: load state %s", console->name, ok ? "done" : "failed");
    return ok;
}

int madeira_console_take_frame(madeira_console *console, int screen, madeira_console_frame *frame)
{
    if (!console || !frame || screen < 0 || screen > 1) return 0;
    return box_take(&console->screens[screen], frame);
}

uint64_t madeira_console_frame_count(madeira_console *console)
{
    return console ? (uint64_t)atomic_load(&console->frames) : 0;
}

void madeira_console_audio_pull(madeira_console *console, float *left, float *right, uint32_t frames)
{
    if (!console) {
        for (uint32_t i = 0; i < frames; i++) {
            if (left) left[i] = 0;
            if (right) right[i] = 0;
        }
        return;
    }
    ring_pull(&console->audio, left, right, frames);
}

void madeira_console_destroy(madeira_console *console)
{
    size_t left;
    if (!console) return;
    if (console->run_started) {
        madeira_console_stop(console);
        pthread_join(console->run_thread, NULL);
    }
    if (console->input_started) {
        atomic_store(&console->input_quit, 1);
        pthread_join(console->input_thread, NULL);
    }
    if (console->emu) console->core->destroy(console->emu);
    console->emu = NULL;
    left = madeira_jit_pool_release_all(console->pool);
    logf_console(0, "%s: session ended: %llu frames; audio %llu underruns, %llu frames skipped, %llu dropped%s",
                 console->name, (unsigned long long)atomic_load(&console->frames),
                 (unsigned long long)atomic_load(&console->audio.underruns),
                 (unsigned long long)atomic_load(&console->audio.skipped),
                 (unsigned long long)atomic_load(&console->audio.dropped),
                 left ? "; JIT blocks the core left allocated were released" : "");
    box_free(&console->screens[0]);
    box_free(&console->screens[1]);
    ring_free(&console->audio);
    pthread_mutex_destroy(&console->input_lock);
    pthread_mutex_destroy(&console->log.lock);
    free(console);
}
