// GPL-3.0-or-later WITH the Madeira Converter Exception, version 1.
// Madeira's bridge to Azahar (Nintendo 3DS): madeira_emu_core from
// app/Madeira/Emulators/madeira_emu.h on top of Azahar's core libraries. build.sh compiles it
// with Azahar's own definitions (patches/0001) and links both into libmadeira_azahar.a, which
// exports only madeira_emu_azahar. See docs/emulators/azahar.md.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include <dlfcn.h>
#include <limits.h>
#include <fmt/format.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#endif

#include "azahar_bridge_util.h"
#include "madeira_emu.h"

#include "audio_core/audio_types.h"
#include "audio_core/sink.h"
#include "audio_core/sink_details.h"
#include "common/arch.h"
#include "common/common_paths.h"
#include "common/dynamic_library.h"
#include "common/file_util.h"
#include "common/logging/backend.h"
#include "common/logging/filter.h"
#include "common/settings.h"
#include "common/vector_math.h"
#include "core/core.h"
#include "core/frontend/applets/default_applets.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/input.h"
#include "core/hle/kernel/kernel.h"
#include "core/loader/loader.h"
#include "video_core/gpu.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"
#ifdef ENABLE_SOFTWARE_RENDERER
#include "video_core/renderer_software/renderer_software.h"
#endif
#if CITRA_ARCH(arm64)
#include <oaknut/code_block.hpp>
#endif

#ifndef MADEIRA_AZAHAR_VERSION
#define MADEIRA_AZAHAR_VERSION "unknown"
#endif
// 1: frames go through video_frame (software renderer); 0: Vulkan on the host's CAMetalLayer.
#ifndef MADEIRA_AZAHAR_SOFTWARE_VIDEO
#define MADEIRA_AZAHAR_SOFTWARE_VIDEO 0
#endif

// Everything but the contract's own names lives in MadeiraAzahar, so that no class name of this
// bridge meets one of another core's bridge in the same app.
namespace MadeiraAzahar {

class MadeiraWindow;

struct StateRequest {
    bool save = false;
    std::string path;
    std::promise<bool> done;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
};

} // namespace MadeiraAzahar

struct madeira_emu {
    madeira_emu_host host{};
    std::string rom_path;
    std::string data_dir;
    std::string cache_dir;
    MadeiraAzahar::Config config;
    bool software = MADEIRA_AZAHAR_SOFTWARE_VIDEO != 0;
    bool jit = false;
    bool audio = false;
    bool input_registered = false;
    u64 program_id = 0;
    void* metal_layer = nullptr;
    std::shared_ptr<Common::DynamicLibrary> vulkan_library;
    std::unique_ptr<MadeiraAzahar::MadeiraWindow> window;
    bool logging = false;

    // set_input(), read by the input devices on the emulation thread
    std::atomic<u32> buttons{0};
    std::array<std::atomic<float>, 4> sticks{}; // circle pad x, y; C-stick x, y
    std::atomic<bool> touching{false};
    std::atomic<float> touch_x{0.0f};
    std::atomic<float> touch_y{0.0f};

    // surface_resized(): width << 32 | height, applied on the emulation thread
    std::atomic<u64> pending_size{0};
    std::mutex rect_mutex;
    bool touch_rect_valid = false;
    float touch_rect[4] = {};

    // run() control
    std::atomic_bool stop_requested{false};
    std::atomic<bool> running{false};
    std::atomic<std::thread::id> emu_thread{};
    std::mutex control_mutex;
    std::condition_variable control_cv;
    bool paused = false;
    std::deque<std::shared_ptr<MadeiraAzahar::StateRequest>> state_requests;

    void Log(int level, const std::string& line) const {
        if (host.log) {
            host.log(host.user, level, line.c_str());
        }
    }
};

