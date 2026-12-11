#pragma once
#include <nlohmann/json_fwd.hpp>

namespace lanremote::macos {
nlohmann::json snapshotAudio();
bool muteSnapshotAudio(const nlohmann::json& snapshot);
bool restoreSnapshotAudio(const nlohmann::json& snapshot);
}
