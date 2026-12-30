#include "editor_ui.h"
#include "map_storage.h"

#if DAMZ_HAS_IMGUI
#include "imgui.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace damz::mapedit {
namespace {

const ImVec4 kAccent    = ImVec4(0.376f, 0.384f, 0.965f, 1.00f); // #6062F6
const ImVec4 kDanger    = ImVec4(0.937f, 0.267f, 0.267f, 1.00f); // #EF4444
const ImVec4 kSuccess   = ImVec4(0.176f, 0.831f, 0.749f, 1.00f); // #2DD4BF
const ImVec4 kText      = ImVec4(0.965f, 0.970f, 0.985f, 1.00f);
const ImVec4 kMuted     = ImVec4(0.620f, 0.650f, 0.730f, 1.00f);

static ImVec4 WithAlpha(const ImVec4& col, float alpha) {
    return ImVec4(col.x, col.y, col.z, std::clamp(alpha, 0.0f, 1.0f));
}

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

static bool TouchButton(const char* label, const ImVec2& size);

struct ActorAnimationPreset {
    int category;
    const char* label;
    const char* library;
    const char* name;
    bool loop;
};

static const char* ActorAnimationCategoryName(int category) {
    static const char* names[] = {
        "Duduk", "Mengobrol", "Gerakan", "Santai", "Gestur", "Tarian", "Aktivitas",
        "Kontekstual"
    };
    return (category >= 0 && category < 8) ? names[category] : names[0];
}

// Curated from the open.mp animation resource. The source index is deliberately
// not stored here: GTA resolves the native association from library + name.
// General actor clips and scene-dependent clips are separated by category.
// Object-only, incomplete, paired, and vehicle-specific clips are excluded.
static const ActorAnimationPreset kActorAnimationPresets[] = {
    // Duduk
    {0, "Mulai duduk di lantai", "Attractors", "Stepsit_in", false},
    {0, "Duduk di lantai", "Attractors", "Stepsit_loop", true},
    {0, "Bangun dari duduk", "Attractors", "Stepsit_out", false},
    {0, "Berbaring santai", "BEACH", "Lay_Bac_Loop", true},
    {0, "Duduk santai di pantai (pria)", "BEACH", "ParkSit_M_loop", true},
    {0, "Duduk santai di pantai (wanita)", "BEACH", "ParkSit_W_loop", true},
    {0, "Duduk menunggu", "BEACH", "SitnWait_loop_W", true},
    {0, "Berjemur (wanita)", "BEACH", "bather", true},

    // Mengobrol
    {1, "Mengobrol santai", "MISC", "Idle_Chat_02", true},
    {1, "Berbicara sambil menggerakkan tangan", "ped", "IDLE_chat", true},

    // Santai
    {3, "Mulai melihat sekitar", "ON_LOOKERS", "lkaround_in", false},
    {3, "Melihat sekitar", "ON_LOOKERS", "lkaround_loop", true},
    {3, "Selesai melihat sekitar", "ON_LOOKERS", "lkaround_out", false},
    {3, "Mulai melihat ke atas", "ON_LOOKERS", "lkup_in", false},
    {3, "Melihat ke atas", "ON_LOOKERS", "lkup_loop", true},
    {3, "Selesai melihat ke atas", "ON_LOOKERS", "lkup_out", false},
    {3, "Bersandar santai", "MISC", "Plyrlean_loop", true},

    // Gestur
    {4, "Mulai menyilangkan tangan", "COP_AMBIENT", "Coplook_in", false},
    {4, "Berdiri menyilangkan tangan", "COP_AMBIENT", "Coplook_loop", true},
    {4, "Mengangguk dengan tangan terlipat", "COP_AMBIENT", "Coplook_nod", true},
    {4, "Akhiri pose tangan terlipat", "COP_AMBIENT", "Coplook_out", false},
    {4, "Menggeleng saat menunggu", "COP_AMBIENT", "Coplook_shake", true},
    {4, "Berpikir sambil berdiri", "COP_AMBIENT", "Coplook_think", true},
    {4, "Melihat jam tangan", "COP_AMBIENT", "Coplook_watch", true},
    {4, "Melihat ke atas sambil menunjuk", "ON_LOOKERS", "lkup_point", false},
    {4, "Mulai menunjuk ke atas", "ON_LOOKERS", "Pointup_in", false},
    {4, "Menunjuk ke atas", "ON_LOOKERS", "Pointup_loop", true},
    {4, "Selesai menunjuk ke atas", "ON_LOOKERS", "Pointup_out", false},
    {4, "Berseru sambil melihat ke atas", "ON_LOOKERS", "Pointup_shout", true},
    {4, "Mulai menunjuk ke depan", "ON_LOOKERS", "point_in", false},
    {4, "Menunjuk ke depan", "ON_LOOKERS", "point_loop", true},
    {4, "Selesai menunjuk ke depan", "ON_LOOKERS", "point_out", false},
    {4, "Bersorak A", "ON_LOOKERS", "shout_01", true},
    {4, "Bersorak B", "ON_LOOKERS", "shout_02", true},
    {4, "Mulai bersorak", "ON_LOOKERS", "shout_in", false},
    {4, "Bersorak berulang", "ON_LOOKERS", "shout_loop", true},
    {4, "Selesai bersorak", "ON_LOOKERS", "shout_out", false},
    {4, "Mulai melambaikan tangan", "ON_LOOKERS", "wave_in", false},
    {4, "Melambaikan tangan", "ON_LOOKERS", "wave_loop", true},
    {4, "Selesai melambaikan tangan", "ON_LOOKERS", "wave_out", false},
    {4, "Facepalm", "MISC", "plyr_shkhead", false},

    // Gerakan
    {2, "Bangun dari posisi jatuh", "ped", "getup", false},
    {2, "Bangun dari posisi tengkurap", "ped", "getup_front", false},
    {2, "Joging (wanita)", "ped", "JOG_femaleA", true},
    {2, "Joging (pria)", "ped", "JOG_maleA", true},

    // Santai
    {3, "Berdiri normal", "ped", "IDLE_stance", true},
    {3, "Berdiri kelelahan", "ped", "IDLE_tired", true},

    // Gestur
    {7, "Menggunakan ATM (butuh mesin ATM)", "ped", "ATM", true},
    {4, "Mengunyah permen karet", "ped", "gum_eat", true},
    {4, "Memanggil taksi", "ped", "IDLE_taxi", true},
    {4, "Memberi isyarat taksi dari kiri", "MISC", "Hiker_Pose_L", true},
    {4, "Memberi isyarat taksi dari kanan", "MISC", "Hiker_Pose", true},

    // Tarian
    {5, "Tepuk tangan A", "DANCING", "bd_clap", true},
    {5, "Tepuk tangan B", "DANCING", "bd_clap1", false},
    {5, "Menari berulang", "DANCING", "dance_loop", true},
    {5, "Gerakan tari bawah", "DANCING", "DAN_Down_A", true},
    {5, "Gerakan tari kiri", "DANCING", "DAN_Left_A", true},
    {5, "Gerakan tari utama", "DANCING", "DAN_Loop_A", true},
    {5, "Gerakan tari kanan", "DANCING", "DAN_Right_A", true},
    {5, "Gerakan tari atas", "DANCING", "DAN_Up_A", true},
    {5, "Tari gaya pria A", "DANCING", "dnce_M_a", true},
    {5, "Tari gaya pria B", "DANCING", "dnce_M_b", true},
    {5, "Tari gaya pria C", "DANCING", "dnce_M_c", true},
    {5, "Tari gaya pria D", "DANCING", "dnce_M_d", true},
    {5, "Tari gaya pria E", "DANCING", "dnce_M_e", true},
    {5, "Gerakan DJ A", "SCRATCHING", "scdldlp", true},
    {5, "Gerakan DJ B", "SCRATCHING", "scdlulp", true},
    {5, "Gerakan DJ C", "SCRATCHING", "scdrdlp", true},
    {5, "Gerakan DJ D", "SCRATCHING", "scdrulp", true},
    {5, "Gerakan DJ kiri A", "SCRATCHING", "sclng_l", true},
    {5, "Gerakan DJ kanan A", "SCRATCHING", "sclng_r", true},
    {5, "Gerakan DJ kiri B", "SCRATCHING", "scmid_l", true},
    {5, "Gerakan DJ kanan B", "SCRATCHING", "scmid_r", true},
    {5, "Gerakan DJ pendek kiri", "SCRATCHING", "scshrtl", true},
    {5, "Gerakan DJ pendek kanan", "SCRATCHING", "scshrtr", true},
    {5, "Gerakan DJ putar kiri", "SCRATCHING", "sc_ltor", false},
    {5, "Gerakan DJ putar kanan", "SCRATCHING", "sc_rtol", false},

    // Aktivitas
    {6, "Mulai gerakan tai chi", "PARK", "Tai_Chi_in", false},
    {6, "Tai chi berulang", "PARK", "Tai_Chi_Loop", true},
    {6, "Akhiri gerakan tai chi", "PARK", "Tai_Chi_Out", false},
    {7, "Mulai membersihkan jendela (butuh jendela)", "POOR", "WINWASH_Start", false},
    {7, "Membersihkan jendela (butuh jendela)", "POOR", "WINWASH_Wash2Beg", false},
    {7, "Mulai melayani pelanggan (butuh meja kasir)", "SHOP", "SHP_Serve_Start", false},
    {7, "Menunggu pelanggan (di meja kasir)", "SHOP", "SHP_Serve_Idle", true},
    {7, "Menghitung uang kasir (di meja kasir)", "SHOP", "SHP_Serve_Loop", true},
    {7, "Selesai melayani pelanggan (di meja kasir)", "SHOP", "SHP_Serve_End", false},
    {7, "Mulai latihan bench press (butuh alat)", "benchpress", "gym_bp_geton", false},
    {7, "Turunkan beban bench press (butuh alat)", "benchpress", "gym_bp_down", false},
    {7, "Angkat beban bench press A (butuh alat)", "benchpress", "gym_bp_up_A", false},
    {7, "Angkat beban bench press B (butuh alat)", "benchpress", "gym_bp_up_B", false},
    {7, "Angkat beban bench press halus (butuh alat)", "benchpress", "gym_bp_up_smooth", false},
    {7, "Selesai latihan bench press (butuh alat)", "benchpress", "gym_bp_getoff", false},
    {7, "Selebrasi setelah latihan bench press", "benchpress", "gym_bp_celebrate", false},
};

static bool DrawSegTab(const char* label, bool selected, float opacity, float height, float width = 0.0f) {
    const float btnAlpha = selected ? std::clamp(opacity + 0.18f, 0.65f, 0.96f)
                                    : std::clamp(opacity * 0.90f, 0.30f, 0.85f);
    const ImVec4 card = WithAlpha(ImVec4(0.094f, 0.102f, 0.129f, 1.0f), btnAlpha);
    const ImVec4 cardHover = WithAlpha(ImVec4(0.145f, 0.158f, 0.210f, 1.0f), std::min(btnAlpha + 0.12f, 0.95f));

    ImGui::PushStyleColor(ImGuiCol_Button, selected ? WithAlpha(kAccent, btnAlpha) : card);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, selected ? WithAlpha(kAccent, 0.98f) : cardHover);
    ImGui::PushStyleColor(ImGuiCol_Text, selected ? kText : kMuted);
    const bool clicked = TouchButton(label, ImVec2(width, height));
    ImGui::PopStyleColor(3);
    return clicked;
}



