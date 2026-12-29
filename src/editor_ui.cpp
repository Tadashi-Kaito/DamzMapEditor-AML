#include "editor_ui.h"

#if DAMZ_HAS_IMGUI
#include "imgui.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace damz::mapedit {
namespace {

const ImVec4 kBg        = ImVec4(0.063f, 0.067f, 0.086f, 0.96f); // #101116
const ImVec4 kCard      = ImVec4(0.094f, 0.102f, 0.129f, 1.00f); // #181A21
const ImVec4 kCardHover = ImVec4(0.122f, 0.133f, 0.173f, 1.00f); // #1F222C
const ImVec4 kBorder    = ImVec4(0.153f, 0.165f, 0.212f, 1.00f); // #272A36
const ImVec4 kAccent    = ImVec4(0.376f, 0.384f, 0.965f, 1.00f); // #6062F6
const ImVec4 kDanger    = ImVec4(0.937f, 0.267f, 0.267f, 1.00f); // #EF4444
const ImVec4 kSuccess   = ImVec4(0.176f, 0.831f, 0.749f, 1.00f); // #2DD4BF
const ImVec4 kText      = ImVec4(0.953f, 0.957f, 0.965f, 1.00f);
const ImVec4 kMuted     = ImVec4(0.510f, 0.537f, 0.608f, 1.00f);

static const char* VehicleClassTag(VehicleClass cls) {
    switch (cls) {
        case VehicleClass::Boat: return "BOAT";
        case VehicleClass::Plane: return "PLANE";
        case VehicleClass::Heli: return "HELI";
        default: return "LAND";
    }
}

static const char* EntityTag(const CatalogEntry& e) {
    if (e.type == EntityType::Actor) return "ACT";
    if (e.type == EntityType::Vehicle) return VehicleClassTag(e.vehicleClass);
    return "OBJ";
}

static MapEntity* FindSelectedEntity(EditorState& state) {
    if (!state.hasSelection) return nullptr;
    for (MapEntity& e : state.entities) {
        if (e.key == state.selectedKey) return &e;
    }
    return nullptr;
}

static bool DrawSegTab(const char* label, bool selected) {
    ImGui::PushStyleColor(ImGuiCol_Button, selected ? kAccent : kCard);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, selected ? kAccent : kCardHover);
    ImGui::PushStyleColor(ImGuiCol_Text, selected ? kText : kMuted);
    const bool clicked = ImGui::Button(label);
    ImGui::PopStyleColor(3);
    return clicked;
}

static void DrawMapsTab(EditorState& state, const EditorUiCallbacks& cb) {
    ImGui::TextColored(kMuted, "Active Slot");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(92.0f);
    ImGui::InputInt("##slot_in", &state.activeSlot);
    if (state.activeSlot < 0) state.activeSlot = 0;

    if (ImGui::Button("Load Slot", ImVec2(-1.0f, 36.0f)) && cb.onLoadSlot) {
        cb.onLoadSlot(state.activeSlot);
    }
    if (ImGui::Button("Save Atomic", ImVec2(-1.0f, 36.0f)) && cb.onSaveSlot) {
        cb.onSaveSlot(state.activeSlot);
    }
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.09f, 0.12f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, kDanger);
    if (ImGui::Button("Unload Slot", ImVec2(-1.0f, 34.0f)) && cb.onUnloadSlot) {
        cb.onUnloadSlot(state.activeSlot);
    }
    ImGui::PopStyleColor(2);

    ImGui::Separator();
    ImGui::BeginChild("##maps_scroll", ImVec2(0, 0), false);
    ImGui::TextColored(kMuted, "Slots (%zu)", state.slots.size());
    for (const MapSlotInfo& info : state.slots) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "mapping_%d.json (%zu)%s",
                      info.slot, info.entityCount, info.dirty ? "*" : "");
        if (ImGui::Selectable(buf, state.activeSlot == info.slot)) {
            state.activeSlot = info.slot;
        }
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextColored(kMuted, "Entities in Slot %d", state.activeSlot);
    size_t shown = 0;
    for (MapEntity& e : state.entities) {
        if (e.key.ownerSlot != state.activeSlot) continue;
        char label[128];
        std::snprintf(label, sizeof(label), "#%llu [%d] %s##ent_%llu",
                      static_cast<unsigned long long>(e.key.uid),
                      e.modelId,
                      e.label.c_str(),
                      static_cast<unsigned long long>(e.key.uid));
        if (ImGui::Button(label, ImVec2(-1.0f, 32.0f))) {
            state.hasSelection = true;
            state.selectedKey = e.key;
            state.backup = { true, e.key, e.pos, e.rot, e.scale };
            state.uiMode = UiMode::Gizmo;
            state.lastStatus = "Editing " + e.label;
        }
        ++shown;
    }
    if (shown == 0) {
        ImGui::TextColored(kMuted, "  (empty)");
    }
    ImGui::EndChild();
}

