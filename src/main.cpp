#include "catalog.h"
#include "editor_state.h"
#include "editor_ui.h"
#include "map_storage.h"

#include <algorithm>
#include <android/log.h>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <dlfcn.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <mutex>
#include <sys/stat.h>
#include <vector>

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

constexpr int kTouchRelease = 1;
constexpr int kTouchPush    = 2;
constexpr int kTouchMove    = 3;

struct QueuedTouch {
    int action; // 0 = down, 1 = up, 2 = move
    float x;
    float y;
};

using FindPlayerPedFn = void* (*)(int);

static EditorState g_state;
static EntityCatalog g_catalog;
static EditorUiCallbacks g_callbacks;
static std::mutex g_stateMutex;
static std::mutex g_touchMutex;
static std::vector<QueuedTouch> g_touchQueue;
static std::string g_logPath;

static void* g_origEglSwapBuffers = nullptr;
static void* g_origGameProcess = nullptr;
static void* g_origTouchEvent = nullptr;
static FindPlayerPedFn g_findPlayerPed = nullptr;
static volatile uint8_t* g_userPause = nullptr;
static volatile uint8_t* g_codePause = nullptr;

static bool g_imguiReady = false;
static std::atomic<int64_t> g_lastGameTickMs{0};
static std::atomic<bool> g_hasPlayer{false};
static std::atomic<bool> g_overlayVisible{false};
static std::atomic<bool> g_wantCaptureMouse{false};
static bool g_lastLoggedVisible = false;
static bool g_loggedFirstDraw = false;

static void WriteLog(const char* fmt, ...) {
    char msg[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);

    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "%s", msg);

    if (g_logPath.empty()) return;
    FILE* f = std::fopen(g_logPath.c_str(), "a");
    if (!f) return;

    std::time_t now = std::time(nullptr);
    std::tm tmBuf {};
    localtime_r(&now, &tmBuf);
    char ts[32];
    std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmBuf);
    std::fprintf(f, "[%s] %s\n", ts, msg);
    std::fclose(f);
}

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

    struct stat st {};
    if (stat((g_state.dataRoot + "/maps").c_str(), &st) != 0) {
        g_state.dataRoot = kDataRootFallback;
        EnsureDir("/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files/DamzMods");
        EnsureDir(g_state.dataRoot);
        EnsureDir(g_state.dataRoot + "/maps");
        EnsureDir(g_state.dataRoot + "/catalog");
        EnsureDir(g_state.dataRoot + "/icons");
    }
    g_logPath = g_state.dataRoot + "/DamzMapEditor.log";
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
            WriteLog("Loaded slot %d (total world entities=%zu).", slot, g_state.entities.size());
        } else {
            g_state.lastStatus = err;
            WriteLog("Load slot %d failed: %s", slot, err.c_str());
        }
        RefreshSlotList();
    };

    g_callbacks.onSaveSlot = [](int32_t slot) {
        std::string err;
        if (SaveSlotAtomic(g_state.dataRoot + "/maps", slot, g_state.entities, &err)) {
            g_state.lastStatus = "Saved slot " + std::to_string(slot);
            WriteLog("Saved slot %d atomically.", slot);
        } else {
            g_state.lastStatus = err;
            WriteLog("Save slot %d failed: %s", slot, err.c_str());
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
        WriteLog("Unloaded slot %d.", slot);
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
        WriteLog("Spawned %s [%d] as (S%d:#%llu).",
                 ent.label.c_str(), ent.modelId, ent.key.ownerSlot,
                 static_cast<unsigned long long>(ent.key.uid));
        RefreshSlotList();
    };

    g_callbacks.onTransformOk = []() {
        std::string err;
        if (SaveSlotAtomic(g_state.dataRoot + "/maps", g_state.selectedKey.ownerSlot, g_state.entities, &err)) {
            g_state.lastStatus = "Saved transform (OK)";
            WriteLog("Transform OK saved for slot %d.", g_state.selectedKey.ownerSlot);
        } else {
            g_state.lastStatus = err;
            WriteLog("Transform OK save failed: %s", err.c_str());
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
        WriteLog("Transform cancelled and reverted.");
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
            WriteLog("Deleted entity (S%d:#%llu).", target.ownerSlot,
                     static_cast<unsigned long long>(target.uid));
            RefreshSlotList();
        }
    };
}