namespace MadeiraAzahar {
namespace {

constexpr char kInputEngine[] = "madeira";
// Asked of the JIT pool once in create(), and given back, to see whether there is one.
constexpr std::size_t kJitProbeSize = 2 * 1024 * 1024;
// How long save_state/load_state wait for the emulation thread.
constexpr auto kStateTimeout = std::chrono::seconds(30);
// How long a state request may wait for the emulated system's file operations to finish.
constexpr auto kStateBusyTimeout = std::chrono::seconds(5);

// Azahar's Core::System is a process-wide singleton: one game at a time.
std::mutex g_session_mutex;
madeira_emu* g_session = nullptr;
std::atomic<madeira_emu*> g_audio_session{nullptr};
std::once_flag g_logging_once;

void CopyError(char* error, std::size_t error_size, const std::string& message) {
    if (error != nullptr && error_size > 0) {
        std::snprintf(error, error_size, "%s", message.c_str());
    }
}

std::string LowerExtension(const std::string& path) {
    const std::size_t slash = path.find_last_of('/');
    const std::size_t dot = path.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) {
        return {};
    }
    std::string extension = path.substr(dot + 1);
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return extension;
}

// The app bundle: Madeira ships MoltenVK as gl/libMoltenVK.dylib inside it.
std::string BundlePath() {
#ifdef __APPLE__
    CFBundleRef bundle = CFBundleGetMainBundle();
    if (bundle == nullptr) {
        return {};
    }
    CFURLRef url = CFBundleCopyBundleURL(bundle);
    if (url == nullptr) {
        return {};
    }
    char path[PATH_MAX];
    const bool ok = CFURLGetFileSystemRepresentation(url, true, reinterpret_cast<UInt8*>(path),
                                                     sizeof(path));
    CFRelease(url);
    return ok ? std::string(path) : std::string{};
#else
    return {};
#endif
}

// The CAMetalLayer's drawable size, for the first layout before surface_resized() arrives.
std::pair<u32, u32> LayerDrawableSize(void* layer) {
#ifdef __APPLE__
    struct Size {
        double width;
        double height;
    };
    if (layer != nullptr) {
        const auto get = reinterpret_cast<Size (*)(id, SEL)>(objc_msgSend);
        const Size size = get(static_cast<id>(layer), sel_registerName("drawableSize"));
        if (size.width >= 1.0 && size.height >= 1.0) {
            return {static_cast<u32>(size.width), static_cast<u32>(size.height)};
        }
    }
#endif
    return {1280, 720};
}

// ---- Executable memory: oaknut code blocks (dynarmic, shader JIT) from the host's JIT pool ----

#if CITRA_ARCH(arm64)
void* JitAllocate(void* user, std::size_t size, std::size_t min_size, void** rw,
                  std::size_t* actual) {
    auto& emu = *static_cast<madeira_emu*>(user);
    for (std::size_t n = size; n != 0; n = NextJitSize(n, min_size)) {
        void* writable = nullptr;
        void* executable = emu.host.jit_alloc(emu.host.user, n, &writable);
        if (executable != nullptr && writable != nullptr) {
            if (n < size) {
                emu.Log(1, fmt::format("Azahar: the JIT pool gave {} KiB of the {} KiB asked for",
                                       n / 1024, size / 1024));
            }
            *rw = writable;
            *actual = n;
            return executable;
        }
        if (executable != nullptr) {
            emu.host.jit_free(emu.host.user, executable, n);
        }
    }
    emu.Log(2, fmt::format("Azahar: the JIT pool is full ({} KiB needed)", min_size / 1024));
    return nullptr;
}

void JitRelease(void* user, void* rx, std::size_t size) {
    auto& emu = *static_cast<madeira_emu*>(user);
    emu.host.jit_free(emu.host.user, rx, size);
}

void JitInvalidate(void* user, void* rx, std::size_t size) {
    auto& emu = *static_cast<madeira_emu*>(user);
    emu.host.jit_invalidate(emu.host.user, rx, size);
}
#endif

// dynarmic and the shader JIT need the host's JIT pool; without one, FastInterp runs the game.
bool PrepareJit(madeira_emu& emu) {
    if (!emu.config.GetBool("cpu_jit", true)) {
        emu.Log(0, "Azahar: CPU JIT turned off (cpu_jit = off), using the interpreter");
        return false;
    }
#if CITRA_ARCH(arm64)
    if (emu.host.jit_alloc == nullptr || emu.host.jit_free == nullptr ||
        emu.host.jit_invalidate == nullptr) {
        emu.Log(1, "Azahar: no JIT pool, using the interpreter (slow)");
        return false;
    }
    void* writable = nullptr;
    void* executable = emu.host.jit_alloc(emu.host.user, kJitProbeSize, &writable);
    if (executable == nullptr || writable == nullptr) {
        if (executable != nullptr) {
            emu.host.jit_free(emu.host.user, executable, kJitProbeSize);
        }
        emu.Log(1, "Azahar: the JIT pool has no room, using the interpreter (slow)");
        return false;
    }
    emu.host.jit_free(emu.host.user, executable, kJitProbeSize);
    oaknut::host_code_memory = {&emu, &JitAllocate, &JitRelease, &JitInvalidate};
    return true;
#else
    emu.Log(1, "Azahar: the CPU JIT needs an arm64 host, using the interpreter");
    return false;
#endif
}

void ReleaseJit() {
#if CITRA_ARCH(arm64)
    oaknut::host_code_memory = {};
#endif
}

// ---- Files: everything under the host's data and cache folders ----

bool SetUpPaths(const madeira_emu& emu, std::string& error) {
    using FileUtil::UserPath;
    const std::string data = WithTrailingSlash(emu.data_dir);
    const std::string cache = WithTrailingSlash(emu.cache_dir);
    const std::array<std::pair<UserPath, std::string>, 11> dirs{{
        {UserPath::SDMCDir, data + SDMC_DIR DIR_SEP},
        {UserPath::NANDDir, data + NAND_DIR DIR_SEP},
        {UserPath::SysDataDir, data + SYSDATA_DIR DIR_SEP},
        {UserPath::CheatsDir, data + CHEATS_DIR DIR_SEP},
        {UserPath::LoadDir, data + LOAD_DIR DIR_SEP},
        {UserPath::DumpDir, data + DUMP_DIR DIR_SEP},
        {UserPath::StatesDir, data + STATES_DIR DIR_SEP},
        {UserPath::ConfigDir, data + CONFIG_DIR DIR_SEP},
        {UserPath::CacheDir, cache},
        {UserPath::ShaderDir, cache + SHADER_DIR DIR_SEP},
        {UserPath::LogDir, cache + LOG_DIR DIR_SEP},
    }};
    // SetUserPath fills every path the first time only; UpdateUserPath below sets them for this
    // game's folders whatever an earlier game used.
    FileUtil::SetUserPath(data);
    for (const auto& [path, dir] : dirs) {
        if (!FileUtil::CreateFullPath(dir) || !FileUtil::IsDirectory(dir)) {
            error = "Azahar could not create the folder " + dir;
            return false;
        }
        FileUtil::UpdateUserPath(path, dir);
    }
    FileUtil::UpdateUserPath(UserPath::UserDir, data);
    FileUtil::UpdateUserPath(UserPath::IconsDir, cache);
    FileUtil::UpdateUserPath(UserPath::DLLDir, cache);
    return true;
}

// ---- Logging ----

void OnLogLine(void* user, Common::Log::Level level, const char* line) {
    const auto& emu = *static_cast<const madeira_emu*>(user);
    if (emu.host.log == nullptr || line == nullptr) {
        return;
    }
    const int host_level = level >= Common::Log::Level::Error     ? 2
                           : level == Common::Log::Level::Warning ? 1
                                                                  : 0;
    // The host takes single lines.
    std::string_view rest{line};
    while (!rest.empty()) {
        const std::size_t newline = rest.find('\n');
        const std::string part{rest.substr(0, newline)};
        if (!part.empty()) {
            emu.host.log(emu.host.user, host_level, part.c_str());
        }
        if (newline == std::string_view::npos) {
            break;
        }
        rest.remove_prefix(newline + 1);
    }
}

void StartLogging(madeira_emu& emu) {
    // Azahar's logger is process-wide and starts once; its file goes to the first game's
    // cache folder (log/azahar_log.txt).
    std::call_once(g_logging_once, [] {
        Common::Log::Initialize();
        Common::Log::Start();
    });
    Common::Log::Filter filter;
    filter.ParseFilterString(Settings::values.log_filter.GetValue());
    Common::Log::SetGlobalFilter(filter);
    Common::Log::SetLineCallback(&OnLogLine, &emu);
    emu.logging = true;
}

// ---- Audio: samples go to the host as the DSP produces them, at 32728 Hz ----

class MadeiraSink final : public AudioCore::Sink {
public:
    unsigned int GetNativeSampleRate() const override {
        return AudioCore::native_sample_rate;
    }

