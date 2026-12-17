// GPL-3.0-or-later WITH the Madeira Converter Exception, version 1.
// (Eden, which this file links against, is GPL-3.0-or-later without it.)
//
// eden_bridge.cpp: Madeira's madeira_emu_core for Eden (Nintendo Switch).
// Built by build/eden-ios/build.sh into libmadeira_eden.a, whose only global
// symbol is madeira_emu_eden. Modelled on Eden's Android frontend
// (src/android/app/src/main/jni/native.cpp) at the pinned commit.
//
// What it does:
//  * dynarmic's code caches come from host->jit_alloc (patch 0008); Eden has
//    no interpreter, so create() fails without the JIT pool;
//  * Vulkan through MoltenVK on host->metal_layer() (VK_EXT_metal_surface);
//  * audio through a sink that mixes Eden's streams and hands them to
//    host->audio at 48 kHz (patch 0007);
//  * input through Eden's virtual gamepad (handheld and player 1) and touch
//    screen;
//  * Eden's folders under start->data_dir (kept) and start->cache_dir
//    (shaders); the player's keys in <data_dir>/keys, firmware NCAs in
//    <data_dir>/firmware. Nothing is ever downloaded.

#include <dlfcn.h>
#include <mach-o/dyld.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "audio_core/common/common.h"
#include "audio_core/sink/null_sink.h"
#include "audio_core/sink/sink.h"
#include "audio_core/sink/sink_details.h"
#include "audio_core/sink/sink_stream.h"
#include "common/dynamic_library.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "common/settings_common.h"
#include "core/core.h"
#include "core/cpu_manager.h"
#include "core/crypto/key_manager.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/am/frontend/applets.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/loader/loader.h"
#include "dynarmic/interface/code_memory.h"
#include "hid_core/hid_core.h"
#include "input_common/drivers/touch_screen.h"
#include "input_common/drivers/virtual_gamepad.h"
#include "input_common/main.h"
#include "video_core/gpu.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"

#include "eden_bridge_util.h"
#include "madeira_emu.h"

namespace fs = std::filesystem;

#ifndef MADEIRA_EDEN_VERSION
#define MADEIRA_EDEN_VERSION "Eden 07f40d5 (2026-09-18)"
#endif

struct madeira_emu;