static void DrawCatalogTab(EditorState& state, const EntityCatalog& catalog, const EditorUiCallbacks& cb) {
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##cat_search", "Cari nama / ID...", state.searchQuery, sizeof(state.searchQuery));

    if (DrawSegTab("All", state.catalogTypeFilter == 0)) state.catalogTypeFilter = 0;
    ImGui::SameLine();
    if (DrawSegTab("Obj", state.catalogTypeFilter == 1)) state.catalogTypeFilter = 1;
    ImGui::SameLine();
    if (DrawSegTab("Act", state.catalogTypeFilter == 2)) state.catalogTypeFilter = 2;
    ImGui::SameLine();
    if (DrawSegTab("Veh", state.catalogTypeFilter == 3)) state.catalogTypeFilter = 3;

    ImGui::Separator();
    const auto filtered = catalog.Filter(state.catalogTypeFilter, state.searchQuery);
    ImGui::BeginChild("##cat_list", ImVec2(0, 0), false);
    for (size_t i = 0; i < filtered.size(); ++i) {
        const CatalogEntry& e = filtered[i];
        char label[160];
        std::snprintf(label, sizeof(label), "[%s %d] %s##cat_%zu",
                      EntityTag(e), e.modelId, e.name.c_str(), i);
        if (ImGui::Button(label, ImVec2(-1.0f, 36.0f)) && cb.onSpawnEntity) {
            cb.onSpawnEntity(e);
        }
    }
    ImGui::EndChild();
}

static void DrawEditTab(EditorState& state) {
    ImGui::TextColored(kMuted, "Transform Speed");
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::SliderFloat("##speed", &state.gizmoSpeed, 0.1f, 5.0f, "%.1fx");

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextColored(kMuted, "World Entities: %zu", state.entities.size());
    ImGui::TextColored(kMuted, "Active Slot: %d", state.activeSlot);
    ImGui::TextColored(kMuted, "Coord Space: world");
    ImGui::Spacing();
    ImGui::TextWrapped("Status: %s", state.lastStatus.c_str());
    ImGui::Spacing();
    if (ImGui::Button("Hide UI (Tap edge to open)", ImVec2(-1.0f, 32.0f))) {
        state.uiMode = UiMode::Chip;
    }
}

static void DrawTransformGizmo(EditorState& state, const EditorUiCallbacks& cb, float displayW, float displayH) {
    MapEntity* ent = FindSelectedEntity(state);
    if (!ent) {
        state.uiMode = UiMode::Rail;
        state.railTab = RailTab::Catalog;
        return;
    }

    const bool isActor = (ent->type == EntityType::Actor);
    const float w = std::min(displayW * 0.44f, 340.0f);
    const float h = isActor ? 320.0f : 244.0f;
    ImGui::SetNextWindowPos(ImVec2(displayW - w - 14.0f, displayH - h - 14.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);

    const ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings;

    if (ImGui::Begin("##DamzGizmo", nullptr, flags)) {
        ImGui::Text("%s [%d]", ent->label.c_str(), ent->modelId);
        ImGui::SameLine();
        ImGui::TextColored(kMuted, "(S%d:#%llu)", ent->key.ownerSlot, static_cast<unsigned long long>(ent->key.uid));
        ImGui::Separator();

        const float step = 0.25f * state.gizmoSpeed;
        ImGui::DragFloat3("Pos", &ent->pos.x, step);
        ImGui::DragFloat3("Rot", &ent->rot.x, 1.0f * state.gizmoSpeed);
        ImGui::DragFloat("Scale", &ent->scale, 0.05f, 0.1f, 10.0f);
        ImGui::SliderFloat("Speed", &state.gizmoSpeed, 0.1f, 5.0f, "%.1fx");

        if (isActor) {
            ImGui::Separator();
            char dictBuf[64] = {};
            char nameBuf[64] = {};
            std::strncpy(dictBuf, ent->anim.dict.c_str(), sizeof(dictBuf) - 1);
            std::strncpy(nameBuf, ent->anim.name.c_str(), sizeof(nameBuf) - 1);
            if (ImGui::InputText("Anim Dict", dictBuf, sizeof(dictBuf))) {
                ent->anim.dict = dictBuf;
            }
            if (ImGui::InputText("Anim Name", nameBuf, sizeof(nameBuf))) {
                ent->anim.name = nameBuf;
            }
            ImGui::Checkbox("Loop Anim", &ent->anim.loop);
        }

        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.11f, 0.35f, 0.31f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, kSuccess);
        if (ImGui::Button("OK", ImVec2(96.0f, 38.0f)) && cb.onTransformOk) {
            cb.onTransformOk();
        }
        ImGui::PopStyleColor(2);
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button, kCardHover);
        if (ImGui::Button("Cancel", ImVec2(96.0f, 38.0f)) && cb.onTransformCancel) {
            cb.onTransformCancel();
        }
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.24f, 0.10f, 0.13f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, kDanger);
        if (ImGui::Button("Del", ImVec2(-1.0f, 38.0f)) && cb.onDeleteSelected) {
            cb.onDeleteSelected();
        }
        ImGui::PopStyleColor(2);
    }
    ImGui::End();
}

} // namespace

