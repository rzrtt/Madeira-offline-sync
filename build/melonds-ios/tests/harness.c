/*
 * harness.c: drives libmelonds.a through madeira_emu.h on the build machine,
 * the way the app does, with the test ROM from make-testrom.py.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * usage: harness TESTROM.nds DSIONLY.nds WORKDIR
 * Prints one "ok" or "FAIL" line per check; exits 1 if any check failed.
 * Run by tests/host/check-melonds-core.py. C on purpose: the library carries
 * its own copies of C++ library code, made local by the prelink.
 *
 * MELONDS_TEST_JIT=1 (Linux, a library built with MELONDS_JIT=1): the host
 * offers a JIT pool like the app's, two views of the same pages, and the
 * first session runs with "jit = 1". MELONDS_TEST_EMULATED=1 says the
 * harness runs under qemu-user (see jit_invalidate).
 */
#ifdef __linux__
#define _GNU_SOURCE                /* memfd_create */
#endif
#include "madeira_emu.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int failures;

static void check(const char *what, int cond)
{
    printf("%s %s\n", cond ? "ok  " : "FAIL", what);
    fflush(stdout);
    if (!cond) failures++;
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void sleep_ms(int ms)
{
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

/* ---- The host side ---- */

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    unsigned frames[2];            /* video_frame calls per screen */
    uint32_t pixels[2][256 * 192];
    int bad_frame;                 /* a frame with unexpected geometry */
    int bad_order;                 /* screen 1 not right after screen 0 */
    int last_screen;
    unsigned long audio_frames;
    int bad_audio;
    int log_lines, warnings, errors, config_warnings, newline_in_log, jit_on;
    char last_error[512];
} host_state;

static host_state hs;

static void on_video(void *user, int screen, const void *pixels, int w, int h, size_t stride)
{
    host_state *s = user;
    pthread_mutex_lock(&s->mutex);
    if ((screen != 0 && screen != 1) || w != 256 || h != 192 || stride < 256 * 4)
    {
        s->bad_frame = 1;
    }
    else
    {
        if ((screen == 1) != (s->last_screen == 0)) s->bad_order = 1;
        s->last_screen = screen;
        for (int y = 0; y < 192; y++)
            memcpy(&s->pixels[screen][y * 256], (const char *)pixels + y * stride, 256 * 4);
        s->frames[screen]++;
    }
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->mutex);
}

static void on_audio(void *user, const int16_t *samples, size_t frames, int rate)
{
    host_state *s = user;
    pthread_mutex_lock(&s->mutex);
    if (!samples || rate != 48000) s->bad_audio = 1;
    s->audio_frames += frames;
    pthread_mutex_unlock(&s->mutex);
}

static void on_log(void *user, int level, const char *line)
{
    host_state *s = user;
    fprintf(stderr, "  [%s] %s\n", level == 2 ? "error" : level == 1 ? "warning" : "info", line);
    pthread_mutex_lock(&s->mutex);
    s->log_lines++;
    if (strchr(line, '\n')) s->newline_in_log = 1;
    if (level == 1) s->warnings++;
    if (level == 2)
    {
        s->errors++;
        snprintf(s->last_error, sizeof(s->last_error), "%s", line);
    }
    if (strstr(line, "config: ")) s->config_warnings++;
    if (strstr(line, "melonDS: JIT on")) s->jit_on = 1;
    pthread_mutex_unlock(&s->mutex);
}

/* ---- A JIT pool like the app's: two views of the same pages ---- */

typedef struct {
    int enabled, emulated;
    pthread_mutex_t mutex;
    unsigned char *rx, *rw;
    size_t size;
    unsigned allocs, frees, bad_frees, invalidates, outside;
} jit_pool;

static jit_pool jp = {0, 0, PTHREAD_MUTEX_INITIALIZER, NULL, NULL, 0, 0, 0, 0, 0, 0};

static size_t pool_pages(size_t size)
{
    return (size + 16383) & ~(size_t)16383;
}