namespace MadeiraEden {
namespace {

// Virtual gamepad ports: Eden binds port N to the controller of player
// index N; the handheld controller has index 8.
constexpr std::size_t kPlayerOnePort = 0;
constexpr std::size_t kHandheldPort = 8;
constexpr std::size_t kHandheldIndex = 8;
constexpr std::size_t kDefaultJitCacheMiB = 64;

void HostLog(const madeira_emu_host* host, int level, const char* format, ...)
    __attribute__((format(printf, 3, 4)));

void HostLog(const madeira_emu_host* host, int level, const char* format, ...) {
    char line[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (host != nullptr && host->log != nullptr) {
        host->log(host->user, level, line);
    }
}

void SetError(char* error, std::size_t error_size, const std::string& message) {
    if (error != nullptr && error_size > 0) {
        std::snprintf(error, error_size, "%s", message.c_str());
    }
}

// ---------------------------------------------------------------------------
// JIT: dynarmic's code caches in Madeira's pool (patch 0008).

struct JitPool {
    std::mutex mutex;
    madeira_emu_host host{};  // a copy; only the jit_* fields and user are used
    std::size_t cap = kDefaultJitCacheMiB << 20;
};

JitPool& Jit() {
    static JitPool pool;
    return pool;
}

void* JitAllocate(void* user, std::size_t* size, void** rw) {
    auto& pool = *static_cast<JitPool*>(user);
    std::scoped_lock lock{pool.mutex};
    if (pool.host.jit_alloc == nullptr) {
        return nullptr;
    }
    // Ask for the capped size first, then halve down to 8 MiB: a smaller
    // cache only means dynarmic flushes it more often.
    const std::size_t first = JitRequestSize(*size, pool.cap);
    const std::size_t smallest = std::min<std::size_t>(first, 8u << 20);
    for (std::size_t want = first;; want = NextJitRequest(want, smallest)) {
        void* writable = nullptr;
        void* const rx = pool.host.jit_alloc(pool.host.user, want, &writable);
        if (rx != nullptr && writable != nullptr) {
            *size = want;
            *rw = writable;
            return rx;
        }
        if (want == smallest) {
            return nullptr;
        }
    }
}

void JitRelease(void* user, void* rx, std::size_t size) {
    auto& pool = *static_cast<JitPool*>(user);
    std::scoped_lock lock{pool.mutex};
    if (pool.host.jit_free != nullptr) {
        pool.host.jit_free(pool.host.user, rx, size);
    }
}

void JitInvalidate(void* user, void* rx, std::size_t size) {
    auto& pool = *static_cast<JitPool*>(user);
    if (pool.host.jit_invalidate != nullptr) {
        pool.host.jit_invalidate(pool.host.user, rx, size);
    }
}

// True when the pool hands out at least one page.
bool InstallJit(const madeira_emu_host* host, std::size_t cap) {
    if (host->jit_alloc == nullptr || host->jit_free == nullptr ||
        host->jit_invalidate == nullptr) {
        return false;
    }
    void* rw = nullptr;
    void* rx = host->jit_alloc(host->user, 16 * 1024, &rw);
    if (rx == nullptr || rw == nullptr) {
        return false;
    }
    host->jit_free(host->user, rx, 16 * 1024);

    auto& pool = Jit();
    {
        std::scoped_lock lock{pool.mutex};
        pool.host = *host;
        pool.cap = cap;
    }
    Dynarmic::ExternalCodeMemory memory{};
    memory.user = &pool;
    memory.allocate = &JitAllocate;
    memory.release = &JitRelease;
    memory.invalidate = &JitInvalidate;
    Dynarmic::SetExternalCodeMemory(&memory);
    return true;
}

// ---------------------------------------------------------------------------
// Audio: Eden's output streams mixed into host->audio (patch 0007).

class HostSinkStream final : public AudioCore::Sink::SinkStream {
public:
    HostSinkStream(Core::System& system_, AudioCore::Sink::StreamType type_, u32 system_channels_)
        : SinkStream{system_, type_} {
        system_channels = system_channels_;
        device_channels = 2;
    }

    ~HostSinkStream() override {
        Finalize();
    }

    void Finalize() override {
        Stop();
    }

    void Start(bool /*resume*/) override {
        paused = false;
    }

    void Stop() override {
        if (!paused) {
            SignalPause();
        }
    }

    // Called by the mixer thread only.
    void Render(std::span<s16> out, std::size_t frames) {
        ProcessAudioOutAndRender(out, frames);
    }
};

class HostSink final : public AudioCore::Sink::Sink {
public:
    explicit HostSink(const madeira_emu_host* host_) : host{host_} {
        device_channels = 2;
        mixer = std::jthread([this](std::stop_token stop) { MixLoop(stop); });
    }

    ~HostSink() override {
        mixer.request_stop();
        if (mixer.joinable()) {
            mixer.join();
        }
        CloseStreams();
    }

    AudioCore::Sink::SinkStream* AcquireSinkStream(Core::System& system, u32 system_channels_,
                                                   const std::string&,
                                                   AudioCore::Sink::StreamType type) override {
        std::scoped_lock lock{mutex};
        if (type == AudioCore::Sink::StreamType::In) {
            // No microphone: the stream records nothing, like Eden's null sink.
            auto stream = std::make_unique<AudioCore::Sink::NullSinkStreamImpl>(system, type);
            stream->SetDeviceVolume(device_volume);
            inputs.push_back(std::move(stream));
            return inputs.back().get();
        }
        auto stream = std::make_unique<HostSinkStream>(system, type, system_channels_);
        stream->SetDeviceVolume(device_volume);
        outputs.push_back(std::move(stream));
        return outputs.back().get();
    }

    void CloseStream(AudioCore::Sink::SinkStream* stream) override {
        std::scoped_lock lock{mutex};
        std::erase_if(outputs, [stream](const auto& s) { return s.get() == stream; });
        std::erase_if(inputs, [stream](const auto& s) { return s.get() == stream; });
    }

    void CloseStreams() override {
        std::scoped_lock lock{mutex};
        outputs.clear();
        inputs.clear();
    }

    f32 GetDeviceVolume() const override {
        return device_volume;
    }

    void SetDeviceVolume(f32 volume) override {
        std::scoped_lock lock{mutex};
        device_volume = volume;
        for (auto& stream : outputs) {
            stream->SetDeviceVolume(volume);
        }
    }

    void SetSystemVolume(f32 volume) override {
        std::scoped_lock lock{mutex};
        for (auto& stream : outputs) {
            stream->SetSystemVolume(volume);
        }
    }

private:
    // Paces itself on the steady clock: every 5 ms it renders the frames that
    // came due (at most 100 ms after a stall) and pushes them to the host.
    void MixLoop(std::stop_token stop) {
        using Clock = std::chrono::steady_clock;
        constexpr std::size_t rate = AudioCore::TargetSampleRate;
        constexpr std::size_t max_frames = rate / 10;
        std::vector<s16> mix(max_frames * 2);
        std::vector<s16> one(max_frames * 2);
        const auto start = Clock::now();
        std::uint64_t produced = 0;
        while (!stop.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            const auto elapsed = Clock::now() - start;
            const auto due = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count() * rate /
                1000000);
            if (due <= produced) {
                continue;
            }
            std::size_t frames = static_cast<std::size_t>(due - produced);
            if (frames > max_frames) {
                produced = due - max_frames;  // drop what a stall could not play
                frames = max_frames;
            }
            produced += frames;

            std::fill_n(mix.begin(), frames * 2, s16{0});
            bool any = false;
            {
                std::scoped_lock lock{mutex};
                for (auto& stream : outputs) {
                    if (stream->IsPaused()) {
                        continue;
                    }
                    stream->Render(std::span<s16>(one.data(), frames * 2), frames);
                    MixSaturating(mix.data(), one.data(), frames * 2);
                    any = true;
                }
            }
            if (any && host->audio != nullptr) {
                host->audio(host->user, mix.data(), frames, static_cast<int>(rate));
            }
        }
    }

    const madeira_emu_host* host;
    std::mutex mutex;
    std::vector<std::unique_ptr<HostSinkStream>> outputs;
    std::vector<std::unique_ptr<AudioCore::Sink::SinkStream>> inputs;
    std::jthread mixer;
};

std::mutex audio_mutex;
const madeira_emu_host* audio_host = nullptr;

std::unique_ptr<AudioCore::Sink::Sink> CreateHostSink(std::string_view) {
    std::scoped_lock lock{audio_mutex};
    if (audio_host == nullptr) {
        return std::make_unique<AudioCore::Sink::NullSink>("null");
    }
    return std::make_unique<HostSink>(audio_host);
}

// ---------------------------------------------------------------------------
// Video: MoltenVK and the CAMetalLayer.

class Context final : public Core::Frontend::GraphicsContext {
public:
    explicit Context(std::shared_ptr<Common::DynamicLibrary> library_)
        : library{std::move(library_)} {}

