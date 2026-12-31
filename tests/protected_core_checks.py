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
    require_tokens(source, "SA-MP runtime registration", (
        "IDE ",
        "IMG ",
        "COLFILE 0 ",
        "_ZN11CFileLoader9LoadLevelEPKc",
        "sampRuntimeReady",
    ))

    col_guard = extract_braced_block(source, "static bool PrepareSafeCollisionFile(")
    require_order(col_guard, "SA-MP COL overflow guard", (
        "IsSupportedColMagic(header)",
        "sizeField < 24u",
        "payloadSize > sourceSize - static_cast<uint64_t>(payloadOffset)",
        "payloadSize > kMaxSafeColDataSize",
        "input.seekg(",
        "output.write(header",
        "::rename(tempPath.c_str(), safePath.c_str())",
    ))
    require_tokens(source, "SA-MP COL guard constants and diagnostics", (
        "kMaxSafeColDataSize = 0x8000",
        "AllSAMPCOLs_safe.col",
        "skippedOversize",
        "will register without custom collision",
    ))

    runtime_prepare = extract_braced_block(source, "static bool PrepareSampRuntimeDat()")
    require_order(runtime_prepare, "SA-MP DAT collision safety", (
        "PrepareSafeCollisionFile(",
        "if (safeColAliasReady)",
        'out << "COLFILE 0 DMSAMP.COL\\n";',
        'out << "EXIT\\n";',
    ))
    require_tokens(source, "SA-MP short relative asset aliases", (
        "EnsureGameRootAlias",
        '"DMSAMP.IDE"',
        '"DMSAMP.IMG"',
        '"DMSAMP.COL"',
        'out << "IDE DMSAMP.IDE\\n";',
        'out << "IMG DMSAMP.IMG\\n";',
    ))
    if 'out << "IMG " << imgPath' in runtime_prepare or 'out << "IDE " << idePath' in runtime_prepare:
        raise AssertionError("SA-MP DAT still contains a long absolute IDE/IMG path")

    ui_source = read_source("src/editor_ui.cpp")
    catalog_ui = extract_braced_block(ui_source, "static void DrawCatalogTab(EditorState& state, const EntityCatalog& catalog, const EditorUiCallbacks& cb, float s)")
    require_tokens(catalog_ui, "SA-MP catalog filter UI", (
        'DrawSegTab("SA-MP", sampOnly',
        'DrawSegTab("Obj", !sampOnly',
        'filterGap * 4.0f) / 5.0f',
        'cache.sampOnly != sampOnly',
        '!IsSampCatalogObjectEntry(catalog.All()[index])',
        'bool numericModelIdQuery = sampOnly',
        'if (numericModelIdQuery) searchCategory = "";',
        'if (sampOnly) kindLabel = "SA-MP";',
    ))
    samp_filter = extract_braced_block(ui_source, "static bool IsSampCatalogObjectEntry(")
    require_tokens(samp_filter, "SA-MP catalog source allowlist", (
        'entry.source == "samp_local"',
        'entry.source == "sa_stock"',
        'entry.source == "gta_sa_ide_objs"',
    ))
    if "ImGui::BeginDisabled(sampOnly)" in catalog_ui:
        raise AssertionError("SA-MP mode still disables ordinary catalog tabs")

    catalog_loader = extract_braced_block(read_source("src/catalog.cpp"), "bool EntityCatalog::LoadCatalogText(")
    require_tokens(catalog_loader, "linear-time catalog indexes", (
        "exactIndex.reserve(entries_.size() + expectedRows)",
        "objectModelIndex.reserve(entries_.size() + expectedRows)",
        "objectModelIndex.find(entry.modelId)",
        "exactIndex.find(key)",
        "exactIndex.insert_or_assign",
    ))
    if "entries_.erase(std::remove_if(entries_.begin(), entries_.end()" in catalog_loader:
        raise AssertionError("SA-MP catalog loading still erases/moves the entire catalog per imported model")
    if "std::find_if(entries_.begin(), entries_.end()" in catalog_loader:
        raise AssertionError("catalog row duplicate checks still scan the full catalog")

    init_load = extract_braced_block(source, "ON_MOD_LOAD()")
    require_tokens(init_load, "startup timing diagnostics", (
        'logInitStage("PrepareSampRuntimeDat")',
        'logInitStage("LoadEmbeddedStockCatalog")',
        'logInitStage("LoadCustomCatalogFile")',
        'logInitStage("RefreshSlotList")',
        'INIT_STAGE %s elapsed=%lldms.',
    ))

    streaming_guard = extract_braced_block(source, "static void FlushWorldCommands()")
    require_order(streaming_guard, "preview model ID bounds guard", (
        "constexpr int32_t kMaxModelInfoId = 20000;",
        "if (c.modelId < 0 || c.modelId >= kMaxModelInfoId)",
        "g_requestModel(c.modelId, kStreamingRequestFlags);",
    ))
    require_tokens(streaming_guard, "preview invalid model diagnostics", (
        "MODEL_STAGE rejected invalid model id=%d",
        "ID model di luar batas streaming GTA; preview dibatalkan agar tidak crash.",
    ))

    enqueue = extract_braced_block(source, "static void EnqueueWorldCommand(const WorldCommand& cmd)")
    require_tokens(enqueue, "EnqueueWorldCommand", (
        "if (it->cmd == WorldCmdType::Delete) return;",
        "it->generation > cmd.generation",
        "else if (cmd.cmd == WorldCmdType::Delete)",
        "g_worldCmdQueue.push_back(cmd);",
    ))

    print("protected_core_checks: PASS")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except AssertionError as error:
        print(f"protected_core_checks: FAIL: {error}", file=sys.stderr)
        raise SystemExit(1)
