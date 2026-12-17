/*
 * madeira_melonds.cpp: melonDS (Nintendo DS) behind Madeira's emulator-core
 * contract, app/Madeira/Emulators/madeira_emu.h (ABI 1).
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * build/melonds-ios/build.sh compiles this file into libmelonds.a together
 * with melonDS's core (no Qt frontend). It provides:
 *   - madeira_emu_melonds(), the only symbol the library exports;
 *   - the emulation loop behind run(): input, one frame, both screens to
 *     host->video_frame, audio to host->audio, pacing at the DS's 59.83 Hz;
 *   - battery saves (<data_dir>/<game>.sav) and save states;
 *   - the melonDS::Platform functions every melonDS frontend implements
 *     (files, threads, logging, save write-back; stubs for Wi-Fi, camera,
 *     microphone and add-ons, which this first version does not offer).
 *
 * melonDS state is touched only while holding Instance::emu_mutex: the run
 * thread holds it for one frame at a time, the state calls hold it between
 * frames. Host callbacks are never made with that mutex held.
 */
#include "madeira_emu.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <vector>

#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif

#include "Args.h"
#include "FreeBIOS.h"
#include "GPU.h"
#include "GPU3D_Soft.h"
#include "MemConstants.h"
#include "NDS.h"
#include "NDSCart.h"
#include "NDS_Header.h"
#include "Platform.h"
#include "SPI_Firmware.h"
#include "SPU.h"
#include "Savestate.h"
#include "version.h"

/* "1.1 (b86390e)": set by build.sh from the pinned release and commit. */
#ifndef MADEIRA_MELONDS_SOURCE
#define MADEIRA_MELONDS_SOURCE MELONDS_VERSION
#endif

using namespace melonDS;

namespace {

using Clock = std::chrono::steady_clock;

/* One DS frame is 263 lines of 2130 cycles of the 33.513982 MHz system clock:
 * 59.8261 frames a second. RunFrame() returns the number of lines it ran. */
constexpr int64_t kCyclesPerLine = 2130;
constexpr int64_t kSystemClock = 33513982;
constexpr int kScreenWidth = 256;
constexpr int kScreenHeight = 192;
constexpr size_t kScreenPixels = size_t(kScreenWidth) * kScreenHeight;

/* A game writes its save in several small steps; like melonDS's own frontend,
 * the file is written once the save memory has been quiet for two seconds. */
constexpr auto kSaveQuiet = std::chrono::seconds(2);

constexpr uint64_t kMaxROMSize = 1ull << 30;     /* the largest DSi cartridge is 1 GB */
constexpr uint64_t kMaxSaveSize = 64ull << 20;   /* NAND carts hold the most, well below this */
constexpr uint64_t kMaxStateSize = 128ull << 20; /* a DS state is about 17 MB */

enum { HostInfo = 0, HostWarning = 1, HostError = 2 };

/* ---- Settings: start->config, "key = value" lines (docs/emulators/melonds.md) ---- */

struct Settings
{
    bool direct_boot = true;
    int language = -1;              /* Firmware::Language; -1 keeps the firmware's */
    std::u16string nickname;        /* empty keeps the firmware's */
    bool threaded_3d = true;
    AudioInterpolation interpolation = AudioInterpolation::None;
    AudioBitDepth bit_depth = AudioBitDepth::Auto;
    int sample_rate = 48000;
    bool stick_dpad = true;
    bool jit = false;
    int jit_block_size = 32;
    Platform::LogLevel log_level = Platform::LogLevel::Info;
};

std::string trim(const std::string& s)
{
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string lower(std::string s)
{
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return s;
}

bool parse_bool(const std::string& v, bool& out)
{
    std::string l = lower(v);
    if (l == "1" || l == "true" || l == "yes" || l == "on") { out = true; return true; }
    if (l == "0" || l == "false" || l == "no" || l == "off") { out = false; return true; }
    return false;
}

bool parse_int(const std::string& v, int lo, int hi, int& out)
{
    if (v.empty()) return false;
    char* end = nullptr;
    errno = 0;
    long n = strtol(v.c_str(), &end, 10);
    if (errno || *end || n < lo || n > hi) return false;
    out = int(n);
    return true;
}

/* The DS nickname: up to 10 UTF-16 code units, characters outside the BMP dropped. */
std::u16string utf8_to_nickname(const std::string& s)
{
    std::u16string out;
    for (size_t i = 0; i < s.size() && out.size() < 10;)
    {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp;
        size_t n;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 4; }
        else { i++; continue; }
        if (i + n > s.size()) break;
        bool ok = true;
        for (size_t k = 1; k < n; k++)
        {
            unsigned char cc = (unsigned char)s[i + k];
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        i += ok ? n : 1;
        if (ok && cp >= 0x20 && cp <= 0xFFFF && (cp < 0xD800 || cp > 0xDFFF))
            out.push_back(char16_t(cp));
    }
    return out;
}

Settings parse_settings(const char* text, const std::function<void(const std::string&)>& warn)
{
    Settings s;
    if (!text) return s;
    std::string all(text);
    size_t pos = 0;
    while (pos <= all.size())
    {
        size_t nl = all.find('\n', pos);
        std::string line = all.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? all.size() + 1 : nl + 1;
        size_t hash = line.find('#');
        if (hash != std::string::npos) line.resize(hash);
        line = trim(line);
        if (line.empty()) continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) { warn("config: ignoring \"" + line + "\": no '='"); continue; }
        std::string key = lower(trim(line.substr(0, eq)));
        std::string value = trim(line.substr(eq + 1));
        std::string lv = lower(value);
        bool ok = true;
        if (key == "direct_boot") ok = parse_bool(value, s.direct_boot);
        else if (key == "threaded_3d") ok = parse_bool(value, s.threaded_3d);
        else if (key == "stick_dpad") ok = parse_bool(value, s.stick_dpad);
        else if (key == "jit") ok = parse_bool(value, s.jit);
        else if (key == "jit_block_size") ok = parse_int(value, 1, 32, s.jit_block_size);
        else if (key == "audio_rate") ok = parse_int(value, 22050, 96000, s.sample_rate);
        else if (key == "nickname")
        {
            s.nickname = utf8_to_nickname(value);
            ok = !s.nickname.empty();
        }
        else if (key == "language")
        {
            static const char* const names[] = {"japanese", "english", "french", "german",
                                                "italian", "spanish", "chinese"};
            ok = false;
            for (int i = 0; i < 7; i++)
                if (lv == names[i]) { s.language = i; ok = true; }
            if (!ok) ok = parse_int(value, 0, 6, s.language);
        }
        else if (key == "audio_interpolation")
        {
            if (lv == "none") s.interpolation = AudioInterpolation::None;
            else if (lv == "linear") s.interpolation = AudioInterpolation::Linear;
            else if (lv == "cosine") s.interpolation = AudioInterpolation::Cosine;
            else if (lv == "cubic") s.interpolation = AudioInterpolation::Cubic;
            else if (lv == "gaussian") s.interpolation = AudioInterpolation::SNESGaussian;
            else ok = false;
        }
        else if (key == "audio_bitdepth")
        {
            if (lv == "auto") s.bit_depth = AudioBitDepth::Auto;
            else if (lv == "10") s.bit_depth = AudioBitDepth::_10Bit;
            else if (lv == "16") s.bit_depth = AudioBitDepth::_16Bit;
            else ok = false;
        }
        else if (key == "log_level")
        {
            if (lv == "debug") s.log_level = Platform::LogLevel::Debug;
            else if (lv == "info") s.log_level = Platform::LogLevel::Info;
            else if (lv == "warning" || lv == "warn") s.log_level = Platform::LogLevel::Warn;
            else if (lv == "error") s.log_level = Platform::LogLevel::Error;
            else ok = false;
        }
        else
        {
            warn("config: ignoring unknown key \"" + key + "\"");
            continue;
        }
        if (!ok) warn("config: ignoring \"" + key + " = " + value + "\": not a valid value");
    }
    return s;
}

/* ---- Files ---- */

bool regular_file(const std::string& path, uint64_t* size = nullptr)
{
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (size) *size = uint64_t(st.st_size);
    return true;
}

bool read_file(const std::string& path, uint64_t max_size, std::unique_ptr<u8[]>& data,
               uint64_t& size, std::string& error)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) { error = strerror(errno); return false; }
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode))
    {
        fclose(f);
        error = "not a regular file";
        return false;
    }
    size = uint64_t(st.st_size);
    if (size > max_size)
    {
        fclose(f);
        error = "too large (" + std::to_string(size) + " bytes)";
        return false;
    }
    data.reset(new (std::nothrow) u8[size ? size : 1]);
    if (!data)
    {
        fclose(f);
        error = "not enough memory";
        return false;
    }
    size_t got = size ? fread(data.get(), 1, size, f) : 0;
    fclose(f);
    if (got != size)
    {
        error = "read only " + std::to_string(got) + " of " + std::to_string(size) + " bytes";
        return false;
    }
    return true;
}

