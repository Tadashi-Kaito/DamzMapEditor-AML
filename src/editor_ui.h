#pragma once

#include "catalog.h"
#include "editor_state.h"
#include <functional>

namespace damz::mapedit {

struct UiTouchRect {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
};

struct EditorUiCallbacks {
    std::function<void(int32_t slot)> onLoadSlot;
    std::function<void(int32_t slot)> onSaveSlot;
    std::function<void(int32_t slot)> onUnloadSlot;
    std::function<bool(const char* mappingName)> onNewSlot;
    std::function<void(const CatalogEntry& entry)> onSpawnEntity;
    std::function<void(const CatalogEntry& entry)> onCycleCatalog;
    std::function<void()> onConfirmCatalogSelection;
    std::function<void()> onCancelCatalogSelection;
    std::function<void(const MapEntity& entity)> onTransformChanged;
    std::function<void()> onTransformOk;
    std::function<void()> onTransformCancel;
    std::function<void()> onDeleteSelected;
    std::function<void(int32_t modelId)> onWorldPickTarget;
    std::function<void(uint64_t token)> onWorldSelectInstance;
    std::function<void()> onWorldAddTargetToGroup;
    std::function<void()> onWorldClearGroup;
    std::function<void()> onWorldDeleteTarget;
    std::function<void()> onWorldUndo;
};

void ApplyEditorTheme(float scale = 1.35f, float opacity = 0.72f);
void DrawMapEditorUi(EditorState& state,
                     const EntityCatalog& catalog,
                     const EditorUiCallbacks& callbacks,
                     float displayW,
                     float displayH,
                     float dt,
                     std::vector<UiTouchRect>* touchCaptureRects = nullptr);

} // namespace damz::mapedit
