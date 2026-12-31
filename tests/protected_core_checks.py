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
    ui = read_source("src/editor_ui.cpp")

    # The catalog must expose a dedicated SA-MP object page without an actor tab.
    require_tokens(ui, "SA-MP catalog UI", (
        'DrawSegTab("OBJEK GTA"',
        'DrawSegTab("KENDARAAN"',
        'DrawSegTab("SA-MP"',
        "IsSampObjectEntry(entry)",
        "OBJEK SA-MP",
        "Pengaturan ukuran berlaku untuk objek GTA dan SA-MP.",
    ))
    if 'DrawSegTab("Aktor"' in ui:
        raise AssertionError("SA-MP catalog UI unexpectedly exposes an actor tab")

    # Keep the built-in world-object deletion screen available independently
    # from the mapping entity's own Hapus action.
    require_tokens(ui, "World Editor delete menu", (
        "DrawWorldTab(state, callbacks, s)",
        "PILIH OBJEK YANG DITATAP",
        "HAPUS OBJEK",
        "URUNGKAN HAPUS TERAKHIR",
    ))

    transform = extract_braced_block(source, "static void ApplyEntityTransform(")
    require_order(transform, "SA-MP RenderWare transform sync", (
        "if (g_updateRwFrame) g_updateRwFrame(gameEnt);",
        "const bool rwMatrixSync = SyncEntityRwMatrix(gameEnt);",
    ))

    transform_callback = extract_braced_block(source, "g_callbacks.onTransformChanged =")
    require_tokens(transform_callback, "live transform callback", (
        "WorldCmdType::UpdateTransform",
        "ent.pos",
        "ent.rot",
        "ent.scale",
        "update.axisScale = ent.axisScale;",
        "EnqueueWorldCommand(update);",
    ))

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

    flush = extract_braced_block(source, "static void FlushWorldCommands()")
    require_tokens(flush, "FlushWorldCommands", (
        "current->worldSpawnGeneration == c.generation",
        "current->type == c.type",
        "current->modelId == c.modelId",
        "Dropped stale picker preview spawn",
    ))

    runtime_loader = extract_braced_block(source, "static void HookedFileLoaderLoadLevel(const char* datPath)")
    require_order(runtime_loader, "SA-MP runtime loader", (
        "IsRetailGtaDat(datPath)",
        "original(g_sampRuntimeDatPath.c_str());",
        "original(datPath);",
    ))
    game_process = extract_braced_block(source, "static void HookedGameProcess()")
    require_order(game_process, "deferred SA-MP IDE/COL registration", (
        "const bool hasPlayer",
        "g_sampRuntimeDatInjected",
        "g_sampRuntimePostDatInjected = true;",
        "g_origFileLoaderLoadLevel",
        "g_sampRuntimePostDatPath.c_str()",
    ))
    require_tokens(source, "split SA-MP runtime DAT", (
        "DAMZ_SAMP_IMG.DAT",
        "DAMZ_SAMP_IDE_COL.DAT",
        "IMG registration returned; loading retail GTA.DAT",
        "player ready; registering SA-MP IDE/COL after startup",
        "deferred IDE/COL registration complete",
    ))
    require_tokens(source, "SA-MP runtime registration", (
        "IDE ",
        "IMG ",
        "COLFILE 0 ",
        "_ZN11CFileLoader9LoadLevelEPKc",
        "sampRuntimeReady",
    ))

    enqueue = extract_braced_block(source, "static void EnqueueWorldCommand(const WorldCommand& cmd)")
    require_tokens(enqueue, "EnqueueWorldCommand", (
        "if (it->cmd == WorldCmdType::Delete) return;",
        "it->generation > cmd.generation",
        "else if (cmd.cmd == WorldCmdType::Delete)",
        "g_worldCmdQueue.push_back(cmd);",
    ))

    lod_index = extract_braced_block(source, "static void BuildLodObjectModelIndex()")
    require_tokens(lod_index, "BuildLodObjectModelIndex", (
        "entry.type != EntityType::Object",
        "entry.modelName[0]",
        "g_lodObjectModelIds.insert(entry.modelId)",
        "g_lodObjectModelIds.insert(3553)",
    ))

    cover_hook = extract_braced_block(source, "static bool HookedCanBeUsedToTakeCoverBehind(void* object)")
    require_tokens(cover_hook, "HookedCanBeUsedToTakeCoverBehind", (
        "g_lodObjectModelIds.find(modelId)",
        "return false;",
        "g_origCanBeUsedToTakeCoverBehind",
    ))

    on_mod_load = extract_braced_block(source, "ON_MOD_LOAD()")
    require_tokens(on_mod_load, "ON_MOD_LOAD", (
        "BuildLodObjectModelIndex();",
        "_ZN7CObject26CanBeUsedToTakeCoverBehindEv",
        "HookedCanBeUsedToTakeCoverBehind",
    ))

    print("protected_core_checks: PASS")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except AssertionError as error:
        print(f"protected_core_checks: FAIL: {error}", file=sys.stderr)
        raise SystemExit(1)