    void SetCallback(std::function<void(s16*, std::size_t)>) override {}

    bool ImmediateSubmission() override {
        return true;
    }

    void PushSamples(const void* data, std::size_t num_samples) override {
        madeira_emu* emu = g_audio_session.load(std::memory_order_acquire);
        if (emu != nullptr && emu->host.audio != nullptr && num_samples != 0) {
            emu->host.audio(emu->host.user, static_cast<const int16_t*>(data), num_samples,
                            AudioCore::native_sample_rate);
        }
    }
};

std::unique_ptr<AudioCore::Sink> MakeMadeiraSink(std::string_view) {
    return std::make_unique<MadeiraSink>();
}

// ---- Input: devices of the "madeira" engine read what set_input() stored ----

class MadeiraButton final : public Input::ButtonDevice {
public:
    MadeiraButton(const madeira_emu& emu_, u32 mask_) : emu{emu_}, mask{mask_} {}

    bool GetStatus() const override {
        return (emu.buttons.load(std::memory_order_relaxed) & mask) != 0;
    }

private:
    const madeira_emu& emu;
    u32 mask;
};

class MadeiraStick final : public Input::AnalogDevice {
public:
    MadeiraStick(const madeira_emu& emu_, int stick_) : emu{emu_}, stick{stick_} {}

    std::tuple<float, float> GetStatus() const override {
        float x = emu.sticks[2 * stick].load(std::memory_order_relaxed);
        float y = emu.sticks[2 * stick + 1].load(std::memory_order_relaxed);
        ClampToUnitCircle(x, y);
        return {x, y};
    }

private:
    const madeira_emu& emu;
    int stick;
};

class MadeiraTouch final : public Input::TouchDevice {
public:
    explicit MadeiraTouch(const madeira_emu& emu_) : emu{emu_} {}

