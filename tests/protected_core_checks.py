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
    "GetEngineModelId(c)", "g_cobjectCreate(engineModelId, true)",
    "EnsureSampModelTemplate(c)", "CreateSampAtomicInstance(c.modelId",
    "g_worldAdd(gameEnt)",
    "CreateRwObject", "kEntityVisibleMask", "kEntityBackfaceCulledMask",
))
expect(flush, "vehicle spawn", (
    "g_createCarForScript(engineModelId, spawnPos, 0)",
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
expect(marker, "selection marker", (
    "kSelectionMarkerId", "g_placeMarkerCone",
    "GetEntityPosition(selected->gameEntity)",
    "g_isObjectPointerValid", "g_isVehiclePointerValid",
    "markerEngineModelId", "actualModelId == markerEngineModelId",
    "static_cast<uint8_t>(1)", "255, 230, 48, 255",
))
absent(marker, "selection marker", ("EntityType::Actor",))
screen_marker = extract(MAIN, "static void DrawSelectionScreenMarker(")
expect(screen_marker, "projected screen-space selection marker", (
    "g_calcScreenCoors", "selected->pos", "selected->gameEntity",
    "ImGui::GetForegroundDrawList()", "AddCircle", "AddRectFilled",
    "MODEL ID", "!g_calcScreenCoors(worldPos",
))
swap = extract(MAIN, "static EGLBoolean HookedEglSwapBuffers(")
expect(swap, "screen marker render phase", (
    "DrawSelectionScreenMarker(static_cast<float>(w), static_cast<float>(h))",
    "ImGui::Render()",
))
expect(MAIN, "screen projection symbol resolution", (
    '"_ZN7CSprite15CalcScreenCoorsERK5RwV3dPS0_PfS4_bb"',
    "g_calcScreenCoors",
))

callbacks = extract(MAIN, "static void SetupCallbacks()")
expect(callbacks, "mapping lifecycle", (
    "g_callbacks.onNewSlot", "g_callbacks.onLoadSlot", "g_callbacks.onSaveSlot",
    "g_callbacks.onUnloadSlot", "g_callbacks.onSpawnEntity", "g_callbacks.onCycleCatalog",
    "g_callbacks.onConfirmCatalogSelection", "g_callbacks.onCancelCatalogSelection",
    "g_callbacks.onTransformChanged", "g_callbacks.onTransformOk",
    "g_callbacks.onTransformCancel", "g_callbacks.onDeleteSelected",
    "SaveSlotAtomic", "LoadSlotIntoWorld", "UnloadSlotFromWorld", "EnqueueWorldCommand",
))
expect(UI, "SA-MP live picker keeps its dedicated catalogue filter", (
    'ent->source == "samp_local" ? 3 : state.catalogTypeFilter',
    "catalog.FilterIndices(navigationTypeFilter",
    "nav.typeFilter != navigationTypeFilter",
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

# World Editor must stay isolated from the protected Object/Vehicle mapping lifecycle.
pick = extract(MAIN, "static bool PickWorldBuilding(")
expect(pick, "World Editor raycast and exact surface marker point", (
    "g_find3rdPersonCamTargetVector", "g_processLineOfSight",
    "g_isBuildingPointerValid", "true, false, false, false",
    "colPointStorage", "hitPosition", "hitNormal",
    "*outMarkerPosition = markerPosition",
    "GetEntityPosition(hitEntity)",
))
absent(pick, "World Editor raycast", ("g_isObjectPointerValid", "g_isVehiclePointerValid",
                                      "EntityType::Object", "EntityType::Vehicle"))
world_add = extract(MAIN, "static void HookedWorldAdd(")
expect(world_add, "persistent world building filter", (
    "g_isBuildingPointerValid", "MatchesDeletedWorldBuilding",
    "g_origWorldAdd", "return; // Keep this IPL building out",
))
world_tick = extract(MAIN, "static void ProcessWorldEditorCommands()")
expect(world_tick, "World Editor game-thread lifecycle", (
    "g_worldPickRequested.exchange", "g_worldDeleteRequested.exchange",
    "g_worldUndoRequested.exchange", "SaveWorldRemovalRecords",
    "g_worldRemove(entity)", "g_worldUndoStack.back()",
    "g_worldUndoStack.pop_back()", "g_worldAdd(undo.entity)",
    "g_isBuildingPointerValid", "g_state.worldRemovedCount",
))
marker = extract(MAIN, "static void UpdateSelectionMarker()")
expect(marker, "World Editor surface marker", (
    "g_state.worldTargetMarkerPos", "worldTargetMarker = true",
    "g_placeMarkerCone(kSelectionMarkerId, markerPos, 1.45f",
    "255, 112, 24, 255",
    "static_cast<uint8_t>(1)",
))
absent(marker, "World Editor surface marker", ("markerPos.z += 1.2f",))
marker_hook = extract(MAIN, "static void HookedC3dMarkersUpdate()")
expect(marker_hook, "3D marker pool update timing", (
    "UpdateSelectionMarker()", "g_orig3dMarkersUpdate",
))
expect(MAIN, "3D marker update hook registration", (
    '"_ZN10C3dMarkers6UpdateEv"', "HookedC3dMarkersUpdate",
    "g_markerUpdateHooked", "placeCone=%p update=%p",
))
game_hook = extract(MAIN, "static void HookedGameProcess()")
expect(game_hook, "fallback marker placement before game tick", (
    "if (!g_markerUpdateHooked", "UpdateSelectionMarker();",
    "if (g_origGameProcess)",
))
expect(STATE, "world hit-point marker state", ("worldTargetMarkerPos",))

expect(MAIN, "persistent removal storage", (
    "world_removals.csv", "fsync", "::rename", "LoadWorldRemovalRecords",
    "kMaxWorldRemovalRecords = 4096",
))
expect(callbacks, "World Editor UI callbacks", (
    "onWorldPickTarget", "onWorldDeleteTarget", "onWorldUndo",
))
expect(UI, "World Editor UI tab", (
    'DrawSegTab("Dunia"', "DrawWorldTab(state, callbacks, s)",
    "PILIH OBJEK YANG DITATAP", "HAPUS OBJEK",
    "URUNGKAN HAPUS TERAKHIR",
))

print("protected_core_checks: PASS")