static void *jit_alloc(void *user, size_t size, void **rw)
{
    (void)user;
    size = pool_pages(size);
    void *x = MAP_FAILED, *w = MAP_FAILED;
#ifdef __linux__
    int fd = memfd_create("melonds-jit", 0);
    if (fd >= 0)
    {
        if (ftruncate(fd, (off_t)size) == 0)
        {
            w = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            x = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
        }
        close(fd);
    }
#endif
    pthread_mutex_lock(&jp.mutex);
    int busy = jp.rx != NULL;
    if (x != MAP_FAILED && w != MAP_FAILED && !busy)
    {
        jp.rx = x;
        jp.rw = w;
        jp.size = size;
        jp.allocs++;
    }
    pthread_mutex_unlock(&jp.mutex);
    if (x == MAP_FAILED || w == MAP_FAILED || busy)
    {
        if (x != MAP_FAILED) munmap(x, size);
        if (w != MAP_FAILED) munmap(w, size);
        return NULL;
    }
    *rw = w;
    return x;
}

static void jit_free(void *user, void *rx, size_t size)
{
    (void)user;
    pthread_mutex_lock(&jp.mutex);
    if (rx && rx == jp.rx && pool_pages(size) == jp.size)
    {
        munmap(jp.rx, jp.size);
        munmap(jp.rw, jp.size);
        jp.rx = jp.rw = NULL;
        jp.frees++;
    }
    else
    {
        jp.bad_frees++;
    }
    pthread_mutex_unlock(&jp.mutex);
}

static void jit_invalidate(void *user, void *rx, size_t size)
{
    (void)user;
    unsigned char *p = rx;
    pthread_mutex_lock(&jp.mutex);
    jp.invalidates++;
    if (!jp.rx || p < jp.rx || size > jp.size || (size_t)(p - jp.rx) > jp.size - size) jp.outside++;
    pthread_mutex_unlock(&jp.mutex);
    __builtin___clear_cache((char *)p, (char *)p + size);
    if (jp.emulated)
    {
        /* qemu-user only notices new code written to the pages it translated
         * through the same view; taking execute permission away and giving
         * it back makes it drop its translations of the range. */
        uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
        uintptr_t a = (uintptr_t)p & ~(page - 1);
        uintptr_t b = ((uintptr_t)p + size + page - 1) & ~(page - 1);
        mprotect((void *)a, b - a, PROT_READ);
        mprotect((void *)a, b - a, PROT_READ | PROT_EXEC);
    }
}

static madeira_emu_host make_host(void)
{
    madeira_emu_host host;
    memset(&host, 0, sizeof(host));
    host.user = &hs;
    host.video_frame = on_video;
    host.audio = on_audio;
    host.log = on_log;
    if (jp.enabled)
    {
        host.jit_alloc = jit_alloc;
        host.jit_free = jit_free;
        host.jit_invalidate = jit_invalidate;
    }
    return host;
}

static unsigned frames_now(void)
{
    pthread_mutex_lock(&hs.mutex);
    unsigned n = hs.frames[0];
    pthread_mutex_unlock(&hs.mutex);
    return n;
}

/* Waits for `count` more top-screen frames; false after 10 s without them. */
static int wait_frames(unsigned count)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 10;
    pthread_mutex_lock(&hs.mutex);
    unsigned target = hs.frames[0] + count;
    int ok = 1;
    while (hs.frames[0] < target)
        if (pthread_cond_timedwait(&hs.cond, &hs.mutex, &until) == ETIMEDOUT) { ok = 0; break; }
    pthread_mutex_unlock(&hs.mutex);
    return ok;
}

static uint32_t pixel(int screen, int x, int y)
{
    pthread_mutex_lock(&hs.mutex);
    uint32_t p = hs.pixels[screen][y * 256 + x] & 0xFFFFFF;   /* X (alpha) is not part of the contract */
    pthread_mutex_unlock(&hs.mutex);
    return p;
}

/* Every pixel of a rectangle has one colour. */
static int area_is(int screen, int x0, int y0, int x1, int y1, uint32_t want)
{
    int ok = 1;
    pthread_mutex_lock(&hs.mutex);
    for (int y = y0; y < y1 && ok; y++)
        for (int x = x0; x < x1; x++)
            if ((hs.pixels[screen][y * 256 + x] & 0xFFFFFF) != want) { ok = 0; break; }
    pthread_mutex_unlock(&hs.mutex);
    return ok;
}

