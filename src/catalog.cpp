#include "catalog.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <iterator>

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

std::string Trim(std::string value) {
    const auto isSpace = [](unsigned char ch) { return std::isspace(ch) != 0; };
    value.erase(value.begin(), std::find_if_not(value.begin(), value.end(), isSpace));
    value.erase(std::find_if_not(value.rbegin(), value.rend(), isSpace).base(), value.end());
    return value;
}

std::vector<std::string> ParseCsvFields(const std::string& line) {
    std::vector<std::string> fields;
    std::string field;
    bool quoted = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char ch = line[i];
        if (ch == '"') {
            if (quoted && i + 1 < line.size() && line[i + 1] == '"') {
                field.push_back('"');
                ++i;
            } else {
                quoted = !quoted;
            }
        } else if (ch == ',' && !quoted) {
            fields.push_back(Trim(field));
            field.clear();
        } else {
            field.push_back(ch);
        }
    }
    if (quoted) return {};
    fields.push_back(Trim(field));
    if (!fields.empty() && fields[0].size() >= 3 &&
        static_cast<unsigned char>(fields[0][0]) == 0xEF &&
        static_cast<unsigned char>(fields[0][1]) == 0xBB &&
        static_cast<unsigned char>(fields[0][2]) == 0xBF) {
        fields[0].erase(0, 3);
        fields[0] = Trim(fields[0]);
    }
    return fields;
}

bool ParseModelId(const std::string& text, long minId, long maxId, long& out) {
    const std::string value = Trim(text);
    if (value.empty()) return false;
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != '\0' || parsed < minId || parsed > maxId)
        return false;
    out = parsed;
    return true;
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
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string trimmedLine = Trim(line);
        if (trimmedLine.empty() || trimmedLine[0] == '#') continue;
        const std::vector<std::string> fields = ParseCsvFields(line);
        if (fields.size() < 3) continue;
        const std::string typeText = ToLower(fields[0]);
        const std::string idText = fields[1];
        const std::string name = fields[2];
        const std::string category = fields.size() > 3 ? fields[3] : std::string();
        const std::string source = fields.size() > 4 ? ToLower(fields[4]) : std::string();
        const std::string classText = fields.size() > 5 ? fields[5] : std::string();
        const std::string modelName = fields.size() > 6 ? fields[6] : std::string();
        const std::string aliases = fields.size() > 7 ? fields[7] : std::string();
        const std::string pedTypeText = fields.size() > 8 ? fields[8] : std::string();
        if (typeText != "object" && typeText != "actor" && typeText != "vehicle") continue;
        long modelId = 0;
        if (!ParseModelId(idText, 0, 100000, modelId) || name.empty()) continue;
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
            long pedType = 0;
            if (ParseModelId(pedTypeText, 0, 31, pedType))
                entry.pedType = static_cast<int32_t>(pedType);
        }
        if (entry.source == "samp_local" && entry.type == EntityType::Object) {
            entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                [&](const CatalogEntry& current) {
                    return current.type == entry.type && current.modelId == entry.modelId;
                }), entries_.end());
            entries_.push_back(std::move(entry));
        } else {
            const auto existing = std::find_if(entries_.begin(), entries_.end(),
                [&](const CatalogEntry& current) {
                    return current.type == entry.type &&
                           current.modelId == entry.modelId &&
                           current.source == entry.source;
                });
            if (existing != entries_.end()) *existing = std::move(entry);
            else entries_.push_back(std::move(entry));
        }
        ++added;
    }
    return added > 0;
}

bool EntityCatalog::LoadSampIdeCatalogFile(const std::string& path) {
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    std::string content;
    char buffer[4096];
    bool readOkay = true;
    while (true) {
        const size_t count = std::fread(buffer, 1, sizeof(buffer), file);
        if (count) {
            content.append(buffer, count);
            if (content.size() > 16u * 1024u * 1024u) { readOkay = false; break; }
        }
        if (count < sizeof(buffer)) {
            if (std::ferror(file)) readOkay = false;
            break;
        }
    }
    std::fclose(file);
    if (!readOkay) return false;

    std::unordered_map<int32_t, CatalogEntry> metadata;
    for (const CatalogEntry& entry : entries_) {
        if (entry.type == EntityType::Object && entry.source == "samp_local")
            metadata[entry.modelId] = entry;
    }

    std::vector<CatalogEntry> ideEntries;
    std::unordered_set<int32_t> seenIds;
    std::istringstream input(content);
    std::string line;
    std::string section;
    size_t rejectedIds = 0;
    while (std::getline(input, line)) {
        std::string clean = Trim(line);
        if (clean.size() >= 3 &&
            static_cast<unsigned char>(clean[0]) == 0xEF &&
            static_cast<unsigned char>(clean[1]) == 0xBB &&
            static_cast<unsigned char>(clean[2]) == 0xBF) {
            clean.erase(0, 3);
            clean = Trim(clean);
        }
        if (clean.empty() || clean[0] == '#') continue;
        const std::string lower = ToLower(clean);
        if (lower == "objs" || lower == "tobj" || lower == "anim" ||
            lower == "cars" || lower == "peds" || lower == "weap" ||
            lower == "hier" || lower == "2dfx") {
            section = lower;
            continue;
        }
        if (lower == "end") { section.clear(); continue; }
        if (section != "objs" && section != "tobj") continue;
        const std::vector<std::string> fields = ParseCsvFields(line);
        if (fields.size() < 3) continue;
        long parsedId = 0;
        if (!ParseModelId(fields[0], 0, 19999, parsedId)) { ++rejectedIds; continue; }
        const int32_t modelId = static_cast<int32_t>(parsedId);
        const std::string modelName = fields[1];
        if (modelName.empty() || !seenIds.insert(modelId).second) continue;

        CatalogEntry entry;
        const auto existing = metadata.find(modelId);
        if (existing != metadata.end()) {
            entry = existing->second;
            entry.modelName = modelName;
            if (entry.name.empty()) entry.name = modelName;
            if (entry.category.empty() || entry.category == "Uncategorized")
                entry.category = section == "tobj" ? "SA-MP / Time Objects" : "SA-MP / Objects";
        } else {
            entry.type = EntityType::Object;
            entry.modelId = modelId;
            entry.name = modelName;
            entry.category = section == "tobj" ? "SA-MP / Time Objects" : "SA-MP / Objects";
            entry.source = "samp_local";
            entry.vehicleClass = VehicleClass::Land;
            entry.modelName = modelName;
        }
        entry.type = EntityType::Object;
        entry.modelId = modelId;
        entry.source = "samp_local";
        entry.vehicleClass = VehicleClass::Land;
        ideEntries.push_back(std::move(entry));
    }
    if (ideEntries.empty()) {
        std::fprintf(stderr, "DamzMapEditor: SA-MP IDE contained no valid objs/tobj entries (%zu invalid IDs).\n",
                     rejectedIds);
        return false;
    }
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
        [](const CatalogEntry& entry) {
            return entry.type == EntityType::Object && entry.source == "samp_local";
        }), entries_.end());
    entries_.insert(entries_.end(),
                    std::make_move_iterator(ideEntries.begin()),
                    std::make_move_iterator(ideEntries.end()));
    return true;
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
