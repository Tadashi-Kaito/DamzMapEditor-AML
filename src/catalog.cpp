#include "catalog.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <sys/stat.h>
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

bool IsSafeAssetBasename(const std::string& name, const char* extension) {
    if (name.empty()) return false;
    if (name.find('/') != std::string::npos ||
        name.find('\\') != std::string::npos ||
        name.find("..") != std::string::npos) return false;
    for (unsigned char ch : name) {
        if (!(std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.')) return false;
    }
    const std::string lower = ToLower(name);
    const std::string suffix(extension);
    return lower.size() > suffix.size() &&
           lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool IsSampCatalogModelId(long modelId) {
    // SA-MP model databases include positive IDs as well as virtual negative IDs.
    // The positive-ID path still requires an explicit stock collision base model.
    return (modelId <= -1000 && modelId >= -30000) ||
           (modelId >= 18632 && modelId <= 19999);
}

bool MatchesType(const CatalogEntry& entry, int32_t typeFilter) {
    if (entry.type == EntityType::Vehicle && !IsAllowedVehicleClass(entry.vehicleClass)) return false;

    const bool sampLocal = entry.source == "samp_local";
    if (typeFilter == 3) {
        return entry.type == EntityType::Object && sampLocal;
    }
    if (typeFilter == 1) {
        return entry.type == EntityType::Object && !sampLocal;
    }
    if (typeFilter == 2) return entry.type == EntityType::Vehicle;
    if (typeFilter != 0) return false;

    // The normal GTA SA catalogue must not mix custom SA-MP models into stock objects.
    return (entry.type == EntityType::Object && !sampLocal) ||
           entry.type == EntityType::Vehicle;
}

} // namespace

void EntityCatalog::LoadBuiltInDefaults() {
    // Stock models are supplied by the embedded object/vehicle catalogue.
    entries_.clear();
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

bool EntityCatalog::LoadSampObjectManifest(const std::string& path,
                                           const std::string& modelsDirectory,
                                           const std::string& texturesDirectory) {
    EntityCatalog parsed;
    if (!parsed.LoadCustomCatalogFile(path)) return false;

    size_t loaded = 0;
    for (const CatalogEntry& entry : parsed.All()) {
        if (entry.type != EntityType::Object || entry.source != "samp_local" ||
            !IsSampCatalogModelId(entry.modelId) ||
            entry.baseModelId < 0 || entry.baseModelId >= 20000 ||
            !IsSafeAssetBasename(entry.dffFile, ".dff") ||
            !IsSafeAssetBasename(entry.txdFile, ".txd")) {
            continue;
        }

        struct stat dffStat {};
        struct stat txdStat {};
        const std::string dffPath = modelsDirectory + "/" + entry.dffFile;
        const std::string txdPath = texturesDirectory + "/" + entry.txdFile;
        if (::stat(dffPath.c_str(), &dffStat) != 0 ||
            !S_ISREG(dffStat.st_mode) || dffStat.st_size <= 0 ||
            ::stat(txdPath.c_str(), &txdStat) != 0 ||
            !S_ISREG(txdStat.st_mode) || txdStat.st_size <= 0) {
            continue;
        }

        const auto existing = std::find_if(entries_.begin(), entries_.end(),
            [&](const CatalogEntry& current) {
                return current.type == entry.type &&
                       current.modelId == entry.modelId &&
                       current.source == entry.source;
            });
        if (existing != entries_.end()) {
            *existing = entry;
        } else {
            entries_.push_back(entry);
        }
        ++loaded;
    }

    return loaded > 0;
}

bool EntityCatalog::LoadCatalogText(const std::string& content) {
    std::istringstream input(content);
    std::string line;
    size_t added = 0;

    while (std::getline(input, line)) {
        if (line.empty() || line[0] == '#') continue;
        if (!line.empty() && line.back() == '\r') line.pop_back();

        std::istringstream row(line);
        std::string typeText, idText, name, category, source, classText;
        std::string modelName, aliases, baseIdText, dffFile, txdFile;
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
        std::getline(row, baseIdText, ',');
        std::getline(row, dffFile, ',');
        std::getline(row, txdFile, ',');

        typeText = ToLower(typeText);
        source = source.empty() ? "sa_stock" : ToLower(source);
        if (typeText != "object" && typeText != "vehicle") continue;

        char* end = nullptr;
        const long modelId = std::strtol(idText.c_str(), &end, 10);
        const bool sampLocalObjectSource =
            source == "samp_local" && typeText == "object";
        const bool sampLocalObject =
            sampLocalObjectSource && IsSampCatalogModelId(modelId);
        if (end == idText.c_str() || *end != '\0' ||
            (sampLocalObjectSource && !sampLocalObject) ||
            (modelId < 0 && !sampLocalObject) ||
            modelId > 100000 || name.empty()) {
            continue;
        }

        int32_t baseModelId = -1;
        if (sampLocalObject) {
            char* baseEnd = nullptr;
            const long parsedBase = std::strtol(baseIdText.c_str(), &baseEnd, 10);
            if (baseEnd == baseIdText.c_str() || *baseEnd != '\0' ||
                parsedBase < 0 || parsedBase >= 20000 ||
                !IsSafeAssetBasename(dffFile, ".dff") ||
                !IsSafeAssetBasename(txdFile, ".txd")) {
                continue;
            }
            baseModelId = static_cast<int32_t>(parsedBase);
        }

        const EntityType type = EntityTypeFromString(typeText);
        const VehicleClass vehicleClass = ParseVehicleClass(classText);
        if (type == EntityType::Vehicle && !IsAllowedVehicleClass(vehicleClass)) continue;

        CatalogEntry entry;
        entry.type = type;
        entry.modelId = static_cast<int32_t>(modelId);
        entry.name = name;
        entry.category = category.empty() ? "Uncategorized" : category;
        entry.source = source;
        entry.vehicleClass = vehicleClass;
        entry.modelName = modelName.empty() ? name : modelName;
        entry.aliases = aliases;
        entry.baseModelId = baseModelId;
        entry.dffFile = dffFile;
        entry.txdFile = txdFile;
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
