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
    Samp,
    World,
    Edit
};

enum class EntityType {
    Object = 0,
    LegacyActor = 1, // parse-only: old mapping records are ignored
    Vehicle = 2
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

// Legacy map-file compatibility only. The mapping editor does not apply animations.
;


// Older map files did not persist the loop policy. Preserve their intended
// one-shot behavior for the stock ped.ifp transitions exposed by the editor.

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
    void* gameEntity = nullptr; // live GTA SA CEntity* handle (runtime only)
    uint64_t worldSpawnGeneration = 0; // invalidates stale queued preview spawns
    bool pendingPlacement = false; // new catalog placement not yet accepted by transform OK
    int32_t liveModelId = -1; // runtime engine model (base ID for SA-MP virtual models)
    EntityType liveType = EntityType::Object; // runtime type currently rendered by gameEntity
    int32_t baseModelId = -1; // SA-MP custom object's stock collision/fallback model
    std::string dffFile; // basename in SA-MP/models
    std::string txdFile; // basename in SA-MP/textures
};

struct TransformBackup {
    bool valid = false;
    EntityKey key {};
    Vec3 pos {};
    Vec3 rot {};
    float scale = 1.0f;
    Vec3 axisScale { 1.0f, 1.0f, 1.0f };
    EntityType type = EntityType::Object;
    int32_t modelId = 0;
    std::string label;
    std::string source = "sa_stock";
    bool wasDirty = false;
    int32_t baseModelId = -1;
    std::string dffFile;
    std::string txdFile;
};

inline bool RestoreEntityFromBackup(MapEntity& entity, const TransformBackup& backup) {
    const bool modelChanged = entity.type != backup.type ||
                              entity.modelId != backup.modelId ||
                              entity.source != backup.source;
    entity.type = backup.type;
    entity.modelId = backup.modelId;
    entity.label = backup.label;
    entity.source = backup.source;
    entity.baseModelId = backup.baseModelId;
    entity.dffFile = backup.dffFile;
    entity.txdFile = backup.txdFile;
    entity.pos = backup.pos;
    entity.rot = backup.rot;
    entity.scale = backup.scale;
    entity.axisScale = backup.axisScale;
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
    int32_t baseModelId = -1; // SA-MP AddSimpleModel base/fallback/collision object
    std::string dffFile;      // SA-MP/models basename
    std::string txdFile;      // SA-MP/textures basename
};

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
    int32_t catalogTypeFilter = 0;  // 0 = All, 1 = Objects, 2 = Vehicles
    char catalogCategoryFilter[192] = {};
    char searchQuery[64] = {};
    bool searchKeyboardOpen = false;
    int32_t selectedCatalogIndex = -1; // catalog choice in the main catalog list
    int32_t pendingCatalogIndex = -1;  // temporary model candidate in the dedicated picker
    bool modelWorldSpawned = false;    // selected entity has been queued/created in the game world

    // World Editor only targets stock static CBuilding map entities.
    bool worldTargetValid = false;
    int32_t worldTargetModelId = -1;
    Vec3 worldTargetPos {};
    Vec3 worldTargetMarkerPos {}; // exact camera ray hit point on the selected building surface
    size_t worldRemovedCount = 0;
    bool worldRemovalReady = false;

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


inline bool IsAllowedVehicleClass(VehicleClass cls) {
    (void)cls;
    return true;
}

inline const char* EntityTypeToString(EntityType type) {
    switch (type) {
        case EntityType::Object: return "object";
        case EntityType::LegacyActor: return "actor";
        case EntityType::Vehicle: return "vehicle";
    }
    return "object";
}

inline EntityType EntityTypeFromString(const std::string& s) {
    if (s == "actor") return EntityType::LegacyActor;
    if (s == "vehicle") return EntityType::Vehicle;
    return EntityType::Object;
}

} // namespace damz::mapedit
