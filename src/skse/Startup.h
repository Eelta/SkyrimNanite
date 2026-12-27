#pragma once
#include "Config.h"
#include "autocook/AutoCook.h"
#include <chrono>
#include <format>

namespace snan::skse {
struct BuilderLog {
    std::uint64_t size{}, written{};
    bool operator==(const BuilderLog&) const = default;
    bool FreshSince(BuilderLog before) const { return size && *this != before; }
};

struct BuilderActivity {
    std::uint64_t cpu100ns{}, ioBytes{};
    BuilderLog log;
};

// Only sustained inactivity is a timeout. The builder's 100 ms UI timer can
// consume a few CPU ticks even if a worker is completely stuck.
struct BuilderWatchdog {
    using Clock = std::chrono::steady_clock;
    static constexpr auto timeout = std::chrono::minutes(10);
    Clock::time_point lastProgress = Clock::now(), lastPoll = lastProgress;
    BuilderActivity previous{};

    bool Stalled(Clock::time_point now, BuilderActivity current) {
        // Don't charge the build for a sleeping computer or a suspended game.
        if (now - lastPoll > std::chrono::seconds(30) || current.log != previous.log || current.ioBytes != previous.ioBytes ||
            current.cpu100ns >= previous.cpu100ns + 1'000'000) // 100 ms in a five-second sample
            lastProgress = now;
        lastPoll = now;
        previous = current;
        return now - lastProgress >= timeout;
    }
};

struct BuilderResult {
    enum State { Exited, Missing, Blocked, TimedOut, WaitFailed } state;
    std::uint32_t code{}; // Process exit code or Win32 error.

    std::string Status(const std::filesystem::path& freshLog) const {
        switch (state) {
        case Missing: return "SkyrimNaniteBuilder.exe missing (check antivirus quarantine and reinstall the mod).";
        case Blocked: return std::format("Windows blocked SkyrimNaniteBuilder.exe (error {}). See SkyrimNanite.log.", code);
        case TimedOut: return "Builder timed out without progress. See SkyrimNanite.log.";
        case WaitFailed: return std::format("Could not wait for the builder (error {}). See SkyrimNanite.log.", code);
        case Exited:
            if (code == autocook::Skipped) return "Skipped for this launch. The distance is built at the next start.";
            if (code == autocook::Built) return {};
            if (!freshLog.empty()) return "Build failed. See " + autocook::Utf8(freshLog);
            return std::format("Build failed (exit code 0x{:X}). See SkyrimNanite.log.", code);
        }
        return {};
    }
};

// Decided once, before the game creates its window.
struct Startup {
    std::filesystem::path ini, own;     // The mod's settings and the player's choices for this mod list
    std::filesystem::path cache;        // Folder with 0000003C and so on. Empty reads the one in Data.
    std::filesystem::path profile;      // Folder of this mod list, for a new build
    std::optional<autocook::Record> build;
    std::string status;                 // One line for the settings panel
    Environment environment;
    bool automatic{};                   // This plugin looks after the cache
};
// Compares the build of this mod list with the installed files and has it built when needed. Shows the
// builder's window and waits for it. Never throws.
Startup PrepareDistance(const std::filesystem::path& gameFolder, const std::filesystem::path& ini);
// A renamed D3D11 proxy also answers to ENB's own functions.
bool EnbLoaded();
} // namespace snan::skse
