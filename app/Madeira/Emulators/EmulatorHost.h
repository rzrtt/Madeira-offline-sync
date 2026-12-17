// SPDX-License-Identifier: GPL-3.0-or-later
// Madeira Converter Exception: see LICENSE-EXCEPTION.md
//
// The host side of a console session (docs/emulators/README.md), in C so the
// parts that run on the core's own threads never touch Swift objects:
//
//  - which cores are linked, and whether their tables fit this host;
//  - the JIT pool allocator behind host->jit_alloc/jit_free/jit_invalidate;
//  - a mailbox per screen for software frames (host->video_frame);
//  - a ring buffer with sample-rate conversion for host->audio;
//  - player 1 (WiniosGamepad's slot 0, which GamepadInput fills from the
//    physical pad and the touch controls) and the touch screen, mapped to
//    madeira_emu_input and sent to the core whenever they change;
//  - the thread run() blocks on, and the log lines, with a [console] prefix.
//
// Swift (Emulators/ConsoleSession.swift) owns the session: it creates one of
// these, hands it paths, the Metal layer and the audio rate, and polls it.
// Every function may be called from any thread unless its comment says
// otherwise. Pointers handed to Swift are opaque.
#ifndef MADEIRA_EMULATOR_HOST_H
#define MADEIRA_EMULATOR_HOST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "madeira_emu.h"

