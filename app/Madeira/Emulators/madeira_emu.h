/*
 * madeira_emu.h: the contract between Madeira (the host app) and a console
 * emulator core: melonDS (DS), Azahar (3DS, Citra's successor), Eden (Switch).
 * ABI version MADEIRA_EMU_ABI; a change that breaks a core raises it.
 *
 * Linking. Each core is a static library built by build/<core>-ios/build.sh,
 * with its bridge (build/<core>-ios/bridge/) compiled into it. It exports ONE
 * C function returning its table: madeira_emu_melonds, madeira_emu_azahar,
 * madeira_emu_eden. The app defines weak stand-ins for all three that return
 * NULL (app/Madeira/Emulators/EmulatorCores.c), and the link force-loads a
 * core's library only when CI built it, so the app builds and runs with any
 * subset of cores. A core never exports other unprefixed C symbols that could
 * collide with Wine, FEX, Mesa, MoltenVK or another core (C++ symbols stay in
 * their own namespaces; vendored third-party code shared by two cores, such as
 * dynarmic, must be built with a core-specific namespace or hidden visibility).
 *
 * Threads. The host calls create(), then run() on a thread of its own; run()
 * returns once stop() was called or the core failed. set_input(), pause(),
 * stop(), surface_resized() and the state calls may come from any thread.
 * Host callbacks may come from any core thread and must not block for long.
 *
 * Generated code. iOS gives an app executable memory only through Madeira's
 * JIT pool, which the debugger prepares (StikJITHelper.allocatePool,
 * JITAllocator.h). The pool has two views of the same pages: code is written
 * through the RW address and executed at the RX address. A core must not use
 * MAP_JIT, pthread_jit_write_protect_np, or mprotect/mmap with PROT_EXEC; it
 * gets code memory only from host->jit_alloc, writes it through the RW alias,
 * and calls host->jit_invalidate on the RX range before executing it. A core
 * whose JIT is not wired up yet runs its interpreter instead.
 *
 * Files. A core reads only what start->rom_path and the folders name. Game
 * files, BIOS, firmware and keys are the player's own dumps, placed in the
 * Files app; a core never downloads any of them and fails with a clear error
 * when a required one is missing.
 */
#ifndef MADEIRA_EMU_H
#define MADEIRA_EMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MADEIRA_EMU_ABI 1

typedef enum {
    MADEIRA_EMU_SYSTEM_NDS = 1,     /* Nintendo DS / DSi: melonDS */
    MADEIRA_EMU_SYSTEM_3DS = 2,     /* Nintendo 3DS: Azahar */
    MADEIRA_EMU_SYSTEM_SWITCH = 3,  /* Nintendo Switch: Eden */
} madeira_emu_system;

/* Buttons: one mask for every system (a core ignores the ones it lacks). */
enum {
    MADEIRA_EMU_BUTTON_A = 1u << 0,
    MADEIRA_EMU_BUTTON_B = 1u << 1,
    MADEIRA_EMU_BUTTON_X = 1u << 2,
    MADEIRA_EMU_BUTTON_Y = 1u << 3,
    MADEIRA_EMU_BUTTON_L = 1u << 4,
    MADEIRA_EMU_BUTTON_R = 1u << 5,
    MADEIRA_EMU_BUTTON_ZL = 1u << 6,
    MADEIRA_EMU_BUTTON_ZR = 1u << 7,
    MADEIRA_EMU_BUTTON_START = 1u << 8,     /* Switch: Plus */
    MADEIRA_EMU_BUTTON_SELECT = 1u << 9,    /* Switch: Minus */
    MADEIRA_EMU_BUTTON_UP = 1u << 10,
    MADEIRA_EMU_BUTTON_DOWN = 1u << 11,
    MADEIRA_EMU_BUTTON_LEFT = 1u << 12,
    MADEIRA_EMU_BUTTON_RIGHT = 1u << 13,
    MADEIRA_EMU_BUTTON_HOME = 1u << 14,
    MADEIRA_EMU_BUTTON_LSTICK = 1u << 15,
    MADEIRA_EMU_BUTTON_RSTICK = 1u << 16,
    MADEIRA_EMU_BUTTON_CAPTURE = 1u << 17,  /* Switch: Capture */
    MADEIRA_EMU_BUTTON_LID = 1u << 18,      /* DS: held = lid closed */
};