    std::shared_ptr<Common::DynamicLibrary> GetDriverLibrary() override {
        return library;
    }

private:
    std::shared_ptr<Common::DynamicLibrary> library;
};

class Window final : public Core::Frontend::EmuWindow {
public:
    Window(void* metal_layer, std::shared_ptr<Common::DynamicLibrary> library_)
        : library{std::move(library_)} {
        window_info.type = Core::Frontend::WindowSystemType::Cocoa;
        window_info.render_surface = metal_layer;
        window_info.render_surface_scale = 1.0f;
        Resize(1280, 720);
    }

    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Context>(library);
    }

    bool IsShown() const override {
        return true;
    }

    void Resize(u32 width_, u32 height_) {
        std::scoped_lock lock{mutex};
        width = std::max<u32>(width_, 1);
        height = std::max<u32>(height_, 1);
        UpdateCurrentFramebufferLayout(width, height);
    }

    bool TouchRect(float rect[4]) {
        std::scoped_lock lock{mutex};
        const auto& layout = GetFramebufferLayout();
        return NormalizedScreenRect(width, height, layout.screen.left, layout.screen.top,
                                    layout.screen.right, layout.screen.bottom, rect);
    }

private:
    std::shared_ptr<Common::DynamicLibrary> library;
    std::mutex mutex;
    u32 width = 1;
    u32 height = 1;
};

std::string ExecutableDirectory() {
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    if (_NSGetExecutablePath(path.data(), &size) != 0) {
        return {};
    }
    path.resize(std::strlen(path.c_str()));
    return fs::path(path).parent_path().string();
}

// MoltenVK as Madeira ships it (<app>/gl/libMoltenVK.dylib), a framework, or
// linked into the app itself (MADEIRA_VULKAN_LDFLAGS=-lmadeira_vulkan).
std::shared_ptr<Common::DynamicLibrary> OpenMoltenVK(const std::string& configured,
                                                     std::string& tried) {
    std::vector<std::string> paths;
    if (!configured.empty()) {
        paths.push_back(configured);
    }
    const std::string app = ExecutableDirectory();
    if (!app.empty()) {
        paths.push_back(app + "/gl/libMoltenVK.dylib");
        paths.push_back(app + "/Frameworks/libMoltenVK.dylib");
        paths.push_back(app + "/Frameworks/MoltenVK.framework/MoltenVK");
    }
    for (const auto& path : paths) {
        auto library = std::make_shared<Common::DynamicLibrary>();
        if (library->Open(path.c_str()) && library->GetSymbolAddress("vkGetInstanceProcAddr")) {
            return library;
        }
        tried += (tried.empty() ? "" : ", ") + path;
    }
    if (void* self = dlopen(nullptr, RTLD_NOW); self != nullptr) {
        if (dlsym(self, "vkGetInstanceProcAddr") != nullptr) {
            return std::make_shared<Common::DynamicLibrary>(self);
        }
        dlclose(self);
    }
    tried += (tried.empty() ? "" : ", ") + std::string("the app itself");
    return nullptr;
}

// ---------------------------------------------------------------------------
// Files: Eden's folders, the player's keys and firmware.

void SetEdenPaths(const fs::path& data, const fs::path& cache) {
    using Common::FS::EdenPath;
    using Common::FS::SetEdenPath;
    const fs::path eden = data / "eden";
    SetEdenPath(EdenPath::EdenDir, eden);
    SetEdenPath(EdenPath::AmiiboDir, eden / "amiibo");
    SetEdenPath(EdenPath::ConfigDir, eden / "config");
    SetEdenPath(EdenPath::CrashDumpsDir, eden / "crash_dumps");
    SetEdenPath(EdenPath::DumpDir, eden / "dump");
    SetEdenPath(EdenPath::KeysDir, data / "keys");
    SetEdenPath(EdenPath::LoadDir, eden / "load");
    SetEdenPath(EdenPath::LogDir, eden / "log");
    SetEdenPath(EdenPath::LosslessDir, eden / "lossless");
    SetEdenPath(EdenPath::NANDDir, eden / "nand");
    SetEdenPath(EdenPath::PlayTimeDir, eden / "play_time");
    SetEdenPath(EdenPath::PostPresetDir, eden / "post_presets");
    SetEdenPath(EdenPath::PostShaderDir, eden / "post_shaders");
    SetEdenPath(EdenPath::SaveDir, eden / "nand");
    SetEdenPath(EdenPath::ScreenshotsDir, eden / "screenshots");
    SetEdenPath(EdenPath::SDMCDir, eden / "sdmc");
    SetEdenPath(EdenPath::TASDir, eden / "tas");
    SetEdenPath(EdenPath::IconsDir, eden / "icons");
    SetEdenPath(EdenPath::CacheDir, cache / "eden");
    SetEdenPath(EdenPath::ShaderDir, cache / "eden" / "shader");
    Common::FS::CreateEdenPaths();
}

// Copies the player's firmware NCAs from <data>/firmware into Eden's system
// NAND (once; existing files of the same size are kept). Returns how many
// NCAs the NAND then holds.
std::size_t InstallFirmware(const madeira_emu_host* host, const fs::path& data) {
    const fs::path from = data / "firmware";
    const fs::path to = data / "eden" / "nand" / "system" / "Contents" / "registered";
    std::error_code ec;
    fs::create_directories(to, ec);
    if (fs::is_directory(from, ec)) {
        for (const auto& entry : fs::directory_iterator(from, ec)) {
            if (!entry.is_regular_file(ec) || Extension(entry.path().string()) != "nca") {
                continue;
            }
            const fs::path target = to / entry.path().filename();
            if (fs::exists(target, ec) && fs::file_size(target, ec) == entry.file_size(ec)) {
                continue;
            }
            fs::copy_file(entry.path(), target, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                HostLog(host, 1, "Eden: could not copy firmware file %s: %s",
                        entry.path().filename().c_str(), ec.message().c_str());
            }
        }
    }
    std::size_t count = 0;
    for (const auto& entry : fs::directory_iterator(to, ec)) {
        if (Extension(entry.path().string()) == "nca") {
            ++count;
        }
    }
    return count;
}

std::string LoadErrorText(Core::SystemResultStatus status) {
    using Core::SystemResultStatus;
    const auto value = static_cast<u32>(status);
    if (value >= static_cast<u32>(SystemResultStatus::ErrorLoader)) {
        const auto loader = static_cast<Loader::ResultStatus>(
            value - static_cast<u32>(SystemResultStatus::ErrorLoader));
        return "Eden could not load the game: " + Loader::GetResultStatusString(loader);
    }
    switch (status) {
    case SystemResultStatus::ErrorGetLoader:
        return "Eden does not recognise this file as a Switch game";
    case SystemResultStatus::ErrorSystemFiles:
        return "Eden is missing system files: put your console's firmware in the firmware folder";
    case SystemResultStatus::ErrorSharedFont:
        return "Eden is missing the shared font: put your console's firmware in the firmware folder";
    case SystemResultStatus::ErrorVideoCore:
        return "Eden could not start Vulkan (MoltenVK)";
    default:
        return "Eden could not start the game";
    }
}

// ---------------------------------------------------------------------------
// The emulated system. Eden keeps process-wide state (settings, key manager,
// input subsystem), so one System serves one session at a time, as on
// Android.

struct Globals {
    std::mutex mutex;
    std::unique_ptr<Core::System> system;
    std::unique_ptr<InputCommon::InputSubsystem> input;
    std::unique_ptr<FileSys::ManualContentProvider> manual_provider;
    bool logging = false;
    madeira_emu* active = nullptr;
};

Globals& G() {
    static Globals globals;
    return globals;
}

void LogFromEden(void* user, Common::Log::Level level, const char* line) {
    const auto* host = static_cast<const madeira_emu_host*>(user);
    int host_level = 0;
    if (level == Common::Log::Level::Warning) {
        host_level = 1;
    } else if (level >= Common::Log::Level::Error) {
        host_level = 2;
    }
    host->log(host->user, host_level, line);
}

void ResetSettings() {
    for (auto& [key, setting] : Settings::values.linkage.by_key) {
        setting->LoadString(setting->DefaultToString());
    }
}

}  // namespace
}  // namespace MadeiraEden

