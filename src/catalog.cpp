#include "catalog.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <sstream>
#include <unordered_map>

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

struct CatalogLookupKey {
    EntityType type = EntityType::Object;
    int32_t modelId = 0;
    std::string source;

    bool operator==(const CatalogLookupKey& other) const {
        return type == other.type && modelId == other.modelId && source == other.source;
    }
};

struct CatalogLookupKeyHash {
    size_t operator()(const CatalogLookupKey& key) const noexcept {
        size_t value = std::hash<int32_t>{}(static_cast<int32_t>(key.type));
        value ^= std::hash<int32_t>{}(key.modelId) + 0x9e3779b9u + (value << 6) + (value >> 2);
        value ^= std::hash<std::string>{}(key.source) + 0x9e3779b9u + (value << 6) + (value >> 2);
        return value;
    }
};

static CatalogLookupKey MakeCatalogLookupKey(const CatalogEntry& entry) {
    return { entry.type, entry.modelId, entry.source };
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

    // Catalog files can contain tens of thousands of rows. A vector scan for
    // every row turns a normal load into O(n^2), and repeated vector erase/move
    // for every SA-MP override is especially expensive on low-end Android.
    // Keep stable vector indices and use hash indexes for duplicate detection.
    const size_t expectedRows = static_cast<size_t>(
        std::count(content.begin(), content.end(), '\n')) + 1u;
    std::unordered_map<CatalogLookupKey, size_t, CatalogLookupKeyHash> exactIndex;
    std::unordered_map<int32_t, size_t> objectModelIndex;
    exactIndex.reserve(entries_.size() + expectedRows);
    objectModelIndex.reserve(entries_.size() + expectedRows);
    for (size_t i = 0; i < entries_.size(); ++i) {
        exactIndex.try_emplace(MakeCatalogLookupKey(entries_[i]), i);
        if (entries_[i].type == EntityType::Object)
            objectModelIndex.try_emplace(entries_[i].modelId, i);
    }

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
        const std::string normalizedName = ToLower(name);
        const std::string normalizedModelName = ToLower(modelName.empty() ? name : modelName);
        // ID 18631 is SA-MP's internal "NoModelFile" sentinel. It is not a
        // placeable model and must never appear in the user-facing spawn catalog.
        if (type == EntityType::Object && source == "samp_local" &&
            (modelId == 18631 || normalizedName == "no model file" ||
             normalizedName == "nomodelfile" || normalizedModelName == "nomodelfile")) {
            continue;
        }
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

        const CatalogLookupKey key = MakeCatalogLookupKey(entry);
        if (entry.source == "samp_local" && entry.type == EntityType::Object) {
            // SA-MP overrides a stock object with the same ID. Replace it in
            // place so model order stays stable without repeated full-vector
            // erase/move operations for every imported model.
            const auto object = objectModelIndex.find(entry.modelId);
            if (object != objectModelIndex.end()) {
                CatalogEntry& current = entries_[object->second];
                exactIndex.erase(MakeCatalogLookupKey(current));
                current = std::move(entry);
                exactIndex.insert_or_assign(MakeCatalogLookupKey(current), object->second);
            } else {
                const size_t index = entries_.size();
                entries_.push_back(std::move(entry));
                objectModelIndex.emplace(entries_[index].modelId, index);
                exactIndex.emplace(MakeCatalogLookupKey(entries_[index]), index);
            }
        } else {
            const auto existing = exactIndex.find(key);
            if (existing != exactIndex.end()) {
                const size_t index = existing->second;
                entries_[index] = std::move(entry);
                exactIndex.insert_or_assign(MakeCatalogLookupKey(entries_[index]), index);
            } else {
                const size_t index = entries_.size();
                entries_.push_back(std::move(entry));
                exactIndex.emplace(MakeCatalogLookupKey(entries_[index]), index);
                if (entries_[index].type == EntityType::Object)
                    objectModelIndex.try_emplace(entries_[index].modelId, index);
            }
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
    const bool numericIdQuery = !needle.empty() &&
        std::all_of(needle.begin(), needle.end(), [](unsigned char ch) {
            return ch >= '0' && ch <= '9';
        });
    const std::string selectedCategory = category ? category : std::string();
    std::vector<size_t> result;
    result.reserve(entries_.size());

    for (size_t index = 0; index < entries_.size(); ++index) {
        const CatalogEntry& entry = entries_[index];
        if (!MatchesType(entry, typeFilter)) continue;
        if (!selectedCategory.empty() && entry.category != selectedCategory) continue;

        if (!needle.empty()) {
            const std::string modelId = std::to_string(entry.modelId);
            if (numericIdQuery) {
                // A numeric query is a model ID, not a substring. This keeps
                // searches for 3553/3554 from also matching 13553/13554.
                if (modelId != needle) continue;
            } else if (!ContainsCaseInsensitive(entry.name, needle) &&
                       !ContainsCaseInsensitive(entry.modelName, needle) &&
                       !ContainsCaseInsensitive(entry.aliases, needle) &&
                       !ContainsCaseInsensitive(entry.category, needle)) {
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
