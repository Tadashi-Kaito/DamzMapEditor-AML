#pragma once

#include "editor_state.h"
#include <string>
#include <vector>

namespace damz::mapedit {

// Multi-map JSON storage with legacy mapping_X.json compatibility.
// Atomic save writes to .tmp then renames to prevent corruption on crash.
std::string MakeSlotPath(const std::string& mapsDir, int32_t slot);
std::string SanitizeMappingName(const std::string& requestedName);
std::string MakeNamedSlotPath(const std::string& mapsDir, const std::string& mappingName);
bool MappingNameExists(const std::string& mapsDir, const std::string& mappingName);
std::string SuggestAvailableMappingName(const std::string& mapsDir, const std::string& requestedName);
bool GetSlotFileInfo(const std::string& mapsDir, int32_t slot, std::string& outFilename, std::string& outMappingName);
bool SaveNamedSlotAtomic(const std::string& mapsDir, int32_t slot, const std::string& mappingName, const std::vector<MapEntity>& allEntities, std::string* outError = nullptr);
bool SaveSlotAtomic(const std::string& mapsDir, int32_t slot, const std::vector<MapEntity>& allEntities, std::string* outError = nullptr);
bool GetSlotEntityCount(const std::string& mapsDir, int32_t slot, size_t& outCount, std::string* outError = nullptr);
bool LoadSlotIntoWorld(const std::string& mapsDir, int32_t slot, std::vector<MapEntity>& inOutEntities, uint64_t* inOutNextUid = nullptr, std::string* outError = nullptr);
void UnloadSlotFromWorld(int32_t slot, std::vector<MapEntity>& inOutEntities);
std::vector<int32_t> DiscoverSlotFiles(const std::string& mapsDir);

} // namespace damz::mapedit
