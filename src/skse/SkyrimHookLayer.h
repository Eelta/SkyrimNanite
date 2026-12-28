#pragma once
#include "RuntimeBackend.h"
#include "Startup.h"
#include <memory>

namespace snan::skse {
// Supply an owned renderer adapter at PostLoad. An empty backend selects telemetry.
void InstallEarlyHooks(Startup startup, std::unique_ptr<IRuntimeNaniteBackend> backend = {});
// Any thread. The build that was checked at startup turned out not to match the loaded game.
void ReportStaleBuild(const std::string& reason);
// Observe Community Shaders before DataLoaded plugins can wrap its deferred pass.
void ObserveNativeLightingHook();
void InstallLateHooks();
void InvalidateWorld(bool loadingSave);
// Seasons of Skyrim keeps a season per save. An empty name starts a new game.
void SeasonLoadSave(std::string_view save);
void SeasonSaveGame();
void FinishSaveLoad();
} // namespace snan::skse
