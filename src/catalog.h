#pragma once

#include "editor_state.h"
#include <string>
#include <vector>

namespace damz::mapedit {

class EntityCatalog {
public:
    void LoadBuiltInDefaults();
    bool LoadCustomCatalogFile(const std::string& path);

    const std::vector<CatalogEntry>& All() const { return entries_; }
    std::vector<CatalogEntry> Filter(int32_t typeFilter, const char* query) const;

private:
    std::vector<CatalogEntry> entries_;
};

} // namespace damz::mapedit
