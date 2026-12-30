#include "catalog.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <sstream>

namespace damz::mapedit {

#if defined(DAMZ_EMBEDDED_CATALOG)
extern const char* DamzGetEmbeddedCatalogCsv();
#endif
namespace {

std::string ToLower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

bool ContainsCaseInsensitive(const std::string& haystack, const std::string& needleLower) {
    return needleLower.empty() || ToLower(haystack).find(needleLower) != std::string::npos;
}

VehicleClass ParseVehicleClass(const std::string& value) {
    const std::string lower = ToLower(value);
    if (lower == "boat") return VehicleClass::Boat;
    if (lower == "plane") return VehicleClass::Plane;
    if (lower == "heli" || lower == "helicopter") return VehicleClass::Heli;
    return VehicleClass::Land;
}

bool MatchesType(const CatalogEntry& entry, int32_t typeFilter) {
    if (entry.type == EntityType::Vehicle && !IsAllowedVehicleClass(entry.vehicleClass)) return false;
    if (typeFilter == 1 && entry.type != EntityType::Object) return false;
    if (typeFilter == 2 && entry.type != EntityType::Actor) return false;
    if (typeFilter == 3 && entry.type != EntityType::Vehicle) return false;
    return true;
}

} // namespace

void EntityCatalog::LoadBuiltInDefaults() {
    entries_.clear();

    // Full stock object model IDs are loaded from catalog/gta_sa_objects.csv.
    // These entries keep a small actor fallback available even without the embedded catalog.
    entries_.push_back({ EntityType::Actor, 0, "CJ (player)", "Ped", "sa_stock", VehicleClass::Land, "player", "" });
    entries_.push_back({ EntityType::Actor, 280, "LSPD Officer", "Police", "sa_stock", VehicleClass::Land, "cop", "" });
    entries_.push_back({ EntityType::Actor, 287, "Army Soldier", "Military", "sa_stock", VehicleClass::Land, "army", "" });
    entries_.push_back({ EntityType::Actor, 105, "Grove Street", "Gang", "sa_stock", VehicleClass::Land, "grove", "" });
    entries_.push_back({ EntityType::Actor, 17, "Business Suit", "Civilian", "sa_stock", VehicleClass::Land, "business", "" });

    // Thirteen documented SCM special-actor names are not represented as
    // ordinary PEDS.IDE rows in the embedded 0..299 catalog. Give them
    // editor-only IDs 300..312; the runtime always loads them into the
    // game's real temporary special-character slots 290..299.
    struct ExtraSpecialActor {
        int32_t editorId;
        const char* modelName;
        const char* displayName;
    };
    static constexpr ExtraSpecialActor extraSpecialActors[] = {
        {300, "COPGRL1", "Cop Girl 1"},
        {301, "COPGRL2", "Cop Girl 2"},
        {302, "CROGRL1", "Crooked Girl 1"},
        {303, "CROGRL2", "Crooked Girl 2"},
        {304, "GANGRL1", "Gang Girl 1"},
        {305, "GANGRL2", "Gang Girl 2"},
        {306, "GUNGRL1", "Gun Girl 1"},
        {307, "GUNGRL2", "Gun Girl 2"},
        {308, "MECGRL1", "Mechanic Girl 1"},
        {309, "MECGRL2", "Mechanic Girl 2"},
        {310, "NURGRL1", "Nurse Girl 1"},
        {311, "NURGRL2", "Nurse Girl 2"},
        {312, "RYDER1", "Ryder 1"}
    };
    for (const ExtraSpecialActor& item : extraSpecialActors) {
        entries_.push_back({ EntityType::Actor, item.editorId, item.displayName,
                             "Special", "sa_special", VehicleClass::Land,
                             item.modelName, item.modelName, 23 });
    }
}

bool EntityCatalog::LoadCustomCatalogFile(const std::string& path) {
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return false;

    std::string content;
    char buffer[4096];
    bool readOkay = true;
    while (true) {
        const size_t count = std::fread(buffer, 1, sizeof(buffer), file);
        if (count > 0) {
            content.append(buffer, count);
            if (content.size() > 32u * 1024u * 1024u) {
                readOkay = false;
                break;
            }
        }
        if (count < sizeof(buffer)) {
            if (std::ferror(file)) readOkay = false;
            break;
        }
    }
    std::fclose(file);
    if (!readOkay) return false;

    return LoadCatalogText(content);
}

bool EntityCatalog::LoadCatalogText(const std::string& content) {
    std::istringstream input(content);
    std::string line;
    size_t added = 0;

    while (std::getline(input, line)) {
        if (line.empty() || line[0] == '#') continue;
        if (!line.empty() && line.back() == '\r') line.pop_back();

        std::istringstream row(line);
        std::string typeText, idText, name, category, source, classText, modelName, aliases, pedTypeText;
        if (!std::getline(row, typeText, ',') ||
            !std::getline(row, idText, ',') ||
            !std::getline(row, name, ',')) {
            continue;
        }
        std::getline(row, category, ',');
        std::getline(row, source, ',');
        std::getline(row, classText, ',');
        std::getline(row, modelName, ',');
        std::getline(row, aliases, ',');
        std::getline(row, pedTypeText, ',');

        typeText = ToLower(typeText);
        if (typeText != "object" && typeText != "actor" && typeText != "vehicle") continue;

        char* end = nullptr;
        const long modelId = std::strtol(idText.c_str(), &end, 10);
        if (end == idText.c_str() || *end != '\0' || modelId < 0 || modelId > 100000 || name.empty()) {
            continue;
        }

        const EntityType type = EntityTypeFromString(typeText);
        const VehicleClass vehicleClass = ParseVehicleClass(classText);
        if (type == EntityType::Vehicle && !IsAllowedVehicleClass(vehicleClass)) continue;

        CatalogEntry entry;
        entry.type = type;
        entry.modelId = static_cast<int32_t>(modelId);
        entry.name = name;
        entry.category = category.empty() ? "Uncategorized" : category;
        entry.source = source.empty() ? "sa_stock" : source;
        entry.vehicleClass = vehicleClass;
        entry.modelName = modelName.empty() ? name : modelName;
        entry.aliases = aliases;
        if (type == EntityType::Actor && !pedTypeText.empty()) {
            char* pedEnd = nullptr;
            const long pedType = std::strtol(pedTypeText.c_str(), &pedEnd, 10);
            if (pedEnd != pedTypeText.c_str() && *pedEnd == '\0' && pedType >= 0 && pedType <= 31)
                entry.pedType = static_cast<int32_t>(pedType);
        }

        const auto existing = std::find_if(entries_.begin(), entries_.end(),
            [&](const CatalogEntry& current) {
                return current.type == entry.type &&
                       current.modelId == entry.modelId &&
                       current.source == entry.source;
            });
        if (existing != entries_.end()) {
            *existing = std::move(entry);
        } else {
            entries_.push_back(std::move(entry));
        }
        ++added;
    }
    return added > 0;
}

bool EntityCatalog::LoadEmbeddedStockCatalog() {
#if defined(DAMZ_EMBEDDED_CATALOG)
    const char* csv = DamzGetEmbeddedCatalogCsv();
    return csv && LoadCatalogText(csv);
#else
    return false;
#endif
}

std::vector<std::string> EntityCatalog::Categories(int32_t typeFilter) const {
    std::set<std::string> unique;
    for (const CatalogEntry& entry : entries_) {
        if (MatchesType(entry, typeFilter) && !entry.category.empty()) {
            unique.insert(entry.category);
        }
    }
    return std::vector<std::string>(unique.begin(), unique.end());
}

std::vector<size_t> EntityCatalog::FilterIndices(int32_t typeFilter,
                                                 const char* query,
                                                 const char* category) const {
    const std::string needle = query ? ToLower(query) : std::string();
    const std::string selectedCategory = category ? category : std::string();
    std::vector<size_t> result;
    result.reserve(entries_.size());

    for (size_t index = 0; index < entries_.size(); ++index) {
        const CatalogEntry& entry = entries_[index];
        if (!MatchesType(entry, typeFilter)) continue;
        if (!selectedCategory.empty() && entry.category != selectedCategory) continue;

        if (!needle.empty()) {
            const std::string modelId = std::to_string(entry.modelId);
            if (!ContainsCaseInsensitive(entry.name, needle) &&
                !ContainsCaseInsensitive(entry.modelName, needle) &&
                !ContainsCaseInsensitive(entry.aliases, needle) &&
                !ContainsCaseInsensitive(entry.category, needle) &&
                modelId.find(needle) == std::string::npos) {
                continue;
            }
        }
        result.push_back(index);
    }
    return result;
}

std::vector<CatalogEntry> EntityCatalog::Filter(int32_t typeFilter,
                                                const char* query,
                                                const char* category) const {
    const std::vector<size_t> indices = FilterIndices(typeFilter, query, category);
    std::vector<CatalogEntry> result;
    result.reserve(indices.size());
    for (size_t index : indices) result.push_back(entries_[index]);
    return result;
}

} // namespace damz::mapedit
