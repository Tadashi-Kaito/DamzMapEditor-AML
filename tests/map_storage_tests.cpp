#include "map_storage.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>
using namespace damz::mapedit;
namespace {
void Check(bool condition, const char* message) {
    if (!condition) { std::cerr << "FAILED: " << message << '\n'; std::exit(1); }
}
MapEntity MakeEntity(int slot, uint64_t uid, EntityType type, int modelId) {
    MapEntity entity;
    entity.key = { slot, uid };
    entity.type = type;
    entity.modelId = modelId;
    entity.label = "Entity";
    entity.source = "sa_stock";
    entity.pos = { 1.25f, -2.5f, 3.75f };
    entity.rot = { 0.0f, 90.0f, -45.0f };
    entity.scale = 1.25f;
    return entity;
}
}
int main() {
    char tempRoot[] = "/tmp/damz-map-storage-XXXXXX";
    char* root = ::mkdtemp(tempRoot);
    Check(root != nullptr, "create temporary test directory");
    const std::string mapsDir = std::string(root) + "/maps";
    Check(::mkdir(mapsDir.c_str(), 0775) == 0, "create maps directory");
    std::unordered_map<EntityKey, int, EntityKeyHash> keyCheck;
    keyCheck[{1, 7}] = 1;
    keyCheck[{1, (1ULL << 32) | 7ULL}] = 2;
    keyCheck[{2, 7}] = 3;
    Check(keyCheck.size() == 3, "entity keys preserve full 64-bit UID and owner slot");

    std::vector<MapEntity> source;
    MapEntity object = MakeEntity(1, 7, EntityType::Object, 1225);
    object.label = "Barrel \"A\"\\Lane\nTab\tText";
    source.push_back(object);
    MapEntity actor = MakeEntity(1, (1ULL << 32) + 8ULL, EntityType::Actor, 280);
    actor.anim.dict = "cop";
    actor.anim.name = "ARREST_IDLE";
    actor.anim.loop = false;
    source.push_back(actor);
    source.push_back(MakeEntity(2, 9, EntityType::Vehicle, 411));
    std::string error;
    Check(SaveSlotAtomic(mapsDir, 1, source, &error), "atomic save slot 1");
    Check(::access((MakeSlotPath(mapsDir, 1) + ".tmp").c_str(), F_OK) != 0, "tmp file is renamed");
    Check(SaveSlotAtomic(mapsDir, 2, source, &error), "atomic save slot 2");
    std::vector<MapEntity> loaded;
    loaded.push_back(MakeEntity(1, 99, EntityType::Object, 1238));
    loaded.push_back(MakeEntity(3, 100, EntityType::Object, 1422));
    uint64_t nextUid = 1;
    Check(LoadSlotIntoWorld(mapsDir, 1, loaded, &nextUid, &error), "load slot 1");
    Check(loaded.size() == 3, "slot load replaces only its own slot");
    Check(loaded[0].key.ownerSlot == 3 && loaded[1].key.uid == 7 &&
          loaded[2].key.uid == (1ULL << 32) + 8ULL && loaded[2].type == EntityType::Actor,
          "slot and unique IDs are preserved");
    Check(loaded[1].label == object.label, "escaped strings round-trip");
    Check(loaded[2].anim.dict == "cop" && loaded[2].anim.name == "ARREST_IDLE" &&
          !loaded[2].anim.loop, "actor animation metadata round-trips");
    Check(nextUid == (1ULL << 32) + 9ULL, "next UID advances without 64-bit precision loss");
    const size_t before = loaded.size();
    {
        std::ofstream broken(MakeSlotPath(mapsDir, 1), std::ios::binary | std::ios::trunc);
        broken << "{\"slot\":1,\"coord_space\":\"world\",\"entities\":[{\"uid\":7,\"type\":\"object\"}";
    }
    Check(!LoadSlotIntoWorld(mapsDir, 1, loaded, &nextUid, &error), "malformed JSON is rejected");
    Check(loaded.size() == before && loaded[0].key.ownerSlot == 3, "failed load preserves memory");
    {
        std::ofstream tmp(MakeSlotPath(mapsDir, 7) + ".tmp"); tmp << "{}";
        std::ofstream bak(MakeSlotPath(mapsDir, 8) + ".bak"); bak << "{}";
    }
    const auto slots = DiscoverSlotFiles(mapsDir);
    Check(slots.size() == 2 && slots[0] == 1 && slots[1] == 2, "temporary files are not listed");
    std::remove(MakeSlotPath(mapsDir, 1).c_str());
    std::remove(MakeSlotPath(mapsDir, 2).c_str());
    std::remove((MakeSlotPath(mapsDir, 7) + ".tmp").c_str());
    std::remove((MakeSlotPath(mapsDir, 8) + ".bak").c_str());
    ::rmdir(mapsDir.c_str());
    ::rmdir(root);
    std::cout << "map_storage_tests: PASS\n";
    return 0;
}