struct madeira_emu {
    madeira_emu_host host{};
    std::string rom;
    fs::path data;
    fs::path cache;
    std::unique_ptr<MadeiraEden::Window> window;
    Core::System* system = nullptr;
    InputCommon::InputSubsystem* input = nullptr;
    bool loaded = false;  // Load succeeded and the process is not shut down yet

    std::mutex mutex;
    std::condition_variable cv;
    bool stop_requested = false;
    bool failed = false;
    bool touching = false;
};

namespace MadeiraEden {
namespace {

madeira_emu* Create(const madeira_emu_host* host, const madeira_emu_start* start, char* error,
                    std::size_t error_size) {
    if (host == nullptr || start == nullptr || start->rom_path == nullptr ||
        start->data_dir == nullptr || start->cache_dir == nullptr) {
        SetError(error, error_size, "Eden: missing host callbacks or start paths");
        return nullptr;
    }
    auto& g = G();
    std::unique_lock globals_lock{g.mutex};
    if (g.active != nullptr) {
        SetError(error, error_size, "Eden is already running a game");
        return nullptr;
    }

    auto emu = std::make_unique<madeira_emu>();
    emu->host = *host;
    emu->rom = start->rom_path;
    emu->data = start->data_dir;
    emu->cache = start->cache_dir;

    // Settings: defaults, Madeira's choices, then the game's config lines.
    ResetSettings();
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Vulkan);
    Settings::values.cpu_backend.SetValue(Settings::CpuBackend::Dynarmic);
    Settings::values.use_docked_mode.SetValue(Settings::ConsoleMode::Handheld);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Auto);
    Settings::values.use_disk_shader_cache.SetValue(true);

