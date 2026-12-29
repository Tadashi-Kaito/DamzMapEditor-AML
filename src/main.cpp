#include "catalog.h"
#include "editor_state.h"
#include "editor_ui.h"
#include "map_storage.h"

#include <android/log.h>
#include <atomic>
#include <chrono>
#include <mutex>
#include <sys/stat.h>
#include <vector>
#include <dlfcn.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#if DAMZ_HAS_AML
#include <mod/amlmod.h>
MYMOD(net.damz.mapeditor64, DamzMapEditor, 0.1.0, DamzMods)
#endif

#if DAMZ_HAS_IMGUI
#include "imgui.h"
#include "backends/imgui_impl_opengl3.h"
#endif

#define LOG_TAG "DamzMapEditor"

namespace damz::mapedit {
namespace {

constexpr const char* kDataRootPrimary = "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/DamzMods/MapEditor";
constexpr const char* kDataRootFallback = "/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files/DamzMods/MapEditor";

static EditorState g_state;
static EntityCatalog g_catalog;
static EditorUiCallbacks g_callbacks;
static std::mutex g_stateMutex;
static void* g_origEglSwapBuffers = nullptr;
static void* g_origGameProcess = nullptr;
static void* g_origTouchEvent = nullptr;
static bool g_imguiReady = false;
static std::atomic<int64_t> g_lastGameTickMs{0};

static int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

static void EnsureDir(const std::string& path) {
    mkdir(path.c_str(), 0775);
}

static void InitDataDirectories() {
    g_state.dataRoot = kDataRootPrimary;
    EnsureDir("/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/DamzMods");
    EnsureDir(g_state.dataRoot);
    EnsureDir(g_state.dataRoot + "/maps");
    EnsureDir(g_state.dataRoot + "/catalog");
    EnsureDir(g_state.dataRoot + "/icons");

    // Fallback check when using unprotected Android data directory
    struct stat st {};
    if (stat((g_state.dataRoot + "/maps").c_str(), &st) != 0) {
        g_state.dataRoot = kDataRootFallback;
        EnsureDir("/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files/DamzMods");
        EnsureDir(g_state.dataRoot);
        EnsureDir(g_state.dataRoot + "/maps");
        EnsureDir(g_state.dataRoot + "/catalog");
        EnsureDir(g_state.dataRoot + "/icons");
    }
}

static void RefreshSlotList() {
    const std::string mapsDir = g_state.dataRoot + "/maps";
    const auto found = DiscoverSlotFiles(mapsDir);
    g_state.slots.clear();
    for (int32_t s : found) {
        MapSlotInfo info;
        info.slot = s;
        info.filename = MakeSlotPath("", s);
        for (const MapEntity& e : g_state.entities) {
            if (e.key.ownerSlot == s) {
                info.loaded = true;
                ++info.entityCount;
            }
        }
        g_state.slots.push_back(info);
    }
}

static MapEntity* FindSelectedEntity() {
    if (!g_state.hasSelection) return nullptr;
    for (MapEntity& e : g_state.entities) {
        if (e.key == g_state.selectedKey) return &e;
    }
    return nullptr;
}

static void SetupCallbacks() {
    g_callbacks.onLoadSlot = [](int32_t slot) {
        std::string err;
        if (LoadSlotIntoWorld(g_state.dataRoot + "/maps", slot, g_state.entities, &g_state.nextUid, &err)) {
            g_state.lastStatus = "Loaded slot " + std::to_string(slot);
        } else {
            g_state.lastStatus = err;
        }
        RefreshSlotList();
    };

    g_callbacks.onSaveSlot = [](int32_t slot) {
        std::string err;
        if (SaveSlotAtomic(g_state.dataRoot + "/maps", slot, g_state.entities, &err)) {
            g_state.lastStatus = "Saved slot " + std::to_string(slot);
        } else {
            g_state.lastStatus = err;
        }
        RefreshSlotList();
    };

    g_callbacks.onUnloadSlot = [](int32_t slot) {
        UnloadSlotFromWorld(slot, g_state.entities);
        if (g_state.hasSelection && g_state.selectedKey.ownerSlot == slot) {
            g_state.hasSelection = false;
            g_state.backup.valid = false;
            g_state.uiMode = UiMode::Rail;
            g_state.railTab = RailTab::Catalog;
        }
        g_state.lastStatus = "Unloaded slot " + std::to_string(slot);
        RefreshSlotList();
    };

    g_callbacks.onSpawnEntity = [](const CatalogEntry& entry) {
        MapEntity ent;
        ent.key = { g_state.activeSlot, g_state.nextUid++ };
        ent.type = entry.type;
        ent.modelId = entry.modelId;
        ent.label = entry.name;
        ent.source = entry.source;
        ent.scale = 1.0f;
        g_state.entities.push_back(ent);

        g_state.hasSelection = true;
        g_state.selectedKey = ent.key;
        g_state.backup = { true, ent.key, ent.pos, ent.rot, ent.scale };
        g_state.uiMode = UiMode::Gizmo; // TransformOnly focus mode
        g_state.lastStatus = "Editing " + ent.label;
        RefreshSlotList();
    };

    g_callbacks.onTransformOk = []() {
        std::string err;
        if (SaveSlotAtomic(g_state.dataRoot + "/maps", g_state.selectedKey.ownerSlot, g_state.entities, &err)) {
            g_state.lastStatus = "Saved transform (OK)";
        } else {
            g_state.lastStatus = err;
        }
        g_state.backup.valid = false;
        g_state.uiMode = UiMode::Rail;
        g_state.railTab = RailTab::Catalog;
        RefreshSlotList();
    };

    g_callbacks.onTransformCancel = []() {
        if (g_state.backup.valid) {
            if (MapEntity* ent = FindSelectedEntity()) {
                ent->pos = g_state.backup.pos;
                ent->rot = g_state.backup.rot;
                ent->scale = g_state.backup.scale;
            }
        }
        g_state.backup.valid = false;
        g_state.uiMode = UiMode::Rail;
        g_state.railTab = RailTab::Catalog;
        g_state.lastStatus = "Transform reverted (Cancel)";
    };

    g_callbacks.onDeleteSelected = []() {
        if (g_state.hasSelection) {
            const EntityKey target = g_state.selectedKey;
            g_state.entities.erase(
                std::remove_if(g_state.entities.begin(), g_state.entities.end(),
                               [&](const MapEntity& e) { return e.key == target; }),
                g_state.entities.end());
            g_state.hasSelection = false;
            g_state.backup.valid = false;
            g_state.uiMode = UiMode::Rail;
            g_state.railTab = RailTab::Catalog;
            g_state.lastStatus = "Entity removed";
            RefreshSlotList();
        }
    };
}

static void HookedGameProcess() {
    if (g_origGameProcess) {
        reinterpret_cast<void (*)()>(g_origGameProcess)();
    }
    g_lastGameTickMs.store(NowMs(), std::memory_order_relaxed);
}

static EGLBoolean HookedEglSwapBuffers(EGLDisplay display, EGLSurface surface) {
    const int64_t lastTick = g_lastGameTickMs.load(std::memory_order_relaxed);
    const bool inGame = (lastTick > 0) && (NowMs() - lastTick <= 350);

#if DAMZ_HAS_IMGUI
    EGLint w = 0, h = 0;
    if (inGame &&
        eglQuerySurface(display, surface, EGL_WIDTH, &w) == EGL_TRUE &&
        eglQuerySurface(display, surface, EGL_HEIGHT, &h) == EGL_TRUE &&
        w > 0 && h > 0) {
        if (!g_imguiReady) {
            IMGUI_CHECKVERSION();
            ImGui::CreateContext();
            ImGuiIO& io = ImGui::GetIO();
            io.IniFilename = nullptr;
            io.ConfigFlags |= ImGuiConfigFlags_IsTouchScreen;
            io.FontGlobalScale = 1.5f;
            ApplyEditorTheme(1.0f);
            ImGui_ImplOpenGL3_Init("#version 300 es");
            g_imguiReady = true;
        }

        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(static_cast<float>(w), static_cast<float>(h));
        io.DeltaTime = 1.0f / 60.0f;

        ImGui_ImplOpenGL3_NewFrame();
        ImGui::NewFrame();
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_state.inGame = true;
            DrawMapEditorUi(g_state, g_catalog, g_callbacks,
                            static_cast<float>(w), static_cast<float>(h), io.DeltaTime);
        }
        ImGui::Render();
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    }
#endif