/* A BGR555 colour as the DS shows it, in the contract's B, G, R, X words. */
static uint32_t ds_colour(unsigned r5, unsigned g5, unsigned b5)
{
    unsigned c[3] = {r5, g5, b5};
    uint32_t out = 0;
    for (int i = 0; i < 3; i++)
    {
        unsigned v6 = c[i] << 1;
        out |= ((v6 << 2) | (v6 >> 4)) << (16 - 8 * i);
    }
    return out;
}

/* The test ROM's frame counter, from its colour (rows 128-191, x 0-127). */
static unsigned rom_counter(void)
{
    uint32_t p = pixel(0, 10, 150);
    return (((p >> 8) & 0xFF) >> 3) << 5 | ((p & 0xFF) >> 3);
}

/* ---- Running a core ---- */

typedef struct {
    const madeira_emu_core *core;
    madeira_emu *emu;
    int result;
} runner;

static void *run_thread(void *arg)
{
    runner *r = arg;
    r->result = r->core->run(r->emu);
    return NULL;
}

static madeira_emu_input no_input(void)
{
    madeira_emu_input in;
    memset(&in, 0, sizeof(in));
    return in;
}

static int file_size(const char *path, long *size)
{
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    *size = (long)st.st_size;
    return 1;
}

static int read_prefix(const char *path, unsigned char *buf, size_t n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t got = fread(buf, 1, n, f);
    fclose(f);
    return got == n;
}

static int copy_prefix(const char *from, const char *to, size_t n)
{
    unsigned char *buf = malloc(n);
    int ok = buf && read_prefix(from, buf, n);
    FILE *f = ok ? fopen(to, "wb") : NULL;
    ok = f && fwrite(buf, 1, n, f) == n;
    if (f) fclose(f);
    free(buf);
    return ok;
}

static void write_bytes(const char *path, const void *data, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (f)
    {
        fwrite(data, 1, n, f);
        fclose(f);
    }
}

static madeira_emu *create(const madeira_emu_core *core, const char *rom, const char *data,
                           const char *cache, const char *config, char *error, size_t error_size)
{
    madeira_emu_host host = make_host();
    madeira_emu_start start = {rom, data, cache, config};
    error[0] = 0;
    return core->create(&host, &start, error, error_size);
}

