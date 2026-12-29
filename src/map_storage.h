#pragma once

#include "editor_state.h"
#include <string>
#include <vector>

namespace damz::mapedit {

// Lightweight multi-slot JSON storage (mapping_X.json, coord_space: "world").
// Atomic save writes to .tmp then renames to prevent corruption on crash.
std::string MakeSlotPath(const std::string& mapsDir, int32_t slot);
bool SaveSlotAtomic(const std::string& mapsDir, int32_t slot, const std::vector<MapEntity>& allEntities, std::string* outError = nullptr);
bool LoadSlotIntoWorld(const std::string& mapsDir, int32_t slot, std::vector<MapEntity>& inOutEntities, uint64_t* inOutNextUid = nullptr, std::string* outError = nullptr);
void UnloadSlotFromWorld(int32_t slot, std::vector<MapEntity>& inOutEntities);
std::vector<int32_t> DiscoverSlotFiles(const std::string& mapsDir);

} // namespace damz::mapedit