#if DAMZ_HAS_IMGUI
static void FlushTouchQueue() {
    std::vector<QueuedTouch> batch;
    {
        std::lock_guard<std::mutex> lock(g_touchMutex);
        if (g_touchQueue.empty()) return;
        batch.swap(g_touchQueue);
    }

    ImGuiIO& io = ImGui::GetIO();
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    for (const QueuedTouch& ev : batch) {
        io.AddMousePosEvent(ev.x, ev.y);
        if (ev.action == 0) io.AddMouseButtonEvent(0, true);
        else if (ev.action == 1) io.AddMouseButtonEvent(0, false);
    }
}
#endif

static void HookedGameProcess() {
    if (g_origGameProcess) {
        reinterpret_cast<void (*)()>(g_origGameProcess)();
    }
    g_lastGameTickMs.store(NowMs(), std::memory_order_relaxed);
    if (g_findPlayerPed) {
        g_hasPlayer.store(g_findPlayerPed(-1) != nullptr, std::memory_order_relaxed);
    }
}

static bool IsActivelyInGame(int64_t& outTickDelta) {
    const int64_t lastTick = g_lastGameTickMs.load(std::memory_order_relaxed);
    outTickDelta = (lastTick > 0) ? (NowMs() - lastTick) : -1;

    const bool hasPlayer = !g_findPlayerPed || g_hasPlayer.load(std::memory_order_relaxed);
    const bool userPaused = g_userPause && (*g_userPause == 1);
    const bool codePaused = g_codePause && (*g_codePause == 1);
    const bool ticking = (lastTick > 0) && (outTickDelta <= 500);

    return hasPlayer && !userPaused && !codePaused && ticking;
}

static EGLBoolean HookedEglSwapBuffers(EGLDisplay display, EGLSurface surface) {
    int64_t tickDelta = -1;
    const bool inGame = IsActivelyInGame(tickDelta);
    g_overlayVisible.store(inGame, std::memory_order_relaxed);

    if (inGame != g_lastLoggedVisible) {
        g_lastLoggedVisible = inGame;
        WriteLog("Visibility -> %s (player=%d, userPause=%d, codePause=%d, tickDelta=%lldms)",
                 inGame ? "VISIBLE" : "HIDDEN",
                 g_hasPlayer.load(std::memory_order_relaxed) ? 1 : 0,
                 g_userPause ? static_cast<int>(*g_userPause) : -1,
                 g_codePause ? static_cast<int>(*g_codePause) : -1,
                 static_cast<long long>(tickDelta));
    }

#if DAMZ_HAS_IMGUI
    EGLint w = 0, h = 0;
    if (inGame &&
        eglQuerySurface(display, surface, EGL_WIDTH, &w) == EGL_TRUE &&
        eglQuerySurface(display, surface, EGL_HEIGHT, &h) == EGL_TRUE &&
        w > 0 && h > 0) {
        // Save critical GL state that GTA SA Android may leave dirty in-game
        GLint prevFbo = 0;
        GLboolean prevColorMask[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
        GLboolean prevDepthTest = glIsEnabled(GL_DEPTH_TEST);
        GLboolean prevStencilTest = glIsEnabled(GL_STENCIL_TEST);
        GLboolean prevCullFace = glIsEnabled(GL_CULL_FACE);
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
        glGetBooleanv(GL_COLOR_WRITEMASK, prevColorMask);

        if (!g_loggedFirstDraw) {
            g_loggedFirstDraw = true;
            WriteLog("First ImGui draw in-game (%dx%d, prevFbo=%d, depth=%d, cull=%d, mask=%d%d%d%d).",
                     w, h, prevFbo, prevDepthTest ? 1 : 0, prevCullFace ? 1 : 0,
                     prevColorMask[0], prevColorMask[1], prevColorMask[2], prevColorMask[3]);
        }

        if (!g_imguiReady) {
            IMGUI_CHECKVERSION();
            ImGui::CreateContext();
            ImGuiIO& io = ImGui::GetIO();
            io.IniFilename = nullptr;
            io.LogFilename = nullptr;
            io.ConfigFlags |= ImGuiConfigFlags_IsTouchScreen;
            io.FontGlobalScale = 1.55f;
            ApplyEditorTheme(1.0f);
            ImGui_ImplOpenGL3_Init("#version 300 es");
            g_imguiReady = true;
            WriteLog("Dear ImGui initialized (%dx%d).", w, h);
        }

        // Force clean default-framebuffer rendering so HUD draws above 3D world
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);

        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(static_cast<float>(w), static_cast<float>(h));
        io.DeltaTime = 1.0f / 60.0f;
        FlushTouchQueue();

        ImGui_ImplOpenGL3_NewFrame();
        ImGui::NewFrame();
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_state.inGame = true;
            DrawMapEditorUi(g_state, g_catalog, g_callbacks,
                            static_cast<float>(w), static_cast<float>(h), io.DeltaTime);
        }
        ImGui::Render();
        g_wantCaptureMouse.store(io.WantCaptureMouse, std::memory_order_relaxed);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

        // Restore GTA SA GL state
        glBindFramebuffer(GL_FRAMEBUFFER, prevFbo);
        glColorMask(prevColorMask[0], prevColorMask[1], prevColorMask[2], prevColorMask[3]);
        if (prevDepthTest) glEnable(GL_DEPTH_TEST);
        if (prevStencilTest) glEnable(GL_STENCIL_TEST);
        if (prevCullFace) glEnable(GL_CULL_FACE);
    } else if (!inGame) {
        g_wantCaptureMouse.store(false, std::memory_order_relaxed);
    }