    std::string vulkan_library;
    std::size_t jit_cache_mib = kDefaultJitCacheMiB;
    bool firmware_required = true;
    for (const auto& [key, value] : ParseConfig(start->config)) {
        if (key == "vulkan_library") {
            vulkan_library = value;
        } else if (key == "jit_cache_mb") {
            jit_cache_mib = static_cast<std::size_t>(ParseLong(value, kDefaultJitCacheMiB, 8, 128));
        } else if (key == "firmware_required") {
            firmware_required = ParseBool(value, true);
        } else if (auto it = Settings::values.linkage.by_key.find(key);
                   it != Settings::values.linkage.by_key.end()) {
            it->second->LoadString(value);
        } else {
            HostLog(host, 1, "Eden: unknown config key '%s' ignored", key.c_str());
        }
    }

    // Eden has no interpreter: without the JIT pool nothing runs.
    if (!InstallJit(host, jit_cache_mib << 20)) {
        SetError(error, error_size,
                 "Eden needs JIT: Madeira's JIT pool is not available (enable JIT, then start "
                 "the game again)");
        return nullptr;
    }

    std::error_code ec;
    fs::create_directories(emu->data, ec);
    fs::create_directories(emu->cache, ec);
    SetEdenPaths(emu->data, emu->cache);

