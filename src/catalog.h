#pragma once

#include "editor_state.h"
#include <cstddef>
#include <string>
#include <vector>

namespace damz::mapedit {

class EntityCatalog {
public:
    void LoadBuiltInDefaults();
    bool LoadCustomCatalogFile(const std::string& path);
    bool LoadSampObjectManifest(const std::string& path,
                                const std::string& modelsDirectory,
                                const std::string& texturesDirectory);
    bool LoadCatalogText(const std::string& content);
    bool LoadEmbeddedStockCatalog();

    const std::vector<CatalogEntry>& All() const { return entries_; }
    std::vector<std::string> Categories(int32_t typeFilter) const;
    std::vector<size_t> FilterIndices(int32_t typeFilter,
                                      const char* query,
                                      const char* category = nullptr) const;
    std::vector<CatalogEntry> Filter(int32_t typeFilter,
                                     const char* query,
                                     const char* category = nullptr) const;

private:
    std::vector<CatalogEntry> entries_;
};

} // namespace damz::mapedit