/* Writes next to the target and renames over it, so a crash or a full disk
 * mid-write leaves the previous file intact. The temporary name is unique,
 * so two writers of one path cannot mix their bytes. */
bool write_file_atomic(const std::string& path, const void* data, size_t size, std::string& error)
{
    std::string tmp = path + ".XXXXXX";
    int fd = mkstemp(&tmp[0]);
    if (fd < 0) { error = strerror(errno); return false; }
    FILE* f = fdopen(fd, "wb");
    if (!f)
    {
        error = strerror(errno);
        close(fd);
        unlink(tmp.c_str());
        return false;
    }
    bool ok = fwrite(data, 1, size, f) == size;
    ok = fflush(f) == 0 && ok;
    ok = fsync(fileno(f)) == 0 && ok;
    int saved = errno;
    ok = fclose(f) == 0 && ok;
    if (ok && rename(tmp.c_str(), path.c_str()) != 0) { ok = false; saved = errno; }
    if (!ok)
    {
        error = strerror(saved ? saved : EIO);
        unlink(tmp.c_str());
    }
    return ok;
}

std::string file_name(const std::string& path)
{
    size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string file_stem(const std::string& path)
{
    std::string name = file_name(path);
    size_t dot = name.find_last_of('.');
    return dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
}

/* ---- The core instance ----
 * The host's madeira_emu handle points to an Instance. The struct the header
 * names is never defined here: every core defines its own, and a definition
 * in the global namespace could clash with another core's at link time. */

#ifdef MADEIRA_MELONDS_JIT
/* ---- JIT code memory (patches/0003-jit-app-code-memory.patch) ----
 * Two views of the same pages from the host's JIT pool: melonDS writes code
 * through rw, runs it at rx and calls the host's jit_invalidate on what it
 * wrote. It uses at most 32 MB and needs at least JITCodeMemory::MinSize. */
struct JitRegion
{
    void* rx = nullptr;
    void* rw = nullptr;
    size_t size = 0;
};

bool jit_reserve(JitRegion& region, const madeira_emu_host& host)
{
    if (!host.jit_alloc || !host.jit_free || !host.jit_invalidate) return false;
    for (size_t size : {size_t(32) << 20, size_t(16) << 20, JITCodeMemory::MinSize})
    {
        void* rw = nullptr;
        void* rx = host.jit_alloc(host.user, size, &rw);
        if (!rx) continue;
        if (!rw)
        {
            host.jit_free(host.user, rx, size);
            continue;
        }
        region.rx = rx;
        region.rw = rw;
        region.size = size;
        return true;
    }
    return false;
}

void jit_release(JitRegion& region, const madeira_emu_host& host)
{
    if (region.rx) host.jit_free(host.user, region.rx, region.size);
    region = JitRegion {};
}
#endif

struct Instance
{
    madeira_emu_host host {};
    std::string rom_path, data_dir, cache_dir, sav_path;
    Settings cfg;
    std::unique_ptr<NDS> nds;

    /* Held while melonDS runs a frame, or while a state call reads or writes it. */
    std::mutex emu_mutex;

    /* run() control. */
    std::mutex ctl_mutex;
    std::condition_variable ctl_cv;
    bool paused = false;
    bool stop_requested = false;
    bool running = false;
    std::atomic<int> console_stop {-1};     /* Platform::StopReason from SignalStop */

    std::mutex input_mutex;
    madeira_emu_input input {};
    bool lid_closed = false;                 /* as last given to melonDS (run thread) */

    /* Battery save: a copy of the cart's save memory, written to sav_path
     * once quiet (kSaveQuiet), on pause, on stop and on destroy. */
    std::mutex save_mutex;
    std::vector<u8> save_data;
    bool save_dirty = false;
    Clock::time_point save_changed {};
    Clock::time_point save_error_logged {};
    std::mutex save_file_mutex;              /* one writer of sav_path at a time */
    bool loading_state = false;              /* under emu_mutex: in DoSavestate(load) */

    std::vector<uint32_t> screens[2];
    std::vector<int16_t> audio;

#ifdef MADEIRA_MELONDS_JIT
    JitRegion jit_region;                    /* from the host's JIT pool, if jit = 1 */
#endif

    ~Instance();

    void log(int level, const char* fmt, ...) __attribute__((format(printf, 3, 4)))
    {
        if (!host.log) return;
        char line[512];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(line, sizeof(line), fmt, ap);
        va_end(ap);
        host.log(host.user, level, line);
    }

    void save_written(const u8* data, u32 len, u32 offset, u32 count);
    void save_reloaded();
    bool flush_save(bool now);
    bool keep_old_save(uint64_t old_size, size_t new_size, std::string& error);
};

Instance* self(madeira_emu* handle)
{
    return reinterpret_cast<Instance*>(handle);
}

/* melonDS's Platform::Log and its "local" files carry no instance pointer, so
 * they go to the most recently created instance. Madeira runs one at a time. */
std::mutex g_mutex;
Instance* g_current = nullptr;
std::atomic<int> g_log_level {int(Platform::LogLevel::Info)};

void set_current(Instance* emu)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_current = emu;
    g_log_level = int(emu->cfg.log_level);
}

