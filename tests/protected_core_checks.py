#!/usr/bin/env python3
"""Regression guards for Object/Vehicle mapping and entity lifecycle."""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MAIN = (ROOT / "src/main.cpp").read_text(encoding="utf-8")
UI = (ROOT / "src/editor_ui.cpp").read_text(encoding="utf-8")
STATE = (ROOT / "src/editor_state.h").read_text(encoding="utf-8")
STORAGE = (ROOT / "src/map_storage.cpp").read_text(encoding="utf-8")

def extract(source: str, marker: str) -> str:
    start = source.find(marker)
    if start < 0:
        raise AssertionError(f"missing code block: {marker}")
    opening = source.find("{", start)
    depth = 0
    mode = "code"
    escaped = False
    i = opening
    while i < len(source):
        ch = source[i]
        nxt = source[i + 1] if i + 1 < len(source) else ""
        if mode == "line":
            if ch == "\n":
                mode = "code"
        elif mode == "block":
            if ch == "*" and nxt == "/":
                mode = "code"
                i += 1
        elif mode in ("string", "char"):
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif (mode == "string" and ch == '"') or (mode == "char" and ch == "'"):
                mode = "code"
        elif ch == "/" and nxt == "/":
            mode = "line"
            i += 1
        elif ch == "/" and nxt == "*":
            mode = "block"
            i += 1
        elif ch == '"':
            mode = "string"
        elif ch == "'":
            mode = "char"
        elif ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return source[opening:i + 1]
        i += 1
    raise AssertionError(f"unbalanced code block: {marker}")

def expect(source: str, label: str, tokens: tuple[str, ...]) -> None:
    missing = [token for token in tokens if token not in source]
    if missing:
        raise AssertionError(f"{label}: missing {missing}")

def absent(source: str, label: str, tokens: tuple[str, ...]) -> None:
    found = [token for token in tokens if token in source]
    if found:
        raise AssertionError(f"{label}: forbidden actor paths {found}")

def ordered(source: str, label: str, tokens: tuple[str, ...]) -> None:
    indices = [source.find(token) for token in tokens]
    if any(index < 0 for index in indices) or indices != sorted(indices):
        raise AssertionError(f"{label}: unexpected order {indices}")

destroy = extract(MAIN, "static bool DestroyGameEntity(const LiveEntity& live)")
expect(destroy, "safe destruction", (
    "g_isObjectPointerValid", "g_isVehiclePointerValid",
    "prefix->modelIndex != live.modelId", "prefix->randomSeed != live.randomSeed",
    "g_worldRemove(live.ptr)", "g_worldRemoveRefs(live.ptr)",
    "reinterpret_cast<DeleteEntityFn>(vtable[1])(live.ptr)",
))
absent(destroy, "safe destruction", ("CPed", "specialSlot", "g_isPedPointerValid"))

flush = extract(MAIN, "static void FlushWorldCommands()")
expect(flush, "command queue and preview guard", (
    "kMaxWorldCommandsPerFrame = 2", "g_worldCmdQueue",
    "worldSpawnGeneration == c.generation", "current->type == c.type",
    "EnqueueWorldCommand(c)", "kModelStreamTimeoutFrames",
))
expect(flush, "object spawn", (
    "g_cobjectCreate(c.modelId, true)", "g_worldAdd(gameEnt)",
    "CreateRwObject", "kEntityVisibleMask", "kEntityBackfaceCulledMask",
))
expect(flush, "vehicle spawn", (
    "g_createCarForScript(c.modelId, spawnPos, 0)",
    "GetEntityPosition(gameEnt)", "isVehicle",
))
ordered(flush, "replacement is created before old entity is removed", (
    "const LiveEntity replacement", "DestroyGameEntity(previous->second)",
    "g_liveEntities[packed] = replacement",
))
absent(flush, "spawn queue", (
    "CPopulation", "AddPed", "RequestSpecialChar", "ActorAnimation",
    "specialActor", "specialSlot", "EntityType::Actor",
))
if "g_loadAllModels" in flush or "LoadAllRequestedModels" in flush:
    raise AssertionError("spawn must not synchronously force model streaming")

game = extract(MAIN, "static void HookedGameProcess()")
expect(game, "game tick", ("FlushWorldCommands();", "UpdateSelectionMarker();"))
absent(game, "game tick", ("ApplyPendingActorRotations", "AuditLiveActors"))
marker = extract(MAIN, "static void UpdateSelectionMarker()")
expect(marker, "selection marker", ("kSelectionMarkerId", "g_placeMarkerCone"))
absent(marker, "selection marker", ("EntityType::Actor",))