    if (g_origEglSwapBuffers) {
        return reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLSurface)>(g_origEglSwapBuffers)(display, surface);
    }
    return EGL_FALSE;
}

static void HookedAndTouchEvent(int type, int fingerId, int x, int y) {
#if DAMZ_HAS_IMGUI
    if (g_imguiReady && fingerId == 0) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
        io.AddMousePosEvent(static_cast<float>(x), static_cast<float>(y));
        if (type == 2) io.AddMouseButtonEvent(0, true);
        else if (type == 1) io.AddMouseButtonEvent(0, false);
        if (io.WantCaptureMouse) return;
    }
#endif
    if (g_origTouchEvent) {
        reinterpret_cast<void (*)(int, int, int, int)>(g_origTouchEvent)(type, fingerId, x, y);
    }
}

} // namespace
} // namespace damz::mapedit

#if DAMZ_HAS_AML
ON_MOD_PRELOAD() {
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "DamzMapEditor64 OnModPreLoad");
}

ON_MOD_LOAD() {
    using namespace damz::mapedit;
    InitDataDirectories();
    g_catalog.LoadBuiltInDefaults();
    g_catalog.LoadCustomCatalogFile(g_state.dataRoot + "/catalog/custom.csv");
    SetupCallbacks();
    RefreshSlotList();

    void* egl = dlopen("libEGL.so", RTLD_NOW);
    void* swapAddr = egl ? dlsym(egl, "eglSwapBuffers") : dlsym(RTLD_DEFAULT, "eglSwapBuffers");
    if (swapAddr && aml) {
        aml->Hook(swapAddr, reinterpret_cast<void*>(&HookedEglSwapBuffers), &g_origEglSwapBuffers);
    }

    const uintptr_t gameLib = aml ? aml->GetLib("libGTASA.so") : 0;
    if (gameLib) {
        const uintptr_t procAddr = aml->GetSym(gameLib, "_ZN5CGame7ProcessEv");
        if (procAddr) {
            aml->Hook(reinterpret_cast<void*>(procAddr), reinterpret_cast<void*>(&HookedGameProcess), &g_origGameProcess);
        }
        const uintptr_t touchAddr = aml->GetSym(gameLib, "_Z14AND_TouchEventiiii");
        if (touchAddr) {
            aml->Hook(reinterpret_cast<void*>(touchAddr), reinterpret_cast<void*>(&HookedAndTouchEvent), &g_origTouchEvent);
        }
    }
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "DamzMapEditor64 ready (root=%s)", g_state.dataRoot.c_str());
}
#endif