void clear_current(Instance* emu)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_current == emu) g_current = nullptr;
}

/* At most this many melonDS log lines a second reach the host. */
constexpr int kLogLinesPerSecond = 60;

Instance::~Instance()
{
    nds.reset();                             /* before its code memory goes back */
#ifdef MADEIRA_MELONDS_JIT
    jit_release(jit_region, host);
#endif
    clear_current(this);
}

/* Platform::WriteNDSSave: the game wrote to its save memory. Called with
 * emu_mutex held, from RunFrame or from a state load. */
void Instance::save_written(const u8* data, u32 len, u32 offset, u32 count)
{
    /* melonDS reports a loaded state's save memory as a write of all of it
     * (CartRetail::DoSavestate). That is not the game saving: the .sav keeps
     * the player's last real save until the game writes again (save_reloaded). */
    if (loading_state) return;
    std::lock_guard<std::mutex> lock(save_mutex);
    if (save_data.size() != len || offset >= len)
    {
        save_data.assign(data, data + len);
    }
    else
    {
        /* Only the written range changed; it can wrap past the end. */
        u32 first = std::min(count, len - offset);
        memcpy(&save_data[offset], &data[offset], first);
        if (count > first)
            memcpy(&save_data[0], &data[0], std::min(count - first, len));
    }
    save_dirty = true;
    save_changed = Clock::now();
}

/* A loaded state replaced the cart's save memory. The copy follows it, so the
 * game's next write merges into the state's save memory, which is then what
 * the .sav gets; until then the .sav is left alone. Caller holds emu_mutex. */
void Instance::save_reloaded()
{
    const u8* data = nds->GetNDSSave();
    u32 len = nds->GetNDSSaveLength();
    std::lock_guard<std::mutex> lock(save_mutex);
    if (data && len) save_data.assign(data, data + len);
    else save_data.clear();
}

/* Before the .sav changes size, the player's file is copied to
 * <game>.sav.bak (or .bak2 ... .bak9, never over an earlier one). That
 * happens when a save made elsewhere has another size than melonDS uses for
 * the game: melonDS keeps what fits, and the game would write back only that. */
bool Instance::keep_old_save(uint64_t old_size, size_t new_size, std::string& error)
{
    std::unique_ptr<u8[]> old;
    uint64_t size = 0;
    std::string why;
    if (!read_file(sav_path, kMaxSaveSize, old, size, why))
    {
        error = "cannot copy it before changing its size: " + why;
        return false;
    }
    for (int n = 1; n <= 9; n++)
    {
        std::string bak = sav_path + ".bak" + (n > 1 ? std::to_string(n) : "");
        if (access(bak.c_str(), F_OK) == 0) continue;
        if (!write_file_atomic(bak, old.get(), size_t(size), why))
        {
            error = "cannot write " + file_name(bak) + ": " + why;
            return false;
        }
        log(HostWarning, "melonDS: the save file had %llu bytes, the game uses %zu; the old file is kept as %s",
            (unsigned long long)old_size, new_size, file_name(bak).c_str());
        return true;
    }
    error = "it would change size, and .bak to .bak9 all exist";
    return false;
}

/* Writes the save if it changed (and has been quiet, unless `now`). False
 * when it could not be written; it stays pending then. */
bool Instance::flush_save(bool now)
{
    std::lock_guard<std::mutex> writing(save_file_mutex);
    std::vector<u8> copy;
    {
        std::lock_guard<std::mutex> lock(save_mutex);
        if (!save_dirty) return true;
        if (!now && Clock::now() - save_changed < kSaveQuiet) return true;
        copy = save_data;
        save_dirty = false;
    }
    std::string error;
    uint64_t old_size = 0;
    bool ok = !regular_file(sav_path, &old_size) || old_size == copy.size()
           || keep_old_save(old_size, copy.size(), error);
    if (ok)
    {
        ok = write_file_atomic(sav_path, copy.data(), copy.size(), error);
        if (ok)
        {
            log(HostInfo, "melonDS: saved %zu bytes to %s", copy.size(), file_name(sav_path).c_str());
            return true;
        }
    }
    std::lock_guard<std::mutex> lock(save_mutex);
    Clock::time_point t = Clock::now();
    if (!error.empty() && t - save_error_logged >= std::chrono::seconds(30))
    {
        log(HostError, "melonDS: cannot write the save file %s: %s", sav_path.c_str(), error.c_str());
        save_error_logged = t;
    }
    if (!save_dirty)
    {
        /* Try again after the next quiet period unless newer data arrived. */
        save_dirty = true;
        save_changed = t;
    }
    return false;
}

} // namespace

/* ---- melonDS::Platform, the frontend interface the core calls ---- */