    if (NeedsKeys(emu->rom) && !fs::is_regular_file(emu->data / "keys" / "prod.keys", ec)) {
        SetError(error, error_size,
                 "Eden needs your console's prod.keys in " + (emu->data / "keys").string() +
                     " (title.keys optional)");
        return nullptr;
    }
    const std::size_t firmware = InstallFirmware(host, emu->data);
    if (NeedsKeys(emu->rom) && firmware == 0) {
        if (firmware_required) {
            SetError(error, error_size,
                     "Eden needs your console's firmware: put its .nca files in " +
                         (emu->data / "firmware").string());
            return nullptr;
        }
        HostLog(host, 1, "Eden: no firmware installed; some games will not start");
    }

    std::string tried;
    auto library = OpenMoltenVK(vulkan_library, tried);
    if (!library) {
        SetError(error, error_size, "Eden could not find MoltenVK (tried " + tried + ")");
        return nullptr;
    }
    void* const layer = host->metal_layer != nullptr ? host->metal_layer(host->user) : nullptr;
    if (layer == nullptr) {
        SetError(error, error_size, "Eden needs a Metal layer to draw on");
        return nullptr;
    }
    emu->window = std::make_unique<Window>(layer, library);

    if (!g.logging) {
        Common::Log::Initialize();
        Common::Log::SetColorConsoleBackendEnabled(false);
        Common::Log::Start();
        g.logging = true;
    }
    // From here on Eden holds pointers into *emu: undo that on failure.
    if (host->log != nullptr) {
        Common::Log::SetExternalBackend(&LogFromEden, &emu->host);
    }
    {
        std::scoped_lock lock{audio_mutex};
        audio_host = &emu->host;
    }
    AudioCore::Sink::SetExternalSinkFactory(&CreateHostSink);
    auto unhook = [] {
        Common::Log::SetExternalBackend(nullptr, nullptr);
        AudioCore::Sink::SetExternalSinkFactory(nullptr);
        std::scoped_lock lock{audio_mutex};
        audio_host = nullptr;
    };