typedef struct {
    uint32_t buttons;                   /* MADEIRA_EMU_BUTTON_* held now */
    float left_x, left_y;               /* -1...1, +y up: 3DS circle pad, Switch left stick */
    float right_x, right_y;             /* -1...1, +y up: 3DS C-stick, Switch right stick */
    bool touching;                      /* a finger on the touch screen */
    float touch_x, touch_y;             /* 0...1 across the touch screen, origin top left */
} madeira_emu_input;

typedef struct {
    void *user;                         /* passed back to every callback */

    /* Executable memory from the JIT pool: returns the RX address of `size`
     * bytes (rounded up to 16 KB pages) and writes the RW alias to *rw, or
     * returns NULL (no pool, or it is full). Free with jit_free. */
    void *(*jit_alloc)(void *user, size_t size, void **rw);
    void (*jit_free)(void *user, void *rx, size_t size);
    /* Makes code written through the RW alias visible at [rx, rx + size). */
    void (*jit_invalidate)(void *user, void *rx, size_t size);

    /* Software frames: one call per screen per frame. Pixels are 32-bit
     * words, B, G, R, X in memory (MTLPixelFormatBGRA8Unorm, alpha ignored).
     * `screen` 0 is the top (or only) screen, 1 the touch screen. The host
     * copies the pixels before returning. */
    void (*video_frame)(void *user, int screen, const void *pixels,
                        int width, int height, size_t stride_bytes);

    /* Vulkan renderers (MoltenVK): the CAMetalLayer to create the VkSurface
     * on (VK_EXT_metal_surface), as a void *. NULL when the host has none. */
    void *(*metal_layer)(void *user);

    /* Interleaved signed 16-bit stereo; `frames` counts stereo pairs. */
    void (*audio)(void *user, const int16_t *samples, size_t frames, int sample_rate);

    /* One line, no newline. level: 0 info, 1 warning, 2 error. */
    void (*log)(void *user, int level, const char *line);
} madeira_emu_host;

typedef struct {
    const char *rom_path;               /* the game file */
    const char *data_dir;               /* kept: saves, states, the player's BIOS/firmware/keys */
    const char *cache_dir;              /* may be purged: shader and pipeline caches */
    const char *config;                 /* "key = value" lines for this game, or NULL */
} madeira_emu_start;

typedef struct madeira_emu madeira_emu;

typedef struct {
    uint32_t abi;                       /* MADEIRA_EMU_ABI the core was built for */
    madeira_emu_system system;
    const char *name;                   /* e.g. "melonDS" */
    const char *version;                /* the pinned source, e.g. "1.0 (abc1234)" */
    const char *const *extensions;      /* lowercase, no dot, NULL-terminated: "nds", ... */
    bool software_video;                /* true: frames come through video_frame; false: metal_layer */

    /* NULL on failure, with a one-line reason in `error`. */
    madeira_emu *(*create)(const madeira_emu_host *host, const madeira_emu_start *start,
                           char *error, size_t error_size);
    /* Blocks on the caller's thread until stop() or a failure; 0 = stopped normally. */
    int (*run)(madeira_emu *emu);
    void (*stop)(madeira_emu *emu);
    void (*pause)(madeira_emu *emu, bool paused);
    void (*set_input)(madeira_emu *emu, const madeira_emu_input *input);
    /* The Vulkan surface's size in pixels changed (rotation, split view). */
    void (*surface_resized)(madeira_emu *emu, int width, int height);
    /* Where the touch screen is inside the Vulkan surface, normalized
     * {x, y, width, height}; false for software video (the host lays out). */
    bool (*touch_screen_rect)(madeira_emu *emu, float rect[4]);
    bool (*save_state)(madeira_emu *emu, const char *path);
    bool (*load_state)(madeira_emu *emu, const char *path);
    /* After run() returned. */
    void (*destroy)(madeira_emu *emu);
} madeira_emu_core;

const madeira_emu_core *madeira_emu_melonds(void);
const madeira_emu_core *madeira_emu_azahar(void);
const madeira_emu_core *madeira_emu_eden(void);

#ifdef __cplusplus
}
#endif

#endif /* MADEIRA_EMU_H */