#endif

    if (g_origEglSwapBuffers) {
        return reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLSurface)>(g_origEglSwapBuffers)(display, surface);
    }
    return EGL_FALSE;
}

static void HookedAndTouchEvent(int type, int fingerId, int x, int y) {
    if (g_overlayVisible.load(std::memory_order_relaxed) && fingerId == 0) {
        int action = -1;
        if (type == kTouchPush) action = 0;
        else if (type == kTouchRelease) action = 1;
        else if (type == kTouchMove) action = 2;

        if (action >= 0) {
            std::lock_guard<std::mutex> lock(g_touchMutex);
            if (g_touchQueue.size() < 64) {
                g_touchQueue.push_back(QueuedTouch{ action, static_cast<float>(x), static_cast<float>(y) });
            }
            if (g_wantCaptureMouse.load(std::memory_order_relaxed)) {
                return;
            }
        }
    }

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
    const bool loadedCustom = g_catalog.LoadCustomCatalogFile(g_state.dataRoot + "/catalog/custom.csv");
    SetupCallbacks();
    RefreshSlotList();

    WriteLog("OnModLoad ready (root=%s, customCatalog=%d, entries=%zu).",
             g_state.dataRoot.c_str(), loadedCustom ? 1 : 0, g_catalog.All().size());

    void* egl = dlopen("libEGL.so", RTLD_NOW);
    void* swapAddr = egl ? dlsym(egl, "eglSwapBuffers") : dlsym(RTLD_DEFAULT, "eglSwapBuffers");
    if (swapAddr && aml) {
        aml->Hook(swapAddr, reinterpret_cast<void*>(&HookedEglSwapBuffers), &g_origEglSwapBuffers);
        WriteLog("Hooked eglSwapBuffers.");
    }

    const uintptr_t gameLib = aml ? aml->GetLib("libGTASA.so") : 0;
    if (gameLib) {
        g_findPlayerPed = reinterpret_cast<FindPlayerPedFn>(aml->GetSym(gameLib, "_Z13FindPlayerPedi"));
        g_userPause = reinterpret_cast<volatile uint8_t*>(aml->GetSym(gameLib, "_ZN6CTimer11m_UserPauseE"));
        g_codePause = reinterpret_cast<volatile uint8_t*>(aml->GetSym(gameLib, "_ZN6CTimer11m_CodePauseE"));
        WriteLog("Symbols: findPlayer=%p userPause=%p codePause=%p",
                 reinterpret_cast<void*>(g_findPlayerPed),
                 const_cast<const uint8_t*>(g_userPause),
                 const_cast<const uint8_t*>(g_codePause));

        const uintptr_t procAddr = aml->GetSym(gameLib, "_ZN5CGame7ProcessEv");
        if (procAddr) {
            aml->Hook(reinterpret_cast<void*>(procAddr), reinterpret_cast<void*>(&HookedGameProcess), &g_origGameProcess);
            WriteLog("Hooked CGame::Process().");
        }
        const uintptr_t touchAddr = aml->GetSym(gameLib, "_Z14AND_TouchEventiiii");
        if (touchAddr) {
            aml->Hook(reinterpret_cast<void*>(touchAddr), reinterpret_cast<void*>(&HookedAndTouchEvent), &g_origTouchEvent);
            WriteLog("Hooked AND_TouchEvent.");
        }
    } else {
        WriteLog("WARN: libGTASA.so not found.");
    }
}
#endif