    if (!g.system) {
        g.input = std::make_unique<InputCommon::InputSubsystem>();
        g.input->Initialize();
        g.system = std::make_unique<Core::System>();
        g.system->Initialize();
    }
    emu->system = g.system.get();
    emu->input = g.input.get();
    Core::System& system = *emu->system;

    Core::Crypto::KeyManager::Instance().ReloadKeys();

    auto vfs = std::make_shared<FileSys::RealVfsFilesystem>();
    system.SetFilesystem(vfs);
    g.manual_provider = std::make_unique<FileSys::ManualContentProvider>();
    system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual,
                                   g.manual_provider.get());
    system.GetFileSystemController().CreateFactories(*vfs);

    // One controller: handheld (the default) or player 1 in docked mode.
    const bool docked =
        Settings::values.use_docked_mode.GetValue() == Settings::ConsoleMode::Docked;
    auto& players = Settings::values.players.GetValue();
    players[0].connected = true;
    players[0].controller_type =
        docked ? Settings::ControllerType::ProController : Settings::ControllerType::Handheld;
    players[kHandheldIndex].connected = !docked;
    players[kHandheldIndex].controller_type = Settings::ControllerType::Handheld;

    system.SetShuttingDown(false);
    system.ApplySettings();
    Settings::LogSettings();
    system.HIDCore().ReloadInputDevices();
    system.SetFrontendAppletSet(Service::AM::Frontend::FrontendAppletSet{});

    Service::AM::FrontendAppletParameters params{};
    params.applet_id = Service::AM::AppletId::Application;
    params.launch_type = Service::AM::LaunchType::FrontendInitiated;
    const Core::SystemResultStatus status = system.Load(*emu->window, emu->rom, params);
    if (status != Core::SystemResultStatus::Success) {
        // System::Load shuts the process down on every failure but one: without
        // a loader it returns with the kernel and the process already set up.
        if (status == Core::SystemResultStatus::ErrorGetLoader) {
            system.ShutdownMainProcess();
        }
        SetError(error, error_size, LoadErrorText(status));
        unhook();
        return nullptr;
    }
    emu->loaded = true;

    system.GPU().Start();
    system.GetCpuManager().OnGpuReady();
    madeira_emu* const raw = emu.get();
    system.RegisterExitCallback([raw] {
        std::scoped_lock lock{raw->mutex};
        raw->stop_requested = true;
        raw->cv.notify_all();
    });

    g.active = raw;
    HostLog(host, 0, "Eden: loaded %s", emu->rom.c_str());
    return emu.release();
}

void ShutDown(madeira_emu* emu) {
    if (!emu->loaded) {
        return;
    }
    Core::System& system = *emu->system;
    system.HIDCore().UnloadInputDevices();
    system.DetachDebugger();
    system.ShutdownMainProcess();
    emu->loaded = false;
}

int Run(madeira_emu* emu) {
    Core::System& system = *emu->system;
    if (Settings::values.use_disk_shader_cache.GetValue()) {
        system.Renderer().ReadRasterizer()->LoadDiskResources(
            system.GetApplicationProcessProgramID(), std::stop_token{},
            [](VideoCore::LoadCallbackStage, std::size_t, std::size_t) {});
    }
    system.Run();
    {
        std::unique_lock lock{emu->mutex};
        emu->cv.wait(lock, [emu] { return emu->stop_requested; });
    }
    ShutDown(emu);
    return emu->failed ? 1 : 0;
}