namespace melonDS::Platform
{

void SignalStop(StopReason reason, void* userdata)
{
    auto* emu = static_cast<Instance*>(userdata);
    if (!emu) return;
    emu->console_stop = int(reason);
    emu->ctl_cv.notify_all();
}

static char AccessMode(FileMode mode, bool exists)
{
    if (mode & FileMode::Append) return 'a';
    if (!(mode & FileMode::Write)) return 'r';
    if (mode & FileMode::NoCreate) return 'r';
    if ((mode & FileMode::Preserve) && exists) return 'r';
    return 'w';
}

FileHandle* OpenFile(const std::string& path, FileMode mode)
{
    if ((mode & (FileMode::ReadWrite | FileMode::Append)) == FileMode::None)
        return nullptr;
    bool exists = regular_file(path);
    if ((mode & FileMode::NoCreate) && !exists)
        return nullptr;
    std::string m(1, AccessMode(mode, exists));
    /* "r" for a write that must not create or truncate needs "+" to write. */
    if ((mode & FileMode::ReadWrite) == FileMode::ReadWrite || (m == "r" && (mode & FileMode::Write)))
        m += '+';
    if (!(mode & FileMode::Text))
        m += 'b';
    return reinterpret_cast<FileHandle*>(fopen(path.c_str(), m.c_str()));
}

std::string GetLocalFilePath(const std::string& filename)
{
    if (!filename.empty() && filename[0] == '/')
        return filename;
    std::lock_guard<std::mutex> lock(g_mutex);
    std::string dir = g_current ? g_current->data_dir : std::string(".");
    return dir + "/" + filename;
}

FileHandle* OpenLocalFile(const std::string& path, FileMode mode)
{
    return OpenFile(GetLocalFilePath(path), mode);
}

bool FileExists(const std::string& name)
{
    return regular_file(name);
}

bool LocalFileExists(const std::string& name)
{
    return regular_file(GetLocalFilePath(name));
}

bool CheckFileWritable(const std::string& filepath)
{
    if (regular_file(filepath))
        return access(filepath.c_str(), W_OK) == 0;
    std::string dir = filepath.substr(0, filepath.find_last_of('/') + 1);
    return access(dir.empty() ? "." : dir.c_str(), W_OK) == 0;
}

bool CheckLocalFileWritable(const std::string& filepath)
{
    return CheckFileWritable(GetLocalFilePath(filepath));
}

bool CloseFile(FileHandle* file)
{
    return fclose(reinterpret_cast<FILE*>(file)) == 0;
}

bool IsEndOfFile(FileHandle* file)
{
    return feof(reinterpret_cast<FILE*>(file)) != 0;
}

bool FileReadLine(char* str, int count, FileHandle* file)
{
    return fgets(str, count, reinterpret_cast<FILE*>(file)) != nullptr;
}

u64 FilePosition(FileHandle* file)
{
    off_t pos = ftello(reinterpret_cast<FILE*>(file));
    return pos < 0 ? 0 : u64(pos);
}

bool FileSeek(FileHandle* file, s64 offset, FileSeekOrigin origin)
{
    int whence = origin == FileSeekOrigin::Start ? SEEK_SET
               : origin == FileSeekOrigin::Current ? SEEK_CUR : SEEK_END;
    return fseeko(reinterpret_cast<FILE*>(file), off_t(offset), whence) == 0;
}

void FileRewind(FileHandle* file)
{
    rewind(reinterpret_cast<FILE*>(file));
}

u64 FileRead(void* data, u64 size, u64 count, FileHandle* file)
{
    return fread(data, size, count, reinterpret_cast<FILE*>(file));
}

bool FileFlush(FileHandle* file)
{
    return fflush(reinterpret_cast<FILE*>(file)) == 0;
}

u64 FileWrite(const void* data, u64 size, u64 count, FileHandle* file)
{
    return fwrite(data, size, count, reinterpret_cast<FILE*>(file));
}

u64 FileWriteFormatted(FileHandle* file, const char* fmt, ...)
{
    if (!fmt) return 0;
    va_list ap;
    va_start(ap, fmt);
    int n = vfprintf(reinterpret_cast<FILE*>(file), fmt, ap);
    va_end(ap);
    return n < 0 ? 0 : u64(n);
}

u64 FileLength(FileHandle* file)
{
    /* Seeking (not fstat) counts data still in the stream's write buffer. */
    FILE* f = reinterpret_cast<FILE*>(file);
    off_t pos = ftello(f);
    if (pos < 0 || fseeko(f, 0, SEEK_END) != 0) return 0;
    off_t len = ftello(f);
    fseeko(f, pos, SEEK_SET);
    return len < 0 ? 0 : u64(len);
}

void Log(LogLevel level, const char* fmt, ...)
{
    if (!fmt || int(level) < g_log_level.load(std::memory_order_relaxed)) return;
    char text[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);

    static Clock::time_point window;
    static int lines = 0, dropped = 0;
    int host_level = level == LogLevel::Error ? HostError : level == LogLevel::Warn ? HostWarning : HostInfo;

    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_current || !g_current->host.log) return;
    const madeira_emu_host& host = g_current->host;
    Clock::time_point now = Clock::now();
    if (now - window >= std::chrono::seconds(1))
    {
        if (dropped)
        {
            char note[96];
            snprintf(note, sizeof(note), "melonDS: %d log lines dropped", dropped);
            host.log(host.user, HostWarning, note);
        }
        window = now;
        lines = dropped = 0;
    }
    /* melonDS ends its messages with '\n' and sometimes prints several lines at once. */
    for (char* line = text; *line;)
    {
        char* end = strchr(line, '\n');
        if (end) *end = 0;
        if (*line)
        {
            if (lines < kLogLinesPerSecond)
            {
                std::string out = std::string("melonDS: ") + line;
                host.log(host.user, host_level, out.c_str());
                lines++;
            }
            else dropped++;
        }
        if (!end) break;
        line = end + 1;
    }
}

struct Thread
{
    pthread_t handle;
    std::function<void()> func;
    bool joined = false;
};

static void* ThreadEntry(void* arg)
{
    static_cast<Thread*>(arg)->func();
    return nullptr;
}

Thread* Thread_Create(std::function<void()> func)
{
    auto* thread = new (std::nothrow) Thread {};
    if (!thread) return nullptr;
    thread->func = std::move(func);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1 << 20);
#ifdef __APPLE__
    /* The 3D render thread paces the frame: it must not run at a lower QoS. */
    pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    int err = pthread_create(&thread->handle, &attr, ThreadEntry, thread);
    pthread_attr_destroy(&attr);
    if (err)
    {
        delete thread;
        return nullptr;
    }
    return thread;
}

void Thread_Wait(Thread* thread)
{
    if (thread && !thread->joined)
    {
        pthread_join(thread->handle, nullptr);
        thread->joined = true;
    }
}

void Thread_Free(Thread* thread)
{
    Thread_Wait(thread);
    delete thread;
}

struct Semaphore
{
    std::mutex mutex;
    std::condition_variable cv;
    int count = 0;
};

Semaphore* Semaphore_Create()
{
    return new (std::nothrow) Semaphore;
}

void Semaphore_Free(Semaphore* sema)
{
    delete sema;
}

void Semaphore_Reset(Semaphore* sema)
{
    std::lock_guard<std::mutex> lock(sema->mutex);
    sema->count = 0;
}

void Semaphore_Wait(Semaphore* sema)
{
    std::unique_lock<std::mutex> lock(sema->mutex);
    sema->cv.wait(lock, [sema] { return sema->count > 0; });
    sema->count--;
}

bool Semaphore_TryWait(Semaphore* sema, int timeout_ms)
{
    std::unique_lock<std::mutex> lock(sema->mutex);
    if (timeout_ms > 0)
        sema->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [sema] { return sema->count > 0; });
    if (sema->count <= 0) return false;
    sema->count--;
    return true;
}

void Semaphore_Post(Semaphore* sema, int count)
{
    {
        std::lock_guard<std::mutex> lock(sema->mutex);
        sema->count += count;
    }
    if (count == 1) sema->cv.notify_one();
    else sema->cv.notify_all();
}

