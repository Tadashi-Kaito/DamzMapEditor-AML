#include "catalog.h"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <sys/stat.h>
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
          "load bundled stock object and vehicle catalogue");

    const auto all = catalog.Filter(0, "");
    const auto objects = catalog.Filter(1, "");
    const auto vehicles = catalog.Filter(2, "");
    Check(objects.size() == 14309, "all stock object entries remain available");
    Check(std::any_of(objects.begin(), objects.end(), [](const CatalogEntry& entry) {
              return entry.modelId == 1225;
          }), "stock fallback collision model 1225 exists in the embedded catalogue");
    Check(vehicles.size() == 212, "all stock vehicle entries remain available");
    Check(all.size() == 14521, "combined catalogue contains objects and vehicles only");
    Check(catalog.Filter(3, "").empty(), "stock object catalogue has no SA-MP-only entries");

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
        "vehicle,411,Test Vehicle,Cars,sa_stock,land,infernus,car\n"
        "object,-2000,SA-MP Wall,SA-MP Custom,samp_local,land,wallzzz,wall,19379,wallzzz.dff,wallzzz.txd\n"
        "object,19164,GTA SA Map 1,SA-MP Objects,samp_local,land,gtasamap1,gtasamap,19379,gtasamap1.dff,gtamap.txd\n"
        "object,-2002,Auto Base,SA-MP Custom,samp_local,land,auto_base,auto,,auto_base.dff,auto_base.txd\n"
        "object,-30001,Out Of Range,SA-MP Custom,samp_local,land,bad,bad,19379,bad.dff,bad.txd\n"
        "object,20000,Invalid Positive ID,SA-MP Objects,samp_local,land,bad,bad,19379,bad.dff,bad.txd\n"
        "object,-2001,Unsafe Path,SA-MP Custom,samp_local,land,bad,bad,19379,../bad.dff,bad.txd\n";
    Check(custom.LoadCatalogText(csv), "custom catalogue accepts supported rows");
    Check(custom.Filter(0, "").size() == 2 &&
          custom.Filter(1, "").size() == 1 &&
          custom.Filter(2, "").size() == 1 &&
          custom.Filter(3, "").size() == 3,
          "stock filters exclude SA-MP objects while the dedicated SA-MP filter retains them");
    const auto samp = custom.Filter(3, "wallzzz");
    Check(samp.size() == 1 && samp[0].modelId == -2000 &&
          samp[0].source == "samp_local" && samp[0].baseModelId == 19379 &&
          samp[0].dffFile == "wallzzz.dff" && samp[0].txdFile == "wallzzz.txd",
          "SA-MP virtual object manifest preserves negative ID, base ID and asset files");
    const auto defaultBase = custom.Filter(3, "Auto Base");
    Check(defaultBase.size() == 1 && defaultBase[0].baseModelId == 1225,
          "SA-MP rows without a base ID receive the verified stock fallback");
    const auto gtastuffSamp = custom.Filter(3, "19164");
    Check(gtastuffSamp.size() == 1 && gtastuffSamp[0].name == "GTA SA Map 1" &&
          gtastuffSamp[0].baseModelId == 19379 &&
          gtastuffSamp[0].dffFile == "gtasamap1.dff" &&
          gtastuffSamp[0].txdFile == "gtamap.txd",
          "positive GTAStuff-style SA-MP IDs preserve DFF/TXD and collision base metadata");
    const auto sampCategories = custom.Categories(3);
    Check(sampCategories.size() == 2 &&
          std::find(sampCategories.begin(), sampCategories.end(), "SA-MP Custom") != sampCategories.end() &&
          std::find(sampCategories.begin(), sampCategories.end(), "SA-MP Objects") != sampCategories.end(),
          "SA-MP objects retain their separate assigned categories");
    Check(custom.Filter(1, "wallzzz").empty(),
          "SA-MP custom models do not leak into the stock GTA SA object tab");
    Check(custom.Filter(3, "-30001").empty() && custom.Filter(3, "-2001").empty() &&
          custom.Filter(3, "20000").empty(),
          "SA-MP virtual and positive database ID ranges plus asset filenames are validated");

    char sampRootTemplate[] = "/tmp/damz-samp-catalog-XXXXXX";
    char* sampRootRaw = ::mkdtemp(sampRootTemplate);
    Check(sampRootRaw != nullptr, "create temporary SA-MP asset directory");
    const std::string sampRoot = sampRootRaw;
    const std::string modelsDir = sampRoot + "/models";
    const std::string texturesDir = sampRoot + "/textures";
    Check(::mkdir(modelsDir.c_str(), 0775) == 0 &&
          ::mkdir(texturesDir.c_str(), 0775) == 0,
          "create temporary SA-MP models and textures folders");
    {
        std::ofstream dff(modelsDir + "/wallzzz.dff", std::ios::binary);
        dff << "dff";
        std::ofstream txd(texturesDir + "/wallzzz.txd", std::ios::binary);
        txd << "txd";
        std::ofstream sampDff(modelsDir + "/gtasamap1.dff", std::ios::binary);
        sampDff << "dff";
        std::ofstream sampTxd(texturesDir + "/gtamap.txd", std::ios::binary);
        sampTxd << "txd";
        std::ofstream autoDff(modelsDir + "/auto_dock.dff", std::ios::binary);
        autoDff << "dff";
        std::ofstream autoTxd(texturesDir + "/auto_dock.txd", std::ios::binary);
        autoTxd << "txd";
        std::ofstream orphanDff(modelsDir + "/orphan.dff", std::ios::binary);
        orphanDff << "dff";
        std::ofstream manifest(sampRoot + "/objects.csv");
        manifest << "object,-2000,Wall,SA-MP Custom,samp_local,land,wall,wall,19379,wallzzz.dff,wallzzz.txd\n"
                 << "object,19164,Map 1,SA-MP Objects,samp_local,land,gtasamap1,gtasamap,19379,gtasamap1.dff,gtamap.txd\n"
                 << "object,-2001,Missing,SA-MP Custom,samp_local,land,missing,missing,19379,missing.dff,missing.txd\n";
    }
    EntityCatalog sampManifest;
    Check(sampManifest.LoadSampObjectManifest(sampRoot + "/objects.csv",
                                               modelsDir, texturesDir),
          "load SA-MP manifest when its DFF and TXD assets exist");
    const auto availableSampObjects = sampManifest.Filter(3, "");
    Check(availableSampObjects.size() == 3 &&
          std::any_of(availableSampObjects.begin(), availableSampObjects.end(),
              [](const CatalogEntry& entry) { return entry.modelId == -2000; }) &&
          std::any_of(availableSampObjects.begin(), availableSampObjects.end(),
              [](const CatalogEntry& entry) { return entry.modelId == 19164; }) &&
          std::any_of(availableSampObjects.begin(), availableSampObjects.end(),
              [](const CatalogEntry& entry) {
                  return entry.name == "auto_dock" && entry.source == "samp_local" &&
                         entry.baseModelId == 1225 && entry.dffFile == "auto_dock.dff" &&
                         entry.txdFile == "auto_dock.txd";
              }),
          "manifest entries and automatically discovered matching DFF/TXD pairs are listed; orphan DFFs remain hidden");
    EntityCatalog repeatedScan;
    Check(repeatedScan.LoadSampObjectManifest(sampRoot + "/objects.csv", modelsDir, texturesDir),
          "repeat SA-MP asset discovery");
    const auto repeatedAuto = repeatedScan.Filter(3, "auto_dock");
    const auto firstAuto = sampManifest.Filter(3, "auto_dock");
    Check(firstAuto.size() == 1 && repeatedAuto.size() == 1 &&
          firstAuto[0].modelId == repeatedAuto[0].modelId,
          "automatically discovered virtual model IDs are stable between launches");
    const auto loadedSampCategories = sampManifest.Categories(3);
    Check(loadedSampCategories.size() == 2 &&
          std::find(loadedSampCategories.begin(), loadedSampCategories.end(), "SA-MP Custom") != loadedSampCategories.end() &&
          std::find(loadedSampCategories.begin(), loadedSampCategories.end(), "SA-MP Objects") != loadedSampCategories.end(),
          "loaded positive and virtual SA-MP object categories are available to the dedicated menu");
    ::unlink((modelsDir + "/wallzzz.dff").c_str());
    ::unlink((texturesDir + "/wallzzz.txd").c_str());
    ::unlink((modelsDir + "/gtasamap1.dff").c_str());
    ::unlink((texturesDir + "/gtamap.txd").c_str());
    ::unlink((modelsDir + "/auto_dock.dff").c_str());
    ::unlink((texturesDir + "/auto_dock.txd").c_str());
    ::unlink((modelsDir + "/orphan.dff").c_str());
    ::unlink((sampRoot + "/objects.csv").c_str());
    ::rmdir(modelsDir.c_str());
    ::rmdir(texturesDir.c_str());
    ::rmdir(sampRoot.c_str());

    std::cout << "catalog_tests: PASS\n";
    return 0;
}
