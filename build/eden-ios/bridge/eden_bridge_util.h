// GPL-3.0-or-later WITH the Madeira Converter Exception, version 1.
//
// eden_bridge_util.h: the parts of the Eden bridge that need no Eden headers,
// so tests/host/check-eden-ios.py can compile and run them on any host.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "madeira_emu.h"

namespace MadeiraEden {

inline std::string_view Trim(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
    }
    return text;
}

inline std::string Lower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// "key = value" lines; blank lines and lines starting with '#' or ';' are
// skipped, as are lines without '=' or with an empty key. Later lines win when
// the caller applies them in order.
inline std::vector<std::pair<std::string, std::string>> ParseConfig(const char* config) {
    std::vector<std::pair<std::string, std::string>> entries;
    if (config == nullptr) {
        return entries;
    }
    std::string_view rest{config};
    while (!rest.empty()) {
        const std::size_t end = rest.find('\n');
        std::string_view line = Trim(rest.substr(0, end));
        rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);
        if (line.empty() || line.front() == '#' || line.front() == ';') {
            continue;
        }
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            continue;
        }
        const std::string_view key = Trim(line.substr(0, eq));
        if (key.empty()) {
            continue;
        }
        entries.emplace_back(std::string(key), std::string(Trim(line.substr(eq + 1))));
    }
    return entries;
}

inline bool ParseBool(std::string_view text, bool fallback) {
    const std::string value = Lower(Trim(text));
    if (value == "1" || value == "true" || value == "yes" || value == "on") {
        return true;
    }
    if (value == "0" || value == "false" || value == "no" || value == "off") {
        return false;
    }
    return fallback;
}

inline long ParseLong(std::string_view text, long fallback, long low, long high) {
    const std::string value{Trim(text)};
    if (value.empty()) {
        return fallback;
    }
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (end == nullptr || *end != '\0' || parsed < low || parsed > high) {
        return fallback;
    }
    return parsed;
}

// The lowercase extension of a path, without the dot.
inline std::string Extension(std::string_view path) {
    const std::size_t slash = path.find_last_of('/');
    const std::size_t dot = path.find_last_of('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) {
        return {};
    }
    return Lower(path.substr(dot + 1));
}

// Formats that hold NCAs need the console's keys; homebrew (NRO, NSO) does not.
inline bool NeedsKeys(std::string_view path) {
    const std::string ext = Extension(path);
    return ext == "nsp" || ext == "xci" || ext == "nca";
}

// Indices of Eden's InputCommon::VirtualGamepad::VirtualButton, which
// EmulatedController::LoadVirtualGamepadParams binds to the Switch buttons.
enum : int {
    EdenButtonA = 0,
    EdenButtonB = 1,
    EdenButtonX = 2,
    EdenButtonY = 3,
    EdenStickL = 4,
    EdenStickR = 5,
    EdenTriggerL = 6,
    EdenTriggerR = 7,
    EdenTriggerZL = 8,
    EdenTriggerZR = 9,
    EdenButtonPlus = 10,
    EdenButtonMinus = 11,
    EdenButtonLeft = 12,
    EdenButtonUp = 13,
    EdenButtonRight = 14,
    EdenButtonDown = 15,
    EdenButtonHome = 18,
    EdenButtonCapture = 19,
};

struct ButtonMapping {
    std::uint32_t madeira;
    int eden;
};

// Every Madeira button the Switch has; MADEIRA_EMU_BUTTON_LID is DS only.
inline constexpr ButtonMapping kButtons[] = {
    {MADEIRA_EMU_BUTTON_A, EdenButtonA},
    {MADEIRA_EMU_BUTTON_B, EdenButtonB},
    {MADEIRA_EMU_BUTTON_X, EdenButtonX},
    {MADEIRA_EMU_BUTTON_Y, EdenButtonY},
    {MADEIRA_EMU_BUTTON_L, EdenTriggerL},
    {MADEIRA_EMU_BUTTON_R, EdenTriggerR},
    {MADEIRA_EMU_BUTTON_ZL, EdenTriggerZL},
    {MADEIRA_EMU_BUTTON_ZR, EdenTriggerZR},
    {MADEIRA_EMU_BUTTON_START, EdenButtonPlus},
    {MADEIRA_EMU_BUTTON_SELECT, EdenButtonMinus},
    {MADEIRA_EMU_BUTTON_UP, EdenButtonUp},
    {MADEIRA_EMU_BUTTON_DOWN, EdenButtonDown},
    {MADEIRA_EMU_BUTTON_LEFT, EdenButtonLeft},
    {MADEIRA_EMU_BUTTON_RIGHT, EdenButtonRight},
    {MADEIRA_EMU_BUTTON_HOME, EdenButtonHome},
    {MADEIRA_EMU_BUTTON_LSTICK, EdenStickL},
    {MADEIRA_EMU_BUTTON_RSTICK, EdenStickR},
    {MADEIRA_EMU_BUTTON_CAPTURE, EdenButtonCapture},
};

inline float ClampAxis(float value) {
    if (!(value == value)) {  // NaN
        return 0.0f;
    }
    return std::clamp(value, -1.0f, 1.0f);
}

// The size to ask the JIT pool for one dynarmic code cache: what dynarmic
// asked for, but at most `cap` bytes, rounded up to the pool's 16 KiB pages.
inline std::size_t JitRequestSize(std::size_t wanted, std::size_t cap) {
    constexpr std::size_t page = 16 * 1024;
    std::size_t size = std::min(wanted, cap);
    if (size < page) {
        size = page;
    }
    return (size + page - 1) / page * page;
}

// The request after the pool refused `want`: half of it, never below
// `smallest`. The caller gives up once a request of `smallest` failed; every
// step is smaller than the one before, so that point is always reached.
inline std::size_t NextJitRequest(std::size_t want, std::size_t smallest) {
    return std::max(smallest, JitRequestSize(want / 2, want));
}

// Where the touch screen (the whole Switch screen) sits inside the Vulkan
// surface, normalized {x, y, width, height}; false without a valid layout.
inline bool NormalizedScreenRect(std::uint32_t surface_width, std::uint32_t surface_height,
                                 std::uint32_t left, std::uint32_t top, std::uint32_t right,
                                 std::uint32_t bottom, float rect[4]) {
    if (surface_width == 0 || surface_height == 0 || right <= left || bottom <= top) {
        return false;
    }
    const float w = static_cast<float>(surface_width);
    const float h = static_cast<float>(surface_height);
    rect[0] = static_cast<float>(left) / w;
    rect[1] = static_cast<float>(top) / h;
    rect[2] = static_cast<float>(right - left) / w;
    rect[3] = static_cast<float>(bottom - top) / h;
    return true;
}

// Mixes `in` into `out` with saturation (signed 16-bit samples).
inline void MixSaturating(std::int16_t* out, const std::int16_t* in, std::size_t samples) {
    for (std::size_t i = 0; i < samples; ++i) {
        const int sum = int(out[i]) + int(in[i]);
        out[i] = static_cast<std::int16_t>(std::clamp(sum, -32768, 32767));
    }
}

}  // namespace MadeiraEden