    std::tuple<float, float, bool> GetStatus() const override {
        const bool down = emu.touching.load(std::memory_order_relaxed);
        return {ClampTouch(emu.touch_x.load(std::memory_order_relaxed)),
                ClampTouch(emu.touch_y.load(std::memory_order_relaxed)), down};
    }

private:
    const madeira_emu& emu;
};

// No motion sensors yet: the console lies still, as with Azahar's motion emulation at rest.
class MadeiraMotion final : public Input::MotionDevice {
public:
    std::tuple<Common::Vec3<float>, Common::Vec3<float>> GetStatus() const override {
        return {Common::MakeVec(0.0f, -1.0f, 0.0f), Common::MakeVec(0.0f, 0.0f, 0.0f)};
    }
};

class ButtonFactory final : public Input::Factory<Input::ButtonDevice> {
public:
    explicit ButtonFactory(const madeira_emu& emu_) : emu{emu_} {}
    std::unique_ptr<Input::ButtonDevice> Create(const Common::ParamPackage& params) override {
        return std::make_unique<MadeiraButton>(emu, static_cast<u32>(params.Get("mask", 0)));
    }

private:
    const madeira_emu& emu;
};

class StickFactory final : public Input::Factory<Input::AnalogDevice> {
public:
    explicit StickFactory(const madeira_emu& emu_) : emu{emu_} {}
    std::unique_ptr<Input::AnalogDevice> Create(const Common::ParamPackage& params) override {
        return std::make_unique<MadeiraStick>(emu, std::clamp(params.Get("stick", 0), 0, 1));
    }

private:
    const madeira_emu& emu;
};

class TouchFactory final : public Input::Factory<Input::TouchDevice> {
public:
    explicit TouchFactory(const madeira_emu& emu_) : emu{emu_} {}
    std::unique_ptr<Input::TouchDevice> Create(const Common::ParamPackage&) override {
        return std::make_unique<MadeiraTouch>(emu);
    }

private:
    const madeira_emu& emu;
};

class MotionFactory final : public Input::Factory<Input::MotionDevice> {
public:
    std::unique_ptr<Input::MotionDevice> Create(const Common::ParamPackage&) override {
        return std::make_unique<MadeiraMotion>();
    }
};

void RegisterInput(madeira_emu& emu) {
    Input::RegisterFactory<Input::ButtonDevice>(kInputEngine, std::make_shared<ButtonFactory>(emu));
    Input::RegisterFactory<Input::AnalogDevice>(kInputEngine, std::make_shared<StickFactory>(emu));
    Input::RegisterFactory<Input::TouchDevice>(kInputEngine, std::make_shared<TouchFactory>(emu));
    Input::RegisterFactory<Input::MotionDevice>(kInputEngine, std::make_shared<MotionFactory>());
    emu.input_registered = true;
}

void UnregisterInput(madeira_emu& emu) {
    if (!emu.input_registered) {
        return;
    }
    Input::UnregisterFactory<Input::ButtonDevice>(kInputEngine);
    Input::UnregisterFactory<Input::AnalogDevice>(kInputEngine);
    Input::UnregisterFactory<Input::TouchDevice>(kInputEngine);
    Input::UnregisterFactory<Input::MotionDevice>(kInputEngine);
    emu.input_registered = false;
}

void SetInputProfile() {
    namespace NativeAnalog = Settings::NativeAnalog;
    namespace NativeButton = Settings::NativeButton;
    constexpr std::array<std::pair<int, u32>, 15> mapping{{
        {NativeButton::A, MADEIRA_EMU_BUTTON_A},
        {NativeButton::B, MADEIRA_EMU_BUTTON_B},
        {NativeButton::X, MADEIRA_EMU_BUTTON_X},
        {NativeButton::Y, MADEIRA_EMU_BUTTON_Y},
        {NativeButton::Up, MADEIRA_EMU_BUTTON_UP},
        {NativeButton::Down, MADEIRA_EMU_BUTTON_DOWN},
        {NativeButton::Left, MADEIRA_EMU_BUTTON_LEFT},
        {NativeButton::Right, MADEIRA_EMU_BUTTON_RIGHT},
        {NativeButton::L, MADEIRA_EMU_BUTTON_L},
        {NativeButton::R, MADEIRA_EMU_BUTTON_R},
        {NativeButton::Start, MADEIRA_EMU_BUTTON_START},
        {NativeButton::Select, MADEIRA_EMU_BUTTON_SELECT},
        {NativeButton::ZL, MADEIRA_EMU_BUTTON_ZL},
        {NativeButton::ZR, MADEIRA_EMU_BUTTON_ZR},
        {NativeButton::Home, MADEIRA_EMU_BUTTON_HOME},
    }};
    auto& profile = Settings::values.current_input_profile;
    profile.buttons.fill("");
    for (const auto& [button, mask] : mapping) {
        profile.buttons[button] = fmt::format("engine:{},mask:{}", kInputEngine, mask);
    }
    profile.analogs[NativeAnalog::CirclePad] = fmt::format("engine:{},stick:0", kInputEngine);
    profile.analogs[NativeAnalog::CStick] = fmt::format("engine:{},stick:1", kInputEngine);
    profile.touch_device = fmt::format("engine:{}", kInputEngine);
    profile.motion_device = fmt::format("engine:{}", kInputEngine);
    profile.controller_touch_device.clear();
    profile.use_touchpad = false;
    profile.use_touch_from_button = false;
}

// ---- Settings: every value the bridge relies on is set for each game ----

s32 RegionFromConfig(const std::string& region) {
    constexpr std::array<std::string_view, 7> names{"jpn", "usa", "eur", "aus", "chn", "kor", "twn"};
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (region == names[i]) {
            return static_cast<s32>(i);
        }
    }
    return Settings::REGION_VALUE_AUTO_SELECT;
}

Settings::LayoutOption LayoutFromConfig(const std::string& layout) {
    if (layout == "single") {
        return Settings::LayoutOption::SingleScreen;
    }
    if (layout == "large") {
        return Settings::LayoutOption::LargeScreen;
    }
    if (layout == "side") {
        return Settings::LayoutOption::SideScreen;
    }
    if (layout == "hybrid") {
        return Settings::LayoutOption::HybridScreen;
    }
    return Settings::LayoutOption::Default;
}

