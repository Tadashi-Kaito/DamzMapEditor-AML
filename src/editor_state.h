#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace damz::mapedit {

enum class UiMode {
    Hidden = 0,
    Chip,
    Rail,
    Gizmo
};

enum class RailTab {
    Maps = 0,
    Catalog,
    Edit
};

enum class EntityType {
    Object = 0,
    Actor,
    Vehicle
};

enum class VehicleClass {
    Land = 0,
    Boat,
    Plane,
    Heli
};

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

struct AnimMetadata {
    std::string dict;
    std::string name;
    bool loop = true;
    bool removeRequested = false; // runtime-only; game-thread fade/clear request
    uint64_t revision = 1; // runtime-only; nonzero requests a one-shot application to the live actor
};


// Older map files did not persist the loop policy. Preserve their intended
// one-shot behavior for the stock ped.ifp transitions exposed by the editor.
inline bool IsOneShotStockActorAnimation(const std::string& animationKey) {
    static constexpr const char* oneShotKeys[] = {
        "0:148", "0:149", "0:145", "0:146",
        "0:4", "0:5", "0:6", "0:7",
        "0:135", "0:136", "0:137", "0:138", "0:153",
        "54:4", "54:5", "0:13", "0:151",
        "0:141", "0:142", "0:143", "0:162", "0:163",
        "0:164", "0:165", "0:166", "0:167", "0:168",
        "1:192", "1:193"
    };
    for (const char* key : oneShotKeys) {
        if (animationKey == key) return true;
    }
    return false;
}

struct EntityKey {
    int32_t ownerSlot = 0;
    uint64_t uid = 0;

    bool operator==(const EntityKey& o) const {
        return ownerSlot == o.ownerSlot && uid == o.uid;
    }
};

struct EntityKeyHash {
    size_t operator()(const EntityKey& key) const noexcept {
        const size_t slotHash = std::hash<int32_t>{}(key.ownerSlot);
        const size_t uidHash = std::hash<uint64_t>{}(key.uid);
        return slotHash ^ (uidHash + static_cast<size_t>(0x9e3779b9U) +
                           (slotHash << 6) + (slotHash >> 2));
    }
};

struct MapEntity {
    EntityKey key {};
    EntityType type = EntityType::Object;
    int32_t modelId = 0;
    std::string label;
    std::string source = "sa_stock"; // "sa_stock" | "samp_local"
    Vec3 pos {};
    Vec3 rot {};   // degrees: rx, ry, rz
    float scale = 1.0f;              // legacy uniform scale
    Vec3 axisScale { 1.0f, 1.0f, 1.0f }; // local X/Y/Z stretch multipliers
    AnimMetadata anim {}; // used for Actors
    void* gameEntity = nullptr; // live GTA SA CEntity* handle (runtime only)
    uint64_t worldSpawnGeneration = 0; // invalidates stale queued preview spawns
    bool pendingPlacement = false; // new catalog placement not yet accepted by transform OK
    int32_t liveModelId = -1; // runtime source model currently rendered by gameEntity
    EntityType liveType = EntityType::Object; // runtime type currently rendered by gameEntity
};

struct TransformBackup {
    bool valid = false;
    EntityKey key {};
    Vec3 pos {};
    Vec3 rot {};
    float scale = 1.0f;
    Vec3 axisScale { 1.0f, 1.0f, 1.0f };
    AnimMetadata anim {};
    EntityType type = EntityType::Object;
    int32_t modelId = 0;
    std::string label;
    std::string source = "sa_stock";
    bool wasDirty = false;
};

inline bool RestoreEntityFromBackup(MapEntity& entity, const TransformBackup& backup) {
    const bool modelChanged = entity.type != backup.type ||
                              entity.modelId != backup.modelId ||
                              entity.source != backup.source;
    entity.type = backup.type;
    entity.modelId = backup.modelId;
    entity.label = backup.label;
    entity.source = backup.source;
    entity.pos = backup.pos;
    entity.rot = backup.rot;
    entity.scale = backup.scale;
    entity.axisScale = backup.axisScale;
    entity.anim = backup.anim;
    return modelChanged;
}

