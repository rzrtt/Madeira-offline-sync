// GPL-3.0-or-later WITH the Madeira Converter Exception, version 1.
// Parts of the Azahar bridge that need no Azahar headers, so that
// tests/host/check-azahar-bridge.py can compile and run them on any host.
#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>

namespace MadeiraAzahar {

// The per-game "key = value" lines of madeira_emu_start::config. Keys are matched in lower
// case; a line starting with '#' or ';' is a comment; the last line for a key wins.
struct Config {
    std::map<std::string, std::string, std::less<>> values;

    std::string Get(std::string_view key, std::string_view fallback) const {
        const auto it = values.find(key);
        return it == values.end() ? std::string(fallback) : it->second;
    }

    // on/off, true/false, yes/no, 1/0; anything else keeps the fallback.
    bool GetBool(std::string_view key, bool fallback) const {
        std::string value = Get(key, "");
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (value == "on" || value == "true" || value == "yes" || value == "1") {
            return true;
        }
        if (value == "off" || value == "false" || value == "no" || value == "0") {
            return false;
        }
        return fallback;
    }

    // A whole number, clamped to [min, max]; the fallback when absent or not a number.
    long GetInt(std::string_view key, long fallback, long min, long max) const {
        const std::string value = Get(key, "");
        if (value.empty()) {
            return fallback;
        }
        char* end = nullptr;
        const long number = std::strtol(value.c_str(), &end, 10);
        if (end == value.c_str() || *end != '\0') {
            return fallback;
        }
        return std::clamp(number, min, max);
    }
};

inline std::string_view Trim(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
    }
    return text;
}

inline Config ParseConfig(const char* text) {
    Config config;
    if (text == nullptr) {
        return config;
    }
    std::string_view rest{text};
    while (!rest.empty()) {
        const std::size_t newline = rest.find('\n');
        std::string_view line = Trim(rest.substr(0, newline));
        rest = newline == std::string_view::npos ? std::string_view{} : rest.substr(newline + 1);
        if (line.empty() || line.front() == '#' || line.front() == ';') {
            continue;
        }
        const std::size_t equals = line.find('=');
        if (equals == std::string_view::npos) {
            continue;
        }
        std::string key{Trim(line.substr(0, equals))};
        if (key.empty()) {
            continue;
        }
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        config.values[key] = std::string(Trim(line.substr(equals + 1)));
    }
    return config;
}

// The size to ask the host's JIT pool for after `current` bytes were refused: half of it, but
// at least `min_size`; 0 once `min_size` itself was refused.
inline std::size_t NextJitSize(std::size_t current, std::size_t min_size) {
    if (current <= min_size) {
        return 0;
    }
    return std::max(current / 2, min_size);
}

// Azahar's software screens are RGBA8; madeira_emu_host::video_frame takes B, G, R, X.
inline void RgbaToBgrx(const std::uint8_t* src, std::uint8_t* dst, std::size_t pixel_count) {
    for (std::size_t i = 0; i < pixel_count; ++i) {
        dst[4 * i + 0] = src[4 * i + 2];
        dst[4 * i + 1] = src[4 * i + 1];
        dst[4 * i + 2] = src[4 * i + 0];
        dst[4 * i + 3] = 0xff;
    }
}

// {x, y, width, height} of a rectangle inside a width x height surface, normalized to 0...1.
inline bool NormalizeRect(std::uint32_t left, std::uint32_t top, std::uint32_t right,
                          std::uint32_t bottom, std::uint32_t width, std::uint32_t height,
                          float out[4]) {
    if (width == 0 || height == 0 || right <= left || bottom <= top) {
        return false;
    }
    out[0] = static_cast<float>(left) / static_cast<float>(width);
    out[1] = static_cast<float>(top) / static_cast<float>(height);
    out[2] = static_cast<float>(right - left) / static_cast<float>(width);
    out[3] = static_cast<float>(bottom - top) / static_cast<float>(height);
    return true;
}

// Azahar's analog devices report positions inside the unit circle.
inline void ClampToUnitCircle(float& x, float& y) {
    if (!std::isfinite(x) || !std::isfinite(y)) {
        x = y = 0.0f;
        return;
    }
    const float length = std::sqrt(x * x + y * y);
    if (length > 1.0f) {
        x /= length;
        y /= length;
    }
}

// Touch coordinates: 0 <= v < 1, so that v * 320 (or 240) stays on the touch screen.
inline float ClampTouch(float v) {
    if (!std::isfinite(v) || v < 0.0f) {
        return 0.0f;
    }
    return std::min(v, 0.999f);
}

inline std::string WithTrailingSlash(std::string path) {
    if (path.empty() || path.back() != '/') {
        path.push_back('/');
    }
    return path;
}

} // namespace MadeiraAzahar