void ApplySettings(madeira_emu& emu) {
    const auto& config = emu.config;
    auto& values = Settings::values;

    values.use_cpu_jit = emu.jit;
    values.use_fastinterp = true;
    values.use_shader_jit = emu.jit && config.GetBool("shader_jit", true);
    values.is_new_3ds = config.GetBool("new_3ds", true);
    values.lle_applets = config.GetBool("lle_applets", false);
    values.region_value = RegionFromConfig(config.Get("region", "auto"));
    values.cpu_clock_percentage = static_cast<s32>(config.GetInt("cpu_clock", 100, 5, 400));
    values.use_virtual_sd = true;
    values.plugin_loader_enabled = false;
    values.use_gdbstub = false;
    values.use_artic_base_controller = false;

    values.graphics_api =
        emu.software ? Settings::GraphicsAPI::Software : Settings::GraphicsAPI::Vulkan;
    values.physical_device = 0;
    values.use_hw_shader = true;
    values.spirv_shader_gen = true;
    values.use_disk_shader_cache = config.GetBool("disk_shader_cache", true);
    values.async_shader_compilation = config.GetBool("async_shaders", false);
    values.async_presentation = true;
    values.use_vsync = config.GetBool("vsync", true);
    values.resolution_factor = static_cast<u32>(config.GetInt("resolution", 2, 1, 10));
    values.filter_mode = config.GetBool("linear_filter", true);
    values.layout_option = LayoutFromConfig(config.Get("layout", "default"));
    values.portrait_layout_option = config.Get("portrait_layout", "") == "original"
                                        ? Settings::PortraitLayoutOption::PortraitOriginal
                                        : Settings::PortraitLayoutOption::PortraitTopFullWidth;
    values.swap_screen = config.GetBool("swap_screens", false);
    values.upright_screen = false;
    values.render_3d = Settings::StereoRenderOption::Off;
    values.factor_3d = 0;
    values.dump_textures = false;
    values.custom_textures = config.GetBool("custom_textures", false);

    values.audio_emulation = config.Get("audio_emulation", "hle") == "lle"
                                 ? Settings::AudioEmulation::LLE
                                 : Settings::AudioEmulation::HLE;
    values.output_type = emu.audio ? AudioCore::SinkType::Auto : AudioCore::SinkType::Null;
    values.input_type = AudioCore::InputType::Null; // no microphone
    values.volume = 1.0f;

    values.camera_name.fill("blank");
    values.log_filter = config.Get("log_filter", "*:Info");
    SetInputProfile();
}

// ---- Vulkan: the MoltenVK Madeira bundles (gl/libMoltenVK.dylib), or one linked into the app ----

std::shared_ptr<Common::DynamicLibrary> OpenVulkanLibrary(const madeira_emu& emu,
                                                          std::string& error) {
    const std::string choice = emu.config.Get("vulkan_library", "moltenvk");
    const std::string bundle = BundlePath();
    std::string path;
    if (choice == "moltenvk") {
        path = bundle + "/gl/libMoltenVK.dylib";
    } else if (choice == "kosmickrisp") {
        path = bundle + "/gl/libvulkan_kosmickrisp.dylib";
    } else if (!choice.empty() && choice.front() == '/') {
        path = choice;
    } else {
        path = bundle + "/" + choice;
    }

    auto library = std::make_shared<Common::DynamicLibrary>();
    if (library->Load(path) && library->GetSymbol<void*>("vkGetInstanceProcAddr") != nullptr) {
        emu.Log(0, "Azahar: Vulkan driver " + path);
        return library;
    }
    const std::string load_error{library->GetLoadError()};

    // MADEIRA_VULKAN_LDFLAGS=-lmadeira_vulkan links a static MoltenVK into the app itself.
    if (void* self = dlopen(nullptr, RTLD_LAZY); self != nullptr) {
        if (dlsym(self, "vkGetInstanceProcAddr") != nullptr) {
            emu.Log(0, "Azahar: Vulkan driver linked into the app");
            return std::make_shared<Common::DynamicLibrary>(self);
        }
        dlclose(self);
    }
    error = fmt::format("Azahar could not load the Vulkan driver {} ({})", path,
                        load_error.empty() ? "no vkGetInstanceProcAddr" : load_error);
    return nullptr;
}

// ---- Messages for failures the player can act on ----

std::string NotAGameMessage(const std::string& rom) {
    if (!FileUtil::Exists(rom)) {
        return "Azahar cannot read the game file " + rom;
    }
    const std::string extension = LowerExtension(rom);
    if (extension == "cia" || extension == "zcia" || extension == "bcia") {
        return "This is a CIA installer, which Azahar cannot start directly. Use the game's .3ds, "
               ".cci or .cxi dump.";
    }
    return "Azahar does not recognise this file as a 3DS game (.3ds, .cci, .cxi, .3dsx).";
}

std::string LoadErrorMessage(const madeira_emu& emu, Core::System::ResultStatus result,
                             const std::string& details) {
    using Status = Core::System::ResultStatus;
    switch (result) {
    case Status::ErrorGetLoader:
        return NotAGameMessage(emu.rom_path);
    case Status::ErrorLoader_ErrorEncrypted:
        return "This game is encrypted. Azahar runs only decrypted games: decrypt your own dump on "
               "your 3DS (for example with GodMode9) and add the decrypted file.";
    case Status::ErrorLoader_ErrorInvalidFormat:
        return "The game file is damaged or not a 3DS game.";
    case Status::ErrorLoader_ErrorGbaTitle:
        return "Azahar does not run GBA Virtual Console games.";
    case Status::ErrorLoader_ErrorPatches:
    case Status::ErrorLoader_ErrorPatchesInvalidTitle:
        return "A mod or patch for this game in " + WithTrailingSlash(emu.data_dir) +
               "load/mods does not fit it" + (details.empty() ? "." : ": " + details);
    case Status::ErrorSystemFiles:
        return "A 3DS system file is missing" + (details.empty() ? "" : " (" + details + ")") +
               ". Put the NAND dump of your own 3DS in " + WithTrailingSlash(emu.data_dir) +
               "nand.";
    case Status::ErrorN3DSApplication:
        return "This game needs a New 3DS: set new_3ds = on for it.";
    case Status::ErrorSystemMode:
        return "Azahar could not read how much memory this game needs; the file may be damaged.";
    default:
        return fmt::format("Azahar could not start the game (error {}){}",
                           static_cast<u32>(result), details.empty() ? "" : ": " + details);
    }
}

} // namespace

// ---- The window: layout for the Vulkan surface, or software frames to the host ----