struct TouchScrollState {
    bool pressedInside = false;
    bool dragging = false;
    ImVec2 pressPosition {};
};

// ImGui receives Android touch input as mouse input. Only a deliberate
// vertical finger drag scrolls the active panel/list. Small thumb movement
// while holding a transform button remains a button hold, not a scroll.
static bool ApplyTouchDragScroll(TouchScrollState& state) {
    const bool down = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    ImGuiIO& io = ImGui::GetIO();
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        state.pressedInside = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
        state.dragging = false;
        state.pressPosition = io.MousePos;
    }

    if (down && state.pressedInside) {
        if (!state.dragging) {
            const float dx = io.MousePos.x - state.pressPosition.x;
            const float dy = io.MousePos.y - state.pressPosition.y;
            state.dragging = std::fabs(dy) >= 12.0f &&
                             std::fabs(dy) >= std::fabs(dx) * 1.10f;
        }
        if (state.dragging) {
            // Swipe up (negative finger delta) moves the content down.
            ImGui::SetScrollY(ImGui::GetScrollY() - io.MouseDelta.y);
        }
        return state.dragging;
    }

    // Keep controls disabled on the release frame so a completed swipe
    // cannot accidentally activate the last row beneath the finger.
    const bool consumedGesture = state.dragging;
    state.pressedInside = false;
    state.dragging = false;
    return consumedGesture;
}

// The overlay should capture only actual editor controls and scrollable
// lists. Touches over unused panel background or open gameplay stay with GTA.
static std::vector<UiTouchRect>* g_touchCaptureRects = nullptr;

static void CaptureLastItemForTouch() {
    if (!g_touchCaptureRects) return;
    const ImVec2 lo = ImGui::GetItemRectMin();
    const ImVec2 hi = ImGui::GetItemRectMax();
    if (hi.x > lo.x && hi.y > lo.y) {
        g_touchCaptureRects->push_back({lo.x, lo.y, hi.x, hi.y});
    }
}

static void CaptureCurrentWindowForTouch() {
    if (!g_touchCaptureRects) return;
    const ImVec2 lo = ImGui::GetWindowPos();
    const ImVec2 size = ImGui::GetWindowSize();
    const ImVec2 hi(lo.x + size.x, lo.y + size.y);
    if (hi.x > lo.x && hi.y > lo.y) {
        g_touchCaptureRects->push_back({lo.x, lo.y, hi.x, hi.y});
    }
}

static bool TouchButton(const char* label, const ImVec2& size) {
    const bool pressed = ImGui::Button(label, size);
    CaptureLastItemForTouch();
    return pressed;
}

// Translation controls support press-and-hold. A short initial delay prevents
// accidental jumps; subsequent repeats are frame-rate independent.
static bool TouchRepeatButton(const char* label, const ImVec2& size) {
    bool pressed = ImGui::Button(label, size);
    const ImGuiID id = ImGui::GetItemID();
    const bool active = ImGui::IsItemActive();
    const bool down = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    static ImGuiID repeatId = 0;
    static float heldSeconds = 0.0f;
    static float repeatAccumulator = 0.0f;
    static bool firedWhileHeld = false;

    if (active && down) {
        if (repeatId != id) {
            repeatId = id;
            heldSeconds = 0.0f;
            repeatAccumulator = 0.0f;
            firedWhileHeld = true;
            // Apply one transform step as soon as the finger touches the button.
            pressed = true;
        } else {
            const float dt = std::clamp(ImGui::GetIO().DeltaTime, 0.0f, 0.05f);
            heldSeconds += dt;
            if (heldSeconds >= 0.30f) {
                repeatAccumulator += dt;
                if (repeatAccumulator >= 0.085f) {
                    repeatAccumulator -= 0.085f;
                    pressed = true;
                }
            }
        }
    }

    // ImGui's normal Button activates on release. Suppress it when the same
    // finger already applied an immediate press/hold transform step.
    if (ImGui::IsItemDeactivated() && repeatId == id) {
        if (firedWhileHeld) pressed = false;
        repeatId = 0;
        heldSeconds = 0.0f;
        repeatAccumulator = 0.0f;
        firedWhileHeld = false;
    }
    CaptureLastItemForTouch();
    return pressed;
}

static bool TouchSelectable(const char* label, bool selected,
                            ImGuiSelectableFlags flags = 0,
                            const ImVec2& size = ImVec2(0.0f, 0.0f)) {
    const bool pressed = ImGui::Selectable(label, selected, flags, size);
    CaptureLastItemForTouch();
    return pressed;
}

static bool TouchInputTextWithHint(const char* label, const char* hint,
                                   char* buffer, size_t bufferSize,
                                   ImGuiInputTextFlags flags = 0) {
    const bool changed = ImGui::InputTextWithHint(label, hint, buffer, bufferSize, flags);
    CaptureLastItemForTouch();
    return changed;
}

static bool TouchInputText(const char* label, char* buffer, size_t bufferSize,
                           ImGuiInputTextFlags flags = 0) {
    const bool changed = ImGui::InputText(label, buffer, bufferSize, flags);
    CaptureLastItemForTouch();
    return changed;
}

static bool TouchSliderFloat(const char* label, float* value, float minValue,
                             float maxValue, const char* format = "%.3f",
                             ImGuiSliderFlags flags = 0) {
    const bool changed = ImGui::SliderFloat(label, value, minValue, maxValue, format, flags);
    CaptureLastItemForTouch();
    return changed;
}

static bool TouchCheckbox(const char* label, bool* value) {
    const bool changed = ImGui::Checkbox(label, value);
    CaptureLastItemForTouch();
    return changed;
}

static void TouchInvisibleButton(const char* id, const ImVec2& size,
                                 ImGuiButtonFlags flags = 0) {
    ImGui::InvisibleButton(id, size, flags);
    CaptureLastItemForTouch();
}

static bool TouchBeginChild(const char* id, const ImVec2& size, bool border,
                            ImGuiWindowFlags flags) {
    const bool visible = ImGui::BeginChild(id, size, border, flags);
    if (visible) CaptureCurrentWindowForTouch();
    return visible;
}

static bool TouchBeginPopupModal(const char* name, bool* open,
                                 ImGuiWindowFlags flags = 0) {
    const bool visible = ImGui::BeginPopupModal(name, open, flags);
    if (visible) CaptureCurrentWindowForTouch();
    return visible;
}

static void AppendMappingCharacter(EditorState& state, char value) {
    const size_t length = std::strlen(state.newMappingName);
    if (length + 1 >= sizeof(state.newMappingName)) return;
    state.newMappingName[length] = value;
    state.newMappingName[length + 1] = '\0';
}

static void BackspaceMappingName(EditorState& state) {
    size_t length = std::strlen(state.newMappingName);
    if (length == 0) return;
    size_t start = length - 1;
    // Remove the complete final UTF-8 codepoint if text was pasted using
    // an external keyboard; virtual keys themselves are ASCII.
    while (start > 0 &&
           (static_cast<unsigned char>(state.newMappingName[start]) & 0xC0u) == 0x80u) {
        --start;
    }
    state.newMappingName[start] = '\0';
}

static void DrawMappingCharacterRow(EditorState& state, const char* keys,
                                    int rowId, float s, float rowWidth,
                                    bool center) {
    const int count = static_cast<int>(std::strlen(keys));
    if (count <= 0) return;
    const float gap = 3.0f * s;
    const float keyWidth = (rowWidth - gap * static_cast<float>(count - 1)) /
                           static_cast<float>(count);
    const float rowUsed = keyWidth * static_cast<float>(count) +
                          gap * static_cast<float>(count - 1);
    if (center && rowUsed < rowWidth) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (rowWidth - rowUsed) * 0.5f);
    }

    ImGui::PushID(rowId);
    for (int i = 0; i < count; ++i) {
        if (i > 0) ImGui::SameLine(0.0f, gap);
        const char raw = keys[i];
        char label[2] = { raw, '\0' };
        if (raw >= 'a' && raw <= 'z' && state.mappingKeyboardShift) {
            label[0] = static_cast<char>(raw - 'a' + 'A');
        }
        if (TouchButton(label, ImVec2(keyWidth, 30.0f * s))) {
            AppendMappingCharacter(state, label[0]);
        }
    }
    ImGui::PopID();
}

static void DrawMappingKeyboard(EditorState& state, float s) {
    const float rowWidth = 320.0f * s;
    const float gap = 3.0f * s;
    const float keyHeight = 30.0f * s;

    ImGui::Spacing();
    ImGui::TextDisabled("KEYBOARD SENTUH");
    DrawMappingCharacterRow(state, "1234567890", 101, s, rowWidth, false);
    DrawMappingCharacterRow(state, "qwertyuiop", 102, s, rowWidth, false);
    DrawMappingCharacterRow(state, "asdfghjkl", 103, s, rowWidth, true);

    // Shift + seven letters + underscore + delete, sized to one full row.
    const float unit = (rowWidth - gap * 9.0f) / 11.0f;
    ImGui::PushID("mapping_keyboard_bottom_letters");
    if (TouchButton(state.mappingKeyboardShift ? "SHIFT" : "shift",
                      ImVec2(unit * 1.25f, keyHeight))) {
        state.mappingKeyboardShift = !state.mappingKeyboardShift;
    }
    const char* tail = "zxcvbnm";
    for (int i = 0; i < 7; ++i) {
        ImGui::SameLine(0.0f, gap);
        char label[2] = { tail[i], '\0' };
        if (state.mappingKeyboardShift) label[0] = static_cast<char>(tail[i] - 'a' + 'A');
        if (TouchButton(label, ImVec2(unit, keyHeight))) {
            AppendMappingCharacter(state, label[0]);
        }
    }
    ImGui::SameLine(0.0f, gap);
    if (TouchButton("_", ImVec2(unit, keyHeight))) AppendMappingCharacter(state, '_');
    ImGui::SameLine(0.0f, gap);
    if (TouchButton("DEL", ImVec2(unit * 1.75f, keyHeight))) BackspaceMappingName(state);
    ImGui::PopID();

    const float bottomUnit = (rowWidth - gap * 2.0f) / 10.0f;
    ImGui::PushID("mapping_keyboard_bottom_actions");
    if (TouchButton("SPASI", ImVec2(bottomUnit * 6.0f, keyHeight))) {
        AppendMappingCharacter(state, ' ');
    }
    ImGui::SameLine(0.0f, gap);
    if (TouchButton("-", ImVec2(bottomUnit, keyHeight))) AppendMappingCharacter(state, '-');
    ImGui::SameLine(0.0f, gap);
    if (TouchButton("BERSIHKAN", ImVec2(bottomUnit * 3.0f, keyHeight))) {
        state.newMappingName[0] = '\0';
    }
    ImGui::PopID();
}

