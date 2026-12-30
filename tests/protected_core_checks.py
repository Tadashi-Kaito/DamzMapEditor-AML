#!/usr/bin/env python3
"""Structural regression guards for the DamzMapEditor entity lifecycle."""
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]


def read_source(relative_path: str) -> str:
    path = ROOT / relative_path
    if not path.is_file():
        raise AssertionError(f"required source file is missing: {relative_path}")
    return path.read_text(encoding="utf-8")


def extract_braced_block(source: str, anchor: str) -> str:
    """Extract the first C++ brace block after anchor, ignoring strings/comments."""
    start = source.find(anchor)
    if start < 0:
        raise AssertionError(f"protected lifecycle symbol missing: {anchor}")
    opening = source.find("{", start + len(anchor))
    if opening < 0:
        raise AssertionError(f"opening brace missing after: {anchor}")

    depth = 0
    state = "code"
    escaped = False
    i = opening
    while i < len(source):
        ch = source[i]
        nxt = source[i + 1] if i + 1 < len(source) else ""
        if state == "line_comment":
            if ch == "\n":
                state = "code"
        elif state == "block_comment":
            if ch == "*" and nxt == "/":
                state = "code"
                i += 1
        elif state in ("string", "char"):
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif (state == "string" and ch == '"') or (state == "char" and ch == "'"):
                state = "code"
        else:
            if ch == "/" and nxt == "/":
                state = "line_comment"
                i += 1
            elif ch == "/" and nxt == "*":
                state = "block_comment"
                i += 1
            elif ch == '"':
                state = "string"
            elif ch == "'":
                state = "char"
            elif ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return source[opening : i + 1]
        i += 1
    raise AssertionError(f"unclosed C++ block after: {anchor}")


def require_tokens(block: str, label: str, tokens: tuple[str, ...]) -> None:
    missing = [token for token in tokens if token not in block]
    if missing:
        raise AssertionError(f"{label} lost protected invariant(s): " + ", ".join(missing))


def require_order(block: str, label: str, tokens: tuple[str, ...]) -> None:
    positions = [block.find(token) for token in tokens]
    if any(position < 0 for position in positions):
        raise AssertionError(f"{label} is missing an ordered invariant: {tokens}")
    if positions != sorted(positions):
        raise AssertionError(f"{label} changed the required operation order: {tokens}")


