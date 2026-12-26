#include "PCH.h"
#include "NaniteRuntimeBackend.h"
#include "SkyrimHookLayer.h"
#include "Startup.h"
#include "TerrainNodeGuards.h"

namespace {
using namespace snan::skse;
Startup startup;
std::filesystem::path GameFolder() {
    std::wstring exe(32768, 0);
    exe.resize(::GetModuleFileNameW(nullptr, exe.data(), DWORD(exe.size())));
    return std::filesystem::path(exe).parent_path();
}
void Message(SKSE::MessagingInterface::Message* message) {
    if (!message)
        return;
    switch (message->type) {
    case SKSE::MessagingInterface::kPostLoad: {
        auto backend = std::make_unique<NaniteRuntimeBackend>(L"Data/SKSE/Plugins/SkyrimNanite",
                                                              SKSE::log::log_directory().value_or(std::filesystem::path{}));
        if (!startup.cache.empty()) backend->UseCache(startup.cache, &ReportStaleBuild);
        InstallEarlyHooks(std::move(startup), std::move(backend));
        break;
    }
    case SKSE::MessagingInterface::kDataLoaded:
        InstallLateHooks();
        break;
    case SKSE::MessagingInterface::kNewGame:
    case SKSE::MessagingInterface::kPreLoadGame:
        SeasonLoadSave(message->type == SKSE::MessagingInterface::kPreLoadGame && message->data
                           ? std::string_view(static_cast<const char*>(message->data), message->dataLen)
                           : std::string_view{});
        InvalidateWorld(message->type == SKSE::MessagingInterface::kPreLoadGame);
        break;
    case SKSE::MessagingInterface::kSaveGame:
        SeasonSaveGame();
        break;
    case SKSE::MessagingInterface::kPostLoadGame:
        FinishSaveLoad();
        break;
    }
}
bool Supported(const REL::Version& runtime) {
    return guards::IsSupportedRuntimeVersion(runtime.major(), runtime.minor(), runtime.patch());
}
} // namespace

extern "C" __declspec(dllexport) constinit auto SKSEPlugin_Version = []() noexcept {
    SKSE::PluginVersionData version{};
    version.PluginName("SkyrimNanite");
    version.PluginVersion(REL::Version{0, 2, 0});
    version.UsesAddressLibrary();
    version.UsesUpdatedStructs();
    return version;
}();
extern "C" __declspec(dllexport) bool SKSEPlugin_Query(const SKSE::QueryInterface* skse, SKSE::PluginInfo* info) {
    if (!info || !skse)
        return false;
    info->infoVersion = SKSE::PluginInfo::kVersion;
    info->name = SKSEPlugin_Version.pluginName;
    info->version = SKSEPlugin_Version.pluginVersion;
    return !skse->IsEditor() && Supported(skse->RuntimeVersion());
}
extern "C" __declspec(dllexport) bool SKSEPlugin_Load(const SKSE::LoadInterface* skse) {
    if (!skse || skse->IsEditor() || !Supported(skse->RuntimeVersion()))
        return false;
    SKSE::Init(skse, SKSE::InitInfo{.log = false});
    if (auto dir = SKSE::log::log_directory()) {
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>((*dir / "SkyrimNanite.log").string(), true);
        auto log = std::make_shared<spdlog::logger>("SkyrimNanite", sink);
        // Avoid synchronous fflush() on every info log from the render thread; flush on warnings/errors
        // and explicitly at lifecycle/diagnostic checkpoints.
        log->flush_on(spdlog::level::warn);
        spdlog::set_default_logger(std::move(log));
    }
    SKSE::AllocTrampoline(128);
    spdlog::info("SkyrimNanite loaded on {} (plugin 0.2.0)", skse->RuntimeVersion().string());
    if (auto logger = spdlog::default_logger())
        logger->flush();
    const auto* bus = SKSE::GetMessagingInterface();
    if (!bus || !bus->RegisterListener(Message)) return false;
    // The game has no window and no graphics device yet, so a build has the whole PC to itself.
    const auto game = GameFolder();
    startup = PrepareDistance(game, game / L"Data/SKSE/Plugins/SkyrimNanite.ini");
    return true;
}