#ifdef __cplusplus
extern "C" {
#endif

// MARK: - Cores

/// The core for `system` (MADEIRA_EMU_SYSTEM_*), or NULL when its library is
/// not linked (the weak stand-in answered) or its table does not fit this
/// host: another ABI, another system, or a required entry point missing. A
/// rejected table is logged once.
const madeira_emu_core *madeira_console_core(int system);
/// 1 when madeira_console_core(system) is not NULL.
int madeira_console_linked(int system);
/// The core's name and pinned version; "" when not linked.
const char *madeira_console_core_name(int system);
const char *madeira_console_core_version(int system);
/// The core's file extensions (lowercase, no dot); 0 and NULL when not linked.
int madeira_console_extension_count(int system);
const char *madeira_console_extension(int system, int index);
/// 1 when the core draws through video_frame, 0 when it renders with Vulkan
/// into the host's CAMetalLayer (or is not linked).
int madeira_console_software_video(int system);

// MARK: - JIT pool

/// The pool's page: what jit_alloc rounds to and hands out.
#define MADEIRA_JIT_PAGE ((size_t)16384)

/// An allocator over this app run's JIT pool (StikJITHelper.allocatePool): RX
/// and RW are two views of the same `size` bytes. One session uses it at a
/// time; everything a session leaves allocated is released when it ends.
typedef struct madeira_jit_pool madeira_jit_pool;

/// NULL when the views are not 16 KB aligned or the pool is smaller than a page.
madeira_jit_pool *madeira_jit_pool_create(void *rx, void *rw, size_t size);
/// Never hands out pool offsets [offset, end): a split pool's holes
/// (StikJITHelper.poolHole, poolHole2) are not pool memory.
void madeira_jit_pool_exclude(madeira_jit_pool *pool, size_t offset, size_t end);
/// The RX address of `size` bytes rounded up to whole pages, first fit, with
/// the RW alias in *rw; NULL (and *rw NULL) when no run of pages is free.
void *madeira_jit_pool_alloc(madeira_jit_pool *pool, size_t size, void **rw);
/// Frees a block by its RX address; 0 when `rx` does not start a block.
int madeira_jit_pool_free(madeira_jit_pool *pool, void *rx);
/// Makes code written through the RW alias visible at [rx, rx + size): the
/// instruction cache is invalidated for the part inside the pool. 0 when the
/// range is not inside the pool (nothing is done then).
int madeira_jit_pool_invalidate(madeira_jit_pool *pool, void *rx, size_t size);
/// Bytes handed out, and bytes that can be (the pool without its holes).
size_t madeira_jit_pool_used(madeira_jit_pool *pool);
size_t madeira_jit_pool_capacity(madeira_jit_pool *pool);
/// Frees every block (a session ended); returns the bytes that were in use.
size_t madeira_jit_pool_release_all(madeira_jit_pool *pool);

// MARK: - Input

/// Player 1's XInput state, by position, as the console's own controller has
/// its buttons: XInput A (bottom) is the console's B, B (right) is A, X (left)
/// is Y, Y (top) is X. LB/RB are L/R, the triggers ZL/ZR (on a DS, which has
/// none, L/R as well), Menu/View are Start/Select (Switch: Plus/Minus), the
/// guide button is Home. A DS has no stick: the left stick presses the D-pad.
/// Touch fields are left at rest.
void madeira_console_map_pad(int system, uint16_t buttons, uint8_t left_trigger, uint8_t right_trigger,
                             int16_t lx, int16_t ly, int16_t rx, int16_t ry, madeira_emu_input *out);

// MARK: - Session

typedef struct madeira_console madeira_console;

/// One software frame as Swift reads it (madeira_console_take_frame): BGRX
/// rows, `stride` bytes apart. `seq` grows with every new frame of the screen.
typedef struct {
    const void *pixels;
    int width;
    int height;
    size_t stride;
    uint64_t seq;
} madeira_console_frame;

/// A session for `system`'s linked core, with the run's pool (NULL: the core
/// gets no executable memory and runs its interpreter). NULL when the core is
/// not linked.
madeira_console *madeira_console_create(int system, madeira_jit_pool *pool);
/// The CAMetalLayer a Vulkan core renders into (host->metal_layer), as an
/// unretained pointer; the caller keeps it alive for the whole session.
void madeira_console_set_metal_layer(madeira_console *console, void *layer);
/// The audio engine's output rate, which host->audio converts to (48000 until set).
void madeira_console_set_audio_rate(madeira_console *console, double rate);
/// Calls the core's create(). Returns 1 on success; else 0 with a one-line
/// reason in `error`.
int madeira_console_open(madeira_console *console, const char *rom_path, const char *data_dir,
                         const char *cache_dir, const char *config, char *error, size_t error_size);
/// Starts run() on a thread of its own (user-interactive QoS, 16 MB stack)
/// and the input thread that sends player 1 every 4 ms when it changed.
/// Returns 0 when a thread could not start.
int madeira_console_run(madeira_console *console);
/// Asks run() to return (core->stop); the session ends once it has.
void madeira_console_stop(madeira_console *console);
/// 1 once run() returned, with its result in *result (0: stopped normally).
int madeira_console_ended(madeira_console *console, int *result);
void madeira_console_pause(madeira_console *console, int paused);
/// A finger on the touch screen at (x, y), 0...1 from its top left; sent at
/// once when it changed.
void madeira_console_set_touch(madeira_console *console, int touching, float x, float y);
/// Reads player 1 and sends the input if anything changed; 1 when it sent.
/// The input thread calls this; it is public for the host tests.
int madeira_console_poll_input(madeira_console *console);
/// The Vulkan surface's size in pixels changed.
void madeira_console_surface_resized(madeira_console *console, int width, int height);
/// Where a Vulkan core draws the touch screen, normalized {x, y, w, h}; 0
/// for software video (the host lays the screens out) or no answer.
int madeira_console_touch_rect(madeira_console *console, float rect[4]);
int madeira_console_save_state(madeira_console *console, const char *path);
int madeira_console_load_state(madeira_console *console, const char *path);
/// The newest frame of `screen` (0 top or only, 1 touch screen): 1 with it
/// in *frame, 0 before the screen's first frame. The pixels stay valid until
/// the next call for the same screen; call from one thread (the renderer).
int madeira_console_take_frame(madeira_console *console, int screen, madeira_console_frame *frame);
/// Frames the core delivered so far, all screens together.
uint64_t madeira_console_frame_count(madeira_console *console);
/// Fills `frames` frames of the audio output (two non-interleaved channels)
/// from the ring, silence where it ran dry. Call from the audio render thread.
void madeira_console_audio_pull(madeira_console *console, float *left, float *right, uint32_t frames);
/// Asks the core to stop if it still runs, waits for run() to return, then
/// destroys the core, frees its pool blocks and the session. Blocks: call it
/// once madeira_console_ended() said so, off the main thread.
void madeira_console_destroy(madeira_console *console);

// MARK: - Log

/// Where the [console] lines go (Swift: LogStore). level: 0 info, 1 warning,
/// 2 error. Lines from cores are limited to a burst of 200, then 50 a second.
typedef void (*madeira_console_log_fn)(int level, const char *line);
void madeira_console_set_logger(madeira_console_log_fn log);
/// A host line, formatted as "[console] <text>".
void madeira_console_log(int level, const char *text);

#ifdef __cplusplus
}
#endif

#endif /* MADEIRA_EMULATOR_HOST_H */