def main() -> int:
    source = read_source("src/main.cpp")

    spawn = extract_braced_block(source, "g_callbacks.onSpawnEntity =")
    require_order(spawn, "onSpawnEntity", (
        "ent.worldSpawnGeneration = 1;",
        "ent.pendingPlacement = true;",
        "g_state.entities.push_back(ent);",
        "EnqueueWorldCommand(preview);",
    ))

    cycle = extract_braced_block(source, "g_callbacks.onCycleCatalog =")
    require_tokens(cycle, "onCycleCatalog", (
        "++selected->worldSpawnGeneration;",
        "preview.generation = selected->worldSpawnGeneration;",
        "EnqueueWorldCommand(preview);",
        "preview.snapToGround = (selected->gameEntity == nullptr);",
    ))

    confirm = extract_braced_block(source, "g_callbacks.onConfirmCatalogSelection =")
    require_tokens(confirm, "onConfirmCatalogSelection", (
        "g_state.backup = { true, selected->key",
        "g_state.transformControlsVisible = true;",
        "SetSlotFlag(g_state.dirtySlots, selected->key.ownerSlot, true);",
    ))

    cancel_picker = extract_braced_block(source, "g_callbacks.onCancelCatalogSelection =")
    require_tokens(cancel_picker, "onCancelCatalogSelection", (
        "EnqueueWorldCommand({ WorldCmdType::Delete",
        "g_state.entities.erase(",
        "g_state.hasSelection = false;",
        "g_state.railTab = RailTab::Catalog;",
    ))

    save = extract_braced_block(source, "g_callbacks.onTransformOk =")
    require_order(save, "onTransformOk", (
        "SaveSlotAtomic(",
        "accepted->pendingPlacement = false;",
    ))

    cancel_transform = extract_braced_block(source, "g_callbacks.onTransformCancel =")
    require_tokens(cancel_transform, "onTransformCancel", (
        "const bool isNewPlacement = ent->pendingPlacement;",
        "if (isNewPlacement)",
        "WorldCmdType::Delete",
        "ent->pos = original.pos;",
        "ent->axisScale = original.axisScale;",
    ))

    require_tokens(source, "ARM64 animation data layouts", (
        "offsetof(ActorAnimationClumpDataLayout64, frameCount) == 0x10",
        "offsetof(ActorAnimationClumpDataLayout64, pedPosition) == 0x18",
        "offsetof(ActorAnimationClumpDataLayout64, frameData) == 0x20",
        "sizeof(ActorAnimationFrameDataLayout64) == 0x20",
    ))

    clump_guard = extract_braced_block(source, "static bool IsActorAnimationClumpReady(")
    require_tokens(clump_guard, "IsActorAnimationClumpReady", (
        "rwType != 2",
        "g_clumpOffsetSymbolAddress",
        "dataAddress + 16u",
        "dataAddress + 32u",
        "ActorAnimationFrameDataLayout64",
        "frameCount <= 0",
        "frameCount > 256",
        "frameArrayBytes",
    ))

    actor_animations = extract_braced_block(source, "static void ApplyPendingActorAnimations()")
    require_order(actor_animations, "ApplyPendingActorAnimations", (
        "IsActorAnimationClumpReady(entityPrefix->rwObject",
        "SnapshotActorAnimationAssociations(entityPrefix->rwObject)",
        "g_blendActorAnimation(entityPrefix->rwObject",
    ))

    flush = extract_braced_block(source, "static void FlushWorldCommands()")
    require_tokens(flush, "ordinary model streaming guard", (
        "const StreamingInfoLayout& modelStreamingInfo = g_streamingInfoArray[c.modelId];",
        "modelStreamingInfo.status == 1",
        "modelStreamingInfo.cdSize == 0",
        "MODEL_STAGE after-RequestModel",
        "g_requestModel(c.modelId, kStreamingRequestFlags);",
    ))
    require_tokens(flush, "FlushWorldCommands", (
        "current->worldSpawnGeneration == c.generation",
        "current->type == c.type",
        "current->modelId == c.modelId",
        "Dropped stale picker preview spawn",
    ))

    enqueue = extract_braced_block(source, "static void EnqueueWorldCommand(const WorldCommand& cmd)")
    require_tokens(enqueue, "EnqueueWorldCommand", (
        "if (it->cmd == WorldCmdType::Delete) return;",
        "it->generation > cmd.generation",
        "else if (cmd.cmd == WorldCmdType::Delete)",
        "g_worldCmdQueue.push_back(cmd);",
    ))

    marker = extract_braced_block(source, "static void UpdateSelectionMarker()")
    require_tokens(marker, "UpdateSelectionMarker", (
        "g_placeMarkerCone",
        "kSelectionMarkerId",
        "g_selectionMarkerVisible",
        "selected->gameEntity",
    ))

    animations = extract_braced_block(source, "static void ApplyPendingActorAnimations()")
    require_tokens(source, "CAnimManager methods use Android 2.10 native association ABI symbols", (
        '"_ZN12CAnimManager14BlendAnimationEP7RpClump12AssocGroupId11AnimationIdf"',
        '"_ZN12CAnimManager12GetAnimationEPKcPK10CAnimBlock"',
        '"_ZN12CAnimManager18GetAnimAssociationE12AssocGroupIdPKc"',
        '"_ZN12CAnimManager12AddAnimationEP7RpClump12AssocGroupId11AnimationId"',
        '"_ZN12CAnimManager16GetAnimBlockNameE12AssocGroupId"',
        '"_ZN12CAnimManager22GetAnimationBlockIndexEPKc"',
    ))
    require_tokens(source, "new library/name presets resolve native GTA association metadata", (
        "g_getAnimationBlockIndex(animationBlockName)",
        "g_getAnimationBlock(animationBlockName)",
        "g_getActorAnimationHierarchy(item.encoded.c_str(), animationBlock)",
        "ResolveActorAnimationAssociationByName(",
        "g_getActorAnimationAssociationByName(candidateGroup, animationName)",
        "hasStaticAssociationMetadata",
        "no valid native static association",
        "raw hierarchy playback is disabled",
        "g_blendActorAnimation(",
        "previousApplied.revision == item.revision",
        "kAnimationFinishAutoRemoveFlag",
        "kAnimationBlendAutoRemoveFlag",
    ))
    for wrong_symbol in (
        '"_ZN12CAnimManager14BlendAnimationEP7RpClumpiif"',
        '"_ZN12CAnimManager12AddAnimationEP7RpClumpii"',
        '"_ZN12CAnimManager22GetAnimationBlockIndexEi"',
        '"_ZN12CAnimManager22GetAnimationBlockIndexE12AssocGroupId"',
    ):
        if wrong_symbol in source:
            raise AssertionError(f"stale int-overload animation symbol remains: {wrong_symbol}")

    require_tokens(animations, "streamed actor animation block loading follows CAnimManager streaming", (
        "g_getAnimationBlockName(groupId)",
        "g_getAnimationBlockIndex(animationBlockName)",
        "kIfpModelIdBase + animationBlockIndex",
        "g_getAnimationBlock(animationBlockName)",
        "blockLayout.loaded != 0",
        "g_isObjectInCdImage(animationModelId)",
        "archiveReported",
        "g_requestModel(animationModelId, kAnimationStreamingRequestFlags)",
        "ACTOR_ANIM_BLOCK request-submitted",
        "ACTOR_ANIM_BLOCK ready",
    ))
    if "hasArchiveEntry && g_requestModel" in animations or "archiveReported && g_requestModel" in animations:
        raise AssertionError("IFP archive metadata must remain diagnostic and must not gate RequestModel")
    animation_stream_path_index = animations.find(
        "const int32_t animationModelId = kIfpModelIdBase + animationBlockIndex;")
    if animation_stream_path_index < 0:
        raise AssertionError("actor animation IFP streaming path is missing")
    animation_stream_path = animations[animation_stream_path_index:]
    require_order(animation_stream_path, "load and pin the IFP before resolving and blending the raw hierarchy", (
        "const int32_t animationModelId = kIfpModelIdBase + animationBlockIndex;",
        "const bool isBuiltInPedBlock =",
        "void* animationBlock = g_getAnimationBlock(animationBlockName);",
        "if (!animationBlock)",
        "const bool archiveReported = g_isObjectInCdImage",
        "g_requestModel(animationModelId, kAnimationStreamingRequestFlags);",
        "if (!HoldActorAnimationBlock(item.entity, animationBlockIndex))",
        "const auto* entityPrefix = static_cast<const EntityPrefixLayout*>(item.entity);",
        "IsActorAnimationClumpReady(entityPrefix->rwObject",
        "g_getActorAnimationHierarchy(item.encoded.c_str(), animationBlock)",
        "ResolveActorAnimationAssociationByName(",
        "g_blendActorAnimation(",
    ))
    require_tokens(animations, "built-in ped IFP readiness bypass", (
        'std::strcmp(animationBlockName, "ped") == 0',
        "if (isBuiltInPedBlock)",
        "CAnimManager::LoadAnimFiles()",
        "using CAnimManager-loaded base ped.ifp.",
    ))
    require_order(animations, "base ped IFP bypasses unrelated streaming metadata", (
        'std::strcmp(animationBlockName, "ped") == 0',
        "if (isBuiltInPedBlock)",
        "using CAnimManager-loaded base ped.ifp.",
        "else if (!animationBlockLoaded)",
        "const bool archiveReported =",
        "g_requestModel(animationModelId, kAnimationStreamingRequestFlags)",
    ))
    require_tokens(animations, "runtime actor animation progress diagnostics", (
        "ACTOR_ANIM_PLAYBACK started",
        "ACTOR_ANIM_PLAYBACK tick",
        "ACTOR_ANIM_PLAYBACK stalled",
        "ACTOR_ANIM_PLAYBACK zero-blend",
        "ACTOR_ANIM_PLAYBACK finished",
        "playback.currentTime",
        "playback.blendAmount",
        "previousApplied.lastProgressFrame",
    ))
    require_tokens(animations, "ApplyPendingActorAnimations", (
        "g_blendActorAnimation",
        "g_addActorAnimation",
        "g_appliedActorAnimations",
        "g_reportedActorAnimationIssues",
        "hasActorAnimation",
        "!entity.anim.dict.empty()",
        "item.library == \"stock\"",
        'item.encoded == "0:153"',
        "rejected legacy actor animation key 0:153",
        "g_getActorAnimationHierarchy",
        "ActorAnimationHierarchyLayout64",
        "item.removeRequested",
        "entityPrefix->rwObject",
        "wasAlreadyApplied",
        "item.loop",
        "if (item.removeRequested)",
        "FadeTrackedActorAnimation",
        "g_actorAnimationRemovalLocks[item.key]",
        "entity.anim.dict.clear();",
        "entity.anim.name.clear();",
        "entity.anim.removeRequested = false;",
        "if (wasAlreadyApplied) {",
        "if (!item.loop) continue;",
        "activeAssociations",
        "previousApplied.association",
        "g_appliedActorAnimations.erase(item.key);",
        "wasAlreadyApplied = false;",
        "SnapshotActorAnimationAssociations",
        "FadeTrackedActorAnimation",
        "AddAnimation fallback",
        "g_blendActorAnimation(entityPrefix->rwObject, groupId, animationId, 4.0f)",
        "SetActorAnimationLoopFlag(association, item.loop)",
        "loopFlagSet",
    ))
    require_tokens(source, "Android 2.10 hierarchy and static association ABI", (
        '"_ZN12CAnimManager12GetAnimationEPKcPK10CAnimBlock"',
        "offsetof(ActorAnimationHierarchyLayout64, sequences) == 0x08",
        "offsetof(ActorAnimationHierarchyLayout64, sequenceCount) == 0x10",
        "offsetof(ActorAnimationHierarchyLayout64, animationBlockId) == 0x14",
        "sizeof(ActorAnimationHierarchyLayout64) == 0x20",
        "sizeof(ActorAnimationStaticAssociationLayout64) == 0x20",
    ))
    require_order(animations, "resolve the library/name against the loaded IFP hierarchy only after clump readiness", (
        "const int32_t animationModelId = kIfpModelIdBase + animationBlockIndex;",
        "else if (!animationBlockLoaded)",
        "if (!HoldActorAnimationBlock(item.entity, animationBlockIndex))",
        "IsActorAnimationClumpReady(entityPrefix->rwObject",
        "g_getActorAnimationHierarchy(item.encoded.c_str(), animationBlock)",
        "ResolveActorAnimationAssociationByName(",
        "g_blendActorAnimation(",
    ))
    require_tokens(source, "preset animations require exact native static association metadata", (
        "candidateGroup < kAnimationAssociationGroupCount",
        "g_getActorAnimationAssociationByName(candidateGroup, animationName)",
        "metadata.hierarchy != expectedHierarchy",
        "if (!hasStaticAssociationMetadata) continue;",
        "g_blendActorAnimation(",
    ))
    if "g_blendActorAnimationHierarchy" in source:
        raise AssertionError("raw hierarchy blend must be disabled for editor actor presets")
    if "FadeTrackedActorAnimation(entityPrefix->rwObject, previousApplied)" in animations:
        raise AssertionError("GTA must own transitions between actor animation presets")
    require_tokens(source, "safe animation association replacement", (
        "g_getFirstActorAnimation",
        "g_getNextActorAnimation",
        "g_setActorAnimationBlend",
        "SetActorAnimationLoopFlag",
        "ActorAnimationAssociationLayout64",
        "kAnimationLoopedFlag",
        "previousApplied.association",
        "associationExistedBefore",
        "native associations will not be removed",
        "A manually faded editor-owned association must be marked for removal",
    ))
    require_tokens(source, "persistent DAMZ actor animation association provenance", (
        "struct OwnedActorAnimationAssociation",
        "g_ownedActorAnimationAssociations",
        "IsTrackedOwnedActorAnimation",
        "RememberTrackedOwnedActorAnimation",
        "PruneTrackedOwnedActorAnimations",
        "ForgetActorAnimationTracking",
        "current->animGroup",
        "current->animationId",
        "item.groupId == static_cast<int32_t>(current->animGroup)",
        "item.animationId == static_cast<int32_t>(current->animationId)",
    ))
    owned_tracker = extract_braced_block(source, "static void RememberTrackedOwnedActorAnimation(")
    require_tokens(owned_tracker, "remember association identity for later reuse", (
        "applied.owned",
        "applied.entity",
        "applied.association",
        "tracked.push_back",
    ))
    owned_pruner = extract_braced_block(source, "static void PruneTrackedOwnedActorAnimations(")
    require_tokens(owned_pruner, "prune only associations no longer linked to the actor", (
        "SnapshotActorAnimationAssociations(clump)",
        "std::remove_if",
        "item.association",
        "g_ownedActorAnimationAssociations.erase(tracked)",
    ))
    require_order(animations, "reused editor-owned association remains removable after prior removal", (
        "PruneTrackedOwnedActorAnimations(item.entity, actorPrefix->rwObject)",
        "IsTrackedOwnedActorAnimation(item.entity, removalAnimation.association)",
        "RememberTrackedOwnedActorAnimation(removalAnimation)",
        "g_appliedActorAnimations.erase(appliedForRemoval)",
    ))
    require_tokens(animations, "reused BlendAnimation association retains editor ownership", (
        "IsTrackedOwnedActorAnimation(item.entity, association)",
        "RememberTrackedOwnedActorAnimation(appliedAnimation)",
    ))
    require_tokens(animations, "native presets use revision tracking for idempotent re-apply", (
        "previousApplied.revision == item.revision",
        "if (wasAlreadyApplied) {",
        "animationHierarchy, owned",
        "g_getActorAnimationHierarchy(item.encoded.c_str(), animationBlock)",
    ))
    if "StockActorAnimationCountForGroup" in source or "RemapLegacyStockActorAnimationId" in source:
        raise AssertionError("global AnimationId values must not be treated as local indexes")
    if "RpAnimBlendClumpRemoveAllAssociations" in source:
        raise AssertionError("animation replacement must not remove all native GTA associations")
    require_tokens(source, "ARM64 animation association loop and finish flag layout", (
        "static_assert(offsetof(ActorAnimationAssociationLayout64, flags) == 0x46",
        "constexpr uint16_t kAnimationLoopedFlag = 0x2u;",
        "constexpr uint16_t kAnimationFinishAutoRemoveFlag = 0x8u;",
        "uint16_t flags = layout->flags;",
        "flags = static_cast<uint16_t>((flags | kAnimationLoopedFlag) &",
        "~kAnimationFinishAutoRemoveFlag);",
        "flags = static_cast<uint16_t>((flags & ~kAnimationLoopedFlag) |",
        "kAnimationFinishAutoRemoveFlag);",
        "layout->flags = flags;",
    ))
    removal = extract_braced_block(source, "g_callbacks.onRemoveActorAnimation =")

    migration_header = read_source("src/editor_state.h")
    require_tokens(migration_header, "legacy stock animation loop-policy migration helper", (
        '"0:141"', '"0:142"', '"0:143"', '"0:164"', '"0:165"',
        '"0:148"', '"0:149"', '"54:4"', '"1:193"',
        "IsOneShotStockActorAnimation",
    ))
    legacy_anim_reader = extract_braced_block(read_source("src/map_storage.cpp"), "bool ReadAnim(")
    require_tokens(legacy_anim_reader, "persisted stock one-shot animations are normalized", (
        'anim.dict == "stock"',
        "IsOneShotStockActorAnimation(anim.name)",
        "anim.loop = false;",
    ))
    require_tokens(removal, "actor animation removal callback", (
        "selected->type != EntityType::Actor",
        "selected->anim.removeRequested = true;",
        "++selected->anim.revision;",
        "SetSlotFlag(g_state.dirtySlots",
    ))
    require_order(animations, "remove action fades the editor association before clearing selection metadata", (
        "if (item.removeRequested)",
        "FadeTrackedActorAnimation",
        "g_actorAnimationRemovalLocks[item.key]",
        "entity.anim.dict.clear();",
        "entity.anim.name.clear();",
        "entity.anim.removeRequested = false;",
    ))
    fade_animation = extract_braced_block(source, "static bool FadeTrackedActorAnimation(")
    loop_flags = extract_braced_block(source, "static bool SetActorAnimationLoopFlag(")
    require_tokens(fade_animation, "only explicit removal requests blend-auto-remove", (
        "kAnimationBlendAutoRemoveFlag",
        "liveAssociation.flags | kAnimationBlendAutoRemoveFlag",
        "g_setActorAnimationBlend(applied.association, 0.0f, -4.0f)",
    ))
    if "kAnimationBlendAutoRemoveFlag" in loop_flags:
        raise AssertionError("blend-auto-remove is reserved for explicit association removal")

    rotations = extract_braced_block(source, "static void ApplyPendingActorRotations()")
    require_tokens(rotations, "animation removal retains placement briefly while fading", (
        "g_actorAnimationRemovalLocks.find(entity.key)",
        "NowMs() < removalLock->second.expiresAtMs",
        "placementPosition = removalLock->second.position",
    ))
    require_tokens(rotations, "ApplyPendingActorRotations", (
        "EntityType::Actor",
        "g_allocatePlaceableMatrix",
        "g_setPlaceableOrientation",
        "g_matrixSetRotate",
        "g_appliedActorRotations",
        "g_updateRwFrame",
        "g_liveEntities.find(item.key)",
        "const bool hasAnimation =",
        "!entity.anim.dict.empty() && !entity.anim.name.empty();",
        "bool keepAtMapPlacement = hasAnimation;",
        "placementPosition, keepAtMapPlacement",
        "const auto removalLock = g_actorAnimationRemovalLocks.find(entity.key);",
        "NowMs() < removalLock->second.expiresAtMs",
        "const bool yawOnlySimpleTransform",
        "if (!yawOnlySimpleTransform && !placeable->matrix && g_allocatePlaceableMatrix)",
        "if (yawOnlySimpleTransform)",
        "placeable->transform.heading = rz;",
        "CSimpleTransform::heading",
        "const Vec3 simplePosition {",
        "TryGetEntityRwFramePosition(item.entity, &framePosition)",
        "const Vec3 placementPosition = item.keepAtMapPlacement",
        "item.placement",
        "placeable->matrix->tx = placementPosition.x;",
        "const bool hasLiveFramePosition =",
        "TryGetEntityRwFramePosition(item.entity, &liveFramePosition)",
        "const Vec3 positionBeforeOrientation = item.keepAtMapPlacement",
        "placeable->matrix->tx = positionBeforeOrientation.x;",
        "CMatrix::SetRotate resets its translation",
    ))
    require_tokens(rotations, "unchanged actor rotation is reasserted after GTA processing", (
        "const auto lastAppliedRotation = g_appliedActorRotations.find(item.key);",
        "const bool unchangedRotation =",
        "lastAppliedRotation->second.entity == item.entity",
        "if (unchangedRotation) {",
        "TryGetEntityRwFramePosition(item.entity, &reassertFramePosition)",
        "const Vec3 reassertPosition = item.keepAtMapPlacement",
        "? item.placement",
        "g_setPlaceableOrientation(item.entity, rx, ry, rz);",
        "g_matrixSetRotate(placeable->matrix, rx, ry, rz);",
        "placeable->matrix->tx = reassertPosition.x;",
        "SyncEntityRwMatrix(item.entity);",
        "if (g_updateRwFrame) g_updateRwFrame(item.entity);",
    ))
    require_order(rotations, "animated actors preserve facing while retaining mapping position", (
        "if (unchangedRotation) {",
        "const Vec3 reassertPosition = item.keepAtMapPlacement",
        "? item.placement",
        "if (g_setPlaceableOrientation != nullptr)",
        "g_matrixSetRotate(placeable->matrix, rx, ry, rz);",
        "placeable->matrix->tx = reassertPosition.x;",
        "SyncEntityRwMatrix(item.entity);",
        "if (g_updateRwFrame) g_updateRwFrame(item.entity);",
    ))
    if "This branch intentionally does not reassert rotation" in rotations:
        raise AssertionError("animated actors must not skip saved orientation reassertion")

    require_tokens(rotations, "animated actors are anchored to saved mapping coordinates", (
        "positionSource = item.keepAtMapPlacement",
        '"map placement"',
        "item.placement",
        "!entity.anim.dict.empty()",
        "entity.anim.name.empty()",
    ))
    require_order(rotations, "yaw-only actor rotation must avoid first-click matrix promotion", (
        "const bool yawOnlySimpleTransform",
        "if (!yawOnlySimpleTransform && !placeable->matrix && g_allocatePlaceableMatrix)",
        "if (yawOnlySimpleTransform)",
        "placeable->transform.heading = rz;",
        "} else if (g_setPlaceableOrientation)",
    ))
    rotation_transform_index = rotations.find("const bool yawOnlySimpleTransform")
    if rotation_transform_index < 0:
        raise AssertionError("actor rotation transform path is missing")
    rotation_transform_path = rotations[rotation_transform_index:]
    require_order(rotation_transform_path, "actor rotation must preserve world position", (
        "const bool yawOnlySimpleTransform",
        "const Vec3 simplePosition {",
        "TryGetEntityRwFramePosition(item.entity, &framePosition)",
        "g_allocatePlaceableMatrix(item.entity);",
        "placeable->matrix->tx = placementPosition.x;",
        "const bool hasLiveFramePosition =",
        "TryGetEntityRwFramePosition(item.entity, &liveFramePosition)",
        "const Vec3 positionBeforeOrientation = item.keepAtMapPlacement",
        "g_matrixSetRotate(placeable->matrix, rx, ry, rz);",
        "const Vec3 positionAfterOrientation = GetEntityPosition(item.entity);",
        "placeable->matrix->tx = positionBeforeOrientation.x;",
    ))
    rotation_apply_index = rotation_transform_path.find(
        "g_matrixSetRotate(placeable->matrix, rx, ry, rz);")
    if rotation_apply_index < 0:
        raise AssertionError("actor rotation matrix application path is missing")
    rotation_apply_path = rotation_transform_path[rotation_apply_index:]
    require_order(rotation_apply_path, "actor rotation must synchronize the RenderWare matrix", (
        "g_matrixSetRotate(placeable->matrix, rx, ry, rz);",
        "const bool rwMatrixSync = SyncEntityRwMatrix(item.entity);",
        "if (g_updateRwFrame) g_updateRwFrame(item.entity);",
    ))

    special_actor = extract_braced_block(source, "static bool IsSpecialActorModelId(")
    require_tokens(special_actor, "special actor streaming classification", (
        "modelId == 1 || modelId == 2",
        "IsSpecialActorModelName(item.modelName)",
    ))
    header = read_source("src/editor_state.h")
    require_tokens(extract_braced_block(header, "inline bool IsSpecialActorModelName("),
                   "named special actor model list", (
                       '"ANDRE"', '"BBTHIN"', '"CAT"', '"KENDL"', '"COPGRL1"',
                       '"NURGRL1"', '"CLAUDE"', '"TRUTH"', '"ZERO"',
                   ))
    require_tokens(extract_braced_block(header, "inline ActorGenderCategory GetActorGenderCategory("),
                   "gender-independent special category", (
                       "IsSpecialActorModelName(entry.modelName)",
                       "ActorGenderCategory::Special",
                   ))

    slot_allocator = extract_braced_block(source, "static int ReserveSpecialActorSlot(")
    require_tokens(slot_allocator, "special actor slot reuse", (
        "preferredSlot",
        "state.pluginOwned",
        "state.referenceCount == 0",
        "gameSlot.flags & 0x06u",
    ))
    actor_spawn = extract_braced_block(source, 'WriteLog("ACTOR_STAGE before-AddPed')
    require_tokens(actor_spawn, "actor renderability path", (
        "kEntityVisibleMask",
        "CreateRwObjectFn",
        "ACTOR_STAGE render-state",
        "actorPrefix->rwObject",
    ))
    require_order(actor_spawn, "editor actor population protection", (
        "g_setPedCreatedBy(gameEnt, kPedCreatedByMission);",
        "actorPrefix->flags |= kEntityVisibleMask;",
        "ACTOR_STAGE render-state",
    ))
    require_tokens(source, "Android mission-owned actor hook", (
        "using SetPedCreatedByFn",
        "_ZN4CPed16SetCharCreatedByEh",
        "g_setPedCreatedBy =",
        "PED_MISSION",
    ))

    ped_render = extract_braced_block(source, "static void HookedPedRender(void* ped)")
    require_tokens(ped_render, "actor render-entry diagnostic", (
        "g_actorRenderTrace.find(ped)",
        "CPed::Render entered",
        "g_origPedRender",
    ))
    entity_render = extract_braced_block(source, "static void HookedEntityRender(void* entity)")
    require_tokens(entity_render, "actor base-render diagnostic", (
        "g_actorRenderTrace.find(entity)",
        "CEntity::Render reached",
        "g_origEntityRender",
    ))
    actor_audit = extract_braced_block(source, "static void AuditLiveActors()")
    require_tokens(actor_audit, "actor runtime audit", (
        "g_isPedPointerValid",
        "g_getEntityOnScreen",
        "if (poolValid != 1)",
        "dereference skipped",
        "ACTOR_AUDIT",
        "renderTrace",
        "kEntityVisibleMask",
    ))
    require_tokens(source, "actor render diagnostics registration", (
        'GetSym(gameLib, "_ZN7CEntity6RenderEv")',
        'GetSym(gameLib, "_ZN4CPed6RenderEv")',
        'GetSym(gameLib, "_ZN7CEntity13GetIsOnScreenEv")',
        "g_actorRenderTrace[gameEnt] = 0",
    ))
    special_preempt = extract_braced_block(source, "if (c.type == EntityType::Actor && specialActor)")
    require_tokens(special_preempt, "preview special slot preemption", (
        "canRecyclePrevious",
        "DestroyGameEntity(previousLive)",
        "preferredSlot = candidateSlot",
        "ReserveSpecialActorSlot(c.modelId, g_streamingInfoArray, preferredSlot)",
    ))

    confirm = extract_braced_block(source, "g_callbacks.onConfirmCatalogSelection =")
    require_order(confirm, "confirm only after live preview replacement", (
        "selected->liveType != chosen.type",
        "selected->liveModelId != chosen.modelId",
        "const bool modelChanged",
    ))
    header = read_source("src/editor_state.h")
    require_tokens(extract_braced_block(header, "struct MapEntity"), "runtime live model tracking", (
        "int32_t liveModelId = -1;",
        "EntityType liveType = EntityType::Object;",
    ))

    animation_block_hold = extract_braced_block(source, "static bool HoldActorAnimationBlock(")
    require_tokens(animation_block_hold, "safe IFP block pinning", (
        "blockIndex == 0",
        "g_addAnimBlockRef",
        "g_removeAnimBlockRef",
        "std::find(heldBlocks.begin(), heldBlocks.end(), blockIndex)",
        "g_addAnimBlockRef(blockIndex);",
        "heldBlocks.push_back(blockIndex);",
    ))
    animation_block_release = extract_braced_block(source, "static void ReleaseActorAnimationBlockRefs(")
    require_order(animation_block_release, "IFP references are released before tracking is erased", (
        "g_removeAnimBlockRef(blockIndex);",
        "g_actorAnimationBlockRefs.erase(held);",
    ))
    animation_apply = extract_braced_block(source, "static void ApplyPendingActorAnimations(")
    require_order(animation_apply, "IFP block must be resident and pinned before blending", (
        "else if (!animationBlockLoaded)",
        "g_isObjectInCdImage(animationModelId)",
        "g_requestModel(animationModelId, kAnimationStreamingRequestFlags);",
        "if (!HoldActorAnimationBlock(item.entity, animationBlockIndex))",
        "g_blendActorAnimation(entityPrefix->rwObject, groupId, animationId, 4.0f)",
    ))
    if "g_loadAllModels" in animation_apply:
        raise AssertionError("animation flow must not synchronously preload every IFP block")
    require_tokens(source, "optional Android CAnimManager IFP reference APIs", (
        '_ZN12CAnimManager15AddAnimBlockRefEi',
        '_ZN12CAnimManager18RemoveAnimBlockRefEi',
    ))
    fade_animation = extract_braced_block(source, "static bool FadeTrackedActorAnimation(")
    require_order(fade_animation, "explicit animation removal uses blend-auto-remove", (
        "SnapshotActorAnimationAssociations(clump)",
        "SafeReadMemory(&liveAssociation, applied.association",
        "kAnimationBlendAutoRemoveFlag",
        "g_setActorAnimationBlend(applied.association, 0.0f, -4.0f)",
    ))

    destroy_actor = extract_braced_block(source, "static bool DestroyGameEntity(")
    destroy_tail = destroy_actor[destroy_actor.find("reinterpret_cast<DeleteEntityFn>"):]
    require_order(destroy_tail, "release IFP refs only after actor destruction", (
        "reinterpret_cast<DeleteEntityFn>(vtable[1])(live.ptr);",
        "ForgetActorAnimationTracking(live.ptr);",
        "ReleaseActorAnimationBlockRefs(live.ptr);",
    ))
    actor_audit = extract_braced_block(source, "static void AuditLiveActors(")
    require_tokens(actor_audit, "release IFP refs after externally removed ped is confirmed invalid", (
        "if (poolValid == 0) {",
        "ForgetActorAnimationTracking(ped);",
        "ReleaseActorAnimationBlockRefs(ped);",
    ))

    animation_callback = extract_braced_block(source, "g_callbacks.onApplyActorAnimation =")
    require_tokens(animation_callback, "onApplyActorAnimation", (
        "selected->type != EntityType::Actor",
        "selected->anim.dict = dict;",
        "selected->anim.name = name;",
        "selected->anim.loop = loop;",
        "++selected->anim.revision;",
        "Animasi aktor masuk antrean",
        "SetSlotFlag(g_state.dirtySlots",
    ))
    ui_header = read_source("src/editor_ui.h")
    require_tokens(ui_header, "actor animation callback carries repeat policy", (
        "const char* name, bool loop",
    ))
    ui_source = read_source("src/editor_ui.cpp")
    preset_struct = extract_braced_block(ui_source, "struct ActorAnimationPreset")
    require_tokens(preset_struct, "actor animation presets carry repeat policy and library/name", (
        "const char* library;",
        "const char* name;",
        "bool loop;",
    ))
    preset_array = extract_braced_block(ui_source, "static const ActorAnimationPreset kActorAnimationPresets[]")
    require_tokens(preset_array, "open.mp library/name catalog categories", (
        '"Attractors"', '"Stepsit_in"', '"Stepsit_loop"', '"Stepsit_out"',
        '"BEACH"', '"Lay_Bac_Loop"', '"benchpress"', '"gym_bp_geton"',
        '"DANCING"', '"dance_loop"', '"SCRATCHING"', '"PARK"',
        '"Tai_Chi_Loop"', '"POOR"', '"WINWASH_Start"', '"SHOP"',
        '"SHP_Serve_Loop"', '"ped"', '"ATM"', '"IDLE_stance"',
    ))
    if '"_O"' in preset_array:
        raise AssertionError("object-only animation names must not be exposed to actors")
    require_tokens(ui_source, "actor animation category labels are neutral and complete", (
        '"Duduk"', '"Mengobrol"', '"Gerakan"', '"Santai"',
        '"Gestur"', '"Tarian"', '"Aktivitas"', '"Kontekstual"',
        "category >= 0 && category < 8",
        "for (int category = 0; category < 8; ++category)",
    ))
    require_tokens(ui_source, "actor animation UI callback uses library and name", (
        "preset.library, preset.name,",
        "preset.loop",
    ))
    require_tokens(ui_source, "actor animation search covers library and animation name", (
        'std::string code = std::string(preset.library) + " " + preset.name;',
        "code.find(query)",
    ))
    require_tokens(ui_source, "actor editor has separate transform and animation tabs", (
        'DrawSegTab("TRANSFORMASI"',
        'DrawSegTab("ANIMASI"',
        "state.actorEditorTab == 0",
        "state.actorEditorTab == 1",
    ))
    require_tokens(ui_source, "actor animation browser has search and category filters", (
        'TouchInputTextWithHint("##actor_animation_search"',
        "state.actorAnimationSearch",
        "ActorAnimationCategoryName(category)",
        "resultCount",
        "Tidak ada animasi yang cocok",
    ))
    require_tokens(ui_source, "actor active animation can be removed from its own tab", (
        "ANIMASI AKTIF",
        '"HAPUS ANIMASI"',
        "cb.onRemoveActorAnimation(ent->key)",
        "ent->anim.removeRequested",
    ))
    require_tokens(ui_source, "rotation reset is available after animation removal", (
        '"RESET ROTASI"',
        "ent->rot = {};",
        "Hapus animasi terlebih dahulu untuk membuka kontrol rotasi.",
    ))

    entity_transform = extract_braced_block(source, "static void ApplyEntityTransform(")
    require_tokens(entity_transform,
                   "base entity transform remains available", (
                       "g_matrixSetRotate",
                       "matrix->tx = tx",
                       "matrix->ty = ty",
                       "matrix->tz = tz",
                   ))
    require_order(entity_transform, "entity transform must synchronize RenderWare matrix", (
        "SyncEntityRwMatrix(gameEnt)",
        "if (g_updateRwFrame) g_updateRwFrame(gameEnt);",
    ))
    rw_frame_position = extract_braced_block(source, "static bool TryGetEntityRwFramePosition(")
    require_tokens(rw_frame_position, "first actor matrix promotion position source", (
        "rwObject->parent",
        "frame->modelling.pos.x",
        "frame->modelling.pos.y",
        "frame->modelling.pos.z",
    ))
    require_tokens(rotations, "animated actor rotation uses saved map placement", (
        "TryGetEntityRwFramePosition(item.entity, &framePosition)",
        "const Vec3 placementPosition = item.keepAtMapPlacement",
        "item.placement",
        "placeable->matrix->tx = placementPosition.x;",
        "placeable->matrix->ty = placementPosition.y;",
        "placeable->matrix->tz = placementPosition.z;",
    ))
    require_order(rotations, "actor orientation must not change world placement", (
        "const bool hasLiveFramePosition =",
        "TryGetEntityRwFramePosition(item.entity, &liveFramePosition)",
        "const Vec3 positionBeforeOrientation = item.keepAtMapPlacement",
        "if (g_setPlaceableOrientation)",
        "const Vec3 positionAfterOrientation = GetEntityPosition(item.entity);",
        "placeable->matrix->tx = positionBeforeOrientation.x;",
        "placeable->matrix->ty = positionBeforeOrientation.y;",
        "placeable->matrix->tz = positionBeforeOrientation.z;",
        "const bool rwMatrixSync = SyncEntityRwMatrix(item.entity);",
    ))

    rw_sync = extract_braced_block(source, "static bool SyncEntityRwMatrix(")
    require_tokens(rw_sync, "inline CEntity::UpdateRwMatrix compatibility", (
        "rwObject->parent",
        "frame->modelling",
        "destination->right.x = matrix.xx",
        "destination->up.x = matrix.xy",
        "destination->at.x = matrix.xz",
        "destination->pos.x = matrix.tx",
        "kRwMatrixInternalIdentity",
        "kRwMatrixTypeOrthonormal",
    ))
    require_order(rw_sync, "RenderWare matrix fields are copied before cache flags are invalidated", (
        "destination->pos.z = matrix.tz;",
        "destination->flags &= ~(kRwMatrixInternalIdentity | kRwMatrixTypeOrthonormal);",
    ))
    if "g_updateRwMatrix" in source:
        raise AssertionError("inline CEntity::UpdateRwMatrix must not be resolved as an exported symbol")

    logger = extract_braced_block(source, "static void WriteLog(")
    require_tokens(logger, "session log continues appending within one run", (
        'std::fopen(g_logPath.c_str(), "a")',
        'std::fprintf(f, "[%s] %s\\n", ts, msg)',
        "std::fclose(f);",
    ))

    log_session = extract_braced_block(source, "static bool BeginLogSession()")
    require_tokens(log_session, "session log resets only once at plugin startup", (
        "if (g_logSessionStarted) return true;",
        'std::fopen(g_logPath.c_str(), "w")',
        "g_logSessionStarted = true;",
        "=== New GTA SA session ===",
        "std::fflush(f)",
        "std::fclose(f)",
    ))

    log_init = extract_braced_block(source, "static void InitDataDirectories()")
    require_order(log_init, "start a new log session after root directory is ready", (
        "if (!EnsureDirTree(root, &error))",
        'g_logPath = root + "/DamzMapEditor.log";',
        "BeginLogSession()",
        'const std::array<std::string, 5> directories',
        'WriteLog("Using Android_unprotected map directory:',
    ))

    print("protected_core_checks: PASS")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except AssertionError as error:
        print(f"protected_core_checks: FAIL: {error}", file=sys.stderr)
        raise SystemExit(1)