void ApplyEditorTheme(float scale) {
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 12.0f * scale;
    st.FrameRounding = 8.0f * scale;
    st.WindowBorderSize = 1.0f;
    st.WindowPadding = ImVec2(10.0f * scale, 10.0f * scale);
    st.ItemSpacing = ImVec2(6.0f * scale, 6.0f * scale);

    ImVec4* c = st.Colors;
    c[ImGuiCol_WindowBg] = kBg;
    c[ImGuiCol_Border] = kBorder;
    c[ImGuiCol_Text] = kText;
    c[ImGuiCol_Button] = kCard;
    c[ImGuiCol_ButtonHovered] = kCardHover;
    c[ImGuiCol_ButtonActive] = kAccent;
    c[ImGuiCol_FrameBg] = kCard;
    c[ImGuiCol_SliderGrab] = kAccent;
    c[ImGuiCol_Separator] = kBorder;
}

void DrawMapEditorUi(EditorState& state,
                     const EntityCatalog& catalog,
                     const EditorUiCallbacks& callbacks,
                     float displayW,
                     float displayH,
                     float dt) {
    if (state.uiMode == UiMode::Hidden) return;

    const float targetSlide = (state.uiMode == UiMode::Rail) ? 1.0f : 0.0f;
    const float blend = std::clamp(dt * 12.0f, 0.0f, 1.0f);
    state.railSlideProgress += (targetSlide - state.railSlideProgress) * blend;

    if (state.uiMode == UiMode::Gizmo) {
        DrawTransformGizmo(state, callbacks, displayW, displayH);
        return;
    }

    // Compact right-edge Chip to open the Tall Right Rail
    if (state.uiMode == UiMode::Chip) {
        ImGui::SetNextWindowPos(ImVec2(displayW - 96.0f, displayH * 0.42f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(84.0f, 46.0f), ImGuiCond_Always);
        const ImGuiWindowFlags flags =
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoScrollbar;
        if (ImGui::Begin("##DamzMapChip", nullptr, flags)) {
            ImGui::PushStyleColor(ImGuiCol_Button, kAccent);
            if (ImGui::Button("MAP", ImVec2(-1.0f, -1.0f))) {
                state.uiMode = UiMode::Rail;
            }
            ImGui::PopStyleColor();
        }
        ImGui::End();
    }

    // Tall Right Rail (vertical slim panel sliding from right edge)
    if (state.railSlideProgress > 0.02f) {
        const float railW = std::min(displayW * 0.32f, 268.0f);
        const float railH = displayH - 24.0f;
        const float xPos = displayW - (railW + 12.0f) * state.railSlideProgress;

        ImGui::SetNextWindowPos(ImVec2(xPos, 12.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(railW, railH), ImGuiCond_Always);
        const ImGuiWindowFlags flags =
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings;

        if (ImGui::Begin("##DamzRightRail", nullptr, flags)) {
            ImGui::Text("DAMZ MAP");
            ImGui::SameLine();
            ImGui::SetCursorPosX(railW - 44.0f);
            if (ImGui::Button("X", ImVec2(28.0f, 26.0f))) {
                state.uiMode = UiMode::Chip;
            }

            if (DrawSegTab("Maps", state.railTab == RailTab::Maps)) state.railTab = RailTab::Maps;
            ImGui::SameLine();
            if (DrawSegTab("Catalog", state.railTab == RailTab::Catalog)) state.railTab = RailTab::Catalog;
            ImGui::SameLine();
            if (DrawSegTab("Edit", state.railTab == RailTab::Edit)) state.railTab = RailTab::Edit;
            ImGui::Separator();

            if (state.railTab == RailTab::Maps) {
                DrawMapsTab(state, callbacks);
            } else if (state.railTab == RailTab::Catalog) {
                DrawCatalogTab(state, catalog, callbacks);
            } else {
                DrawEditTab(state);
            }
        }
        ImGui::End();
    }
}

} // namespace damz::mapedit

#else
namespace damz::mapedit {
void ApplyEditorTheme(float) {}
void DrawMapEditorUi(EditorState&, const EntityCatalog&, const EditorUiCallbacks&, float, float, float) {}
} // namespace damz::mapedit
#endif