struct MapSlotInfo {
    int32_t slot = 0;
    std::string filename;
    std::string mappingName;
    std::string coordSpace = "world";
    bool loaded = false;
    bool dirty = false;
    size_t entityCount = 0;
};

struct CatalogEntry {
    EntityType type = EntityType::Object;
    int32_t modelId = 0;
    std::string name;
    std::string category;
    std::string source = "sa_stock";
    VehicleClass vehicleClass = VehicleClass::Land;
    std::string modelName;  // Original model/DFF identifier
    std::string aliases;    // Alternate names and browser keywords
    int32_t pedType = 4;     // GTA ePedType from PEDS.IDE (used when spawning stock actors)
};

enum class ActorGenderCategory : uint8_t { Male = 0, Female = 1, Special = 2 };

// Names documented by the GTA San Andreas SCM "Special Actors" list.
// These are loaded from the extra-objects/cutscene archive into one of the
// ten temporary model slots (290..299), regardless of the character's gender.
inline bool IsSpecialActorModelName(const std::string& modelName) {
    static constexpr const char* names[] = {
        "ANDRE", "BBTHIN", "BB", "CAT", "CESAR",
        "COPGRL1", "COPGRL2", "CLAUDE", "CROGRL1", "CROGRL2",
        "DWAYNE", "EMMET", "FORELLI", "JANITOR", "JETHRO", "JIZZY",
        "HERN", "GANGRL1", "GANGRL2", "GUNGRL1", "GUNGRL2",
        "KENDL", "MACCER", "MADDOGG", "MECGRL1", "MECGRL2",
        "NURGRL1", "NURGRL2", "OGLOC", "PAUL", "PULASKI", "ROSE",
        "RYDER1", "RYDER2", "RYDER3", "SINDACO", "SMOKE", "SMOKEV",
        "SUZIE", "SWEET", "TBONE", "TENPEN", "TORINO", "TRUTH",
        "WUZIMU", "ZERO"
    };
    for (const char* name : names) {
        if (modelName == name) return true;
    }
    return false;
}

inline ActorGenderCategory GetActorGenderCategory(const CatalogEntry& entry) {
    if (entry.type != EntityType::Actor) return ActorGenderCategory::Male;
    if (IsSpecialActorModelName(entry.modelName) ||
        entry.modelId == 1 || entry.modelId == 2 ||
        (entry.modelId >= 290 && entry.modelId <= 299) ||
        entry.category == "Player / Special" || entry.category == "Special")
        return ActorGenderCategory::Special;
    // Stock PEDS.IDE ePedType 5 = CIVFEMALE and 22 = PROSTITUTE.
    if (entry.pedType == 5 || entry.pedType == 22)
        return ActorGenderCategory::Female;
    return ActorGenderCategory::Male;
}