callbacks = extract(MAIN, "static void SetupCallbacks()")
expect(callbacks, "mapping lifecycle", (
    "g_callbacks.onNewSlot", "g_callbacks.onLoadSlot", "g_callbacks.onSaveSlot",
    "g_callbacks.onUnloadSlot", "g_callbacks.onSpawnEntity", "g_callbacks.onCycleCatalog",
    "g_callbacks.onConfirmCatalogSelection", "g_callbacks.onCancelCatalogSelection",
    "g_callbacks.onTransformChanged", "g_callbacks.onTransformOk",
    "g_callbacks.onTransformCancel", "g_callbacks.onDeleteSelected",
    "SaveSlotAtomic", "LoadSlotIntoWorld", "UnloadSlotFromWorld", "EnqueueWorldCommand",
))
expect(UI, "object/vehicle transform UI", (
    'DrawSegTab("Objek"', 'DrawSegTab("Kendaraan"',
    "ent->type == EntityType::Object", "drawMovementControls()",
    "drawRotationControls()", 'TouchButton("SIMPAN"',
))
absent(UI, "editor UI", ('DrawSegTab("Aktor"', "actorGenderFilter",
                         "EntityType::Actor", "ANIMASI"))
expect(STORAGE, "legacy mapping support", (
    "EntityType::LegacyActor", "ent.type != EntityType::LegacyActor",
    "SkipValue();", "e.type != EntityType::Vehicle",
))
absent(MAIN, "runtime", (
    "EntityType::Actor", "CPopulation", "AddPed", "RequestSpecialChar",
    "CPed", "ActorAnimation", "ApplyPendingActorRotations",
    "HookedPedRender", "AuditLiveActors",
))
expect(STATE, "parse-only legacy type", ("LegacyActor = 1", "Vehicle = 2"))

# World Editor uses a Model ID filter but deletes only exact raycast instances.
pick = extract(MAIN, "static bool PickWorldBuilding(")
expect(pick, "World Editor ID raycast", (
    "int32_t expectedModelId", "g_find3rdPersonCamTargetVector",
    "g_processLineOfSight", "g_isBuildingPointerValid",
    "actualModelId != expectedModelId", "outCandidate->record",
    "prefix->randomSeed", "MatchesDeletedWorldBuilding",
))
absent(pick, "World Editor ID raycast", (
    "g_getBuildingPool", "BuildWorldBuildingGroup",
    "g_isObjectPointerValid", "g_isVehiclePointerValid",
    "EntityType::Object", "EntityType::Vehicle",
))
world_add = extract(MAIN, "static void HookedWorldAdd(")
expect(world_add, "persistent exact-instance filter", (
    "g_isBuildingPointerValid", "MatchesDeletedWorldBuilding",
    "prefix->randomSeed", "g_origWorldAdd",
    "return; // Keep this IPL building out",
))
world_tick = extract(MAIN, "static void ProcessWorldEditorCommands()")
expect(world_tick, "World Editor explicit instance staging", (
    "g_worldRequestedModelId.exchange", "PickWorldBuilding(requestedModelId",
    "g_worldAddTargetRequested.exchange", "g_worldClearGroupRequested.exchange",
    "g_worldSelectedGroup.push_back(candidate)",
    "g_worldDeleteRequested.exchange", "SaveWorldRemovalRecords",
    "g_worldRemove(item.entity)", "g_worldUndoStack.back().groupId",
    "g_worldUndoStack.pop_back()", "g_worldAdd(entity)",
    "g_state.worldRemovedCount", "g_state.worldTargetGroupCount",
))
expect(MAIN, "persistent exact instance storage", (
    "world_removals.csv", "fsync", "::rename", "LoadWorldRemovalRecords",
    "kMaxWorldRemovalRecords = 4096", "group,model,seed,x,y,z",
    "record.randomSeed", "SameWorldRemoval",
))
expect(callbacks, "World Editor UI callbacks", (
    "onWorldPickTarget", "onWorldAddTargetToGroup",
    "onWorldClearGroup", "onWorldDeleteTarget", "onWorldUndo",
))
expect(UI, "World Editor Model ID workflow", (
    'DrawSegTab("Dunia"', "DrawWorldTab(state, callbacks, s)",
    "worldModelIdInput", "TAMPILKAN OBJEK ID INI",
    "TAMBAHKAN INSTANCE KE GRUP", "HAPUS GRUP (%zu INSTANCE)",
    "URUNGKAN GRUP TERAKHIR", "ID hanya menyaring jenis model",
))
print("protected_core_checks: PASS")