struct Mutex
{
    std::mutex mutex;
};

Mutex* Mutex_Create()
{
    return new (std::nothrow) Mutex;
}

void Mutex_Free(Mutex* mutex)
{
    delete mutex;
}

void Mutex_Lock(Mutex* mutex)
{
    mutex->mutex.lock();
}

void Mutex_Unlock(Mutex* mutex)
{
    mutex->mutex.unlock();
}

bool Mutex_TryLock(Mutex* mutex)
{
    return mutex->mutex.try_lock();
}

void Sleep(u64 usecs)
{
    struct timespec ts = {time_t(usecs / 1000000), long(usecs % 1000000) * 1000};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

static Clock::time_point StartTime()
{
    static const Clock::time_point start = Clock::now();
    return start;
}

u64 GetMSCount()
{
    return u64(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - StartTime()).count());
}

u64 GetUSCount()
{
    return u64(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - StartTime()).count());
}

void WriteNDSSave(const u8* savedata, u32 savelen, u32 writeoffset, u32 writelen, void* userdata)
{
    if (auto* emu = static_cast<Instance*>(userdata))
        emu->save_written(savedata, savelen, writeoffset, writelen);
}

/* No GBA cartridge is ever inserted. */
void WriteGBASave(const u8*, u32, u32, u32, void*) {}

/* The player's firmware.bin is their dump: it is never written back. Changes
 * made in the DS system menu last until the game is closed. */
void WriteFirmware(const Firmware&, u32, u32, void*) {}

/* The clock is set from the device at every start (core_create). */
void WriteDateTime(int, int, int, int, int, int, void*) {}

/* Local wireless play and Wi-Fi are not offered: nothing is ever received. */
void MP_Begin(void*) {}
void MP_End(void*) {}
int MP_SendPacket(u8*, int, u64, void*) { return 0; }
int MP_RecvPacket(u8*, u64*, void*) { return 0; }
int MP_SendCmd(u8*, int, u64, void*) { return 0; }
int MP_SendReply(u8*, int, u64, u16, void*) { return 0; }
int MP_SendAck(u8*, int, u64, void*) { return 0; }
int MP_RecvHostPacket(u8*, u64*, void*) { return 0; }
u16 MP_RecvReplies(u8*, u64, u16, void*) { return 0; }
int Net_SendPacket(u8*, int, void*) { return 0; }
int Net_RecvPacket(u8*, void*) { return 0; }

/* DSi cameras (DSi mode is not offered): a blank picture. */
void Camera_Start(int, void*) {}
void Camera_Stop(int, void*) {}
void Camera_CaptureFrame(int, u32* frame, int width, int height, bool, void*)
{
    if (frame && width > 0 && height > 0)
        memset(frame, 0, size_t(width) * size_t(height) * sizeof(u32));
}

/* No microphone yet: games hear silence. */
void Mic_Start(void*) {}
void Mic_Stop(void*) {}
int Mic_ReadInput(s16*, int, void*) { return 0; }

/* AAC is only for the DSi DSP's HLE. */
AACDecoder* AAC_Init() { return nullptr; }
void AAC_DeInit(AACDecoder*) {}
bool AAC_Configure(AACDecoder*, int, int) { return false; }
bool AAC_DecodeFrame(AACDecoder*, const void*, int, void*, int) { return false; }

/* Slot-2 add-ons (Guitar Grip, Rumble Pak, Motion Pak) are never inserted. */
bool Addon_KeyDown(KeyType, void*) { return false; }
void Addon_RumbleStart(u32, void*) {}
void Addon_RumbleStop(void*) {}
float Addon_MotionQuery(MotionQueryType, void*) { return 0.0f; }

/* An iOS app may load only what is in its bundle; melonDS's optional
 * libraries (libpcap, libandroid) are never there. */
DynamicLibrary* DynamicLibrary_Load(const char*) { return nullptr; }
void DynamicLibrary_Unload(DynamicLibrary*) {}
void* DynamicLibrary_LoadFunction(DynamicLibrary*, const char*) { return nullptr; }

} // namespace melonDS::Platform

/* ---- The madeira_emu_core table ---- */