class MadeiraWindow final : public Frontend::EmuWindow {
public:
    explicit MadeiraWindow(madeira_emu& emu_) : emu{emu_} {
        window_info.type = emu.software ? Frontend::WindowSystemType::Headless
                                        : Frontend::WindowSystemType::MacOS;
        window_info.render_surface = emu.software ? nullptr : emu.metal_layer;
        window_info.render_surface_scale = 1.0f;
        strict_context_required = false;
        if (!emu.software) {
            const auto [width, height] = LayerDrawableSize(emu.metal_layer);
            ApplySize(width, height);
        }
    }

    // Called by the renderer at the end of every frame, on the emulation thread.
    void PollEvents() override {
        const u64 size = emu.pending_size.exchange(0);
        if (size != 0 && !emu.software) {
            ApplySize(static_cast<u32>(size >> 32), static_cast<u32>(size & 0xffffffffu));
        }
        if (emu.software) {
            SendSoftwareFrames();
        }
    }

    std::shared_ptr<Common::DynamicLibrary> GetDriverLibrary() override {
        return emu.vulkan_library;
    }

private:
    void ApplySize(u32 width, u32 height) {
        UpdateCurrentFramebufferLayout(width, height, height > width);
        const Layout::FramebufferLayout& layout = GetFramebufferLayout();
        float rect[4];
        const bool valid = layout.bottom_screen_enabled &&
                           NormalizeRect(layout.bottom_screen.left, layout.bottom_screen.top,
                                         layout.bottom_screen.right, layout.bottom_screen.bottom,
                                         layout.width, layout.height, rect);
        std::scoped_lock lock{emu.rect_mutex};
        emu.touch_rect_valid = valid;
        if (valid) {
            std::copy(std::begin(rect), std::end(rect), std::begin(emu.touch_rect));
        }
    }

    void SendSoftwareFrames() {
#ifdef ENABLE_SOFTWARE_RENDERER
        if (emu.host.video_frame == nullptr) {
            return;
        }
        auto& renderer =
            static_cast<SwRenderer::RendererSoftware&>(Core::System::GetInstance().GPU().Renderer());
        constexpr std::array<std::pair<VideoCore::ScreenId, int>, 2> screens{{
            {VideoCore::ScreenId::TopLeft, 0},
            {VideoCore::ScreenId::Bottom, 1},
        }};
        for (const auto& [id, index] : screens) {
            const auto& info = renderer.Screen(id);
            // The 3DS framebuffers are stored rotated: the image is info.height pixels wide.
            const u32 width = info.height;
            const u32 height = info.width;
            const std::size_t pixels = static_cast<std::size_t>(width) * height;
            if (pixels == 0 || info.pixels.size() < pixels * 4) {
                continue;
            }
            frame.resize(pixels * 4);
            RgbaToBgrx(info.pixels.data(), frame.data(), pixels);
            emu.host.video_frame(emu.host.user, index, frame.data(), static_cast<int>(width),
                                 static_cast<int>(height), static_cast<std::size_t>(width) * 4);
        }
#endif
    }

    madeira_emu& emu;
    std::vector<u8> frame;
};

