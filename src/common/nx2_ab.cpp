// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>

#include "common/logging.h"
#include "common/nx2_ab.h"

namespace Common::Nx2Ab {
namespace {

struct Config {
    std::string variable; ///< Empty: no switch, every window is A (EDEN_NX2_UNPACED alone)
    std::string value;
    u32 seconds = 6;
};

const std::optional<Config>& GetConfig() {
    static const std::optional<Config> config = []() -> std::optional<Config> {
        const char* const raw = std::getenv("EDEN_NX2_AB");
        if (raw == nullptr || *raw == '\0') {
            // EDEN_NX2_UNPACED=1: the windows alone, for their unpaced FPS.
            const char* const unpaced = std::getenv("EDEN_NX2_UNPACED");
            if (unpaced != nullptr && unpaced[0] == '1') {
                return Config{};
            }
            return std::nullopt;
        }
        std::string text{raw};
        Config result;
        if (const size_t colon = text.rfind(':'); colon != std::string::npos) {
            const int seconds = std::atoi(text.c_str() + colon + 1);
            if (seconds >= 2 && seconds <= 600) {
                result.seconds = static_cast<u32>(seconds);
            }
            text.resize(colon);
        }
        const size_t equals = text.find('=');
        if (equals == std::string::npos || equals == 0) {
            return std::nullopt;
        }
        result.variable = text.substr(0, equals);
        result.value = text.substr(equals + 1);
        return result;
    }();
    return config;
}

void RunWindows(Config config) {
    using Clock = std::chrono::steady_clock;
    if (config.variable.empty()) {
        LOG_INFO(Common, "Nx2 A/B: no switch, {} s windows for the unpaced FPS", config.seconds);
    } else {
        LOG_INFO(Common, "Nx2 A/B: {} between its environment value (A) and {} (B), {} s windows",
                 config.variable, config.value, config.seconds);
    }
    // A B B A, repeated.
    constexpr bool order[4]{false, true, true, false};
    for (u64 window = 0;; ++window) {
        const bool b = !config.variable.empty() && order[window % 4];
        g_b_window.store(b, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::seconds(1)); // settle after the flip
        const u64 presents_start = g_presents.load(std::memory_order_relaxed);
        const u64 pace_start = g_pace_ns.load(std::memory_order_relaxed);
        const auto start = Clock::now();
        std::this_thread::sleep_for(std::chrono::seconds(config.seconds - 1));
        const u64 presents = g_presents.load(std::memory_order_relaxed) - presents_start;
        const double pace_ms =
            static_cast<double>(g_pace_ns.load(std::memory_order_relaxed) - pace_start) / 1e6;
        const double ms =
            std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        // Unpaced: the frames per second had the present not waited for its vblank (the game's
        // own frame cap): the window's time without those waits. An estimate: frames freed of
        // the wait can make the GPU fence waits longer instead where the GPU is the limit.
        const double unpaced_ms = ms - pace_ms;
        LOG_INFO(Common,
                 "Nx2 A/B window {} {}: {:.2f} FPS, {:.2f} unpaced FPS ({} presents in {:.0f} ms, "
                 "{:.0f} ms of it pacing)",
                 window, b ? "B" : "A", ms > 0 ? presents * 1000.0 / ms : 0.0,
                 unpaced_ms > 0 ? presents * 1000.0 / unpaced_ms : 0.0, presents, ms, pace_ms);
    }
}

void Start(const Config& config) {
    static const bool started = [&] {
        std::thread{RunWindows, config}.detach();
        return true;
    }();
    (void)started;
}

} // namespace

std::optional<std::string_view> Target(std::string_view variable) {
    const auto& config = GetConfig();
    if (!config || config->variable.empty() || variable != config->variable) {
        return std::nullopt;
    }
    Start(*config);
    return std::string_view{config->value};
}

void NotePresent(u64 pace_ns) noexcept {
    g_presents.fetch_add(1, std::memory_order_relaxed);
    g_pace_ns.fetch_add(pace_ns, std::memory_order_relaxed);
    static const bool configured = GetConfig().has_value();
    if (configured) {
        Start(*GetConfig());
    }
}

} // namespace Common::Nx2Ab