static void DrawMapsTab(EditorState& state, const EditorUiCallbacks& cb, float s) {
    const float btnH = 38.0f * s;
    const float itemH = 34.0f * s;
    const std::string mapsDir = state.dataRoot + "/maps";

    if (!state.mapDetailView) {
        ImGui::PushStyleColor(ImGuiCol_Button, WithAlpha(kAccent, std::clamp(state.uiOpacity + 0.18f, 0.55f, 0.96f)));
        if (TouchButton("+  Mapping Baru", ImVec2(-1.0f, btnH))) {
            state.newMappingName[0] = '\0';
            state.suggestedMappingName[0] = '\0';
            state.newMappingNameCollision = false;
            state.mappingKeyboardShift = false;
            state.lastStatus.clear();
            ImGui::OpenPopup("Buat Mapping Baru");
        }
        ImGui::PopStyleColor();
    }

    if (TouchBeginPopupModal("Buat Mapping Baru", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::TextColored(kAccent, "NAMA MAPPING");
        ImGui::SetNextItemWidth(320.0f * s);
        TouchInputTextWithHint("##new_mapping_name", "Contoh: Kota_Bandung",
                                 state.newMappingName, sizeof(state.newMappingName));
        ImGui::TextWrapped("Nama ini akan digunakan sebagai nama file JSON di folder maps.");

        // Keep the primary actions directly below the name field. The on-screen
        // keyboard is tall on phones and must never push the Create button
        // outside the visible popup area.
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float actionW = (320.0f * s - gap) * 0.5f;
        if (state.newMappingNameCollision) {
            ImGui::TextColored(kDanger, "Nama mapping sudah digunakan!");
            ImGui::TextWrapped("Gunakan nama otomatis berikut agar file lama tidak tertimpa:");
            ImGui::TextColored(kSuccess, "%s.json", state.suggestedMappingName);
            if (TouchButton("Gunakan nama otomatis", ImVec2(actionW, btnH))) {
                std::snprintf(state.newMappingName, sizeof(state.newMappingName), "%s",
                              state.suggestedMappingName);
                if (cb.onNewSlot && cb.onNewSlot(state.newMappingName)) {
                    state.newMappingNameCollision = false;
                    ImGui::CloseCurrentPopup();
                } else {
                    if (state.lastStatus.empty())
                        state.lastStatus = "Tidak dapat membuat mapping. Periksa penyimpanan.";
                    const std::string next = SuggestAvailableMappingName(mapsDir, state.newMappingName);
                    std::snprintf(state.suggestedMappingName, sizeof(state.suggestedMappingName),
                                  "%s", next.c_str());
                }
            }
            ImGui::SameLine(0.0f, gap);
            if (TouchButton("Ganti nama", ImVec2(-1.0f, btnH))) {
                state.newMappingNameCollision = false;
                state.suggestedMappingName[0] = '\0';
            }
            if (TouchButton("Batal", ImVec2(-1.0f, btnH))) {
                state.newMappingNameCollision = false;
                state.suggestedMappingName[0] = '\0';
                ImGui::CloseCurrentPopup();
            }
        } else {
            if (TouchButton("Buat", ImVec2(actionW, btnH))) {
                const std::string safeName = SanitizeMappingName(state.newMappingName);
                if (safeName.empty()) {
                    state.lastStatus = "Nama mapping tidak valid.";
                } else if (MappingNameExists(mapsDir, safeName)) {
                    const std::string suggestion = SuggestAvailableMappingName(mapsDir, safeName);
                    state.newMappingNameCollision = true;
                    std::snprintf(state.suggestedMappingName, sizeof(state.suggestedMappingName),
                                  "%s", suggestion.c_str());
                    state.lastStatus = "Nama mapping sudah digunakan.";
                } else if (cb.onNewSlot && cb.onNewSlot(safeName.c_str())) {
                    state.newMappingNameCollision = false;
                    ImGui::CloseCurrentPopup();
                } else if (!cb.onNewSlot) {
                    state.lastStatus = "Callback pembuatan mapping tidak tersedia.";
                } else if (state.lastStatus.empty()) {
                    state.lastStatus = "Gagal membuat mapping. Periksa folder penyimpanan.";
                }
            }
            ImGui::SameLine(0.0f, gap);
            if (TouchButton("Batal", ImVec2(-1.0f, btnH))) {
                state.newMappingNameCollision = false;
                ImGui::CloseCurrentPopup();
            }
        }

        if (!state.lastStatus.empty()) {
            ImGui::TextWrapped("%s", state.lastStatus.c_str());
        }
        DrawMappingKeyboard(state, s);
        ImGui::EndPopup();
    }

    if (!state.mapDetailView) {
        // Map picker: only create and choose files here. No slot number input
        // or active-slot controls are exposed on this first screen.
        ImGui::Spacing();
        ImGui::TextColored(kAccent, "PILIH MAPPING");
        ImGui::TextDisabled("Pilih mapping yang ingin dibuka.");

        static TouchScrollState mapPickerTouchScroll;
        TouchBeginChild("##map_picker_scroll",
                        ImVec2(0.0f, -(btnH + 54.0f * s)), false,
                        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        const bool pickerSwipeActive = ApplyTouchDragScroll(mapPickerTouchScroll);
        ImGui::BeginDisabled(pickerSwipeActive);
        if (state.slots.empty()) {
            ImGui::TextColored(kMuted, "Belum ada mapping. Buat mapping baru untuk memulai.");
        } else {
            for (const MapSlotInfo& info : state.slots) {
                std::string displayName = info.mappingName.empty()
                    ? info.filename : info.mappingName;
                if (displayName.size() > 5 &&
                    displayName.compare(displayName.size() - 5, 5, ".json") == 0) {
                    displayName.resize(displayName.size() - 5);
                }
                char row[320];
                std::snprintf(row, sizeof(row), "%s  ·  %zu objek%s##map_%d",
                              displayName.c_str(),
                              info.entityCount,
                              info.loaded ? "  ·  TERBUKA" : "",
                              info.slot);
                const bool selected = state.mapSelectionSlot == info.slot;
                if (TouchSelectable(row, selected, 0, ImVec2(0.0f, itemH))) {
                    state.mapSelectionSlot = info.slot;
                    state.lastStatus = "Mapping dipilih: " + displayName;
                }
            }
        }
        ImGui::EndDisabled();
        ImGui::EndChild();

        int32_t selectedMapSlot = -1;
        bool selectedMapLoaded = false;
        size_t selectedMapEntityCount = 0;
        std::string selectedMapName;
        for (const MapSlotInfo& info : state.slots) {
            if (info.slot == state.mapSelectionSlot) {
                selectedMapSlot = info.slot;
                selectedMapLoaded = info.loaded;
                selectedMapEntityCount = info.entityCount;
                selectedMapName = info.mappingName.empty()
                    ? info.filename : info.mappingName;
                break;
            }
        }

        if (selectedMapSlot >= 0) {
            std::string displayName = selectedMapName;
            if (displayName.size() > 5 &&
                displayName.compare(displayName.size() - 5, 5, ".json") == 0) {
                displayName.resize(displayName.size() - 5);
            }
            ImGui::TextColored(kSuccess, "Terpilih: %s", displayName.c_str());
            ImGui::TextDisabled("Objek dalam mapping: %zu", selectedMapEntityCount);
            ImGui::BeginDisabled(selectedMapLoaded);
            ImGui::PushStyleColor(ImGuiCol_Button,
                WithAlpha(kAccent, std::clamp(state.uiOpacity + 0.18f, 0.55f, 0.96f)));
            if (TouchButton("Muat Mapping", ImVec2(-1.0f, btnH)) && cb.onLoadSlot) {
                cb.onLoadSlot(selectedMapSlot);
            }
            ImGui::PopStyleColor();
            ImGui::EndDisabled();
            if (selectedMapLoaded) {
                ImGui::TextDisabled("Mapping ini sudah terbuka.");
                if (TouchButton("Buka Isi Mapping", ImVec2(-1.0f, btnH))) {
                    state.activeSlot = selectedMapSlot;
                    state.mapDetailView = true;
                }
            }
        } else if (state.slots.empty()) {
            ImGui::TextDisabled("Daftar mapping akan muncul di sini.");
        } else {
            ImGui::TextDisabled("Ketuk nama mapping untuk memilihnya.");
        }
    } else {
        // Mapping detail: save/unload actions and the exact list of entities
        // belonging to the currently active mapping.
        const MapSlotInfo* activeMap = nullptr;
        for (const MapSlotInfo& info : state.slots) {
            if (info.slot == state.activeSlot) {
                activeMap = &info;
                break;
            }
        }
        std::string activeName = activeMap
            ? (activeMap->mappingName.empty() ? activeMap->filename : activeMap->mappingName)
            : ("Mapping " + std::to_string(state.activeSlot));
        if (activeName.size() > 5 &&
            activeName.compare(activeName.size() - 5, 5, ".json") == 0) {
            activeName.resize(activeName.size() - 5);
        }

        ImGui::Spacing();
        ImGui::TextColored(kAccent, "%s", activeName.c_str());
        ImGui::TextDisabled("Isi mapping  ·  objek yang tersimpan di dalamnya");
        ImGui::Spacing();

        const bool mappingLoaded = IsSlotLoaded(state, state.activeSlot);
        ImGui::BeginDisabled(!mappingLoaded);
        ImGui::PushStyleColor(ImGuiCol_Button, WithAlpha(kSuccess, 0.22f));
        ImGui::PushStyleColor(ImGuiCol_Text, kSuccess);
        if (TouchButton("Simpan", ImVec2(-1.0f, btnH)) && cb.onSaveSlot) {
            cb.onSaveSlot(state.activeSlot);
        }
        ImGui::PopStyleColor(2);
        ImGui::PushStyleColor(ImGuiCol_Button,
            WithAlpha(ImVec4(0.24f, 0.09f, 0.12f, 1.0f),
                      std::clamp(state.uiOpacity + 0.12f, 0.45f, 0.95f)));
        ImGui::PushStyleColor(ImGuiCol_Text, kDanger);
        if (TouchButton("Lepas Slot Aktif", ImVec2(-1.0f, btnH)) && cb.onUnloadSlot) {
            cb.onUnloadSlot(state.activeSlot);
        }
        ImGui::PopStyleColor(2);
        ImGui::EndDisabled();

        if (IsSlotDirty(state, state.activeSlot)) {
            ImGui::TextColored(kDanger,
                "Ada perubahan belum disimpan. Lepas Slot Aktif akan menyimpan otomatis dahulu.");
        } else {
            ImGui::TextColored(kMuted,
                "Lepas Slot Aktif akan menyimpan kondisi mapping lalu kembali ke daftar mapping.");
        }

        ImGui::Spacing();
        ImGui::Separator();
        size_t activeEntityCount = 0;
        for (const MapEntity& entity : state.entities) {
            if (entity.key.ownerSlot == state.activeSlot) ++activeEntityCount;
        }
        ImGui::TextColored(kAccent, "DAFTAR OBJEK  ·  %zu", activeEntityCount);

        struct SlotEntityIndexCache {
            const EditorState* state = nullptr;
            const MapEntity* data = nullptr;
            size_t size = 0;
            uint64_t revision = 0;
            int32_t slot = -1;
            std::vector<size_t> indices;
        };
        static SlotEntityIndexCache entityCache;
        if (entityCache.state != &state || entityCache.data != state.entities.data() ||
            entityCache.size != state.entities.size() ||
            entityCache.revision != state.entitiesRevision ||
            entityCache.slot != state.activeSlot) {
            entityCache.indices.clear();
            entityCache.indices.reserve(state.entities.size());
            for (size_t i = 0; i < state.entities.size(); ++i) {
                if (state.entities[i].key.ownerSlot == state.activeSlot) {
                    entityCache.indices.push_back(i);
                }
            }
            entityCache.state = &state;
            entityCache.data = state.entities.data();
            entityCache.size = state.entities.size();
            entityCache.revision = state.entitiesRevision;
            entityCache.slot = state.activeSlot;
        }

        static TouchScrollState mappingEntitiesTouchScroll;
        TouchBeginChild("##mapping_entities_scroll", ImVec2(0.0f, 0.0f), false,
                        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        const bool entitySwipeActive = ApplyTouchDragScroll(mappingEntitiesTouchScroll);
        ImGui::BeginDisabled(entitySwipeActive);
        if (entityCache.indices.empty()) {
            ImGui::TextColored(kMuted, "Mapping ini belum memiliki objek.");
        } else {
            ImGuiListClipper entityClipper;
            entityClipper.Begin(static_cast<int>(entityCache.indices.size()), itemH);
            while (entityClipper.Step()) {
                for (int rowIndex = entityClipper.DisplayStart;
                     rowIndex < entityClipper.DisplayEnd; ++rowIndex) {
                    MapEntity& entity = state.entities[
                        entityCache.indices[static_cast<size_t>(rowIndex)]];
                    const bool isEditing = state.hasSelection &&
                                           state.selectedKey == entity.key;
                    char row[192];
                    if (isEditing) {
                        std::snprintf(row, sizeof(row), "[SEDANG DIEDIT] #%llu  [%d]  %s##ent_%llu",
                                      static_cast<unsigned long long>(entity.key.uid),
                                      entity.modelId, entity.label.c_str(),
                                      static_cast<unsigned long long>(entity.key.uid));
                    } else {
                        std::snprintf(row, sizeof(row), "#%llu  [%d]  %s##ent_%llu",
                                      static_cast<unsigned long long>(entity.key.uid),
                                      entity.modelId, entity.label.c_str(),
                                      static_cast<unsigned long long>(entity.key.uid));
                    }

                    if (isEditing) {
                        ImGui::PushStyleColor(ImGuiCol_Button, WithAlpha(kAccent, 0.82f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, WithAlpha(kAccent, 0.96f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonActive, WithAlpha(kAccent, 1.0f));
                        ImGui::PushStyleColor(ImGuiCol_Text, kText);
                    }
                    if (TouchButton(row, ImVec2(-1.0f, itemH))) {
                        state.hasSelection = true;
                        state.selectedKey = entity.key;
                        state.transformControlsVisible = true;
                        state.backup = { true, entity.key, entity.pos, entity.rot,
                                         entity.scale, entity.axisScale, entity.anim,
                                         entity.type, entity.modelId, entity.label,
                                         entity.source, IsSlotDirty(state, entity.key.ownerSlot) };
                        state.uiMode = UiMode::Gizmo;
                        state.lastStatus = "Sedang mengedit: " + entity.label;
                    }
                    if (isEditing) ImGui::PopStyleColor(4);
                }
            }
        }
        ImGui::EndDisabled();
        ImGui::EndChild();
    }
}

static void AppendSearchCharacter(EditorState& state, char value) {
    const size_t length = std::strlen(state.searchQuery);
    if (length + 1 >= sizeof(state.searchQuery)) return;
    state.searchQuery[length] = value;
    state.searchQuery[length + 1] = '\0';
}

static void BackspaceSearchQuery(EditorState& state) {
    size_t length = std::strlen(state.searchQuery);
    if (length == 0) return;
    size_t start = length - 1;
    while (start > 0 &&
           (static_cast<unsigned char>(state.searchQuery[start]) & 0xC0u) == 0x80u) {
        --start;
    }
    state.searchQuery[start] = '\0';
}

static void DrawSearchKeyRow(EditorState& state, const char* keys, int rowId,
                             float s, float rowWidth, bool center = false) {
    const int count = static_cast<int>(std::strlen(keys));
    if (count <= 0) return;
    const float gap = 3.0f * s;
    const float keyWidth = (rowWidth - gap * static_cast<float>(count - 1)) /
                           static_cast<float>(count);
    const float rowUsed = keyWidth * static_cast<float>(count) +
                          gap * static_cast<float>(count - 1);
    if (center && rowUsed < rowWidth)
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (rowWidth - rowUsed) * 0.5f);

    ImGui::PushID(rowId);
    for (int i = 0; i < count; ++i) {
        if (i > 0) ImGui::SameLine(0.0f, gap);
        char key[2] = { keys[i], '\0' };
        if (TouchButton(key, ImVec2(keyWidth, 29.0f * s)))
            AppendSearchCharacter(state, key[0]);
    }
    ImGui::PopID();
}

static void DrawSearchKeyboard(EditorState& state, float s) {
    const float width = ImGui::GetContentRegionAvail().x;
    const float gap = 3.0f * s;
    const float height = 30.0f * s;
    ImGui::Spacing();
    ImGui::TextDisabled("KEYBOARD PENCARIAN");
    DrawSearchKeyRow(state, "1234567890", 201, s, width);
    DrawSearchKeyRow(state, "qwertyuiop", 202, s, width);
    DrawSearchKeyRow(state, "asdfghjkl", 203, s, width, true);

    DrawSearchKeyRow(state, "zxcvbnm", 204, s, width, true);

    const float actionWidth = (width - gap * 2.0f) / 3.0f;
    ImGui::PushID("catalog_search_keyboard_actions");
    if (TouchButton("SPASI", ImVec2(actionWidth, height)))
        AppendSearchCharacter(state, ' ');
    ImGui::SameLine(0.0f, gap);
    if (TouchButton("HAPUS", ImVec2(actionWidth, height)))
        BackspaceSearchQuery(state);
    ImGui::SameLine(0.0f, gap);
    if (TouchButton("TUTUP", ImVec2(actionWidth, height)))
        state.searchKeyboardOpen = false;
    ImGui::PopID();
}

static void DrawCatalogTab(EditorState& state, const EntityCatalog& catalog, const EditorUiCallbacks& cb, float s) {
    const float tabH = 32.0f * s;
    const float btnH = 42.0f * s;

    const float keyboardButtonWidth = 78.0f * s;
    ImGui::SetNextItemWidth(std::max(80.0f, ImGui::GetContentRegionAvail().x - keyboardButtonWidth - 6.0f * s));
    TouchInputTextWithHint("##cat_search", "Cari ID / nama / model DFF...", state.searchQuery, sizeof(state.searchQuery));
    if (ImGui::IsItemActivated()) state.searchKeyboardOpen = true;
    ImGui::SameLine(0.0f, 6.0f * s);
    if (TouchButton(state.searchKeyboardOpen ? "TUTUP" : "KEYS",
                    ImVec2(keyboardButtonWidth, 36.0f * s))) {
        state.searchKeyboardOpen = !state.searchKeyboardOpen;
    }
    if (state.searchKeyboardOpen) DrawSearchKeyboard(state, s);

    const float filterGap = ImGui::GetStyle().ItemSpacing.x;
    const float filterW = (ImGui::GetContentRegionAvail().x - filterGap * 3.0f) / 4.0f;
    if (DrawSegTab("Semua", state.catalogTypeFilter == 0, state.uiOpacity, tabH, filterW)) { state.catalogTypeFilter = 0; state.catalogCategoryFilter[0] = '\0'; state.searchQuery[0] = '\0'; }
    ImGui::SameLine(0.0f, filterGap);
    if (DrawSegTab("Obj", state.catalogTypeFilter == 1, state.uiOpacity, tabH, filterW)) { state.catalogTypeFilter = 1; state.catalogCategoryFilter[0] = '\0'; state.searchQuery[0] = '\0'; }
    ImGui::SameLine(0.0f, filterGap);
    if (DrawSegTab("Aktor", state.catalogTypeFilter == 2, state.uiOpacity, tabH, filterW)) { state.catalogTypeFilter = 2; state.actorGenderFilter = 0; state.catalogCategoryFilter[0] = '\0'; state.searchQuery[0] = '\0'; }
    ImGui::SameLine(0.0f, filterGap);
    if (DrawSegTab("Kend", state.catalogTypeFilter == 3, state.uiOpacity, tabH, filterW)) { state.catalogTypeFilter = 3; state.catalogCategoryFilter[0] = '\0'; state.searchQuery[0] = '\0'; }

    // Keep category choices cached too; there are roughly fifty stock object groups.
    struct CatalogFilterCache {
        const EntityCatalog* source = nullptr;
        size_t sourceSize = 0;
        int typeFilter = -1;
        std::string query;
        std::string category;
        int genderFilter = -1;
        std::vector<std::string> categories;
        std::vector<size_t> indices;
    };
    static CatalogFilterCache cache;
    const std::string query(state.searchQuery);
    const size_t sourceSize = catalog.All().size();

    if (cache.source != &catalog || cache.sourceSize != sourceSize ||
        cache.typeFilter != state.catalogTypeFilter) {
        cache.categories = catalog.Categories(state.catalogTypeFilter);
        cache.source = &catalog;
        cache.sourceSize = sourceSize;
        // Keep typeFilter invalid until the index list below is rebuilt.
        // Updating it here made the second condition miss type changes,
        // leaving stale/empty rows after switching Obj / Act / Veh.
        cache.typeFilter = -1;
        const std::string selected = state.catalogCategoryFilter;
        if (!selected.empty() &&
            std::find(cache.categories.begin(), cache.categories.end(), selected) == cache.categories.end()) {
            state.catalogCategoryFilter[0] = '\0';
        }
    }

    static bool categoryPickerOpen = false;
    static TouchScrollState categoryTouchScroll;
    if (state.catalogTypeFilter == 2) {
        // Actor-only gender filter: male models, female models, and special peds.
        const float genderGap = ImGui::GetStyle().ItemSpacing.x;
        const float genderW = (ImGui::GetContentRegionAvail().x - genderGap * 3.0f) / 4.0f;
        if (DrawSegTab("Semua", state.actorGenderFilter == 0, state.uiOpacity, tabH, genderW))
            state.actorGenderFilter = 0;
        ImGui::SameLine(0.0f, genderGap);
        if (DrawSegTab("Male", state.actorGenderFilter == 1, state.uiOpacity, tabH, genderW))
            state.actorGenderFilter = 1;
        ImGui::SameLine(0.0f, genderGap);
        if (DrawSegTab("Female", state.actorGenderFilter == 2, state.uiOpacity, tabH, genderW))
            state.actorGenderFilter = 2;
        ImGui::SameLine(0.0f, genderGap);
        if (DrawSegTab("Spesial", state.actorGenderFilter == 3, state.uiOpacity, tabH, genderW))
            state.actorGenderFilter = 3;
    } else {
        ImGui::SetNextItemWidth(-1.0f);
        const char* categoryPreview = state.catalogCategoryFilter[0]
            ? state.catalogCategoryFilter : "Semua kategori";
        if (TouchButton(categoryPreview, ImVec2(-1.0f, btnH))) {
            categoryPickerOpen = !categoryPickerOpen;
            categoryTouchScroll = TouchScrollState{};
        }
    
        // A dedicated overlay window replaces ImGui's native combo popup. This
        // gives the category list the same finger-drag scrolling as other panels
        // and removes the Android scrollbar entirely.
        if (categoryPickerOpen) {
            const ImVec2 anchor = ImGui::GetItemRectMin();
            const ImVec2 anchorMax = ImGui::GetItemRectMax();
            const float popupW = anchorMax.x - anchor.x;
            const float availableBelow = ImGui::GetIO().DisplaySize.y - anchorMax.y - 12.0f * s;
            const float availableAbove = anchor.y - 12.0f * s;
            const bool placeAbove = availableBelow < 140.0f * s && availableAbove > availableBelow;
            const float popupH = std::max(120.0f * s, std::min(260.0f * s,
                placeAbove ? availableAbove : availableBelow));
            ImGui::SetNextWindowPos(ImVec2(anchor.x, placeAbove ? anchor.y - popupH - 4.0f * s : anchorMax.y + 4.0f * s), ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(popupW, std::max(120.0f * s, popupH)), ImGuiCond_Always);
            ImGui::SetNextWindowBgAlpha(0.98f);
            const ImGuiWindowFlags popupFlags =
                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
            if (ImGui::Begin("##DamzCategoryPicker", &categoryPickerOpen, popupFlags)) {
                TouchBeginChild("##DamzCategoryPickerList", ImVec2(0, 0), false,
                                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
                const bool categorySwipeActive = ApplyTouchDragScroll(categoryTouchScroll);
                ImGui::BeginDisabled(categorySwipeActive);
                const bool allSelected = state.catalogCategoryFilter[0] == '\0';
                if (TouchSelectable("Semua kategori", allSelected, 0, ImVec2(0, btnH))) {
                    state.catalogCategoryFilter[0] = '\0';
                    state.searchQuery[0] = '\0';
                    categoryPickerOpen = false;
                }
                for (const std::string& category : cache.categories) {
                    const bool selected = category == state.catalogCategoryFilter;
                    if (TouchSelectable(category.c_str(), selected, 0, ImVec2(0, btnH))) {
                        std::snprintf(state.catalogCategoryFilter, sizeof(state.catalogCategoryFilter),
                                      "%s", category.c_str());
                        // Start a clean category list; an old search term must not hide every model.
                        state.searchQuery[0] = '\0';
                        categoryPickerOpen = false;
                    }
                }
                ImGui::EndDisabled();
                ImGui::EndChild();
            }
            ImGui::End();
        }
    
    }

    const std::string selectedCategory(state.catalogCategoryFilter);
    if (cache.source != &catalog || cache.sourceSize != sourceSize ||
        cache.typeFilter != state.catalogTypeFilter ||
        cache.query != query || cache.category != selectedCategory ||
        cache.genderFilter != state.actorGenderFilter) {
        cache.indices = catalog.FilterIndices(state.catalogTypeFilter,
                                               state.searchQuery,
                                               state.catalogCategoryFilter);
        cache.source = &catalog;
        cache.sourceSize = sourceSize;
        cache.typeFilter = state.catalogTypeFilter;
        cache.query = query;
        cache.category = selectedCategory;
        cache.genderFilter = state.actorGenderFilter;
        if (state.catalogTypeFilter == 2 && state.actorGenderFilter != 0) {
            const ActorGenderCategory wanted = static_cast<ActorGenderCategory>(
                state.actorGenderFilter - 1);
            cache.indices.erase(std::remove_if(cache.indices.begin(), cache.indices.end(),
                [&](size_t index) {
                    return GetActorGenderCategory(catalog.All()[index]) != wanted;
                }), cache.indices.end());
        }
    }

    const bool canSpawn = IsSlotLoaded(state, state.activeSlot);
    if (state.selectedCatalogIndex >= 0 &&
        static_cast<size_t>(state.selectedCatalogIndex) >= catalog.All().size()) {
        state.selectedCatalogIndex = -1;
    }

    ImGui::TextDisabled("%zu model cocok dengan pilihan kategori/filter", cache.indices.size());
    if (!canSpawn) {
        ImGui::TextColored(kMuted, "Muat mapping terlebih dahulu untuk mulai spawn.");
    }

    if (cache.indices.empty()) {
        ImGui::TextWrapped("Tidak ada model yang cocok. Pilih kategori lain atau atur ulang pencarian.");
        if (TouchButton("Atur ulang filter", ImVec2(-1.0f, 38.0f * s))) {
            state.catalogCategoryFilter[0] = '\\0';
            state.searchQuery[0] = '\\0';
            cache.indices = catalog.FilterIndices(state.catalogTypeFilter, "", "");
            cache.query.clear();
            cache.category.clear();
        }
        return;
    }

    // The catalog screen is intentionally a category/filter step only.
    // OKE opens a compact model picker; its Previous/Next buttons spawn the
    // selected model as a live preview, rather than requiring a long list tap.
    const CatalogEntry& firstEntry = catalog.All()[cache.indices.front()];
    const char* kindLabel = "ITEM";
    const char* openLabel = "OKE";
    if (state.catalogTypeFilter == 1) {
        kindLabel = "OBJEK";
        openLabel = "OKE";
    } else if (state.catalogTypeFilter == 2) {
        kindLabel = "AKTOR";
        openLabel = "OKE";
    } else if (state.catalogTypeFilter == 3) {
        kindLabel = "KENDARAAN";
        openLabel = "OKE";
    }

    ImGui::Separator();
    ImGui::TextColored(kAccent, "KATEGORI %s", kindLabel);
    ImGui::TextDisabled("Dipilih: %s",
                        selectedCategory.empty() ? "Semua kategori" : selectedCategory.c_str());
    ImGui::TextWrapped("Tekan OKE untuk memunculkan objek pertama pada kategori ini. Gunakan Sebelumnya/Berikutnya untuk mencari objek lain.");
    ImGui::TextDisabled("Model pertama: [%d] %s",
                        firstEntry.modelId, firstEntry.name.c_str());

    ImGui::BeginDisabled(!canSpawn || !cb.onSpawnEntity);
    if (TouchButton(openLabel, ImVec2(-1.0f, 48.0f * s)) && cb.onSpawnEntity) {
        cb.onSpawnEntity(firstEntry);
        state.selectedCatalogIndex = -1;
    }
    ImGui::EndDisabled();

}

static void DrawEditTab(EditorState& state, float s) {
    ImGui::TextColored(kAccent, "TAMPILAN");
    ImGui::TextDisabled("Atur tampilan panel editor.");
    ImGui::Text("Skala menu");
    ImGui::SetNextItemWidth(-1.0f);
    if (TouchSliderFloat("##ui_scale", &state.uiScale, 0.85f, 2.20f, "%.2fx")) {
        ApplyEditorTheme(state.uiScale, state.uiOpacity);
    }

    ImGui::Text("Transparansi");
    ImGui::SetNextItemWidth(-1.0f);
    if (TouchSliderFloat("##ui_opacity", &state.uiOpacity, 0.25f, 1.00f, "%.0f%%")) {
        ApplyEditorTheme(state.uiScale, state.uiOpacity);
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextColored(kAccent, "TRANSFORMASI");
    ImGui::TextDisabled("Kecepatan geser dan rotasi objek.");
    ImGui::SetNextItemWidth(-1.0f);
    TouchSliderFloat("##speed", &state.gizmoSpeed, 0.1f, 5.0f, "%.1fx");

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextColored(kAccent, "JARAK SPAWN");
    ImGui::TextDisabled("Atur jarak objek dari posisi CJ saat dibuat.");
    ImGui::SetNextItemWidth(-1.0f);
    TouchSliderFloat("##spawn_distance", &state.spawnDistance, 1.0f, 12.0f, "%.1f meter");

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextColored(kAccent, "INFORMASI");
    ImGui::Text("Entitas tersimpan di memori: %zu", state.entities.size());
    ImGui::Text("Slot aktif: %d", state.activeSlot);
    ImGui::Text("Font: %s", state.usingTtfFont ? "Roboto" : "Default");
    ImGui::TextWrapped("Status: %s", state.lastStatus.c_str());
    ImGui::Spacing();
    if (TouchButton("Tutup panel", ImVec2(-1.0f, 36.0f * s))) {
        state.uiMode = UiMode::Chip;
    }
}

static void DrawTransformGizmo(EditorState& state, const EntityCatalog& catalog, const EditorUiCallbacks& cb, float displayW, float displayH) {
    MapEntity* ent = FindSelectedEntity(state);
    if (!ent) {
        state.uiMode = UiMode::Rail;
        state.railTab = RailTab::Catalog;
        return;
    }

    const float s = std::clamp(state.uiScale, 0.85f, 2.20f);
    const bool isActor = (ent->type == EntityType::Actor);
    const float w = std::clamp(350.0f * s, 292.0f, displayW * 0.72f);
    const float panelBaseHeight = state.transformControlsVisible
        ? (isActor ? 640.0f : 560.0f)
        : 250.0f;
    const float h = std::min(panelBaseHeight * s, displayH - 18.0f);
    ImGui::SetNextWindowPos(ImVec2(displayW - w - 10.0f, displayH - h - 10.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);

    const ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    if (ImGui::Begin("##DamzGizmo", nullptr, flags)) {
        // The entire transform panel accepts vertical finger drags for scroll.
        // Horizontal camera gestures are handed back to GTA by the touch hook.
        CaptureCurrentWindowForTouch();
        static TouchScrollState gizmoTouchScroll;
        const bool gizmoSwipeActive = ApplyTouchDragScroll(gizmoTouchScroll);
        ImGui::BeginDisabled(gizmoSwipeActive);

        // Cache navigation results between frames. Re-filtering and allocating
        // 14k catalog indices on every gizmo frame wastes CPU on low-end devices.
        struct NavigationCache {
            const EntityCatalog* catalog = nullptr;
            size_t catalogSize = 0;
            int typeFilter = -1;
            int genderFilter = -1;
            std::string query;
            std::string category;
            EntityType entityType = EntityType::Object;
            int32_t modelId = -1;
            std::string source;
            int pendingIndex = -1;
            std::vector<size_t> visible;
            int current = -1;
        };
        static NavigationCache nav;
        const std::string navQuery(state.searchQuery);
        const std::string navCategory(state.catalogCategoryFilter);
        if (nav.catalog != &catalog || nav.catalogSize != catalog.All().size() ||
            nav.typeFilter != state.catalogTypeFilter ||
            nav.genderFilter != state.actorGenderFilter || nav.query != navQuery ||
            nav.category != navCategory || nav.entityType != ent->type ||
            nav.modelId != ent->modelId || nav.source != ent->source ||
            nav.pendingIndex != state.pendingCatalogIndex) {
            nav.visible = catalog.FilterIndices(state.catalogTypeFilter,
                                                state.searchQuery,
                                                state.catalogCategoryFilter);
            if (ent->type == EntityType::Actor && state.actorGenderFilter != 0) {
                const ActorGenderCategory wanted = static_cast<ActorGenderCategory>(
                    state.actorGenderFilter - 1);
                nav.visible.erase(std::remove_if(nav.visible.begin(), nav.visible.end(),
                    [&](size_t index) {
                        return GetActorGenderCategory(catalog.All()[index]) != wanted;
                    }), nav.visible.end());
            }
            nav.current = -1;
            if (state.pendingCatalogIndex >= 0) {
                for (size_t i = 0; i < nav.visible.size(); ++i) {
                    if (nav.visible[i] == static_cast<size_t>(state.pendingCatalogIndex)) {
                        nav.current = static_cast<int>(i);
                        break;
                    }
                }
            }
            if (nav.current < 0) {
                for (size_t i = 0; i < nav.visible.size(); ++i) {
                    const CatalogEntry& item = catalog.All()[nav.visible[i]];
                    if (item.type == ent->type && item.modelId == ent->modelId &&
                        item.source == ent->source) {
                        nav.current = static_cast<int>(i);
                        break;
                    }
                }
            }
            nav.catalog = &catalog;
            nav.catalogSize = catalog.All().size();
            nav.typeFilter = state.catalogTypeFilter;
            nav.genderFilter = state.actorGenderFilter;
            nav.query = navQuery;
            nav.category = navCategory;
            nav.entityType = ent->type;
            nav.modelId = ent->modelId;
            nav.source = ent->source;
            nav.pendingIndex = state.pendingCatalogIndex;
        }
        const std::vector<size_t>& visible = nav.visible;
        const int current = nav.current;

        // Stage 1 is a live model picker. Previous/Next replaces the in-world preview immediately.
        if (!state.transformControlsVisible) {
            ImGui::TextColored(kAccent, "PREVIEW MODEL");
            const CatalogEntry* candidate = nullptr;
            if (current >= 0 && !visible.empty())
                candidate = &catalog.All()[visible[static_cast<size_t>(current)]];
            if (candidate) {
                ImGui::TextWrapped("%s", candidate->name.c_str());
                ImGui::TextDisabled("Model ID: %d  |  %d / %zu",
                                    candidate->modelId, current + 1, visible.size());
            } else {
                ImGui::TextDisabled("Tidak ada model yang cocok dengan kategori ini.");
            }

            const float gap = ImGui::GetStyle().ItemSpacing.x;
            const float navW = (ImGui::GetContentRegionAvail().x - gap) * 0.5f;
            ImGui::Spacing();
            ImGui::BeginDisabled(!candidate || !cb.onCycleCatalog);
            if (TouchButton("Sebelumnya", ImVec2(navW, 42.0f * s)) &&
                current >= 0 && !visible.empty() && cb.onCycleCatalog) {
                const size_t prev = (static_cast<size_t>(current) + visible.size() - 1) % visible.size();
                cb.onCycleCatalog(catalog.All()[visible[prev]]);
            }
            ImGui::SameLine();
            if (TouchButton("Berikutnya", ImVec2(-1.0f, 42.0f * s)) &&
                current >= 0 && !visible.empty() && cb.onCycleCatalog) {
                const size_t next = (static_cast<size_t>(current) + 1) % visible.size();
                cb.onCycleCatalog(catalog.All()[visible[next]]);
            }
            ImGui::EndDisabled();

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::TextDisabled("Preview model langsung diganti di dunia game saat tombol navigasi ditekan.");
            ImGui::BeginDisabled(!candidate || !cb.onConfirmCatalogSelection);
            if (TouchButton("PILIH", ImVec2(navW, 44.0f * s)) &&
                cb.onConfirmCatalogSelection) {
                cb.onConfirmCatalogSelection();
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (TouchButton("CANCEL", ImVec2(-1.0f, 44.0f * s)) &&
                cb.onCancelCatalogSelection) {
                cb.onCancelCatalogSelection();
            }
            ImGui::EndDisabled(); // closes the outer touch-swipe disabled scope
            ImGui::End();
            return;
        }

        // Stage 2 contains transform controls only; model browsing stays on
        // the preceding dedicated picker screen.
        ImGui::TextColored(kAccent, "ATUR OBJEK");
        ImGui::Text("%s", ent->label.c_str());
        ImGui::TextDisabled("Model ID: %d", ent->modelId);
        ImGui::Separator();

        bool changed = false;
        const float moveStep = 0.25f * state.moveSpeed;
        const float rotateStep = 5.0f * state.rotateSpeed;
        const float scaleStep = 0.05f * state.scaleSpeed;
        const float dimensionStep = 0.05f * state.dimensionSpeed;
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float halfW = (ImGui::GetContentRegionAvail().x - gap) * 0.5f;
        const ImVec2 axisButton(halfW, 38.0f * s);

        const auto drawMovementControls = [&]() {
            ImGui::TextColored(kAccent, "GERAKAN");
            ImGui::TextDisabled("Kecepatan gerak: %.1fx (0.1–20.0x)", state.moveSpeed);
            TouchSliderFloat("##move_speed", &state.moveSpeed, 0.1f, 20.0f, "%.1fx");
            ImGui::TextDisabled("Tekan dan tahan untuk menggeser aktor/objek.");
            if (TouchRepeatButton("Kiri", axisButton)) { ent->pos.x -= moveStep; changed = true; }
            ImGui::SameLine(); if (TouchRepeatButton("Kanan", axisButton)) { ent->pos.x += moveStep; changed = true; }
            if (TouchRepeatButton("Mundur", axisButton)) { ent->pos.y -= moveStep; changed = true; }
            ImGui::SameLine(); if (TouchRepeatButton("Maju", axisButton)) { ent->pos.y += moveStep; changed = true; }
            if (TouchRepeatButton("Turun", axisButton)) { ent->pos.z -= moveStep; changed = true; }
            ImGui::SameLine(); if (TouchRepeatButton("Naik", axisButton)) { ent->pos.z += moveStep; changed = true; }
        };

        const auto drawRotationControls = [&]() {
            ImGui::Spacing();
            ImGui::TextColored(kAccent, "ROTASI");
            ImGui::TextDisabled("Kecepatan rotasi: %.1fx (0.1–20.0x)", state.rotateSpeed);
            TouchSliderFloat("##rotate_speed", &state.rotateSpeed, 0.1f, 20.0f, "%.1fx");
            ImGui::TextDisabled("Tekan dan tahan untuk mengubah arah hadap.");
            if (TouchRepeatButton("Tunduk", axisButton)) { ent->rot.x -= rotateStep; changed = true; }
            ImGui::SameLine(); if (TouchRepeatButton("Tengadah", axisButton)) { ent->rot.x += rotateStep; changed = true; }
            if (TouchRepeatButton("Miring kiri", axisButton)) { ent->rot.y -= rotateStep; changed = true; }
            ImGui::SameLine(); if (TouchRepeatButton("Miring kanan", axisButton)) { ent->rot.y += rotateStep; changed = true; }
            if (TouchRepeatButton("Putar kiri", axisButton)) { ent->rot.z -= rotateStep; changed = true; }
            ImGui::SameLine(); if (TouchRepeatButton("Putar kanan", axisButton)) { ent->rot.z += rotateStep; changed = true; }
        };

        if (isActor) {
            const float tabGap = ImGui::GetStyle().ItemSpacing.x;
            const float tabWidth = (ImGui::GetContentRegionAvail().x - tabGap) * 0.5f;
            if (DrawSegTab("TRANSFORMASI", state.actorEditorTab == 0,
                           state.uiOpacity, 38.0f * s, tabWidth)) {
                state.actorEditorTab = 0;
            }
            ImGui::SameLine();
            if (DrawSegTab("ANIMASI", state.actorEditorTab == 1,
                           state.uiOpacity, 38.0f * s, tabWidth)) {
                state.actorEditorTab = 1;
            }
            ImGui::Spacing();
            ImGui::Separator();

            if (state.actorEditorTab == 0) {
                drawMovementControls();

                const bool animationActive =
                    !ent->anim.dict.empty() && !ent->anim.name.empty();
                if (animationActive) {
                    ImGui::TextColored(kMuted,
                        "Hapus animasi terlebih dahulu untuk membuka kontrol rotasi.");
                }
                ImGui::BeginDisabled(animationActive || ent->anim.removeRequested);
                drawRotationControls();
                if (TouchButton("RESET ROTASI", ImVec2(-1.0f, 36.0f * s))) {
                    ent->rot = {};
                    changed = true;
                }
                ImGui::EndDisabled();
            } else {
                ImGui::TextColored(kAccent, "ANIMASI AKTOR");
                ImGui::TextDisabled("Pilih animasi untuk aktor ini. Animasi sekali jalan tidak diulang otomatis.");

                const bool animationActive =
                    !ent->anim.dict.empty() && !ent->anim.name.empty();
                const ActorAnimationPreset* activePreset = nullptr;
                if (animationActive) {
                    for (const ActorAnimationPreset& preset : kActorAnimationPresets) {
                        if (ent->anim.dict == preset.library && ent->anim.name == preset.name) {
                            activePreset = &preset;
                            break;
                        }
                    }
                    ImGui::BeginChild("##actor_active_animation", ImVec2(0.0f, 82.0f * s),
                                      true, ImGuiWindowFlags_NoScrollbar);
                    ImGui::TextColored(kSuccess, "ANIMASI AKTIF");
                    ImGui::TextWrapped("%s",
                        activePreset ? activePreset->label : ent->anim.name.c_str());
                    ImGui::TextDisabled("Mode: %s",
                        ent->anim.loop ? "Berulang" : "Sekali jalan");
                    ImGui::EndChild();

                    const bool removalPending = ent->anim.removeRequested;
                    const float deleteAlpha = std::clamp(state.uiOpacity + 0.15f, 0.55f, 0.96f);
                    ImGui::PushStyleColor(ImGuiCol_Button,
                        WithAlpha(ImVec4(0.38f, 0.10f, 0.13f, 1.0f), deleteAlpha));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                        WithAlpha(ImVec4(0.55f, 0.13f, 0.17f, 1.0f), 0.96f));
                    ImGui::PushStyleColor(ImGuiCol_Text, kText);
                    ImGui::BeginDisabled(removalPending || !cb.onRemoveActorAnimation);
                    const char* removeLabel = removalPending
                        ? "MENGHAPUS ANIMASI..." : "HAPUS ANIMASI";
                    if (TouchButton(removeLabel, ImVec2(-1.0f, 42.0f * s)) &&
                        cb.onRemoveActorAnimation) {
                        cb.onRemoveActorAnimation(ent->key);
                    }
                    ImGui::EndDisabled();
                    ImGui::PopStyleColor(3);
                } else {
                    ImGui::BeginChild("##actor_active_animation_empty",
                                      ImVec2(0.0f, 62.0f * s), true,
                                      ImGuiWindowFlags_NoScrollbar);
                    ImGui::TextDisabled("Belum ada animasi yang digunakan.");
                    ImGui::TextDisabled("Pilih salah satu animasi dari daftar di bawah.");
                    ImGui::EndChild();
                }

                ImGui::Spacing();
                ImGui::TextColored(kAccent, "CARI ANIMASI");
                TouchInputTextWithHint("##actor_animation_search",
                    "Ketik nama animasi...", state.actorAnimationSearch,
                    sizeof(state.actorAnimationSearch));

                const float categoryGap = ImGui::GetStyle().ItemSpacing.x;
                const float categoryWidth =
                    (ImGui::GetContentRegionAvail().x - categoryGap * 2.0f) / 3.0f;
                for (int category = 0; category < 8; ++category) {
                    if (category > 0 && (category % 3) != 0) ImGui::SameLine();
                    if (TouchSelectable(ActorAnimationCategoryName(category),
                                        state.actorAnimationCategory == category,
                                        0, ImVec2(categoryWidth, 34.0f * s))) {
                        state.actorAnimationCategory = category;
                    }
                }

                if (state.actorAnimationCategory == 7) {
                    ImGui::TextWrapped(
                        "Klip ini memerlukan konteks adegan seperti mesin ATM, jendela, meja kasir, "
                        "atau alat bench press. DAMZ hanya memutar animasi; aktor tidak otomatis "
                        "menyesuaikan posisi ke objek tersebut.");
                }

                std::string query = state.actorAnimationSearch;
                std::transform(query.begin(), query.end(), query.begin(),
                    [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                size_t resultCount = 0;
                for (const ActorAnimationPreset& preset : kActorAnimationPresets) {
                    if (preset.category != state.actorAnimationCategory) continue;
                    std::string label = preset.label;
                    std::string code = std::string(preset.library) + " " + preset.name;
                    std::transform(label.begin(), label.end(), label.begin(),
                        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                    std::transform(code.begin(), code.end(), code.begin(),
                        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                    if (!query.empty() && label.find(query) == std::string::npos &&
                        code.find(query) == std::string::npos) continue;
                    ++resultCount;
                }

                ImGui::Spacing();
                ImGui::TextDisabled("%zu animasi ditemukan • %s",
                    resultCount, ActorAnimationCategoryName(state.actorAnimationCategory));
                bool hasVisiblePreset = false;
                for (const ActorAnimationPreset& preset : kActorAnimationPresets) {
                    if (preset.category != state.actorAnimationCategory) continue;
                    std::string label = preset.label;
                    std::string code = std::string(preset.library) + " " + preset.name;
                    std::transform(label.begin(), label.end(), label.begin(),
                        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                    std::transform(code.begin(), code.end(), code.begin(),
                        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                    if (!query.empty() && label.find(query) == std::string::npos &&
                        code.find(query) == std::string::npos) continue;

                    hasVisiblePreset = true;
                    const bool selectedPreset = ent->anim.dict == preset.library &&
                                                ent->anim.name == preset.name &&
                                                !ent->anim.removeRequested;
                    std::string rowLabel = preset.label;
                    rowLabel += preset.loop ? "  [BERULANG]" : "  [SEKALI JALAN]";
                    if (selectedPreset) rowLabel += "  [AKTIF]";
                    if (TouchSelectable(rowLabel.c_str(), selectedPreset, 0,
                                        ImVec2(0.0f, 40.0f * s))) {
                        if (cb.onApplyActorAnimation) {
                            cb.onApplyActorAnimation(ent->key, preset.library, preset.name,
                                                     preset.loop);
                        }
                    }
                }
                if (!hasVisiblePreset) {
                    ImGui::TextDisabled("Tidak ada animasi yang cocok. Coba kata kunci lain atau pilih kategori berbeda.");
                }
            }
        } else {
            drawMovementControls();
            drawRotationControls();

            if (ent->type == EntityType::Object) {
                ImGui::Spacing();
                ImGui::TextColored(kAccent, "SKALA KESELURUHAN");
                ImGui::TextDisabled("Kecepatan skala: %.1fx (0.1–20.0x)", state.scaleSpeed);
                TouchSliderFloat("##scale_speed", &state.scaleSpeed, 0.1f, 20.0f, "%.1fx");
                ImGui::TextDisabled("Mengubah semua dimensi dengan proporsi yang sama.");
                if (TouchRepeatButton("Perkecil", axisButton)) {
                    ent->scale = std::max(0.1f, ent->scale - scaleStep);
                    changed = true;
                }
                ImGui::SameLine();
                if (TouchRepeatButton("Perbesar", axisButton)) {
                    ent->scale = std::min(10.0f, ent->scale + scaleStep);
                    changed = true;
                }

                ImGui::Spacing();
                ImGui::TextColored(kAccent, "DIMENSI TERPISAH");
                ImGui::TextDisabled("Kecepatan dimensi: %.1fx (0.1–20.0x)", state.dimensionSpeed);
                TouchSliderFloat("##dimension_speed", &state.dimensionSpeed, 0.1f, 20.0f, "%.1fx");
                ImGui::TextDisabled("Panjang, lebar, dan tinggi dapat diatur sendiri.");
                ImGui::TextDisabled("Panjang: %.2fx   Lebar: %.2fx   Tinggi: %.2fx",
                                    ent->axisScale.y, ent->axisScale.x, ent->axisScale.z);

                if (TouchRepeatButton("Panjang -", axisButton)) {
                    ent->axisScale.y = std::max(0.1f, ent->axisScale.y - dimensionStep);
                    changed = true;
                }
                ImGui::SameLine();
                if (TouchRepeatButton("Panjang +", axisButton)) {
                    ent->axisScale.y = std::min(10.0f, ent->axisScale.y + dimensionStep);
                    changed = true;
                }
                if (TouchRepeatButton("Lebar -", axisButton)) {
                    ent->axisScale.x = std::max(0.1f, ent->axisScale.x - dimensionStep);
                    changed = true;
                }
                ImGui::SameLine();
                if (TouchRepeatButton("Lebar +", axisButton)) {
                    ent->axisScale.x = std::min(10.0f, ent->axisScale.x + dimensionStep);
                    changed = true;
                }
                if (TouchRepeatButton("Tinggi -", axisButton)) {
                    ent->axisScale.z = std::max(0.1f, ent->axisScale.z - dimensionStep);
                    changed = true;
                }
                ImGui::SameLine();
                if (TouchRepeatButton("Tinggi +", axisButton)) {
                    ent->axisScale.z = std::min(10.0f, ent->axisScale.z + dimensionStep);
                    changed = true;
                }
            }
        }

        if (changed && cb.onTransformChanged) cb.onTransformChanged(*ent);

        ImGui::Spacing();
        const float btnH = 42.0f * s;
        const float secondaryW = (ImGui::GetContentRegionAvail().x - gap) * 0.5f;
        const float btnAlpha = std::clamp(state.uiOpacity + 0.18f, 0.55f, 0.96f);
        ImGui::PushStyleColor(ImGuiCol_Button, WithAlpha(ImVec4(0.11f, 0.35f, 0.31f, 1.0f), btnAlpha));
        ImGui::PushStyleColor(ImGuiCol_Text, kSuccess);
        if (TouchButton("SIMPAN", ImVec2(-1.0f, btnH)) && cb.onTransformOk) cb.onTransformOk();
        ImGui::PopStyleColor(2);
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Button, WithAlpha(ImVec4(0.14f, 0.16f, 0.21f, 1.0f), btnAlpha));
        const char* cancelLabel = ent->pendingPlacement ? "Batal - Hapus Baru" : "Batal";
        if (TouchButton(cancelLabel, ImVec2(secondaryW, 34.0f * s)) && cb.onTransformCancel)
            cb.onTransformCancel();
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button, WithAlpha(ImVec4(0.28f, 0.10f, 0.13f, 1.0f), btnAlpha));
        ImGui::PushStyleColor(ImGuiCol_Text, kDanger);
        if (TouchButton("Hapus", ImVec2(secondaryW, 34.0f * s)) && cb.onDeleteSelected) cb.onDeleteSelected();
        ImGui::PopStyleColor(2);
        ImGui::TextDisabled("Status: %s", state.lastStatus.c_str());
        ImGui::EndDisabled();
    }
    ImGui::End();
}

} // namespace

void ApplyEditorTheme(float scale, float opacity) {
    const float s = std::clamp(scale, 0.85f, 2.20f);
    const float a = std::clamp(opacity, 0.25f, 1.00f);

    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 12.0f * s;
    st.FrameRounding = 8.0f * s;
    st.ChildRounding = 8.0f * s;
    st.GrabRounding = 6.0f * s;
    st.WindowBorderSize = 1.0f;
    st.WindowPadding = ImVec2(10.0f * s, 10.0f * s);
    st.FramePadding = ImVec2(8.0f * s, 6.0f * s);
    st.ItemSpacing = ImVec2(6.0f * s, 6.0f * s);
    st.GrabMinSize = 14.0f * s;
    st.ScrollbarSize = 14.0f * s;

    const ImVec4 bg        = WithAlpha(ImVec4(0.063f, 0.067f, 0.086f, 1.0f), a);
    const ImVec4 card      = WithAlpha(ImVec4(0.094f, 0.102f, 0.129f, 1.0f), std::clamp(a + 0.08f, 0.30f, 0.96f));
    const ImVec4 cardHover = WithAlpha(ImVec4(0.145f, 0.158f, 0.210f, 1.0f), std::clamp(a + 0.18f, 0.40f, 0.98f));
    const ImVec4 border    = WithAlpha(ImVec4(0.320f, 0.350f, 0.460f, 1.0f), std::clamp(a + 0.10f, 0.30f, 0.85f));

    ImVec4* c = st.Colors;
    c[ImGuiCol_WindowBg]         = bg;
    c[ImGuiCol_ChildBg]          = WithAlpha(ImVec4(0.04f, 0.045f, 0.06f, 1.0f), a * 0.45f);
    c[ImGuiCol_PopupBg]          = bg;
    c[ImGuiCol_Border]           = border;
    c[ImGuiCol_Text]             = kText;
    c[ImGuiCol_TextDisabled]     = kMuted;
    c[ImGuiCol_Button]           = card;
    c[ImGuiCol_ButtonHovered]    = cardHover;
    c[ImGuiCol_ButtonActive]     = WithAlpha(kAccent, std::clamp(a + 0.25f, 0.70f, 1.0f));
    c[ImGuiCol_FrameBg]          = card;
    c[ImGuiCol_FrameBgHovered]   = cardHover;
    c[ImGuiCol_FrameBgActive]    = WithAlpha(kAccent, 0.45f);
    c[ImGuiCol_SliderGrab]       = kAccent;
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.49f, 0.45f, 0.98f, 1.0f);
    c[ImGuiCol_Separator]        = border;
    c[ImGuiCol_Header]           = card;
    c[ImGuiCol_HeaderHovered]    = cardHover;
    c[ImGuiCol_HeaderActive]     = WithAlpha(kAccent, 0.75f);
}

void DrawMapEditorUi(EditorState& state,
                     const EntityCatalog& catalog,
                     const EditorUiCallbacks& callbacks,
                     float displayW,
                     float displayH,
                     float dt,
                     std::vector<UiTouchRect>* touchCaptureRects) {
    struct TouchCaptureScope {
        std::vector<UiTouchRect>* previous;
        explicit TouchCaptureScope(std::vector<UiTouchRect>* current)
            : previous(g_touchCaptureRects) { g_touchCaptureRects = current; }
        ~TouchCaptureScope() { g_touchCaptureRects = previous; }
    } touchScope(touchCaptureRects);
    if (touchCaptureRects) touchCaptureRects->clear();
    if (state.uiMode == UiMode::Hidden) return;

    const float s = std::clamp(state.uiScale, 0.85f, 2.20f);
    ImGuiIO& io = ImGui::GetIO();
    io.FontGlobalScale = state.usingTtfFont ? (s / 1.25f) : (s * 1.15f);

    const float targetSlide = (state.uiMode == UiMode::Rail) ? 1.0f : 0.0f;
    const float blend = std::clamp(dt * 12.0f, 0.0f, 1.0f);
    state.railSlideProgress += (targetSlide - state.railSlideProgress) * blend;

    if (state.uiMode == UiMode::Gizmo) {
        DrawTransformGizmo(state, catalog, callbacks, displayW, displayH);
        return;
    }

    // Compact right-edge Chip to open the Tall Right Rail
    if (state.uiMode == UiMode::Chip) {
        const float chipW = 92.0f * s;
        const float chipH = 50.0f * s;
        ImGui::SetNextWindowPos(ImVec2(displayW - chipW - 10.0f, displayH * 0.40f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(chipW, chipH), ImGuiCond_Always);
        const ImGuiWindowFlags flags =
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoScrollbar;
        if (ImGui::Begin("##DamzMapChip", nullptr, flags)) {
            ImGui::PushStyleColor(ImGuiCol_Button, WithAlpha(kAccent, std::clamp(state.uiOpacity + 0.12f, 0.55f, 0.96f)));
            if (TouchButton("MAP", ImVec2(-1.0f, -1.0f))) {
                state.uiMode = UiMode::Rail;
            }
            ImGui::PopStyleColor();
        }
        ImGui::End();
    }

    // Tall Right Rail (vertical slim panel sliding from right edge)
    if (state.railSlideProgress > 0.02f) {
        const float defaultRailW = std::clamp(displayW * 0.34f * (s / 1.25f), 280.0f, displayW * 0.65f);
        const float railW = state.railWidth > 0.0f
            ? std::clamp(state.railWidth, 260.0f, displayW * 0.85f)
            : defaultRailW;
        const float defaultRailH = displayH - 20.0f;
        const float railH = state.railHeight > 0.0f
            ? std::clamp(state.railHeight, std::min(300.0f, defaultRailH), defaultRailH)
            : defaultRailH;
        const float xPos = displayW - (railW + 10.0f) * state.railSlideProgress;

        ImGui::SetNextWindowPos(ImVec2(xPos, 10.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(railW, railH), ImGuiCond_Always);
        const ImGuiWindowFlags flags =
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

        if (ImGui::Begin("##DamzRightRail", nullptr, flags)) {
            // Blank panel space also belongs to the vertical scroll gesture,
            // not to the game's camera touch handler.
            CaptureCurrentWindowForTouch();
            static TouchScrollState railTouchScroll;
            const bool railSwipeActive = ApplyTouchDragScroll(railTouchScroll);
            ImGui::BeginDisabled(railSwipeActive);
            ImGui::Text("DAMZ MAP");
            const float closeSz = 30.0f * s;
            ImGui::SameLine();
            ImGui::SetCursorPosX(railW - closeSz - 16.0f * s);
            if (TouchButton("X", ImVec2(closeSz, closeSz))) {
                state.uiMode = UiMode::Chip;
            }

            const float tabH = 36.0f * s;
            const float tabGap = ImGui::GetStyle().ItemSpacing.x;
            const float tabW = (ImGui::GetContentRegionAvail().x - tabGap * 2.0f) / 3.0f;
            if (DrawSegTab("Peta", state.railTab == RailTab::Maps, state.uiOpacity, tabH, tabW)) state.railTab = RailTab::Maps;
            ImGui::SameLine(0.0f, tabGap);
            if (DrawSegTab("Katalog", state.railTab == RailTab::Catalog, state.uiOpacity, tabH, tabW)) state.railTab = RailTab::Catalog;
            ImGui::SameLine(0.0f, tabGap);
            if (DrawSegTab("Pengaturan", state.railTab == RailTab::Edit, state.uiOpacity, tabH, tabW)) state.railTab = RailTab::Edit;
            ImGui::Spacing();
            ImGui::Separator();

            if (state.railTab == RailTab::Maps) {
                DrawMapsTab(state, callbacks, s);
            } else if (state.railTab == RailTab::Catalog) {
                DrawCatalogTab(state, catalog, callbacks, s);
            } else {
                DrawEditTab(state, s);
            }

            // Bottom-left corner grip: drag left/right to change panel width
            // and up/down to change panel height. The rail remains anchored
            // to the right edge, so it never drifts over the game controls.
            const float gripSize = 24.0f * s;
            ImGui::SetCursorPos(ImVec2(7.0f * s, railH - gripSize - 5.0f * s));
            TouchInvisibleButton("##damz_rail_resize_grip", ImVec2(gripSize, gripSize));
            const ImVec2 gripMin = ImGui::GetItemRectMin();
            const ImVec2 gripMax = ImGui::GetItemRectMax();
            ImDrawList* draw = ImGui::GetWindowDrawList();
            const ImU32 gripColor = ImGui::GetColorU32(WithAlpha(kMuted, 0.85f));
            for (int line = 0; line < 3; ++line) {
                const float inset = (2.0f + line * 5.0f) * s;
                draw->AddLine(
                    ImVec2(gripMin.x + inset, gripMax.y - 2.0f * s),
                    ImVec2(gripMax.x - 2.0f * s, gripMin.y + inset),
                    gripColor, 1.6f * s);
            }
            if (ImGui::IsItemActive()) {
                state.railWidth = std::clamp(railW - io.MouseDelta.x, 260.0f, displayW * 0.85f);
                state.railHeight = std::clamp(railH + io.MouseDelta.y,
                    std::min(300.0f, defaultRailH), defaultRailH);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Tarik pojok untuk mengubah ukuran panel");
            }
            ImGui::EndDisabled();
        }
        ImGui::End();
    }
}

} // namespace damz::mapedit

#else
namespace damz::mapedit {
void ApplyEditorTheme(float, float) {}
void DrawMapEditorUi(EditorState&, const EntityCatalog&, const EditorUiCallbacks&, float, float, float, std::vector<UiTouchRect>*) {}
} // namespace damz::mapedit
#endif