int main(int argc, char **argv)
{
    if (argc != 4)
    {
        fprintf(stderr, "usage: %s TESTROM.nds DSIONLY.nds WORKDIR\n", argv[0]);
        return 2;
    }
    const char *rom = argv[1], *dsionly = argv[2], *work = argv[3];
    pthread_mutex_init(&hs.mutex, NULL);
    pthread_cond_init(&hs.cond, NULL);
    hs.last_screen = 1;
    jp.enabled = getenv("MELONDS_TEST_JIT") != NULL;
    jp.emulated = getenv("MELONDS_TEST_EMULATED") != NULL;
#ifndef __linux__
    if (jp.enabled)
    {
        fprintf(stderr, "MELONDS_TEST_JIT needs Linux (memfd_create)\n");
        return 2;
    }
#endif

    char data[1024], cache[1024], other[1024], path[1200], error[512];
    snprintf(data, sizeof(data), "%s/data", work);
    snprintf(cache, sizeof(cache), "%s/cache", work);
    snprintf(other, sizeof(other), "%s/other", work);
    mkdir(data, 0755);
    mkdir(cache, 0755);
    mkdir(other, 0755);

    /* The table */
    const madeira_emu_core *core = madeira_emu_melonds();
    check("madeira_emu_melonds() returns a table", core != NULL);
    if (!core) return 1;
    check("ABI 1, system NDS, software video",
          core->abi == MADEIRA_EMU_ABI && core->system == MADEIRA_EMU_SYSTEM_NDS && core->software_video);
    check("name melonDS, a version", core->name && !strcmp(core->name, "melonDS") && core->version && *core->version);
    int has_nds = 0, lower = 1;
    for (const char *const *e = core->extensions; e && *e; e++)
    {
        if (!strcmp(*e, "nds")) has_nds = 1;
        for (const char *c = *e; *c; c++)
            if ((*c >= 'A' && *c <= 'Z') || *c == '.') lower = 0;
    }
    check("extensions include nds, lowercase without dots", has_nds && lower);
    check("every function is set",
          core->create && core->run && core->stop && core->pause && core->set_input && core->surface_resized &&
          core->touch_screen_rect && core->save_state && core->load_state && core->destroy);
    printf("     %s %s\n", core->name, core->version);

    /* Refusals */
    madeira_emu_host host = make_host();
    madeira_emu_start start = {rom, data, cache, NULL};
    check("create without a host fails", core->create(NULL, &start, error, sizeof(error)) == NULL);
    snprintf(path, sizeof(path), "%s/missing.nds", work);
    check("a missing game fails with a reason",
          create(core, path, data, cache, NULL, error, sizeof(error)) == NULL && *error);
    printf("     reason: %s\n", error);
    snprintf(path, sizeof(path), "%s/tiny.nds", work);
    write_bytes(path, "not a DS game", 13);
    check("a tiny file fails with a reason", create(core, path, data, cache, NULL, error, sizeof(error)) == NULL && *error);
    printf("     reason: %s\n", error);
    check("a DSi-only game is refused",
          create(core, dsionly, data, cache, NULL, error, sizeof(error)) == NULL && strstr(error, "DSi"));
    printf("     reason: %s\n", error);
    snprintf(path, sizeof(path), "%s/bios7.bin", other);
    write_bytes(path, "short", 5);
    check("a bios7.bin of the wrong size is refused, not replaced",
          create(core, rom, other, cache, NULL, error, sizeof(error)) == NULL && strstr(error, "bios7.bin"));
    printf("     reason: %s\n", error);
    (void)host;

    /* A session */
    char config[512];
    snprintf(config, sizeof(config), "%s%s",
             "# a comment\n"
             "nickname = Madeira\n"
             "language = german\n"
             "audio_rate = 48000\n"
             "threaded_3d = yes\n"
             "bogus_key = 1\n"
             "direct_boot = maybe\n",
             jp.enabled ? "jit = 1\n" : "");
    madeira_emu *emu = create(core, rom, data, cache, config, error, sizeof(error));
    check("create with the test ROM", emu != NULL);
    if (!emu)
    {
        printf("     error: %s\n", error);
        return 1;
    }
    check("two config lines are reported, the rest accepted", hs.config_warnings == 2);
    if (jp.enabled)
        check("jit = 1: the JIT is on, its code memory from the host's pool", hs.jit_on && jp.allocs == 1);
    float rect[4];
    check("touch_screen_rect is false (software video)", !core->touch_screen_rect(emu, rect));
    core->surface_resized(emu, 1024, 768);

    runner r = {core, emu, -1};
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &r);
    check("frames arrive", wait_frames(20));
    check("frames are 256x192, screen 0 then screen 1", !hs.bad_frame && !hs.bad_order && hs.frames[1] >= 19);

    uint32_t blue = ds_colour(0, 0, 31), red = ds_colour(31, 0, 0);
    uint32_t yellow = ds_colour(31, 31, 0), green = ds_colour(0, 31, 0);
    check("top screen: the ROM's blue area", area_is(0, 0, 0, 256, 64, blue));
    printf("     top-left pixel %06X, expected %06X\n", pixel(0, 0, 0), blue);
    check("top screen: yellow, the ROM wrote its save", area_is(0, 0, 64, 256, 128, yellow));
    check("top screen: the pen is up (black)", area_is(0, 128, 128, 256, 192, 0));
    uint32_t bottom = pixel(1, 0, 0);
    check("bottom screen: engine B off, white", area_is(1, 0, 0, 256, 192, 0xFFFFFF));
    printf("     bottom pixel %06X\n", bottom);

    /* Input */
    madeira_emu_input in = no_input();
    in.buttons = MADEIRA_EMU_BUTTON_A;
    core->set_input(emu, &in);
    wait_frames(4);
    check("A held: red", area_is(0, 0, 0, 256, 64, red));
    in = no_input();
    core->set_input(emu, &in);
    wait_frames(4);
    check("A released: blue", area_is(0, 0, 0, 256, 64, blue));

    in = no_input();
    in.touching = true;
    in.touch_x = 0.5f;      /* pixel 128 */
    in.touch_y = 0.25f;     /* pixel 48 */
    core->set_input(emu, &in);
    wait_frames(5);
    uint32_t touch = ds_colour(128 >> 3, 48 >> 3, 31);
    check("touch at (0.5, 0.25) reaches the DS as pixel (128, 48)", area_is(0, 128, 128, 256, 192, touch));
    printf("     touch pixel %06X, expected %06X\n", pixel(0, 200, 150), touch);
    in.touch_x = 2.0f;      /* clamped to 255 */
    in.touch_y = -1.0f;     /* clamped to 0 */
    core->set_input(emu, &in);
    wait_frames(5);
    check("touch outside the screen is clamped to its edge", area_is(0, 128, 128, 256, 192, ds_colour(255 >> 3, 0, 31)));
    in = no_input();
    core->set_input(emu, &in);
    wait_frames(5);
    check("pen up again", area_is(0, 128, 128, 256, 192, 0));

    /* Pacing and sound */
    pthread_mutex_lock(&hs.mutex);
    unsigned f0 = hs.frames[0];
    unsigned long a0 = hs.audio_frames;
    pthread_mutex_unlock(&hs.mutex);
    double t0 = now();
    sleep_ms(2000);
    pthread_mutex_lock(&hs.mutex);
    unsigned f1 = hs.frames[0];
    unsigned long a1 = hs.audio_frames;
    pthread_mutex_unlock(&hs.mutex);
    double fps = (f1 - f0) / (now() - t0);
    printf("     %.2f frames/s, %.1f audio frames per video frame\n", fps,
           f1 > f0 ? (double)(a1 - a0) / (f1 - f0) : 0.0);
    /* Sanitizer builds may run slower than the DS; never faster. */
    int slow = getenv("MELONDS_TEST_SLOW") != NULL;
    check("paced at the DS's 59.83 Hz, not faster", (slow || fps > 50.0) && fps < 63.0);
    check("audio at 48000 Hz, about 802 frames per video frame",
          !hs.bad_audio && f1 > f0 && (double)(a1 - a0) / (f1 - f0) > 760 && (double)(a1 - a0) / (f1 - f0) < 845);

    /* Pause: no frames; the save is written */
    core->pause(emu, true);
    sleep_ms(150);
    unsigned p0 = frames_now();
    sleep_ms(300);
    check("pause stops frames", frames_now() == p0);
    snprintf(path, sizeof(path), "%s/testrom.sav", data);
    long size = 0;
    unsigned char save[8];
    check("pause wrote the save: testrom.sav, 8 KB, \"MDRA\"",
          file_size(path, &size) && size == 8192 && read_prefix(path, save, 8) &&
          !memcmp(save, "MDRA", 4) && save[4] == 0xFF);
    core->pause(emu, false);
    check("frames resume", wait_frames(5));

    /* States. The .sav gets a marker first: loading a state must not write
     * the state's save memory over it (the game has not saved since). */
    unsigned char marked[8192];
    memset(marked, 0xEE, sizeof(marked));
    memcpy(marked, "MDRA", 4);
    write_bytes(path, marked, sizeof(marked));
    char state[1200], bad[1200], cut[1200];
    snprintf(state, sizeof(state), "%s/state1.mst", data);
    snprintf(bad, sizeof(bad), "%s/garbage.mst", work);
    snprintf(cut, sizeof(cut), "%s/cut.mst", work);
    wait_frames(2);
    unsigned n1 = rom_counter();
    check("save_state", core->save_state(emu, state));
    unsigned char magic[4];
    check("the state file is melonDS's (MELN)", read_prefix(state, magic, 4) && !memcmp(magic, "MELN", 4));
    file_size(state, &size);
    printf("     state %ld bytes, counter %u\n", size, n1);
    wait_frames(40);
    unsigned n2 = rom_counter();
    check("load_state", core->load_state(emu, state));
    wait_frames(2);
    unsigned n3 = rom_counter();
    printf("     counter %u before loading, %u after\n", n2, n3);
    check("load_state went back to the saved frame", ((n3 - n1) & 1023) <= 6 && ((n2 - n1) & 1023) >= 30);
    write_bytes(bad, "this is no state", 16);
    check("a file that is no state is refused", !core->load_state(emu, bad));
    copy_prefix(state, cut, 100000);
    check("a cut-off state is refused", !core->load_state(emu, cut));
    unsigned n4 = rom_counter();
    wait_frames(10);
    check("the game goes on after refused loads", ((rom_counter() - n4) & 1023) >= 8);
    check("load_state with no file fails", !core->load_state(emu, "/nonexistent/state"));
    sleep_ms(2500);   /* longer than the bridge's quiet period for saves */
    check("loading a state left the .sav alone",
          read_prefix(path, save, 8) && !memcmp(save, "MDRA", 4) && save[4] == 0xEE);

    /* Lid */
    in = no_input();
    in.buttons = MADEIRA_EMU_BUTTON_LID;
    core->set_input(emu, &in);
    wait_frames(3);
    in = no_input();
    core->set_input(emu, &in);
    check("closing and opening the lid", wait_frames(3));

    /* Stop */
    core->stop(emu);
    pthread_join(thread, NULL);
    check("run() returns 0 after stop()", r.result == 0);
    unsigned invalidates = jp.invalidates;
    core->destroy(emu);
    check("no log line carries a newline", !hs.newline_in_log);
    if (jp.enabled)
    {
        printf("     %u jit_invalidate calls while running\n", invalidates);
        check("compiled code was made visible with jit_invalidate, inside the pool",
              invalidates >= 20 && jp.outside == 0);
        check("destroy gave the code memory back", jp.frees == 1 && jp.bad_frees == 0 && jp.rx == NULL);
    }

    /* A second session finds the save */
    emu = create(core, rom, data, cache, NULL, error, sizeof(error));
    check("create again", emu != NULL);
    if (emu)
    {
        r.emu = emu;
        r.result = -1;
        pthread_create(&thread, NULL, run_thread, &r);
        wait_frames(10);
        check("the ROM found its save (green)", area_is(0, 0, 64, 256, 128, green));
        core->stop(emu);
        pthread_join(thread, NULL);
        check("run() returns 0 again", r.result == 0);
        core->destroy(emu);
    }
    check("the save is unchanged", read_prefix(path, save, 8) && !memcmp(save, "MDRA", 4) && save[4] == 0xEE);

    /* A save of another size (made elsewhere) is kept as .bak before the
     * game's first write replaces it. */
    char moved[1024], bak[1300];
    snprintf(moved, sizeof(moved), "%s/moved", work);
    mkdir(moved, 0755);
    snprintf(path, sizeof(path), "%s/testrom.sav", moved);
    snprintf(bak, sizeof(bak), "%s/testrom.sav.bak", moved);
    unsigned char zeros[100] = {0};
    write_bytes(path, zeros, sizeof(zeros));
    emu = create(core, rom, moved, cache, NULL, error, sizeof(error));
    check("create with a 100-byte save", emu != NULL);
    if (emu)
    {
        r.emu = emu;
        r.result = -1;
        pthread_create(&thread, NULL, run_thread, &r);
        wait_frames(10);
        check("the ROM did not find its mark, wrote it (yellow)", area_is(0, 0, 64, 256, 128, yellow));
        core->stop(emu);
        pthread_join(thread, NULL);
        core->destroy(emu);
    }
    unsigned char kept[100];
    check("the 100-byte file is kept as testrom.sav.bak",
          file_size(bak, &size) && size == 100 && read_prefix(bak, kept, 100) && !memcmp(kept, zeros, 100));
    check("testrom.sav now has the game's 8 KB",
          file_size(path, &size) && size == 8192 && read_prefix(path, save, 8) && !memcmp(save, "MDRA", 4));

    /* Destroy without run; stop before run */
    emu = create(core, rom, data, cache, NULL, error, sizeof(error));
    check("create and destroy without running", emu != NULL);
    if (emu) core->destroy(emu);
    emu = create(core, rom, data, cache, NULL, error, sizeof(error));
    if (emu)
    {
        core->stop(emu);
        r.emu = emu;
        check("run() after stop() returns at once", core->run(emu) == 0);
        core->destroy(emu);
    }

    printf("%s: %d failed\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