struct EditorState {
    // UI state machine
    UiMode uiMode = UiMode::Chip;
    RailTab railTab = RailTab::Catalog;
    float railSlideProgress = 0.0f; // 0.0 = hidden off right edge, 1.0 = open
    float railWidth = 0.0f;         // 0 = use responsive default; user can drag the corner
    float railHeight = 0.0f;        // 0 = use responsive default; user can drag the corner
    float uiScale = 1.35f;          // 0.85x - 2.20x (scalable mobile UI)
    float uiOpacity = 0.72f;        // 0.25 - 1.00 (panel transparency)
    bool usingTtfFont = false;      // true if Android system Roboto TTF loaded
    float gizmoSpeed = 1.0f;        // legacy/global default
    float moveSpeed = 1.0f;          // 0.1x - 20.0x
    float rotateSpeed = 1.0f;        // 0.1x - 20.0x
    float scaleSpeed = 1.0f;         // 0.1x - 20.0x
    float dimensionSpeed = 1.0f;     // 0.1x - 20.0x
    float spawnDistance = 3.0f;    // 1.0m - 12.0m in front of CJ
    int32_t activeSlot = 0;
    int32_t mapSelectionSlot = -1; // map highlighted in the map-picker screen
    bool mapDetailView = false;   // false: map picker; true: active map contents
    bool newMappingNameCollision = false;
    char newMappingName[96] = {};
    char suggestedMappingName[112] = {};
    bool mappingKeyboardShift = false;
    int32_t catalogTypeFilter = 0;  // 0 = All, 1 = Objects, 2 = Actors, 3 = Vehicles
    int32_t actorGenderFilter = 0; // 0 = All, 1 = Male, 2 = Female, 3 = Special
    int32_t actorAnimationCategory = 0; // selected category in the actor animation browser
    int32_t actorEditorTab = 0; // 0 = Transformasi, 1 = Animasi
    char actorAnimationSearch[64] = {};
    char catalogCategoryFilter[192] = {};
    char searchQuery[64] = {};
    bool searchKeyboardOpen = false;
    int32_t selectedCatalogIndex = -1; // catalog choice in the main catalog list
    int32_t pendingCatalogIndex = -1;  // temporary model candidate in the dedicated picker
    bool modelWorldSpawned = false;    // selected entity has been queued/created in the game world

    // Selection & transform focus mode
    bool hasSelection = false;
    bool transformControlsVisible = false; // false: choose model with -/+; true: edit transform
    EntityKey selectedKey {};
    TransformBackup backup {};

    // Loaded slots & live world entities
    std::vector<MapSlotInfo> slots;
    std::vector<MapEntity> entities;
    std::vector<int32_t> loadedSlots;
    std::vector<int32_t> dirtySlots;
    uint64_t entitiesRevision = 0; // invalidates cached slot/entity index views

    // Runtime diagnostics
    bool inGame = false;
    std::string dataRoot;
    std::string lastStatus = "Siap";
    uint64_t nextUid = 1;
};

inline bool IsSlotLoaded(const EditorState& state, int32_t slot) {
    return std::find(state.loadedSlots.begin(), state.loadedSlots.end(), slot) !=
           state.loadedSlots.end();
}

inline bool IsSlotDirty(const EditorState& state, int32_t slot) {
    return std::find(state.dirtySlots.begin(), state.dirtySlots.end(), slot) !=
           state.dirtySlots.end();
}

inline void SetSlotFlag(std::vector<int32_t>& slots, int32_t slot, bool enabled) {
    const auto it = std::find(slots.begin(), slots.end(), slot);
    if (enabled && it == slots.end()) {
        slots.push_back(slot);
    } else if (!enabled && it != slots.end()) {
        slots.erase(std::remove(slots.begin(), slots.end(), slot), slots.end());
    }
}

inline int32_t PedTypeForPopulationAddPed(int32_t pedType) {
    if (pedType < 0 || pedType > 31) return -1;
    // CPopulation::AddPed has no constructor cases for player variants or BUM.
    // COP interprets its second argument as eCopType, not a model ID.
    switch (pedType) {
        case 0: case 1: case 2: case 3: case 6: case 21:
            return 4; // PEDTYPE_CIVMALE; keep the requested model ID for visuals.
        default:
            return pedType;
    }
}

inline bool IsAllowedVehicleClass(VehicleClass cls) {
    (void)cls;
    return true;
}

inline const char* EntityTypeToString(EntityType type) {
    switch (type) {
        case EntityType::Object: return "object";
        case EntityType::Actor: return "actor";
        case EntityType::Vehicle: return "vehicle";
    }
    return "object";
}

inline EntityType EntityTypeFromString(const std::string& s) {
    if (s == "actor") return EntityType::Actor;
    if (s == "vehicle") return EntityType::Vehicle;
    return EntityType::Object;
}

} // namespace damz::mapedit
