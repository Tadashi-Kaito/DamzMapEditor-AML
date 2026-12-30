#include "catalog.h"
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <set>
#include <string>

using namespace damz::mapedit;

namespace {
void Check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        std::exit(1);
    }
}
}

int main() {
    EntityCatalog catalog;
    catalog.LoadBuiltInDefaults();
    Check(catalog.LoadCustomCatalogFile("catalog/gta_sa_objects.csv"),
          "load bundled stock object and vehicle catalogue");

    const auto all = catalog.Filter(0, "");
    const auto objects = catalog.Filter(1, "");
    const auto vehicles = catalog.Filter(2, "");
    Check(objects.size() == 14309, "all stock object entries remain available");
    Check(vehicles.size() == 212, "all stock vehicle entries remain available");
    Check(all.size() == 14521, "combined catalogue contains objects and vehicles only");
    Check(catalog.Filter(3, "").empty(), "obsolete actor filter has no entries");

    std::set<int32_t> objectIds;
    for (const CatalogEntry& entry : objects) {
        Check(entry.type == EntityType::Object, "object filter returns objects only");
        Check(!entry.name.empty() && !entry.category.empty() && !entry.modelName.empty(),
              "object metadata remains intact");
        Check(objectIds.insert(entry.modelId).second, "object model IDs remain unique");
    }
    Check(catalog.Categories(1).size() >= 45, "object categories remain available");

    std::set<int32_t> vehicleIds;
    for (const CatalogEntry& entry : vehicles) {
        Check(entry.type == EntityType::Vehicle, "vehicle filter returns vehicles only");
        Check(!entry.name.empty() && !entry.category.empty() && !entry.modelName.empty(),
              "vehicle metadata remains intact");
        Check(IsAllowedVehicleClass(entry.vehicleClass), "vehicle class filtering remains valid");
        Check(vehicleIds.insert(entry.modelId).second, "vehicle model IDs remain unique");
    }
    Check(!catalog.Categories(2).empty(), "vehicle categories remain available");
    Check(!catalog.Filter(1, "trafficcone").empty(), "object model search works");
    Check(!catalog.Filter(1, "", "Transportation / Roads & Bridges & Tunnels").empty(),
          "object category search works");
    const auto infernus = catalog.Filter(2, "infernus");
    Check(!infernus.empty() && std::all_of(infernus.begin(), infernus.end(),
          [](const CatalogEntry& entry) { return entry.type == EntityType::Vehicle; }),
          "vehicle search works");

    EntityCatalog custom;
    const std::string csv =
        "object,1234,Test Object,Props,sa_stock,land,test_object,prop\n"
        "actor,280,Old Ped,Ped,sa_stock,land,cop,cop,6\n"
        "vehicle,411,Test Vehicle,Cars,sa_stock,land,infernus,car\n";
    Check(custom.LoadCatalogText(csv), "custom catalogue accepts supported rows");
    Check(custom.Filter(0, "").size() == 2 &&
          custom.Filter(1, "").size() == 1 &&
          custom.Filter(2, "").size() == 1,
          "legacy actor rows are ignored while object/vehicle rows remain available");

    std::cout << "catalog_tests: PASS\n";
    return 0;
}
