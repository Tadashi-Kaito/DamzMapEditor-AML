#include "map_storage.h"
#include <cstdio>
#include <cmath>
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
    entity.axisScale = { 1.10f, 0.85f, 1.25f };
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

    MapEntity edited = MakeEntity(1, 70, EntityType::Vehicle, 411);
    edited.label = "Changed model";
    edited.source = "samp_local";
    edited.pos = { 90.0f, 80.0f, 70.0f };
    TransformBackup original;
    original.valid = true;
    original.key = edited.key;
    original.pos = { 1.0f, 2.0f, 3.0f };
    original.rot = { 10.0f, 20.0f, 30.0f };
    original.scale = 1.5f;
    original.axisScale = { 1.25f, 0.75f, 1.5f };
    original.type = EntityType::Object;
    original.modelId = 1225;
    original.label = "Original object";
    original.source = "sa_stock";
    Check(RestoreEntityFromBackup(edited, original),
          "cancel detects that the selected model changed");
    Check(edited.type == EntityType::Object && edited.modelId == 1225 &&
          edited.label == "Original object" && edited.source == "sa_stock" &&
          edited.pos.x == 1.0f && edited.pos.y == 2.0f && edited.pos.z == 3.0f &&
          edited.rot.x == 10.0f && edited.rot.y == 20.0f && edited.rot.z == 30.0f &&
          edited.scale == 1.5f &&
          edited.axisScale.x == 1.25f && edited.axisScale.y == 0.75f &&
          edited.axisScale.z == 1.5f,
          "cancel restores the original model identity and every transform axis");
    Check(!RestoreEntityFromBackup(edited, original),
          "restoring an unchanged model does not request an unnecessary respawn");

    EditorState slotState;
    SetSlotFlag(slotState.loadedSlots, 2, true);
    SetSlotFlag(slotState.loadedSlots, 2, true);
    SetSlotFlag(slotState.dirtySlots, 2, true);
    Check(IsSlotLoaded(slotState, 2) && IsSlotDirty(slotState, 2) &&
          slotState.loadedSlots.size() == 1,
          "loaded and dirty slot tracking is stable and idempotent");
    SetSlotFlag(slotState.dirtySlots, 2, false);
    SetSlotFlag(slotState.loadedSlots, 2, false);
    Check(!IsSlotLoaded(slotState, 2) && !IsSlotDirty(slotState, 2),
          "slot flags clear cleanly after save and unload");

    Check(PedTypeForPopulationAddPed(0) == 4 &&
          PedTypeForPopulationAddPed(1) == 4 &&
          PedTypeForPopulationAddPed(2) == 4 &&
          PedTypeForPopulationAddPed(3) == 4 &&
          PedTypeForPopulationAddPed(6) == 4 &&
          PedTypeForPopulationAddPed(21) == 4,
          "unsupported player, cop, and bum ped types use safe civilian construction");
    Check(PedTypeForPopulationAddPed(5) == 5 &&
          PedTypeForPopulationAddPed(7) == 7 &&
          PedTypeForPopulationAddPed(18) == 18 &&
          PedTypeForPopulationAddPed(19) == 19 &&
          PedTypeForPopulationAddPed(23) == 23 &&
          PedTypeForPopulationAddPed(31) == 31 &&
          PedTypeForPopulationAddPed(-1) == -1 &&
          PedTypeForPopulationAddPed(32) == -1,
          "supported ped types remain intact and invalid types are rejected");

    std::vector<MapEntity> source;
    MapEntity object = MakeEntity(1, 7, EntityType::Object, 1225);
    object.label = "Barrel \"A\"\\Lane\nTab\tText\b\f";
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

    std::vector<MapEntity> namedEntities;
    namedEntities.push_back(MakeEntity(3, 30, EntityType::Object, 1234));
    Check(SaveNamedSlotAtomic(mapsDir, 3, "Kota Bandung", namedEntities, &error),
          "create named mapping");
    const std::string namedPath = MakeNamedSlotPath(mapsDir, "Kota Bandung");
    Check(namedPath == mapsDir + "/Kota_Bandung.json", "spaces become safe filename underscores");
    Check(::access(namedPath.c_str(), F_OK) == 0, "named JSON file exists");
    Check(MappingNameExists(mapsDir, "kota_bandung"), "duplicate detection is case-insensitive");
    Check(SuggestAvailableMappingName(mapsDir, "Kota Bandung") == "Kota_Bandung (1)",
          "duplicate name gets next numeric suffix");
    Check(!SaveNamedSlotAtomic(mapsDir, 4, "Kota Bandung", namedEntities, &error),
          "duplicate named mapping cannot overwrite original");
    Check(SaveNamedSlotAtomic(mapsDir, 4, "Kota_Bandung (1)", namedEntities, &error),
          "create mapping with automatic suffix");
    const std::string longName(64, 'L');
    Check(SaveNamedSlotAtomic(mapsDir, 5, longName, namedEntities, &error),
          "create mapping with maximum-length name");
    const std::string longSuggestion = SuggestAvailableMappingName(mapsDir, longName);
    Check(longSuggestion.size() <= 64 &&
          longSuggestion.size() >= 4 &&
          longSuggestion.compare(longSuggestion.size() - 4, 4, " (1)") == 0,
          "numeric suffix fits maximum filename length");
    Check(SaveNamedSlotAtomic(mapsDir, 6, longSuggestion, namedEntities, &error),
          "create automatically suffixed maximum-length mapping");
    std::string namedFilename, displayName;
    Check(GetSlotFileInfo(mapsDir, 3, namedFilename, displayName), "read named slot metadata");
    Check(namedFilename == "Kota_Bandung.json" && displayName == "Kota_Bandung",
          "named slot metadata preserves mapping file and name");
    std::vector<MapEntity> namedLoaded;
    Check(LoadSlotIntoWorld(mapsDir, 3, namedLoaded, nullptr, &error),
          "load mapping by metadata slot");
    Check(namedLoaded.size() == 1 && namedLoaded[0].key.uid == 30,
          "named map entities round-trip");
    namedLoaded[0].pos.x = 99.0f;
    Check(SaveSlotAtomic(mapsDir, 3, namedLoaded, &error),
          "regular save updates original named file");
    size_t namedEntityCount = 0;
    Check(GetSlotEntityCount(mapsDir, 3, namedEntityCount, &error) &&
          namedEntityCount == 1,
          "read entity count from an unloaded named mapping file");
    Check(::access((MakeSlotPath(mapsDir, 3)).c_str(), F_OK) != 0,
          "saving named slot does not create legacy slot filename");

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
    Check(std::fabs(loaded[1].axisScale.x - 1.10f) < 0.0001f &&
          std::fabs(loaded[1].axisScale.y - 0.85f) < 0.0001f &&
          std::fabs(loaded[1].axisScale.z - 1.25f) < 0.0001f,
          "independent local-axis scale values round-trip");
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
        std::ofstream incomplete(MakeSlotPath(mapsDir, 9), std::ios::binary | std::ios::trunc);
        incomplete << R"json({"slot":9,"coord_space":"world","entities":[{"uid":1,"type":"object","pos":[0,0,0],"rot":[0,0,0]}]})json";
    }
    Check(!LoadSlotIntoWorld(mapsDir, 9, loaded, &nextUid, &error),
          "entity without model_id is rejected");
    Check(loaded.size() == before, "missing required entity field does not mutate loaded world");
    {
        std::ofstream invalidAnim(MakeSlotPath(mapsDir, 10), std::ios::binary | std::ios::trunc);
        invalidAnim << R"json({"slot":10,"coord_space":"world","entities":[{"uid":1,"type":"actor","model_id":280,"pos":[0,0,0],"rot":[0,0,0],"anim":{"dict":false}}]})json";
    }
    Check(!LoadSlotIntoWorld(mapsDir, 10, loaded, &nextUid, &error),
          "actor animation fields with wrong JSON types are rejected");
    {
        std::ofstream legacyScale(MakeSlotPath(mapsDir, 11), std::ios::binary | std::ios::trunc);
        legacyScale << R"json({"slot":11,"coord_space":"world","entities":[{"uid":1,"type":"object","model_id":1225,"pos":[0,0,0],"rot":[0,0,0]}]})json";
    }
    Check(LoadSlotIntoWorld(mapsDir, 11, loaded, &nextUid, &error),
          "older mapping entities without optional scale remain compatible");
    Check(loaded.back().scale == 1.0f, "missing legacy scale defaults to one");
    Check(loaded.back().axisScale.x == 1.0f &&
          loaded.back().axisScale.y == 1.0f &&
          loaded.back().axisScale.z == 1.0f,
          "missing legacy axis scale defaults to unchanged dimensions");
    UnloadSlotFromWorld(11, loaded);

    {
        std::ofstream legacyAnimations(MakeSlotPath(mapsDir, 15),
                                       std::ios::binary | std::ios::trunc);
        legacyAnimations << R"json({"slot":15,"coord_space":"world","entities":[
          {"uid":1,"type":"actor","model_id":280,"pos":[0,0,0],"rot":[0,0,0],
           "anim":{"dict":"stock","name":"0:148"}},
          {"uid":2,"type":"actor","model_id":280,"pos":[1,0,0],"rot":[0,0,0],
           "anim":{"dict":"stock","name":"0:150"}},
          {"uid":3,"type":"actor","model_id":280,"pos":[2,0,0],"rot":[0,0,0],
           "anim":{"dict":"stock","name":"0:148","loop":true}},
          {"uid":4,"type":"actor","model_id":280,"pos":[3,0,0],"rot":[0,0,0],
           "anim":{"dict":"stock","name":"0:150","loop":false}},
          {"uid":5,"type":"actor","model_id":280,"pos":[4,0,0],"rot":[0,0,0],
           "anim":{"dict":"stock","name":"0:150","loop":true}}
        ]})json";
    }
    std::vector<MapEntity> legacyAnimationsLoaded;
    Check(LoadSlotIntoWorld(mapsDir, 15, legacyAnimationsLoaded, nullptr, &error),
          "legacy stock actor animations without loop metadata remain compatible");
    Check(legacyAnimationsLoaded.size() == 5 &&
          !legacyAnimationsLoaded[0].anim.loop &&
          legacyAnimationsLoaded[1].anim.loop,
          "legacy one-shot transitions infer non-looping while stock idles remain looping");
    Check(!legacyAnimationsLoaded[2].anim.loop &&
          !legacyAnimationsLoaded[3].anim.loop &&
          legacyAnimationsLoaded[4].anim.loop,
          "known one-shots are normalized and explicit idle loop policies are preserved");
    UnloadSlotFromWorld(15, legacyAnimationsLoaded);
    std::remove(MakeSlotPath(mapsDir, 15).c_str());
    {
        std::ofstream unicodeMap(MakeSlotPath(mapsDir, 12), std::ios::binary | std::ios::trunc);
        unicodeMap << R"json({"slot":12,"coord_space":"world","entities":[{"uid":1,"type":"object","model_id":1225,"label":"\u0042andung","pos":[0,0,0],"rot":[0,0,0]}]})json";
    }
    Check(LoadSlotIntoWorld(mapsDir, 12, loaded, &nextUid, &error),
          "valid Unicode JSON escapes are accepted");
    Check(loaded.back().label == "Bandung", "Unicode JSON escapes decode to UTF-8 text");
    UnloadSlotFromWorld(12, loaded);
    {
        std::ofstream badNumber(MakeSlotPath(mapsDir, 13), std::ios::binary | std::ios::trunc);
        badNumber << R"json({"slot":13,"coord_space":"world","entities":[{"uid":1,"type":"object","model_id":1225,"pos":[01,0,0],"rot":[0,0,0]}]})json";
    }
    Check(!LoadSlotIntoWorld(mapsDir, 13, loaded, &nextUid, &error),
          "invalid leading-zero JSON numbers are rejected");
    std::remove(MakeSlotPath(mapsDir, 9).c_str());
    std::remove(MakeSlotPath(mapsDir, 10).c_str());
    std::remove(MakeSlotPath(mapsDir, 11).c_str());
    std::remove(MakeSlotPath(mapsDir, 12).c_str());
    std::remove(MakeSlotPath(mapsDir, 13).c_str());
    {
        std::ofstream maxUid(MakeSlotPath(mapsDir, 14), std::ios::binary | std::ios::trunc);
        maxUid << R"json({"slot":14,"coord_space":"world","entities":[{"uid":18446744073709551615,"type":"object","model_id":1225,"pos":[0,0,0],"rot":[0,0,0]}]})json";
    }
    Check(!LoadSlotIntoWorld(mapsDir, 14, loaded, &nextUid, &error),
          "maximum uint64 UID is rejected to prevent next-ID overflow");
    std::remove(MakeSlotPath(mapsDir, 14).c_str());
    {
        std::ofstream upper(mapsDir + "/UpperCase.JSON", std::ios::binary | std::ios::trunc);
        upper << R"json({"slot":7,"name":"UpperCase","coord_space":"world","entities":[]})json";
    }
    Check(MappingNameExists(mapsDir, "uppercase"),
          "duplicate detection recognizes uppercase JSON extensions");
    std::string upperFilename, upperName;
    Check(GetSlotFileInfo(mapsDir, 7, upperFilename, upperName) &&
          upperFilename == "UpperCase.JSON",
          "slot lookup recognizes uppercase JSON extensions");
    {
        std::ofstream tmp(MakeSlotPath(mapsDir, 7) + ".tmp"); tmp << "{}";
        std::ofstream bak(MakeSlotPath(mapsDir, 8) + ".bak"); bak << "{}";
    }
    const auto slots = DiscoverSlotFiles(mapsDir);
    Check(slots.size() == 7 && slots[0] == 1 && slots[1] == 2 && slots[2] == 3 &&
          slots[3] == 4 && slots[4] == 5 && slots[5] == 6 && slots[6] == 7,
          "named maps and uppercase JSON extensions are discovered; temporary files are ignored");
    std::remove(MakeSlotPath(mapsDir, 1).c_str());
    std::remove(MakeSlotPath(mapsDir, 2).c_str());
    std::remove((mapsDir + "/UpperCase.JSON").c_str());
    std::remove(MakeNamedSlotPath(mapsDir, "Kota Bandung").c_str());
    std::remove(MakeNamedSlotPath(mapsDir, "Kota Bandung (1)").c_str());
    std::remove(MakeNamedSlotPath(mapsDir, longName).c_str());
    std::remove(MakeNamedSlotPath(mapsDir, longSuggestion).c_str());
    std::remove((MakeSlotPath(mapsDir, 7) + ".tmp").c_str());
    std::remove((MakeSlotPath(mapsDir, 8) + ".bak").c_str());
    std::remove(MakeSlotPath(mapsDir, 9).c_str());
    std::remove(MakeSlotPath(mapsDir, 10).c_str());
    std::remove(MakeSlotPath(mapsDir, 11).c_str());
    ::rmdir(mapsDir.c_str());
    ::rmdir(root);
    std::cout << "map_storage_tests: PASS\n";
    return 0;
}
