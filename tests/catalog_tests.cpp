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
        "object,1234,Test Object,Props,sa_stock,land,test_object,prop\\n"
        "actor,280,Old Ped,Ped,sa_stock,land,cop,cop,6\\n"
        "vehicle,411,Test Vehicle,Cars,sa_stock,land,infernus,car\\n"
        "object,-2000,SA-MP Wall,SA-MP Custom,samp_local,land,wallzzz,wall,19379,wallzzz.dff,wallzzz.txd\\n"
        "object,-30001,Out Of Range,SA-MP Custom,samp_local,land,bad,bad,19379,bad.dff,bad.txd\\n"
        "object,-2001,Unsafe Path,SA-MP Custom,samp_local,land,bad,bad,19379,../bad.dff,bad.txd\\n";
    Check(custom.LoadCatalogText(csv), "custom catalogue accepts supported rows");
    Check(custom.Filter(0, "").size() == 2 &&
          custom.Filter(1, "").size() == 1 &&
          custom.Filter(2, "").size() == 1,
          "legacy actor rows are ignored while object/vehicle rows remain available");
    const auto samp = custom.Filter(1, "wallzzz");
    Check(samp.size() == 1 && samp[0].modelId == -2000 &&
          samp[0].source == "samp_local" && samp[0].baseModelId == 19379 &&
          samp[0].dffFile == "wallzzz.dff" && samp[0].txdFile == "wallzzz.txd",
          "SA-MP virtual object manifest preserves negative ID, base ID and asset files");
    Check(custom.Filter(1, "-30001").empty() && custom.Filter(1, "-2001").empty(),
          "SA-MP virtual object ID range and asset filenames are validated");

    std::cout << "catalog_tests: PASS\n";
    return 0;
}
