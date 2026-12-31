#include "catalog.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <set>
#include <unistd.h>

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
          "load bundled stock object categories");

    const auto all = catalog.Filter(0, "");
    Check(all.size() == catalog.All().size(), "empty query returns the full built-in catalog");

    const auto objects = catalog.Filter(1, "");
    const auto actors = catalog.Filter(2, "");
    const auto vehicles = catalog.Filter(3, "");
    Check(objects.size() == 14309, "complete stock object catalog has 14,309 unique model IDs");
    Check(actors.size() == 299, "complete stock PEDS.IDE catalog has 299 model IDs");
    Check(vehicles.size() == 212, "complete stock vehicle catalog has 212 model IDs");
    Check(!objects.empty() && !actors.empty() && !vehicles.empty(),
          "all three entity categories are present after loading the stock data");

    std::set<int32_t> actorIds;
    for (const CatalogEntry& entry : actors) {
        Check(entry.type == EntityType::Actor && entry.source == "sa_stock",
              "stock ped catalog contains stock actor rows only");
        Check(entry.pedType >= 0 && entry.pedType <= 31,
              "ped type metadata is present and within GTA's ePedType range");
        Check(actorIds.insert(entry.modelId).second, "stock ped model IDs are unique");
    }
    Check(actorIds.count(0) == 1 && actorIds.count(299) == 1,
          "stock ped catalog includes CJ and Claude endpoints");
    int maleActors = 0;
    int femaleActors = 0;
    int specialActors = 0;
    bool foundFemaleWfyri = false;
    bool foundSpecialMaccer = false;
    for (const CatalogEntry& entry : actors) {
        switch (GetActorGenderCategory(entry)) {
            case ActorGenderCategory::Male: ++maleActors; break;
            case ActorGenderCategory::Female:
                ++femaleActors;
                if (entry.modelId == 91) foundFemaleWfyri = true;
                break;
            case ActorGenderCategory::Special:
                ++specialActors;
                if (entry.modelId == 2) foundSpecialMaccer = true;
                break;
        }
    }
    Check(maleActors == 217 && femaleActors == 79 && specialActors == 3,
          "all 299 stock actors are partitioned into male, female, and special groups");
    Check(foundFemaleWfyri && foundSpecialMaccer,
          "WFYRI is female and Maccer is special");
    Check(actorIds.count(74) == 0,
          "undefined PEDS.IDE model ID 74 is not fabricated");
    for (int32_t id = 0; id <= 299; ++id) {
        if (id == 74) continue;
        Check(actorIds.count(id) == 1,
              "every defined PEDS.IDE model ID is present exactly once");
    }

    std::set<int32_t> vehicleIds;
    for (const CatalogEntry& entry : vehicles) {
        Check(entry.type == EntityType::Vehicle && IsAllowedVehicleClass(entry.vehicleClass),
              "all stock vehicle classes are available");
        Check(vehicleIds.insert(entry.modelId).second, "stock vehicle IDs are unique");
        Check(entry.modelId >= 400 && entry.modelId <= 611,
              "stock vehicle IDs remain in the GTA SA range 400-611");
    }
    Check(vehicleIds.size() == 212 && *vehicleIds.begin() == 400 && *vehicleIds.rbegin() == 611,
          "all 212 stock vehicle IDs are represented");

    for (const CatalogEntry& entry : vehicles) {
        Check(entry.type == EntityType::Vehicle && IsAllowedVehicleClass(entry.vehicleClass),
              "all stock vehicle classes are available");
    }

    const auto byName = catalog.Filter(3, "infernus");
    Check(byName.size() == 1 && byName[0].modelId == 411,
          "catalog search is case-insensitive");
    const auto byId = catalog.Filter(3, "596");
    Check(byId.size() == 1 && byId[0].modelName == "copcarla",
          "catalog search matches model IDs");

    char path[] = "/tmp/damz-catalog-XXXXXX";
    const int fd = ::mkstemp(path);
    Check(fd >= 0, "create temporary custom catalog");
    ::close(fd);
    {
        std::ofstream csv(path);
        csv << "vehicle,400,Landstalker,Off Road,sa_stock,land\n";
        csv << "vehicle,452,Speeder,Boat,samp_local,boat\n";
        csv << "vehicle,593,Dodo,Plane,samp_local,plane\n";
        csv << "vehicle,487,Maverick,Heli,samp_local,heli\n";
        csv << "object,19000,SA-MP Test Object,Custom,samp_local,land\n";
        csv << "object,18631,No Model File,SA-MP / Internal,samp_local,land,NoModelFile\n";
    }

    Check(catalog.LoadCustomCatalogFile(path), "load valid custom catalog entries");
    std::remove(path);

    const auto allAfterCustom = catalog.Filter(0, "");
    const auto vehicleAfterCustom = catalog.Filter(3, "");
    bool foundSampObject = false;
    bool foundNoModelFile = false;
    bool foundBoat = false;
    bool foundPlane = false;
    bool foundHeli = false;
    for (const CatalogEntry& entry : allAfterCustom) {
        if (entry.name == "SA-MP Test Object" && entry.source == "samp_local") foundSampObject = true;
        if (entry.modelId == 18631 || entry.name == "No Model File" ||
            entry.modelName == "NoModelFile") foundNoModelFile = true;
        if (entry.name == "Speeder") foundBoat = true;
        if (entry.name == "Dodo") foundPlane = true;
        if (entry.name == "Maverick") foundHeli = true;
    }
    Check(foundSampObject, "custom samp_local objects are supported");
    Check(!foundNoModelFile, "SA-MP NoModelFile sentinel is excluded from the spawn catalog");
    Check(foundBoat && foundPlane && foundHeli,
          "custom boat, plane, and heli vehicles are included");
    Check(vehicleAfterCustom.size() == vehicles.size() + 4,
          "all custom vehicle classes are added to the vehicle filter");
    Check(vehicles.size() == 212, "all 212 stock vehicle IDE entries (IDs 400-611) are present");
    std::set<int32_t> uniqueVehicleIds;
    for (const CatalogEntry& entry : vehicles) {
        Check(uniqueVehicleIds.insert(entry.modelId).second,
              "stock vehicle model IDs are unique");
    }

    Check(actors.size() == 299, "all 299 defined stock ped IDE entries (IDs 0-299, excluding undefined ID 74) are present");
    std::set<int32_t> uniqueActorIds;
    for (const CatalogEntry& entry : actors) {
        Check(entry.type == EntityType::Actor && !entry.modelName.empty() && entry.pedType >= 0 && entry.pedType <= 31,
              "stock ped entries include a model identifier");
        Check(uniqueActorIds.insert(entry.modelId).second,
              "stock ped model IDs are unique");
    }
    const auto pedSearch = catalog.Filter(2, "bfyst");
    Check(!pedSearch.empty() && std::any_of(pedSearch.begin(), pedSearch.end(),
              [](const CatalogEntry& entry) { return entry.modelId == 13; }),
          "ped search matches the original model/DFF identifier");
    const auto copPed = catalog.Filter(2, "280");
    Check(copPed.size() == 1 && copPed[0].pedType == 6,
          "police ped keeps the COP population type");
    const auto firePed = catalog.Filter(2, "277");
    Check(firePed.size() == 1 && firePed[0].pedType == 19,
          "firefighter ped keeps the FIREMAN population type");
    const auto pedCategories = catalog.Categories(2);
    Check(pedCategories.size() >= 6,
          "ped catalog is separated into civilian, police, gang, and emergency categories");


    // Full stock GTA SA placeable-object catalog: one row per unique model ID.
    EntityCatalog stockObjects;
    stockObjects.LoadBuiltInDefaults();
    Check(stockObjects.LoadCustomCatalogFile("catalog/gta_sa_objects.csv"),
          "load the bundled GTA SA object catalog");
    const auto allStockObjects = stockObjects.Filter(1, "");
    Check(allStockObjects.size() >= 14000,
          "stock object catalog includes the MTA browser and retail IDE model definitions");

    std::set<int32_t> uniqueObjectIds;
    for (const CatalogEntry& entry : allStockObjects) {
        Check(entry.type == EntityType::Object &&
                  (entry.source == "sa_stock" || entry.source.rfind("gta_sa_ide_", 0) == 0),
              "bundled object catalog contains only stock MTA/retail IDE entries");
        Check(!entry.category.empty() && !entry.modelName.empty(),
              "stock object entries include category and model identifier");
        Check(uniqueObjectIds.insert(entry.modelId).second,
              "stock object model IDs are unique");
    }
    Check(stockObjects.Categories(1).size() >= 45,
          "object catalog is separated into many distinct categories");
    const auto modelSearch = stockObjects.Filter(1, "trafficcone");
    Check(!modelSearch.empty(),
          "search matches the original model/DFF identifier");

    // Regression: numeric queries in the SA-MP browser must resolve both
    // stock and retail IDE object IDs, including the sign pair reported by
    // the Android picker test.
    const auto model3553 = stockObjects.Filter(1, "3553");
    Check(model3553.size() == 1 &&
              model3553[0].modelId == 3553 &&
              model3553[0].modelName == "lodagesign04" &&
              model3553[0].source == "gta_sa_ide_objs",
          "numeric search finds retail IDE object model 3553");
    const auto model3554 = stockObjects.Filter(1, "3554");
    Check(model3554.size() == 1 &&
              model3554[0].modelId == 3554 &&
              model3554[0].modelName == "visagesign04" &&
              model3554[0].source == "sa_stock",
          "numeric search finds stock object model 3554");
    const auto model3554ByName = stockObjects.Filter(1, "visagesign04");
    Check(model3554ByName.size() == 1 && model3554ByName[0].modelId == 3554,
          "the 3554 object remains searchable by its DFF name");
    const auto categorySearch = stockObjects.Filter(1, "", "Transportation / Roads & Bridges & Tunnels");
    Check(!categorySearch.empty(),
          "category filter returns only entries from the selected group");

    // A supplied SA-MP catalog row must override the stock row for the same
    // model ID, otherwise the picker would show duplicate choices for one ID.
    EntityCatalog overrideCatalog;
    overrideCatalog.LoadBuiltInDefaults();
    Check(overrideCatalog.LoadCustomCatalogFile("catalog/gta_sa_objects.csv"),
          "load stock catalog for SA-MP override test");
    const auto firstObject = std::find_if(overrideCatalog.All().begin(),
                                          overrideCatalog.All().end(),
        [](const CatalogEntry& entry) { return entry.type == EntityType::Object; });
    Check(firstObject != overrideCatalog.All().end(), "stock object exists for override test");
    const int32_t overrideId = firstObject->modelId;
    const std::string overrideCsv = "object," + std::to_string(overrideId) +
        ",SA-MP Override,SA-MP / Imported,samp_local,land,SAMPOverride,";
    Check(overrideCatalog.LoadCatalogText(overrideCsv),
          "load SA-MP object row over stock model ID");
    size_t overrideMatches = 0;
    bool overrideSourceFound = false;
    for (const CatalogEntry& entry : overrideCatalog.All()) {
        if (entry.type == EntityType::Object && entry.modelId == overrideId) {
            ++overrideMatches;
            overrideSourceFound = entry.source == "samp_local";
        }
    }
    Check(overrideMatches == 1 && overrideSourceFound,
          "SA-MP row replaces the stock catalog row for the same model ID");

    // Import many SA-MP overrides at once. Each row must replace its stock
    // model in-place without creating duplicates or repeatedly moving the
    // entire 14k-entry catalog.
    const size_t objectCountBeforeBulk = static_cast<size_t>(std::count_if(
        overrideCatalog.All().begin(), overrideCatalog.All().end(),
        [](const CatalogEntry& entry) { return entry.type == EntityType::Object; }));
    std::string bulkOverrides;
    std::set<int32_t> bulkIds;
    const size_t bulkCount = std::min<size_t>(1200, allStockObjects.size());
    for (size_t i = 0; i < bulkCount; ++i) {
        const int32_t id = allStockObjects[i].modelId;
        bulkIds.insert(id);
        bulkOverrides += "object," + std::to_string(id) +
            ",SA-MP Bulk Override " + std::to_string(i) +
            ",SA-MP / Bulk,samp_local,land,BulkOverride" +
            std::to_string(i) + "\n";
    }
    Check(overrideCatalog.LoadCatalogText(bulkOverrides),
          "load a large batch of SA-MP object overrides");
    const size_t objectCountAfterBulk = static_cast<size_t>(std::count_if(
        overrideCatalog.All().begin(), overrideCatalog.All().end(),
        [](const CatalogEntry& entry) { return entry.type == EntityType::Object; }));
    Check(objectCountAfterBulk == objectCountBeforeBulk,
          "bulk SA-MP overrides replace stock rows without increasing catalog size");
    for (int32_t id : bulkIds) {
        size_t matches = 0;
        bool isSamp = false;
        for (const CatalogEntry& entry : overrideCatalog.All()) {
            if (entry.type == EntityType::Object && entry.modelId == id) {
                ++matches;
                isSamp = entry.source == "samp_local";
            }
        }
        Check(matches == 1 && isSamp,
              "each bulk SA-MP model replaces exactly one stock object row");
    }

    std::cout << "catalog_tests: PASS\n";
    return 0;
}
