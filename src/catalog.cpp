#include "catalog.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <sstream>

namespace damz::mapedit {
namespace {

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

bool ContainsCaseInsensitive(const std::string& hay, const std::string& needleLower) {
    if (needleLower.empty()) return true;
    return ToLower(hay).find(needleLower) != std::string::npos;
}

VehicleClass ParseVehicleClass(const std::string& s) {
    const std::string lower = ToLower(s);
    if (lower == "boat") return VehicleClass::Boat;
    if (lower == "plane") return VehicleClass::Plane;
    if (lower == "heli" || lower == "helicopter") return VehicleClass::Heli;
    return VehicleClass::Land;
}

} // namespace

void EntityCatalog::LoadBuiltInDefaults() {
    entries_.clear();

    // Starter GTA SA stock objects (sa_stock; extensible for samp_local)
    entries_.push_back({ EntityType::Object, 1225, "Explosive Barrel", "Props", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Object, 1238, "Traffic Cone", "Road", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Object, 1422, "Road Barrier", "Road", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Object, 1425, "Detour Sign", "Road", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Object, 1632, "Stunt Ramp", "Stunt", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Object, 3279, "Watch Tower", "Structure", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Object, 980,  "Airport Gate", "Structure", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Object, 1215, "Bollard Light", "Props", "sa_stock", VehicleClass::Land });

    // Starter actors (peds with optional animation metadata)
    entries_.push_back({ EntityType::Actor, 0,   "CJ (player)", "Ped", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Actor, 280, "LSPD Officer", "Police", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Actor, 287, "Army Soldier", "Military", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Actor, 105, "Grove Street", "Gang", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Actor, 17,  "Business Suit", "Civilian", "sa_stock", VehicleClass::Land });

    // Starter vehicles (all classes: Land, Boat, Plane, Heli)
    entries_.push_back({ EntityType::Vehicle, 411, "Infernus", "Sports", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Vehicle, 560, "Sultan", "Sedan", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Vehicle, 596, "Police LS", "Emergency", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Vehicle, 522, "NRG-500", "Bike", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Vehicle, 422, "Bobcat", "Utility", "sa_stock", VehicleClass::Land });
    entries_.push_back({ EntityType::Vehicle, 452, "Speeder", "Boat", "sa_stock", VehicleClass::Boat });
    entries_.push_back({ EntityType::Vehicle, 473, "Dinghy", "Boat", "sa_stock", VehicleClass::Boat });
    entries_.push_back({ EntityType::Vehicle, 593, "Dodo", "Plane", "sa_stock", VehicleClass::Plane });
    entries_.push_back({ EntityType::Vehicle, 520, "Hydra", "Plane", "sa_stock", VehicleClass::Plane });
    entries_.push_back({ EntityType::Vehicle, 487, "Maverick", "Heli", "sa_stock", VehicleClass::Heli });
}

bool EntityCatalog::LoadCustomCatalogFile(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;

    std::string content;
    char buf[1024];
    while (size_t n = std::fread(buf, 1, sizeof(buf), f)) {
        content.append(buf, n);
    }
    std::fclose(f);

    // Lightweight CSV format: type,modelId,name,category,source,vehicleClass
    std::istringstream iss(content);
    std::string line;
    size_t added = 0;
    while (std::getline(iss, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ls(line);
        std::string typeStr, idStr, name, category, source, vClassStr;
        if (!std::getline(ls, typeStr, ',') ||
            !std::getline(ls, idStr, ',') ||
            !std::getline(ls, name, ',')) {
            continue;
        }
        std::getline(ls, category, ',');
        std::getline(ls, source, ',');
        std::getline(ls, vClassStr, ',');

        const EntityType type = EntityTypeFromString(ToLower(typeStr));
        const VehicleClass vClass = ParseVehicleClass(vClassStr);

        CatalogEntry entry;
        entry.type = type;
        entry.modelId = std::atoi(idStr.c_str());
        entry.name = name;
        entry.category = category.empty() ? "Custom" : category;
        entry.source = source.empty() ? "sa_stock" : source;
        entry.vehicleClass = vClass;
        entries_.push_back(entry);
        ++added;
    }
    return added > 0;
}

std::vector<CatalogEntry> EntityCatalog::Filter(int32_t typeFilter, const char* query) const {
    const std::string needle = query ? ToLower(query) : std::string();
    std::vector<CatalogEntry> result;
    result.reserve(entries_.size());

    for (const CatalogEntry& entry : entries_) {
        if (entry.type == EntityType::Vehicle && !IsAllowedVehicleClass(entry.vehicleClass)) {
            continue;
        }
        if (typeFilter == 1 && entry.type != EntityType::Object) continue;
        if (typeFilter == 2 && entry.type != EntityType::Actor) continue;
        if (typeFilter == 3 && entry.type != EntityType::Vehicle) continue;

        if (!needle.empty()) {
            const std::string idStr = std::to_string(entry.modelId);
            if (!ContainsCaseInsensitive(entry.name, needle) &&
                !ContainsCaseInsensitive(entry.category, needle) &&
                idStr.find(needle) == std::string::npos) {
                continue;
            }
        }
        result.push_back(entry);
    }
    return result;
}

} // namespace damz::mapedit