void Stop(madeira_emu* emu) {
    std::scoped_lock lock{emu->mutex};
    emu->stop_requested = true;
    emu->cv.notify_all();
}

void Pause(madeira_emu* emu, bool paused) {
    if (paused) {
        emu->system->Pause();
    } else {
        emu->system->Run();
    }
}

void SetInput(madeira_emu* emu, const madeira_emu_input* in) {
    if (in == nullptr) {
        return;
    }
    auto* pad = emu->input->GetVirtualGamepad();
    for (const std::size_t port : {kPlayerOnePort, kHandheldPort}) {
        for (const auto& button : kButtons) {
            pad->SetButtonState(port, button.eden, (in->buttons & button.madeira) != 0);
        }
        pad->SetStickPosition(port, InputCommon::VirtualGamepad::VirtualStick::Left,
                              ClampAxis(in->left_x), ClampAxis(in->left_y));
        pad->SetStickPosition(port, InputCommon::VirtualGamepad::VirtualStick::Right,
                              ClampAxis(in->right_x), ClampAxis(in->right_y));
    }
    auto* touch = emu->input->GetTouchScreen();
    if (in->touching) {
        const float x = std::clamp(in->touch_x, 0.0f, 1.0f);
        const float y = std::clamp(in->touch_y, 0.0f, 1.0f);
        if (emu->touching) {
            touch->TouchMoved(x, y, 0);
        } else {
            touch->TouchPressed(x, y, 0);
        }
        emu->touching = true;
    } else if (emu->touching) {
        touch->TouchReleased(0);
        emu->touching = false;
    }
}

void SurfaceResized(madeira_emu* emu, int width, int height) {
    if (width > 0 && height > 0) {
        emu->window->Resize(static_cast<u32>(width), static_cast<u32>(height));
    }
}

bool TouchScreenRect(madeira_emu* emu, float rect[4]) {
    return emu->window->TouchRect(rect);
}

// Eden has no save states (neither had yuzu).
bool SaveState(madeira_emu* emu, const char*) {
    HostLog(&emu->host, 1, "Eden has no save states");
    return false;
}

bool LoadState(madeira_emu* emu, const char*) {
    HostLog(&emu->host, 1, "Eden has no save states");
    return false;
}

void Destroy(madeira_emu* emu) {
    if (emu == nullptr) {
        return;
    }
    auto& g = G();
    std::scoped_lock globals_lock{g.mutex};
    ShutDown(emu);  // when run() was never called
    Common::Log::SetExternalBackend(nullptr, nullptr);
    AudioCore::Sink::SetExternalSinkFactory(nullptr);
    {
        std::scoped_lock lock{audio_mutex};
        audio_host = nullptr;
    }
    if (g.active == emu) {
        g.active = nullptr;
    }
    delete emu;
}

constexpr const char* kExtensions[] = {"nsp", "xci", "nca", "nro", "nso", nullptr};

const madeira_emu_core kCore = {
    .abi = MADEIRA_EMU_ABI,
    .system = MADEIRA_EMU_SYSTEM_SWITCH,
    .name = "Eden",
    .version = MADEIRA_EDEN_VERSION,
    .extensions = kExtensions,
    .software_video = false,
    .create = &Create,
    .run = &Run,
    .stop = &Stop,
    .pause = &Pause,
    .set_input = &SetInput,
    .surface_resized = &SurfaceResized,
    .touch_screen_rect = &TouchScreenRect,
    .save_state = &SaveState,
    .load_state = &LoadState,
    .destroy = &Destroy,
};

}  // namespace
}  // namespace MadeiraEden

extern "C" __attribute__((visibility("default"))) const madeira_emu_core* madeira_emu_eden(void) {
    return &MadeiraEden::kCore;
}