namespace {

// ---- Save states: written and read on the emulation thread between RunLoop() calls ----

bool SaveStateTo(const madeira_emu& emu, const std::string& path) {
    try {
        const std::vector<u8> state = Core::System::GetInstance().SaveStateBuffer();
        const std::string temporary = path + ".tmp";
        std::FILE* file = std::fopen(temporary.c_str(), "wb");
        if (file == nullptr) {
            emu.Log(2, "Azahar: cannot write the save state " + path);
            return false;
        }
        const bool written = std::fwrite(state.data(), 1, state.size(), file) == state.size();
        const bool closed = std::fclose(file) == 0;
        if (!written || !closed || std::rename(temporary.c_str(), path.c_str()) != 0) {
            std::remove(temporary.c_str());
            emu.Log(2, "Azahar: cannot write the save state " + path);
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        emu.Log(2, std::string("Azahar: saving the state failed: ") + e.what());
        return false;
    }
}

bool LoadStateFrom(const madeira_emu& emu, const std::string& path) {
    std::vector<u8> state;
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        emu.Log(2, "Azahar: cannot read the save state " + path);
        return false;
    }
    u8 chunk[64 * 1024];
    std::size_t count;
    while ((count = std::fread(chunk, 1, sizeof(chunk), file)) > 0) {
        state.insert(state.end(), chunk, chunk + count);
    }
    const bool failed = std::ferror(file) != 0;
    std::fclose(file);
    if (failed) {
        emu.Log(2, "Azahar: cannot read the save state " + path);
        return false;
    }
    try {
        if (!Core::System::GetInstance().LoadStateBuffer(std::move(state))) {
            emu.Log(2, "Azahar: the save state is not for this game or this Azahar version");
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        emu.Log(2, std::string("Azahar: loading the state failed: ") + e.what());
        return false;
    }
}

// Serves the oldest state request once the emulated system has no file operation in flight.
void ServeStateRequests(madeira_emu& emu, bool paused) {
    std::shared_ptr<StateRequest> request;
    {
        std::scoped_lock lock{emu.control_mutex};
        if (emu.state_requests.empty()) {
            return;
        }
        request = emu.state_requests.front();
        const bool busy = Core::System::GetInstance().Kernel().AreAsyncOperationsPending();
        if (busy && !paused &&
            std::chrono::steady_clock::now() - request->since < kStateBusyTimeout) {
            return; // try again after the next RunLoop()
        }
        emu.state_requests.pop_front();
        if (busy) {
            emu.Log(1, "Azahar: the game is busy with its files, try the save state again");
            request->done.set_value(false);
            return;
        }
    }
    request->done.set_value(request->save ? SaveStateTo(emu, request->path)
                                          : LoadStateFrom(emu, request->path));
}

void FailStateRequests(madeira_emu& emu) {
    std::scoped_lock lock{emu.control_mutex};
    for (auto& request : emu.state_requests) {
        request->done.set_value(false);
    }
    emu.state_requests.clear();
}

bool RequestState(madeira_emu* emu, bool save, const char* path) {
    if (emu == nullptr || path == nullptr || *path == '\0') {
        return false;
    }
    if (!emu->running.load()) {
        emu->Log(1, "Azahar: save states need a running game");
        return false;
    }
    if (std::this_thread::get_id() == emu->emu_thread.load()) {
        // A host callback on the emulation thread: RunLoop() is not running right now.
        return save ? SaveStateTo(*emu, path) : LoadStateFrom(*emu, path);
    }
    auto request = std::make_shared<StateRequest>();
    request->save = save;
    request->path = path;
    std::future<bool> done = request->done.get_future();
    {
        std::scoped_lock lock{emu->control_mutex};
        emu->state_requests.push_back(request);
    }
    emu->control_cv.notify_all();
    if (done.wait_for(kStateTimeout) != std::future_status::ready) {
        emu->Log(2, "Azahar: the save state request timed out");
        return false;
    }
    return done.get();
}

// ---- Session setup and teardown ----

void ShutDownSystem() {
    Core::System& system = Core::System::GetInstance();
    if (system.IsPoweredOn()) {
        system.Shutdown();
    }
    system.EjectCartridge();
}

// Undoes create() in reverse; the emulated system must be shut down first.
void ReleaseSession(madeira_emu& emu) {
    emu.window.reset();
    UnregisterInput(emu);
    AudioCore::SetFrontendSink(nullptr);
    g_audio_session.store(nullptr, std::memory_order_release);
    ReleaseJit();
    emu.vulkan_library.reset();
    if (emu.logging) {
        Common::Log::SetLineCallback(nullptr, nullptr);
        emu.logging = false;
    }
    std::scoped_lock lock{g_session_mutex};
    if (g_session == &emu) {
        g_session = nullptr;
    }
}

// ---- madeira_emu_core ----

madeira_emu* Create(const madeira_emu_host* host, const madeira_emu_start* start, char* error,
                    std::size_t error_size) {
    if (host == nullptr || start == nullptr || start->rom_path == nullptr ||
        start->data_dir == nullptr || start->cache_dir == nullptr) {
        CopyError(error, error_size, "Azahar: incomplete start parameters");
        return nullptr;
    }
    auto emu = std::make_unique<madeira_emu>();
    {
        std::scoped_lock lock{g_session_mutex};
        if (g_session != nullptr) {
            CopyError(error, error_size,
                      "Azahar runs one game at a time; close the other 3DS game first.");
            return nullptr;
        }
        g_session = emu.get();
    }
    const auto fail = [&](const std::string& message) -> madeira_emu* {
        ShutDownSystem();
        ReleaseSession(*emu);
        CopyError(error, error_size, message);
        return nullptr;
    };

    emu->host = *host;
    emu->rom_path = start->rom_path;
    emu->data_dir = start->data_dir;
    emu->cache_dir = start->cache_dir;
    emu->config = ParseConfig(start->config);
    emu->audio = host->audio != nullptr && emu->config.GetBool("audio", true);

    std::string message;
    if (!SetUpPaths(*emu, message)) {
        return fail(message);
    }
    if (!emu->software) {
        emu->metal_layer = host->metal_layer ? host->metal_layer(host->user) : nullptr;
        if (emu->metal_layer == nullptr) {
            return fail("Azahar needs a Metal layer to draw on.");
        }
        emu->vulkan_library = OpenVulkanLibrary(*emu, message);
        if (!emu->vulkan_library) {
            return fail(message);
        }
    }

    ApplySettings(*emu);
    StartLogging(*emu);
    emu->Log(0, "Azahar " MADEIRA_AZAHAR_VERSION);
    emu->jit = PrepareJit(*emu);
    ApplySettings(*emu); // again, with the JIT decision
    RegisterInput(*emu);
    if (emu->audio) {
        g_audio_session.store(emu.get(), std::memory_order_release);
        AudioCore::SetFrontendSink(&MakeMadeiraSink);
    }

    Core::System& system = Core::System::GetInstance();
    Core::System::ResultStatus result = Core::System::ResultStatus::ErrorUnknown;
    try {
        emu->window = std::make_unique<MadeiraWindow>(*emu);
        std::unique_ptr<Loader::AppLoader> loader = Loader::GetLoader(emu->rom_path);
        if (!loader) {
            message = NotAGameMessage(emu->rom_path);
        } else {
            loader->ReadProgramId(emu->program_id);
            system.RegisterAppLoaderEarly(loader);
            system.ApplySettings();
            Frontend::RegisterDefaultApplets(system);
            result = system.Load(*emu->window, emu->rom_path);
            if (result != Core::System::ResultStatus::Success) {
                message = LoadErrorMessage(*emu, result, system.GetStatusDetails());
            }
        }
    } catch (const std::exception& e) {
        result = Core::System::ResultStatus::ErrorUnknown;
        message = std::string("Azahar could not start the game: ") + e.what();
    }
    if (result != Core::System::ResultStatus::Success) {
        emu->Log(2, message);
        return fail(message);
    }
    return emu.release();
}

int Run(madeira_emu* emu) {
    if (emu == nullptr) {
        return 1;
    }
    Core::System& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return 1;
    }
    emu->emu_thread.store(std::this_thread::get_id());
    emu->running.store(true);
    system.RegisterCoreLoopThreadId();

    int status = 0;
    try {
        system.GPU().ApplyPerProgramSettings(emu->program_id);
        system.GPU().Renderer().Rasterizer()->LoadDefaultDiskResources(
            emu->stop_requested,
            [](VideoCore::LoadCallbackStage, std::size_t, std::size_t, const std::string&) {});

        while (!emu->stop_requested.load()) {
            ServeStateRequests(*emu, false);
            {
                std::unique_lock lock{emu->control_mutex};
                if (emu->paused) {
                    emu->control_cv.wait(lock, [emu] {
                        return !emu->paused || emu->stop_requested.load() ||
                               !emu->state_requests.empty();
                    });
                    const bool still_paused = emu->paused;
                    lock.unlock();
                    if (still_paused) {
                        ServeStateRequests(*emu, true);
                    }
                    continue;
                }
            }

            using Status = Core::System::ResultStatus;
            const Status result = system.RunLoop();
            if (result == Status::Success) {
                continue;
            }
            if (result == Status::ShutdownRequested) {
                break; // the game turned the console off
            }
            const std::string details = system.GetStatusDetails();
            if (result == Status::ErrorSavestate || result == Status::ErrorSavestateBuildMismatch) {
                emu->Log(1, "Azahar: save state failed: " + details);
                continue;
            }
            if (result == Status::ErrorShaderCacheCrash) {
                emu->Log(1, "Azahar: the last shader cache build of this game crashed; if it "
                            "crashes again, clear Madeira's cache for it (" +
                                details + ")");
                continue;
            }
            emu->Log(2, LoadErrorMessage(*emu, result, details));
            status = 1;
            break;
        }
    } catch (const std::exception& e) {
        emu->Log(2, std::string("Azahar stopped: ") + e.what());
        status = 1;
    }

    emu->running.store(false);
    FailStateRequests(*emu);
    ShutDownSystem();
    return status;
}

void Stop(madeira_emu* emu) {
    if (emu == nullptr) {
        return;
    }
    {
        std::scoped_lock lock{emu->control_mutex};
        emu->stop_requested.store(true);
    }
    emu->control_cv.notify_all();
}

void Pause(madeira_emu* emu, bool paused) {
    if (emu == nullptr) {
        return;
    }
    {
        std::scoped_lock lock{emu->control_mutex};
        emu->paused = paused;
    }
    emu->control_cv.notify_all();
}

void SetInput(madeira_emu* emu, const madeira_emu_input* input) {
    if (emu == nullptr || input == nullptr) {
        return;
    }
    emu->buttons.store(input->buttons, std::memory_order_relaxed);
    emu->sticks[0].store(input->left_x, std::memory_order_relaxed);
    emu->sticks[1].store(input->left_y, std::memory_order_relaxed);
    emu->sticks[2].store(input->right_x, std::memory_order_relaxed);
    emu->sticks[3].store(input->right_y, std::memory_order_relaxed);
    emu->touch_x.store(input->touch_x, std::memory_order_relaxed);
    emu->touch_y.store(input->touch_y, std::memory_order_relaxed);
    emu->touching.store(input->touching, std::memory_order_relaxed);
}

void SurfaceResized(madeira_emu* emu, int width, int height) {
    if (emu == nullptr || width <= 0 || height <= 0) {
        return;
    }
    emu->pending_size.store(static_cast<u64>(width) << 32 | static_cast<u32>(height));
}

bool TouchScreenRect(madeira_emu* emu, float rect[4]) {
    if (emu == nullptr || rect == nullptr || emu->software) {
        return false;
    }
    std::scoped_lock lock{emu->rect_mutex};
    if (!emu->touch_rect_valid) {
        return false;
    }
    std::copy(std::begin(emu->touch_rect), std::end(emu->touch_rect), rect);
    return true;
}

bool SaveState(madeira_emu* emu, const char* path) {
    return RequestState(emu, true, path);
}

bool LoadState(madeira_emu* emu, const char* path) {
    return RequestState(emu, false, path);
}

void Destroy(madeira_emu* emu) {
    if (emu == nullptr) {
        return;
    }
    ShutDownSystem(); // when run() never ran
    ReleaseSession(*emu);
    delete emu;
}

// What Azahar's loader starts (its libretro core's list, without "app", which iOS uses for app
// bundles). CIA files are installers that the loader does not start.
constexpr const char* kExtensions[] = {"3ds",  "cci",  "cxi",  "3dsx", "zcci", "zcxi", "z3dsx",
                                       "bcci", "bcxi", "elf",  "axf",  nullptr};

const madeira_emu_core kCore = {
    MADEIRA_EMU_ABI,
    MADEIRA_EMU_SYSTEM_3DS,
    "Azahar",
    MADEIRA_AZAHAR_VERSION,
    kExtensions,
    MADEIRA_AZAHAR_SOFTWARE_VIDEO != 0,
    &Create,
    &Run,
    &Stop,
    &Pause,
    &SetInput,
    &SurfaceResized,
    &TouchScreenRect,
    &SaveState,
    &LoadState,
    &Destroy,
};

} // namespace
} // namespace MadeiraAzahar

extern "C" __attribute__((visibility("default"))) const madeira_emu_core* madeira_emu_azahar(void) {
    return &MadeiraAzahar::kCore;
}