namespace {

void fail(char* error, size_t error_size, const std::string& reason)
{
    if (error && error_size)
        snprintf(error, error_size, "%s", reason.c_str());
}

/* A player-supplied BIOS or firmware file: absent is fine (melonDS's own are
 * used), present but unreadable or of the wrong size fails the start, so a
 * broken dump is not silently replaced. */
bool load_optional(Instance& emu, const char* name, const std::vector<uint64_t>& sizes,
                   std::unique_ptr<u8[]>& data, uint64_t& size, std::string& error)
{
    std::string path = emu.data_dir + "/" + name;
    if (!regular_file(path)) return true;
    std::string why;
    if (!read_file(path, 1 << 20, data, size, why))
    {
        error = std::string("cannot read ") + name + ": " + why;
        return false;
    }
    if (std::find(sizes.begin(), sizes.end(), size) == sizes.end())
    {
        std::string expected;
        for (uint64_t s : sizes)
            expected += (expected.empty() ? "" : " or ") + std::to_string(s);
        error = std::string(name) + " is " + std::to_string(size) + " bytes, not " + expected
              + ": it is not a DS dump";
        data.reset();
        return false;
    }
    return true;
}

void apply_firmware_settings(Firmware& firmware, const Settings& cfg)
{
    if (cfg.language < 0 && cfg.nickname.empty()) return;
    auto& user = firmware.GetEffectiveUserData();
    if (cfg.language >= 0)
    {
        user.Settings &= ~u16(Firmware::Language::Reserved);
        user.Settings |= u16(cfg.language);
    }
    if (!cfg.nickname.empty())
    {
        memset(user.Nickname, 0, sizeof(user.Nickname));
        memcpy(user.Nickname, cfg.nickname.data(), cfg.nickname.size() * sizeof(char16_t));
        user.NameLength = u16(cfg.nickname.size());
    }
    firmware.UpdateChecksums();
}

void set_clock_from_device(NDS& nds)
{
    time_t now = time(nullptr);
    struct tm local;
    localtime_r(&now, &local);
    nds.RTC.SetDateTime(local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                        local.tm_hour, local.tm_min, local.tm_sec);
}

madeira_emu* core_create(const madeira_emu_host* host, const madeira_emu_start* start,
                         char* error, size_t error_size)
{
    if (!host || !start || !start->rom_path || !*start->rom_path || !start->data_dir || !*start->data_dir)
    {
        fail(error, error_size, "melonDS needs a game file and a data folder");
        return nullptr;
    }
    try
    {
        auto emu = std::make_unique<Instance>();
        emu->host = *host;
        emu->rom_path = start->rom_path;
        emu->data_dir = start->data_dir;
        while (emu->data_dir.size() > 1 && emu->data_dir.back() == '/') emu->data_dir.pop_back();
        emu->cache_dir = start->cache_dir ? start->cache_dir : "";
        emu->cfg = parse_settings(start->config, [&](const std::string& msg) {
            emu->log(HostWarning, "melonDS: %s", msg.c_str());
        });
        set_current(emu.get());

        /* The game. */
        std::unique_ptr<u8[]> rom;
        uint64_t romlen = 0;
        std::string why;
        if (!read_file(emu->rom_path, kMaxROMSize, rom, romlen, why))
        {
            fail(error, error_size, "cannot read the game file: " + why);
            return nullptr;
        }
        if (romlen < 0x200)
        {
            fail(error, error_size, "the game file is too small to be a DS game");
            return nullptr;
        }
        if (romlen < sizeof(NDSHeader))
        {
            /* melonDS reads a full 4 KB header; tiny homebrew is shorter. */
            std::unique_ptr<u8[]> padded(new u8[sizeof(NDSHeader)]());
            memcpy(padded.get(), rom.get(), romlen);
            rom = std::move(padded);
            romlen = sizeof(NDSHeader);
        }
        NDSHeader header;
        memcpy(&header, rom.get(), sizeof(header));
        if ((header.UnitCode & 0x03) == 0x03 || header.IsDSiWare())
        {
            fail(error, error_size, "this is a DSi-only game; melonDS runs here in DS mode only");
            return nullptr;
        }

        /* BIOS and firmware: the player's dumps from data_dir when present,
         * otherwise melonDS's FreeBIOS and generated firmware. */
        NDSArgs args;
        std::unique_ptr<u8[]> data;
        uint64_t size = 0;
        if (!load_optional(*emu, "bios9.bin", {ARM9BIOSSize}, data, size, why))
        {
            fail(error, error_size, why);
            return nullptr;
        }
        if (data)
        {
            args.ARM9BIOS = std::make_unique<ARM9BIOSImage>();
            memcpy(args.ARM9BIOS->data(), data.get(), ARM9BIOSSize);
            emu->log(HostInfo, "melonDS: using bios9.bin from the data folder");
        }
        data.reset();
        if (!load_optional(*emu, "bios7.bin", {ARM7BIOSSize}, data, size, why))
        {
            fail(error, error_size, why);
            return nullptr;
        }
        if (data)
        {
            args.ARM7BIOS = std::make_unique<ARM7BIOSImage>();
            memcpy(args.ARM7BIOS->data(), data.get(), ARM7BIOSSize);
            emu->log(HostInfo, "melonDS: using bios7.bin from the data folder");
        }
        data.reset();
        if (!load_optional(*emu, "firmware.bin", {128 << 10, 256 << 10, 512 << 10}, data, size, why))
        {
            fail(error, error_size, why);
            return nullptr;
        }
        if (data)
        {
            args.Firmware = Firmware(data.get(), u32(size));
            if (!args.Firmware.Buffer())
            {
                fail(error, error_size, "firmware.bin could not be loaded");
                return nullptr;
            }
            emu->log(HostInfo, "melonDS: using firmware.bin from the data folder");
        }
        data.reset();
        apply_firmware_settings(args.Firmware, emu->cfg);

        args.JIT = std::nullopt;
#ifdef MADEIRA_MELONDS_JIT
        if (emu->cfg.jit)
        {
            /* Code memory comes from the host's JIT pool; without it, the interpreter runs. */
            if (jit_reserve(emu->jit_region, emu->host))
            {
                JITArgs jit;
                jit.MaxBlockSize = unsigned(emu->cfg.jit_block_size);
                jit.FastMemory = false;
                jit.CodeMemory.RW = static_cast<u8*>(emu->jit_region.rw);
                jit.CodeMemory.RX = static_cast<u8*>(emu->jit_region.rx);
                jit.CodeMemory.Size = emu->jit_region.size;
                jit.CodeMemory.Invalidate = emu->host.jit_invalidate;
                jit.CodeMemory.User = emu->host.user;
                args.JIT = jit;
                emu->log(HostInfo, "melonDS: JIT on (%zu KB of code memory)", emu->jit_region.size >> 10);
            }
            else
            {
                emu->log(HostWarning, "melonDS: no JIT memory from the host, using the interpreter");
            }
        }
#else
        if (emu->cfg.jit)
            emu->log(HostWarning, "melonDS: this build has no JIT, using the interpreter");
#endif
        args.BitDepth = emu->cfg.bit_depth;
        args.Interpolation = emu->cfg.interpolation;
        args.OutputSampleRate = emu->cfg.sample_rate;
        args.Renderer3D = std::make_unique<SoftRenderer>();

        /* The battery save, named after the game like melonDS's own. */
        emu->sav_path = emu->data_dir + "/" + file_stem(emu->rom_path) + ".sav";
        NDSCart::NDSCartArgs cartargs;
        if (regular_file(emu->sav_path))
        {
            std::unique_ptr<u8[]> sram;
            uint64_t sramlen = 0;
            if (!read_file(emu->sav_path, kMaxSaveSize, sram, sramlen, why))
            {
                /* Starting without it would let the game overwrite the player's save. */
                fail(error, error_size, "cannot read the save file " + file_name(emu->sav_path) + ": " + why);
                return nullptr;
            }
            if (sramlen)
            {
                cartargs.SRAM = std::move(sram);
                cartargs.SRAMLength = u32(sramlen);
                emu->log(HostInfo, "melonDS: loaded %llu bytes of save data", (unsigned long long)sramlen);
            }
        }

        std::unique_ptr<NDSCart::CartCommon> cart =
            NDSCart::ParseROM(std::move(rom), u32(romlen), emu.get(), std::move(cartargs));
        if (!cart)
        {
            fail(error, error_size, "melonDS cannot read this file as a DS game");
            return nullptr;
        }

        emu->nds = std::make_unique<NDS>(std::move(args), emu.get());
        /* The SPU's constructor turns 10-bit output off whatever it was given;
         * like melonDS's frontend, set the audio options once more. */
        emu->nds->SPU.SetInterpolation(emu->cfg.interpolation);
        emu->nds->SPU.SetDegrade10Bit(emu->cfg.bit_depth);
        static_cast<SoftRenderer&>(emu->nds->GetRenderer3D()).SetThreaded(emu->cfg.threaded_3d, emu->nds->GPU);
        emu->nds->Reset();
        emu->nds->SetNDSCart(std::move(cart));
        emu->nds->Reset();
        if (emu->cfg.direct_boot || emu->nds->NeedsDirectBoot())
        {
            if (!emu->cfg.direct_boot)
                emu->log(HostInfo, "melonDS: starting the game directly; the DS menu needs the player's BIOS and firmware");
            emu->nds->SetupDirectBoot(file_name(emu->rom_path));
        }
        set_clock_from_device(*emu->nds);
        emu->nds->Start();

        emu->screens[0].assign(kScreenPixels, 0);
        emu->screens[1].assign(kScreenPixels, 0);
        emu->log(HostInfo, "melonDS %s: %.12s (%.4s)", MADEIRA_MELONDS_SOURCE, header.GameTitle, header.GameCode);
        return reinterpret_cast<madeira_emu*>(emu.release());
    }
    catch (const std::bad_alloc&)
    {
        fail(error, error_size, "not enough memory to start melonDS");
    }
    catch (const std::exception& e)
    {
        fail(error, error_size, std::string("melonDS failed to start: ") + e.what());
    }
    catch (...)
    {
        fail(error, error_size, "melonDS failed to start");
    }
    return nullptr;
}

void apply_input(Instance& emu, const madeira_emu_input& in)
{
    /* DS key bits, active low: A B Select Start Right Left Up Down R L X Y. */
    static const uint32_t order[12] = {
        MADEIRA_EMU_BUTTON_A, MADEIRA_EMU_BUTTON_B, MADEIRA_EMU_BUTTON_SELECT, MADEIRA_EMU_BUTTON_START,
        MADEIRA_EMU_BUTTON_RIGHT, MADEIRA_EMU_BUTTON_LEFT, MADEIRA_EMU_BUTTON_UP, MADEIRA_EMU_BUTTON_DOWN,
        MADEIRA_EMU_BUTTON_R, MADEIRA_EMU_BUTTON_L, MADEIRA_EMU_BUTTON_X, MADEIRA_EMU_BUTTON_Y,
    };
    uint32_t buttons = in.buttons;
    if (emu.cfg.stick_dpad)
    {
        /* The left stick also works the D-pad (+y is up). */
        if (in.left_x > 0.5f) buttons |= MADEIRA_EMU_BUTTON_RIGHT;
        if (in.left_x < -0.5f) buttons |= MADEIRA_EMU_BUTTON_LEFT;
        if (in.left_y > 0.5f) buttons |= MADEIRA_EMU_BUTTON_UP;
        if (in.left_y < -0.5f) buttons |= MADEIRA_EMU_BUTTON_DOWN;
    }
    u32 mask = 0xFFF;
    for (int bit = 0; bit < 12; bit++)
        if (buttons & order[bit]) mask &= ~(1u << bit);
    emu.nds->SetKeyMask(mask);

    if (in.touching)
    {
        /* NaN fails both tests and lands on 0. */
        float x = in.touch_x >= 0.0f ? std::min(in.touch_x, 1.0f) : 0.0f;
        float y = in.touch_y >= 0.0f ? std::min(in.touch_y, 1.0f) : 0.0f;
        emu.nds->TouchScreen(u16(std::min(int(x * kScreenWidth), kScreenWidth - 1)),
                             u16(std::min(int(y * kScreenHeight), kScreenHeight - 1)));
    }
    else
    {
        emu.nds->ReleaseScreen();
    }

    /* SetLidClosed(false) raises the lid-open interrupt: only on a change. */
    bool lid = (in.buttons & MADEIRA_EMU_BUTTON_LID) != 0;
    if (lid != emu.lid_closed)
    {
        emu.nds->SetLidClosed(lid);
        emu.lid_closed = lid;
    }
}

/* No exception may reach the host's C code. */
void final_flush(Instance& emu)
{
    try
    {
        emu.flush_save(true);
    }
    catch (...)
    {
        emu.log(HostError, "melonDS: the save could not be written");
    }
}

int stop_result(Instance& emu, int reason)
{
    switch (Platform::StopReason(reason))
    {
    case Platform::StopReason::External:
        return 0;
    case Platform::StopReason::PowerOff:
        emu.log(HostInfo, "melonDS: the console was switched off");
        return 0;
    case Platform::StopReason::GBAModeNotSupported:
        emu.log(HostError, "melonDS: the game switched to GBA mode, which melonDS does not emulate");
        return 2;
    case Platform::StopReason::BadExceptionRegion:
        emu.log(HostError, "melonDS: the emulated console crashed (bad exception region)");
        return 3;
    default:
        emu.log(HostError, "melonDS: the emulated console stopped");
        return 1;
    }
}

int core_run(madeira_emu* handle)
{
    Instance* emu = self(handle);
    if (!emu || !emu->nds) return -1;
    {
        std::lock_guard<std::mutex> lock(emu->ctl_mutex);
        if (emu->running)
        {
            emu->log(HostError, "melonDS: run() is already running");
            return -1;
        }
        emu->running = true;
    }

    int result = 0;
    Clock::time_point deadline = Clock::now();
    try
    {
        for (;;)
        {
            {
                std::unique_lock<std::mutex> lock(emu->ctl_mutex);
                if (emu->paused && !emu->stop_requested)
                {
                    /* A pause often comes before iOS suspends the app: keep the save now. */
                    lock.unlock();
                    emu->flush_save(true);
                    lock.lock();
                    emu->ctl_cv.wait(lock, [emu] { return !emu->paused || emu->stop_requested; });
                    deadline = Clock::now();
                }
                if (emu->stop_requested) break;
            }
            int reason = emu->console_stop.load();
            if (reason >= 0)
            {
                result = stop_result(*emu, reason);
                break;
            }

            madeira_emu_input input;
            {
                std::lock_guard<std::mutex> lock(emu->input_mutex);
                input = emu->input;
            }

            u32 lines;
            size_t frames = 0;
            {
                std::lock_guard<std::mutex> lock(emu->emu_mutex);
                apply_input(*emu, input);
                lines = emu->nds->RunFrame();
                /* Screen 0 is the top screen, whichever 2D engine drew it. */
                int front = emu->nds->GPU.FrontBuffer;
                for (int screen = 0; screen < 2; screen++)
                {
                    const u32* pixels = emu->nds->GPU.Framebuffer[front][screen].get();
                    if (pixels)
                        memcpy(emu->screens[screen].data(), pixels, kScreenPixels * sizeof(u32));
                }
                int available = emu->nds->SPU.GetOutputSize();
                if (available > 0)
                {
                    if (emu->audio.size() < size_t(available) * 2)
                        emu->audio.resize(size_t(available) * 2);
                    frames = size_t(emu->nds->SPU.ReadOutput(emu->audio.data(), available));
                }
            }

            /* melonDS's soft renderer writes 0xAARRGGBB words: B, G, R, A in memory. */
            if (emu->host.video_frame)
                for (int screen = 0; screen < 2; screen++)
                    emu->host.video_frame(emu->host.user, screen, emu->screens[screen].data(),
                                          kScreenWidth, kScreenHeight, kScreenWidth * sizeof(uint32_t));
            if (frames && emu->host.audio)
                emu->host.audio(emu->host.user, emu->audio.data(), frames, emu->cfg.sample_rate);

            emu->flush_save(false);

            /* Pacing: the next frame is due one emulated frame after this one.
             * After a long stall (more than four frames late) the backlog is
             * dropped rather than run at full speed. */
            auto frame = std::chrono::nanoseconds(int64_t(std::max<u32>(lines, 1)) * kCyclesPerLine
                                                  * 1000000000LL / kSystemClock);
            deadline += frame;
            Clock::time_point now = Clock::now();
            if (now > deadline + 4 * frame)
            {
                deadline = now;
            }
            else if (deadline > now)
            {
                std::unique_lock<std::mutex> lock(emu->ctl_mutex);
                emu->ctl_cv.wait_until(lock, deadline, [emu] {
                    return emu->stop_requested || emu->paused || emu->console_stop.load() >= 0;
                });
            }
        }
    }
    catch (const std::exception& e)
    {
        emu->log(HostError, "melonDS: emulation failed: %s", e.what());
        result = 1;
    }
    catch (...)
    {
        emu->log(HostError, "melonDS: emulation failed");
        result = 1;
    }

    final_flush(*emu);
    {
        std::lock_guard<std::mutex> lock(emu->ctl_mutex);
        emu->running = false;
    }
    return result;
}

void core_stop(madeira_emu* handle)
{
    Instance* emu = self(handle);
    if (!emu) return;
    {
        std::lock_guard<std::mutex> lock(emu->ctl_mutex);
        emu->stop_requested = true;
    }
    emu->ctl_cv.notify_all();
}

void core_pause(madeira_emu* handle, bool paused)
{
    Instance* emu = self(handle);
    if (!emu) return;
    {
        std::lock_guard<std::mutex> lock(emu->ctl_mutex);
        emu->paused = paused;
    }
    emu->ctl_cv.notify_all();
}

void core_set_input(madeira_emu* handle, const madeira_emu_input* input)
{
    Instance* emu = self(handle);
    if (!emu || !input) return;
    std::lock_guard<std::mutex> lock(emu->input_mutex);
    emu->input = *input;
}

void core_surface_resized(madeira_emu*, int, int)
{
    /* Software video: the host scales the frames. */
}

bool core_touch_screen_rect(madeira_emu*, float*)
{
    return false;
}

bool core_save_state(madeira_emu* handle, const char* path)
{
    Instance* emu = self(handle);
    if (!emu || !emu->nds || !path || !*path) return false;
    try
    {
        auto state = std::make_unique<Savestate>();
        if (state->Error) return false;
        {
            std::lock_guard<std::mutex> lock(emu->emu_mutex);
            if (!emu->nds->DoSavestate(state.get()) || state->Error)
            {
                emu->log(HostError, "melonDS: could not save the state");
                return false;
            }
        }
        std::string why;
        if (!write_file_atomic(path, state->Buffer(), state->Length(), why))
        {
            emu->log(HostError, "melonDS: cannot write the state %s: %s", path, why.c_str());
            return false;
        }
        return true;
    }
    catch (const std::bad_alloc&)
    {
        emu->log(HostError, "melonDS: not enough memory to save the state");
    }
    catch (...)
    {
        emu->log(HostError, "melonDS: saving the state failed");
    }
    return false;
}

bool core_load_state(madeira_emu* handle, const char* path)
{
    Instance* emu = self(handle);
    if (!emu || !emu->nds || !path || !*path) return false;
    try
    {
        std::unique_ptr<u8[]> data;
        uint64_t size = 0;
        std::string why;
        if (!read_file(path, kMaxStateSize, data, size, why))
        {
            emu->log(HostError, "melonDS: cannot read the state %s: %s", path, why.c_str());
            return false;
        }
        /* Checks the magic, the version and the length before anything changes. */
        Savestate state(data.get(), u32(size), false);
        if (state.Error)
        {
            emu->log(HostError, "melonDS: %s is not a state this melonDS can load", path);
            return false;
        }

        std::lock_guard<std::mutex> lock(emu->emu_mutex);
        /* The game's last save goes to disk first; after the load, the save
         * copy follows the state's save memory (save_reloaded). */
        if (!emu->flush_save(true))
        {
            emu->log(HostError, "melonDS: the game's save could not be written; the state was not loaded");
            return false;
        }
        /* A state can fail half-way through (a section missing, a cut-off
         * file); the console then goes back to where it was. */
        auto backup = std::make_unique<Savestate>();
        if (backup->Error || !emu->nds->DoSavestate(backup.get()) || backup->Error)
        {
            emu->log(HostError, "melonDS: cannot keep the current state; the state was not loaded");
            return false;
        }
        bool loaded;
        {
            struct Loading
            {
                Instance& emu;
                explicit Loading(Instance& e) : emu(e) { emu.loading_state = true; }
                ~Loading() { emu.loading_state = false; }
            } loading(*emu);
            loaded = emu->nds->DoSavestate(&state) && !state.Error;
            if (!loaded)
            {
                emu->log(HostError, "melonDS: the state %s does not fit this game; the game goes on", path);
                Savestate restore(backup->Buffer(), backup->Length(), false);
                if (restore.Error || !emu->nds->DoSavestate(&restore) || restore.Error)
                    emu->log(HostError, "melonDS: the game could not be restored after the failed load");
            }
        }
        emu->save_reloaded();
        return loaded;
    }
    catch (const std::bad_alloc&)
    {
        emu->log(HostError, "melonDS: not enough memory to load the state");
    }
    catch (...)
    {
        emu->log(HostError, "melonDS: loading the state failed");
    }
    return false;
}

void core_destroy(madeira_emu* handle)
{
    Instance* emu = self(handle);
    if (!emu) return;
    final_flush(*emu);
    delete emu;
}

const char* const kExtensions[] = {"nds", "dsi", "ids", "srl", nullptr};

const madeira_emu_core kCore = {
    MADEIRA_EMU_ABI,
    MADEIRA_EMU_SYSTEM_NDS,
    "melonDS",
    MADEIRA_MELONDS_SOURCE,
    kExtensions,
    true,
    core_create,
    core_run,
    core_stop,
    core_pause,
    core_set_input,
    core_surface_resized,
    core_touch_screen_rect,
    core_save_state,
    core_load_state,
    core_destroy,
};

} // namespace

extern "C" __attribute__((visibility("default"))) const madeira_emu_core* madeira_emu_melonds(void)
{
    return &kCore;
}
