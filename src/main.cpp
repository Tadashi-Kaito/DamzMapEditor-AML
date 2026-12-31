#include "catalog.h"
#include "editor_state.h"
#include "editor_ui.h"
#include "map_storage.h"

#include <algorithm>
#include <array>
#include <android/log.h>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdarg>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <dlfcn.h>
#include <deque>
#include <cerrno>
#include <fcntl.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <mutex>
#include <limits>
#include <sys/stat.h>
#include <unordered_map>
#include <utility>
#include <unistd.h>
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

constexpr const char* kDataRootPrimary = "/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files/DamzMods/MapEditor";

constexpr int kTouchRelease = 1;
constexpr int kTouchPush    = 2;
constexpr int kTouchMove    = 3;
constexpr float kDegToRad   = 0.01745329251994329577f;
constexpr int kStreamingRequestFlags = 0x10; // PRIORITY_REQUEST: prioritize async map spawns without blocking the game thread.
constexpr uint16_t kModelStreamTimeoutFrames = 900;

struct QueuedTouch {
    int action; // 0 = down, 1 = up, 2 = move
    float x;
    float y;
};

struct TouchFingerState {
    enum class Route : uint8_t {
        Game = 0,
        Editor,
        GameHandoff
    };

    Route route = Route::Game;
    int startX = 0;
    int startY = 0;
};

enum class WorldCmdType {
    Spawn = 0,
    UpdateTransform,
    Delete
};

struct LiveEntity {
    void* ptr = nullptr;
    EntityType type = EntityType::Object;
    int32_t modelId = 0; // GTA engine model ID (base ID for SA-MP virtual objects)
    uint16_t randomSeed = 0;
    void* ownedRwFrame = nullptr; // non-null for a cloned SA-MP simple-model atomic
};

struct SampModelAsset {
    int32_t txdSlot = -1;
    void* templateAtomic = nullptr;
    void* templateFrame = nullptr;
};

struct WorldRemovalRecord {
    int32_t modelId = -1;
    Vec3 pos {};
};

struct WorldUndoEntry {
    WorldRemovalRecord record {};
    void* entity = nullptr;
    uint16_t randomSeed = 0;
};

struct WorldCommand {
    WorldCmdType cmd = WorldCmdType::Spawn;
    EntityKey key {};
    EntityType type = EntityType::Object;
    int32_t modelId = 0;
    Vec3 pos {};
    Vec3 rot {};
    float scale = 1.0f;
    bool snapToGround = false; // only for newly spawned catalog entries
    Vec3 axisScale { 1.0f, 1.0f, 1.0f };
    uint16_t modelLoadAttempts = 0;
    bool modelRequestIssued = false;
    uint64_t generation = 0; // nonzero for replaceable live catalog previews
    std::string source = "sa_stock";
    int32_t baseModelId = -1;
    std::string dffFile;
    std::string txdFile;
};

/*
 * Verified ARM64 GTA SA 2.10 layouts from the matching Android class headers:
 * CPlaceable: vptr, CSimpleTransform (CVector + heading), CMatrix*.
 * CMatrix: 16 floats followed by RwMatrix* and ownership flag.
 */
struct SimpleTransformLayout {
    float x, y, z, heading;
};
struct MatrixLayout {
    float xx, yx, zx, pad1;
    float xy, yy, zy, pad2;
    float xz, yz, zz, pad3;
    float tx, ty, tz, pad4;
    void* rwMatrix;
    uint32_t owner;
    uint32_t padding;
};
struct PlaceableLayout {
    void* vtable;
    SimpleTransformLayout transform;
    MatrixLayout* matrix;
};
struct RwObjectLayout {
    uint8_t type, subType, flags, privateFlags;
    void* parent;
};
struct RwLLLinkLayout { void* next; void* previous; };
struct RwVec3Layout { float x, y, z; };
struct RwMatrixStorageLayout {
    RwVec3Layout right; uint32_t flags;
    RwVec3Layout up; uint32_t pad1;
    RwVec3Layout at; uint32_t pad2;
    RwVec3Layout pos; uint32_t pad3;
};
struct RwFrameLayout {
    RwObjectLayout object;
    RwLLLinkLayout inDirtyListLink;
    RwMatrixStorageLayout modelling;
};
static_assert(sizeof(RwObjectLayout) == 16, "Unexpected RenderWare object layout");
static_assert(offsetof(RwObjectLayout, parent) == 8, "Unexpected RenderWare parent offset");
static_assert(sizeof(RwLLLinkLayout) == 16, "Unexpected RenderWare link layout");
static_assert(sizeof(RwMatrixStorageLayout) == 64, "Unexpected RenderWare matrix layout");
static_assert(offsetof(RwFrameLayout, modelling) == 32, "Unexpected RenderWare frame matrix offset");
constexpr uint32_t kRwMatrixInternalIdentity = 0x00020000u;
constexpr uint32_t kRwMatrixTypeOrthonormal = 0x00000003u;

;
struct StreamingInfoLayout {
    int16_t nextIndex;
    int16_t prevIndex;
    int16_t nextModelOnCd;
    uint8_t flags;
    uint8_t image;
    uint32_t cdPosn;
    uint32_t cdSize;
    uint8_t status;
    uint8_t reserved[3];
};
struct EntityPrefixLayout {
    PlaceableLayout placeable;
    void* rwObject;
    uint64_t flags;
    uint16_t randomSeed;
    int16_t modelIndex;
};
static_assert(sizeof(SimpleTransformLayout) == 16, "Unexpected CSimpleTransform size");
static_assert(sizeof(PlaceableLayout) == 32, "Unexpected CPlaceable size");
static_assert(offsetof(PlaceableLayout, transform) == 8, "Unexpected CPlaceable transform offset");
static_assert(offsetof(PlaceableLayout, matrix) == 24, "Unexpected CPlaceable matrix offset");
static_assert(offsetof(MatrixLayout, tx) == 48, "Unexpected CMatrix translation offset");
static_assert(offsetof(EntityPrefixLayout, rwObject) == 0x20, "Unexpected CEntity RW object offset");
static_assert(offsetof(EntityPrefixLayout, randomSeed) == 0x30, "Unexpected CEntity random seed offset");
static_assert(offsetof(EntityPrefixLayout, modelIndex) == 0x32, "Unexpected CEntity model index offset");
static_assert(offsetof(StreamingInfoLayout, status) == 16, "Unexpected CStreamingInfo status offset");
static_assert(sizeof(StreamingInfoLayout) == 20, "Unexpected CStreamingInfo size");
static_assert(sizeof(MatrixLayout) == 80, "Unexpected ARM64 CMatrix size");

struct RwObjectHasFrameLayout {
    RwObjectLayout object;
    RwLLLinkLayout frameLink;
    void* sync;
};
struct RpAtomicCallbackPrefixLayout {
    RwObjectHasFrameLayout object;
    void* resourceEntry;
    void* geometry;
    float boundingSphere[4];
    float worldBoundingSphere[4];
    void* clump;
    RwLLLinkLayout clumpLink;
    void* renderCallBack;
};
static_assert(offsetof(RpAtomicCallbackPrefixLayout, renderCallBack) == 112,
              "Unexpected ARM64 RenderWare RpAtomic callback offset");
constexpr size_t kCObjectScaleOffset = 0x1C0; // CObject::m_fScale in GTA SA Android ARM64 2.10
constexpr uint64_t kEntityBackfaceCulledMask = 1ULL << 27; // CEntity::m_bBackfaceCulled, flags bit 27
constexpr uint64_t kEntityVisibleMask = 1ULL << 7; // CEntity::m_bIsVisible; CreateRwObject returns early when unset.

using FindPlayerPedFn       = void* (*)(int);
using FindPlayerCoorsFn     = Vec3 (*)(int);
using FindGroundZFn         = float (*)(float, float);
using RequestModelFn        = void (*)(int, int);
using CObjectCreateFn       = void* (*)(int, bool);
using CreateRwObjectFn      = void (*)(void*);
using CreateCarForScriptFn  = void* (*)(int, Vec3, uint8_t);
using CWorldAddRemoveFn     = void (*)(void*);
using EntityPointerValidFn  = bool (*)(void*);
using Find3rdPersonCamTargetVectorFn = bool (*)(void*, float, Vec3, Vec3*, Vec3*);
using ProcessLineOfSightFn = bool (*)(const Vec3*, const Vec3*, void*, void**, bool, bool, bool, bool, bool, bool, bool, bool);
using DeleteEntityFn        = void (*)(void*);
using MatrixSetRotateFn     = void (*)(void*, float, float, float);
using SetPlaceableOrientationFn = void (*)(void*, float, float, float);
using AllocatePlaceableMatrixFn = void (*)(void*);
using UpdateEntityFn        = void (*)(void*);
using PlaceMarkerConeFn     = void (*)(uint64_t, Vec3&, float, uint8_t, uint8_t, uint8_t, uint8_t, uint16_t, float, int16_t, uint8_t);
using CalcScreenCoorsFn      = bool (*)(const Vec3&, Vec3*, float*, float*, bool, bool);
using TxdAddSlotFn           = int32_t (*)(const char*, const char*, bool);
using TxdFindSlotFn          = int32_t (*)(const char*);
using TxdLoadFn              = bool (*)(int32_t, const char*);
using TxdRemoveSlotFn        = void (*)(int32_t);
using TxdSetCurrentFn        = void (*)(int32_t, const char*);
using TxdStackFn             = void (*)();
using RwStreamOpenFn         = void* (*)(int32_t, int32_t, const void*);
using RwStreamFindChunkFn    = bool (*)(void*, uint32_t, uint32_t*, uint32_t*);
using RwStreamCloseFn        = bool (*)(void*, void*);
using RpClumpStreamReadFn    = void* (*)(void*);
using RpClumpDestroyFn       = void (*)(void*);
using RpGetFirstAtomicFn     = void* (*)(void*);
using RpAtomicCloneFn        = void* (*)(void*);
using RpAtomicDestroyFn      = bool (*)(void*);
using RwFrameCreateFn        = void* (*)();
using RwFrameDestroyFn       = bool (*)(void*);
using RpAtomicSetFrameFn     = void* (*)(void*, void*);
using EntityDeleteRwObjectFn = void (*)(void*);

static EditorState g_state;
static EntityCatalog g_catalog;
static EditorUiCallbacks g_callbacks;
static std::mutex g_stateMutex;
static std::mutex g_touchMutex;
static std::mutex g_worldCmdMutex;
static std::vector<QueuedTouch> g_touchQueue;
static std::deque<WorldCommand> g_worldCmdQueue;
static std::unordered_map<EntityKey, LiveEntity, EntityKeyHash> g_liveEntities;
static std::unordered_map<int32_t, SampModelAsset> g_sampModelAssets;
static bool g_selectionMarkerVisible = false;
static Vec3 g_lastSelectionMarkerPosition {};
static std::string g_logPath;
static bool g_logSessionStarted = false;

static void* g_origEglSwapBuffers = nullptr;
static void* g_origGameProcess = nullptr;
static void* g_orig3dMarkersUpdate = nullptr;
static bool g_markerUpdateHooked = false;
static void* g_origTouchEvent = nullptr;

// Resolved GTA SA symbols
static FindPlayerPedFn       g_findPlayerPed = nullptr;
static FindPlayerCoorsFn     g_findPlayerCoors = nullptr;
static FindGroundZFn         g_findGroundZ = nullptr;
static RequestModelFn        g_requestModel = nullptr;
static CObjectCreateFn       g_cobjectCreate = nullptr;
static CreateCarForScriptFn  g_createCarForScript = nullptr;
static CWorldAddRemoveFn     g_worldAdd = nullptr;
static CWorldAddRemoveFn     g_worldRemove = nullptr;
static CWorldAddRemoveFn     g_worldRemoveRefs = nullptr;
static void* g_origWorldAdd = nullptr;
static EntityPointerValidFn  g_isBuildingPointerValid = nullptr;
static Find3rdPersonCamTargetVectorFn g_find3rdPersonCamTargetVector = nullptr;
static ProcessLineOfSightFn g_processLineOfSight = nullptr;
static void* g_theCamera = nullptr;
static void** g_ignoreEntity = nullptr;
static std::vector<WorldRemovalRecord> g_worldRemovalRecords;
static std::vector<WorldUndoEntry> g_worldUndoStack;
static void* g_worldSelectedBuilding = nullptr;
static int32_t g_worldSelectedModelId = -1;
static uint16_t g_worldSelectedRandomSeed = 0;
static Vec3 g_worldSelectedPosition {};
static std::atomic<bool> g_worldPickRequested{false};
static std::atomic<bool> g_worldDeleteRequested{false};
static std::atomic<bool> g_worldUndoRequested{false};
static EntityPointerValidFn  g_isObjectPointerValid = nullptr;
static EntityPointerValidFn  g_isVehiclePointerValid = nullptr;
static const StreamingInfoLayout* g_streamingInfoArray = nullptr;
static uintptr_t g_streamingInfoSymbolAddress = 0;
static uintptr_t g_streamingInfoArrayBaseSymbolAddress = 0;
static MatrixSetRotateFn     g_matrixSetRotate = nullptr;
static SetPlaceableOrientationFn g_setPlaceableOrientation = nullptr;
static AllocatePlaceableMatrixFn g_allocatePlaceableMatrix = nullptr;
static UpdateEntityFn        g_updateRwFrame = nullptr;
static PlaceMarkerConeFn     g_placeMarkerCone = nullptr;
static CalcScreenCoorsFn      g_calcScreenCoors = nullptr;
static TxdAddSlotFn           g_txdAddSlot = nullptr;
static TxdFindSlotFn          g_txdFindSlot = nullptr;
static TxdLoadFn              g_txdLoad = nullptr;
static TxdRemoveSlotFn        g_txdRemoveSlot = nullptr;
static TxdSetCurrentFn        g_txdSetCurrent = nullptr;
static TxdStackFn             g_txdPushCurrent = nullptr;
static TxdStackFn             g_txdPopCurrent = nullptr;
static RwStreamOpenFn         g_rwStreamOpen = nullptr;
static RwStreamFindChunkFn    g_rwStreamFindChunk = nullptr;
static RwStreamCloseFn        g_rwStreamClose = nullptr;
static RpClumpStreamReadFn    g_rpClumpStreamRead = nullptr;
static RpClumpDestroyFn       g_rpClumpDestroy = nullptr;
static RpGetFirstAtomicFn     g_getFirstAtomic = nullptr;
static RpAtomicCloneFn        g_rpAtomicClone = nullptr;
static RpAtomicDestroyFn      g_rpAtomicDestroy = nullptr;
static RwFrameCreateFn        g_rwFrameCreate = nullptr;
static RwFrameDestroyFn       g_rwFrameDestroy = nullptr;
static RpAtomicSetFrameFn     g_rpAtomicSetFrame = nullptr;
static void*                  g_atomicDefaultRenderCallBack = nullptr;
static volatile uint8_t*     g_userPause = nullptr;
static volatile uint8_t*     g_codePause = nullptr;

static bool g_imguiReady = false;
static EGLContext g_imguiContext = EGL_NO_CONTEXT;
static std::atomic<int64_t> g_lastGameTickMs{0};
static std::atomic<bool> g_hasPlayer{false};
static std::atomic<bool> g_overlayVisible{false};
static std::mutex g_touchCaptureRectsMutex;
static std::vector<UiTouchRect> g_touchCaptureRects;
static std::mutex g_touchFingerMutex;
static std::unordered_map<int, TouchFingerState> g_touchFingerStates;
static int g_editorPointerFinger = -1;
static std::atomic<float> g_playerX{0.0f};
static std::atomic<float> g_playerY{0.0f};
static std::atomic<float> g_playerZ{0.0f};
static std::atomic<float> g_playerHeading{0.0f};
static bool g_lastLoggedVisible = false;
static bool g_loggedFirstDraw = false;

static void WriteLog(const char* fmt, ...) {
    char msg[1024];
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

static bool BeginLogSession() {
    if (g_logSessionStarted) return true;
    if (g_logPath.empty()) return false;

    // Keep one diagnostic file per GTA process/session. The previous session is
    // intentionally discarded here; WriteLog() appends all events for this run.
    FILE* f = std::fopen(g_logPath.c_str(), "w");
    if (!f) {
        const int error = errno;
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "Could not reset session log '%s': %s (errno %d).",
                            g_logPath.c_str(), std::strerror(error), error);
        return false;
    }

    g_logSessionStarted = true;
    const std::time_t now = std::time(nullptr);
    std::tm tmBuf {};
    localtime_r(&now, &tmBuf);
    char ts[32];
    std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmBuf);
    std::fprintf(f, "[%s] === New GTA SA session ===\n", ts);
    const bool flushed = std::fflush(f) == 0;
    const int closeResult = std::fclose(f);
    if (!flushed || closeResult != 0) {
        const int error = errno ? errno : EIO;
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "Session log header write failed for '%s': %s (errno %d).",
                            g_logPath.c_str(), std::strerror(error), error);
        return false;
    }

    __android_log_print(ANDROID_LOG_INFO, LOG_TAG,
                        "Started fresh session log: %s", g_logPath.c_str());
    return true;
}




static int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

static bool EnsureDirTree(const std::string& path, std::string* outError = nullptr) {
    if (outError) outError->clear();
    if (path.empty()) {
        if (outError) *outError = "path folder kosong";
        return false;
    }

    std::string current;
    size_t pos = 0;
    if (path[0] == '/') {
        current = "/";
        pos = 1;
    }
    while (pos <= path.size()) {
        const size_t slash = path.find('/', pos);
        const std::string part = path.substr(pos, slash == std::string::npos
            ? std::string::npos : slash - pos);
        if (!part.empty()) {
            if (!current.empty() && current.back() != '/') current.push_back('/');
            current += part;
            if (::mkdir(current.c_str(), 0775) != 0 && errno != EEXIST) {
                const int error = errno;
                if (outError) *outError = "mkdir '" + current + "': " +
                    std::string(std::strerror(error)) + " (errno " +
                    std::to_string(error) + ")";
                return false;
            }

            struct stat st {};
            if (::stat(current.c_str(), &st) != 0) {
                const int error = errno;
                if (outError) *outError = "stat '" + current + "': " +
                    std::string(std::strerror(error)) + " (errno " +
                    std::to_string(error) + ")";
                return false;
            }
            if (!S_ISDIR(st.st_mode)) {
                if (outError) *outError = "'" + current + "' bukan direktori";
                return false;
            }
        }
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    return true;
}

static bool IsDirectoryWritable(const std::string& path, std::string* outError = nullptr) {
    if (outError) outError->clear();

    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        const int error = errno;
        if (outError) *outError = "stat '" + path + "': " +
            std::string(std::strerror(error)) + " (errno " +
            std::to_string(error) + ")";
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (outError) *outError = "'" + path + "' bukan direktori";
        return false;
    }

    const std::string probe = path + "/.damz_write_probe_" +
        std::to_string(::getpid()) + "_" + std::to_string(NowMs());
    errno = 0;
    const int fd = ::open(probe.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0664);
    if (fd < 0) {
        const int error = errno;
        if (outError) *outError = "open '" + probe + "': " +
            std::string(std::strerror(error)) + " (errno " +
            std::to_string(error) + ")";
        return false;
    }

    const char marker = '1';
    errno = 0;
    const ssize_t written = ::write(fd, &marker, 1);
    const int writeError = errno;
    errno = 0;
    const int closeResult = ::close(fd);
    const int closeError = errno;
    if (written != 1 || closeResult != 0) {
        const int error = written != 1 ? (writeError ? writeError : EIO) :
            (closeError ? closeError : EIO);
        ::unlink(probe.c_str());
        if (outError) *outError = "write probe '" + probe + "': " +
            std::string(std::strerror(error)) + " (errno " +
            std::to_string(error) + ")";
        return false;
    }

    if (::unlink(probe.c_str()) != 0) {
        const int error = errno;
        if (outError) *outError = "unlink probe '" + probe + "': " +
            std::string(std::strerror(error)) + " (errno " +
            std::to_string(error) + ")";
        return false;
    }
    return true;
}

struct AndroidStorageContext {
    std::string packageName;
    std::string externalFilesDir;
    bool fastmanModified = false;
    int allFilesAccess = -1; // -1 = unavailable / Android version does not expose it
};

#if DAMZ_HAS_AML
static void ClearJniException(JNIEnv* env) {
    if (env && env->ExceptionCheck()) env->ExceptionClear();
}

static std::string JavaFileAbsolutePath(JNIEnv* env, jobject fileObject) {
    if (!env || !fileObject) return {};
    jclass fileClass = env->GetObjectClass(fileObject);
    if (!fileClass) {
        ClearJniException(env);
        return {};
    }
    jmethodID getAbsolutePath = env->GetMethodID(
        fileClass, "getAbsolutePath", "()Ljava/lang/String;");
    if (!getAbsolutePath) {
        ClearJniException(env);
        env->DeleteLocalRef(fileClass);
        return {};
    }
    jstring pathString = static_cast<jstring>(
        env->CallObjectMethod(fileObject, getAbsolutePath));
    if (env->ExceptionCheck() || !pathString) {
        ClearJniException(env);
        env->DeleteLocalRef(fileClass);
        return {};
    }
    const char* chars = env->GetStringUTFChars(pathString, nullptr);
    std::string path;
    if (chars) {
        path.assign(chars);
        env->ReleaseStringUTFChars(pathString, chars);
    }
    ClearJniException(env);
    env->DeleteLocalRef(pathString);
    env->DeleteLocalRef(fileClass);
    return path;
}

static AndroidStorageContext QueryAndroidStorageContext() {
    AndroidStorageContext result;
    if (!aml) return result;

    result.fastmanModified = aml->HasFastmanAPKModified();

    // AML resolves the Fastman92 launcher override before loading this mod.
    // Prefer its own Android files path instead of reconstructing it.
    const char* amlFilesPath = aml->GetAndroidDataPath();
    if (amlFilesPath && amlFilesPath[0]) {
        std::string candidate(amlFilesPath);
        while (!candidate.empty() && candidate.back() == '/') candidate.pop_back();
        if (candidate.find("/Android_unprotected/") != std::string::npos &&
            candidate.size() >= 6 &&
            candidate.compare(candidate.size() - 6, 6, "/files") == 0) {
            result.externalFilesDir = candidate;
        } else {
            WriteLog("AML GetAndroidDataPath rejected (not Android_unprotected): '%s'.",
                     candidate.c_str());
        }
    }

    JNIEnv* env = aml->GetJNIEnvironment();
    jobject context = aml->GetCurrentContext();
    if (!env || !context) {
        WriteLog("Storage context unavailable: JNI=%d context=%d.",
                 env ? 1 : 0, context ? 1 : 0);
        return result;
    }

    jclass contextClass = env->GetObjectClass(context);
    if (!contextClass) {
        ClearJniException(env);
        return result;
    }

    // Read the package name from the running game instead of assuming that
    // every GTA SA APK uses the same application ID.
    jmethodID getPackageName = env->GetMethodID(
        contextClass, "getPackageName", "()Ljava/lang/String;");
    if (getPackageName) {
        jstring packageString = static_cast<jstring>(
            env->CallObjectMethod(context, getPackageName));
        if (!env->ExceptionCheck() && packageString) {
            const char* chars = env->GetStringUTFChars(packageString, nullptr);
            if (chars) {
                result.packageName.assign(chars);
                env->ReleaseStringUTFChars(packageString, chars);
            }
            env->DeleteLocalRef(packageString);
        }
        ClearJniException(env);
    } else {
        ClearJniException(env);
    }

    // Verify the special all-files permission for this exact game process.
    // A launcher having the permission does not prove the game APK has it.
    jclass environmentClass = env->FindClass("android/os/Environment");
    if (environmentClass) {
        jmethodID isExternalStorageManager = env->GetStaticMethodID(
            environmentClass, "isExternalStorageManager", "()Z");
        if (isExternalStorageManager) {
            result.allFilesAccess =
                env->CallStaticBooleanMethod(environmentClass,
                                             isExternalStorageManager) ? 1 : 0;
            ClearJniException(env);
        } else {
            ClearJniException(env);
        }
        env->DeleteLocalRef(environmentClass);
    } else {
        ClearJniException(env);
    }

    // Follow AML/Fastman92's own lookup first. The launcher may redirect
    // getExternalFilesDir() into Android_unprotected; this is the authoritative
    // app-specific directory for the modified APK.
    jobject classLoader = nullptr;
    jmethodID getClassLoader = env->GetMethodID(
        contextClass, "getClassLoader", "()Ljava/lang/ClassLoader;");
    if (getClassLoader) {
        classLoader = env->CallObjectMethod(context, getClassLoader);
        ClearJniException(env);
    } else {
        ClearJniException(env);
    }

    jclass settingsClass = nullptr;
    if (result.externalFilesDir.empty() && classLoader) {
        jclass loaderClass = env->GetObjectClass(classLoader);
        if (loaderClass) {
            jmethodID loadClass = env->GetMethodID(
                loaderClass, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
            if (loadClass) {
                jstring className = env->NewStringUTF(
                    "com.fastman92.main_activity_launcher.Settings");
                if (className) {
                    settingsClass = static_cast<jclass>(
                        env->CallObjectMethod(classLoader, loadClass, className));
                    ClearJniException(env);
                    env->DeleteLocalRef(className);
                }
            } else {
                ClearJniException(env);
            }
            env->DeleteLocalRef(loaderClass);
        } else {
            ClearJniException(env);
        }
        env->DeleteLocalRef(classLoader);
    }

    if (settingsClass) {
        jmethodID getFlaExternalFilesDir = env->GetStaticMethodID(
            settingsClass, "getExternalFilesDir",
            "(Landroid/content/Context;)Ljava/io/File;");
        if (getFlaExternalFilesDir) {
            jobject files = env->CallStaticObjectMethod(
                settingsClass, getFlaExternalFilesDir, context);
            if (!env->ExceptionCheck() && files) {
                result.externalFilesDir = JavaFileAbsolutePath(env, files);
                env->DeleteLocalRef(files);
            }
            ClearJniException(env);
        } else {
            ClearJniException(env);
        }
        env->DeleteLocalRef(settingsClass);
    }

    // Standard Context fallback is accepted only when it points into
    // Android_unprotected. Never silently use the restricted Android/data path.
    if (result.externalFilesDir.empty()) {
        jmethodID getExternalFilesDir = env->GetMethodID(
            contextClass, "getExternalFilesDir", "(Ljava/lang/String;)Ljava/io/File;");
        if (getExternalFilesDir) {
            jobject files = env->CallObjectMethod(context, getExternalFilesDir, nullptr);
            if (!env->ExceptionCheck() && files) {
                result.externalFilesDir = JavaFileAbsolutePath(env, files);
                env->DeleteLocalRef(files);
            }
            ClearJniException(env);
        } else {
            ClearJniException(env);
        }
    }

    env->DeleteLocalRef(contextClass);

    // Reject standard Android/data and any non-files path. The plugin must not
    // create mapping files under Android/data or assume a different app ID.
    const std::string marker = "/Android_unprotected/";
    const bool isUnprotectedPath =
        result.externalFilesDir.find(marker) != std::string::npos;
    const bool endsInFiles =
        result.externalFilesDir.size() >= 6 &&
        result.externalFilesDir.compare(result.externalFilesDir.size() - 6, 6, "/files") == 0;
    if (!isUnprotectedPath || !endsInFiles) {
        WriteLog("Android external files path rejected: '%s' (package=%s fastman=%d allFiles=%d).",
                 result.externalFilesDir.c_str(), result.packageName.c_str(),
                 result.fastmanModified ? 1 : 0, result.allFilesAccess);
        result.externalFilesDir.clear();
    } else {
        WriteLog("Resolved Android_unprotected files dir='%s' package='%s' fastman=%d allFiles=%d.",
                 result.externalFilesDir.c_str(), result.packageName.c_str(),
                 result.fastmanModified ? 1 : 0, result.allFilesAccess);
    }
    return result;
}
#endif

static void InitDataDirectories() {
    // Mapping files and MapEditor assets belong inside Android_unprotected only.
    // Do not probe or create /storage/emulated/0/DamzMods as an external fallback.
    AndroidStorageContext androidContext;
#if DAMZ_HAS_AML
    androidContext = QueryAndroidStorageContext();
#endif

    std::string root;
    if (!androidContext.externalFilesDir.empty()) {
        root = androidContext.externalFilesDir + "/DamzMods/MapEditor";
    } else if (!androidContext.packageName.empty()) {
        root = "/storage/emulated/0/Android_unprotected/data/" +
            androidContext.packageName + "/files/DamzMods/MapEditor";
    } else {
        root = kDataRootPrimary;
    }

    std::string error;
    g_state.dataRoot = root;
    if (!EnsureDirTree(root, &error)) {
        g_state.lastStatus = "Gagal menyiapkan Android_unprotected: " + error;
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "ERROR: Android_unprotected root setup failed: %s (package=%s fastman=%d allFiles=%d).",
                            error.c_str(), androidContext.packageName.c_str(),
                            androidContext.fastmanModified ? 1 : 0, androidContext.allFilesAccess);
        return;
    }

    // Reset the prior run once per plugin load, then keep appending this run's
    // diagnostics. WriteLog() still closes each entry so crash diagnostics survive.
    g_logPath = root + "/DamzMapEditor.log";
    if (!BeginLogSession()) {
        g_state.lastStatus = "Folder log tidak bisa dibuat atau ditulis.";
    }

    const std::array<std::string, 5> directories = {
        root + "/maps",
        root + "/SA-MP",
        root + "/SA-MP/models",
        root + "/SA-MP/textures",
        root + "/SA-MP/collision"
    };

    for (const std::string& directory : directories) {
        if (!EnsureDirTree(directory, &error)) {
            g_state.lastStatus = "Gagal menyiapkan Android_unprotected: " + error;
            WriteLog("ERROR: Android_unprotected directory setup failed: %s (package=%s fastman=%d allFiles=%d).",
                     error.c_str(), androidContext.packageName.c_str(),
                     androidContext.fastmanModified ? 1 : 0, androidContext.allFilesAccess);
            return;
        }
    }

    if (!IsDirectoryWritable(root + "/maps", &error)) {
        g_state.lastStatus = "Folder Android_unprotected/maps tidak bisa ditulis: " + error;
        WriteLog("ERROR: Android_unprotected map folder is not writable: %s", error.c_str());
        return;
    }

    g_state.lastStatus = "Penyimpanan aktif: Android_unprotected/data/" +
        (androidContext.packageName.empty() ? std::string("com.rockstargames.gtasa") :
         androidContext.packageName) + "/files/DamzMods/MapEditor/maps";
    WriteLog("Using Android_unprotected map directory: %s (package=%s fastman=%d allFiles=%d).",
             (root + "/maps").c_str(), androidContext.packageName.c_str(),
             androidContext.fastmanModified ? 1 : 0, androidContext.allFilesAccess);
}
static void EnsureSampManifestTemplate() {
    const std::string path = g_state.dataRoot + "/SA-MP/objects.csv";
    if (::access(path.c_str(), F_OK) == 0) return;
    FILE* file = std::fopen(path.c_str(), "wb");
    if (!file) {
        WriteLog("WARN: cannot create SA-MP manifest template: %s (errno=%d).",
                 path.c_str(), errno);
        return;
    }
    std::fputs(
        "# DamzMapEditor SA-MP simple object manifest\n"
        "# Format: type,modelId,name,category,source,vehicleClass,modelName,aliases,baseModelId,dffFile,txdFile\n"
        "# modelId: SA-MP virtual ID (-1000..-30000) or positive database ID (18632..19999)\n"
        "# baseModelId: verified stock GTA object used for collision and fallback; required\n"
        "# Place DFF in SA-MP/models and TXD in SA-MP/textures.\n"
        "// Example (uncomment after copying both files):\n"
        "# object,-2000,Custom Wall,SA-MP Custom,samp_local,land,wallzzz,wall,1225,wallzzz.dff,wallzzz.txd\n",
        file);
    if (std::fclose(file) != 0) {
        WriteLog("WARN: failed to finish SA-MP manifest template: %s.", path.c_str());
    } else {
        WriteLog("Created SA-MP manifest template: %s.", path.c_str());
    }
}

static void EnqueueWorldCommand(const WorldCommand& cmd) {
    std::lock_guard<std::mutex> lock(g_worldCmdMutex);
    if (cmd.cmd == WorldCmdType::Spawn) {
        // Model-picker navigation is a live preview. Keep only the newest
        // queued model for this temporary entity so rapid Previous/Next taps
        // cannot create a backlog of obsolete objects.
        for (auto it = g_worldCmdQueue.begin(); it != g_worldCmdQueue.end();) {
            if (!(it->key == cmd.key)) {
                ++it;
                continue;
            }
            if (it->cmd == WorldCmdType::Delete) return;
            if (it->cmd == WorldCmdType::Spawn) {
                // A streaming retry from an older picker selection must never
                // replace a newer Previous/Next choice.
                if (it->generation > cmd.generation) return;
                                *it = cmd;
                return;
            }
            ++it;
        }
    } else if (cmd.cmd == WorldCmdType::UpdateTransform) {
        // Keep only the newest transform for a key while its command is pending.
        // If its Spawn is still queued, fold the transform into that Spawn.
        for (auto it = g_worldCmdQueue.rbegin(); it != g_worldCmdQueue.rend(); ++it) {
            if (!(it->key == cmd.key)) continue;
            if (it->cmd == WorldCmdType::Delete) return;
            if (it->cmd == WorldCmdType::Spawn) {
                const bool positionEdited =
                    it->pos.x != cmd.pos.x || it->pos.y != cmd.pos.y ||
                    it->pos.z != cmd.pos.z;
                it->pos = cmd.pos;
                it->rot = cmd.rot;
                it->scale = cmd.scale;
                it->axisScale = cmd.axisScale;
                if (positionEdited) it->snapToGround = false;
                return;
            }
            if (it->cmd == WorldCmdType::UpdateTransform) {
                *it = cmd;
                return;
            }
        }
    } else if (cmd.cmd == WorldCmdType::Delete) {
        bool hasPendingDelete = false;
        for (auto it = g_worldCmdQueue.begin(); it != g_worldCmdQueue.end();) {
            if (!(it->key == cmd.key)) {
                ++it;
                continue;
            }
            if (it->cmd == WorldCmdType::UpdateTransform) {
                it = g_worldCmdQueue.erase(it);
            } else if (it->cmd == WorldCmdType::Spawn) {
                                it = g_worldCmdQueue.erase(it);
            } else {
                hasPendingDelete = true;
                ++it;
            }
        }
        // A preview replacement can be queued while an older model for this
        // key is already live. Always enqueue Delete unless one is already
        // pending; Delete is harmless when no live entity has been created yet.
        if (hasPendingDelete) return;
    }
    g_worldCmdQueue.push_back(cmd);
}
static float GetEntityHeading(void* gameEnt) {
    if (!gameEnt) return 0.0f;
    const auto* placeable = static_cast<const PlaceableLayout*>(gameEnt);
    if (placeable->matrix) {
        return std::atan2(-placeable->matrix->xy, placeable->matrix->yy);
    }
    return placeable->transform.heading;
}

static Vec3 GetEntityPosition(void* gameEnt) {
    if (!gameEnt) return {};
    const auto* placeable = static_cast<const PlaceableLayout*>(gameEnt);
    if (placeable->matrix) {
        return { placeable->matrix->tx, placeable->matrix->ty, placeable->matrix->tz };
    }
    return { placeable->transform.x, placeable->transform.y, placeable->transform.z };
}


static bool IsFinitePosition(const Vec3& p) {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) &&
           std::fabs(p.x) < 20000.0f && std::fabs(p.y) < 20000.0f &&
           std::fabs(p.z) < 20000.0f;
}

static bool SameWorldRemoval(const WorldRemovalRecord& record, int32_t modelId,
                             const Vec3& pos) {
    if (record.modelId != modelId) return false;
    const float dx = record.pos.x - pos.x;
    const float dy = record.pos.y - pos.y;
    const float dz = record.pos.z - pos.z;
    return (dx * dx + dy * dy + dz * dz) <= 0.0225f; // 15 cm tolerance
}

static bool MatchesDeletedWorldBuilding(int32_t modelId, const Vec3& pos) {
    for (const WorldRemovalRecord& record : g_worldRemovalRecords) {
        if (SameWorldRemoval(record, modelId, pos)) return true;
    }
    return false;
}

static std::string WorldRemovalFilePath() {
    return g_state.dataRoot.empty() ? std::string()
                                    : g_state.dataRoot + "/world_removals.csv";
}

static bool SaveWorldRemovalRecords(std::string* outError = nullptr) {
    if (outError) outError->clear();
    const std::string path = WorldRemovalFilePath();
    if (path.empty()) {
        if (outError) *outError = "Folder penyimpanan World Editor belum siap.";
        return false;
    }
    const std::string tempPath = path + ".tmp";
    FILE* file = std::fopen(tempPath.c_str(), "w");
    if (!file) {
        if (outError) *outError = "Tidak bisa membuat daftar penghapusan.";
        return false;
    }
    bool ok = std::fprintf(file, "# DamzMapEditor world removals v1\n") > 0;
    for (const WorldRemovalRecord& record : g_worldRemovalRecords) {
        if (!ok) break;
        ok = std::fprintf(file, "%d,%.4f,%.4f,%.4f\n",
                          record.modelId, record.pos.x, record.pos.y, record.pos.z) > 0;
    }
    if (ok) ok = std::fflush(file) == 0;
    if (ok) ok = ::fsync(::fileno(file)) == 0;
    if (std::fclose(file) != 0) ok = false;
    if (ok) ok = (::rename(tempPath.c_str(), path.c_str()) == 0);
    if (!ok) {
        const int error = errno;
        ::unlink(tempPath.c_str());
        if (outError) *outError = "Gagal menyimpan daftar penghapusan (errno " +
                                  std::to_string(error) + ").";
        return false;
    }
    return true;
}

static void LoadWorldRemovalRecords() {
    g_worldRemovalRecords.clear();
    g_worldSelectedBuilding = nullptr;
    g_worldUndoStack.clear();
    const std::string path = WorldRemovalFilePath();
    if (!path.empty()) {
        FILE* file = std::fopen(path.c_str(), "r");
        if (file) {
            constexpr size_t kMaxWorldRemovalRecords = 4096;
            char line[256];
            while (std::fgets(line, sizeof(line), file) &&
                   g_worldRemovalRecords.size() < kMaxWorldRemovalRecords) {
                int modelId = -1;
                Vec3 pos {};
                unsigned groupId = 0;
                unsigned seedValue = 0;

                // Read the original v1 layout and the later v2/v3 layouts safely.
                // The restored single-target editor stores only model + position,
                // so the group/seed metadata is intentionally flattened here.
                const int v3Fields = std::sscanf(
                    line, "%u,%d,%u,%f,%f,%f",
                    &groupId, &modelId, &seedValue,
                    &pos.x, &pos.y, &pos.z);
                if (v3Fields == 6) {
                    if (groupId == 0 || seedValue > 65535) continue;
                } else {
                    groupId = 0;
                    seedValue = 0;
                    const int v2Fields = std::sscanf(
                        line, "%u,%d,%f,%f,%f",
                        &groupId, &modelId, &pos.x, &pos.y, &pos.z);
                    if (v2Fields != 5) {
                        if (std::sscanf(line, "%d,%f,%f,%f",
                                        &modelId, &pos.x, &pos.y, &pos.z) != 4) {
                            continue;
                        }
                    } else if (groupId == 0) {
                        continue;
                    }
                }
                if (modelId < 0 || modelId >= 20000 || !IsFinitePosition(pos)) continue;
                const bool duplicate = std::any_of(
                    g_worldRemovalRecords.begin(), g_worldRemovalRecords.end(),
                    [&](const WorldRemovalRecord& r) {
                        return SameWorldRemoval(r, modelId, pos);
                    });
                if (!duplicate) g_worldRemovalRecords.push_back({modelId, pos});
            }
            std::fclose(file);
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_state.worldRemovalReady = !path.empty();
        g_state.worldRemovedCount = g_worldRemovalRecords.size();
        g_state.worldTargetValid = false;
        g_state.worldTargetModelId = -1;
    }
    WriteLog("World Editor removal list loaded: %zu records (file=%s).",
             g_worldRemovalRecords.size(), path.c_str());
}

static bool PickWorldBuilding(int32_t* outModelId, uint16_t* outRandomSeed,
                              Vec3* outPosition, Vec3* outMarkerPosition,
                              void** outEntity) {
    if (!outModelId || !outRandomSeed || !outPosition ||
        !outMarkerPosition || !outEntity ||
        !g_findPlayerPed || !g_findPlayerCoors || !g_theCamera ||
        !g_find3rdPersonCamTargetVector || !g_processLineOfSight ||
        !g_isBuildingPointerValid || !g_ignoreEntity || !g_worldRemove ||
        !g_origWorldAdd || !g_worldAdd) return false;
    void* player = g_findPlayerPed(-1);
    if (!player) return false;
    const Vec3 playerPos = g_findPlayerCoors(-1);
    Vec3 rayStart {}, rayEnd {};
    if (!g_find3rdPersonCamTargetVector(g_theCamera, 200.0f, playerPos,
                                        &rayStart, &rayEnd) ||
        !IsFinitePosition(rayStart) || !IsFinitePosition(rayEnd)) return false;

    alignas(16) uint8_t colPointStorage[0x100] {};
    void* hitEntity = nullptr;
    void* previousIgnore = *g_ignoreEntity;
    *g_ignoreEntity = player;
    const bool hit = g_processLineOfSight(&rayStart, &rayEnd, colPointStorage,
                                          &hitEntity, true, false, false, false,
                                          false, false, false, false);
    *g_ignoreEntity = previousIgnore;
    if (!hit || !hitEntity || !g_isBuildingPointerValid(hitEntity)) return false;

    // CColPoint starts with the exact world-space surface hit at offset 0x00;
    // its surface normal follows at offset 0x10. Use the hit point for the
    // selection marker instead of floating the marker above the building origin.
    const Vec3 hitPosition =
        *reinterpret_cast<const Vec3*>(colPointStorage);
    const Vec3 hitNormal =
        *reinterpret_cast<const Vec3*>(colPointStorage + 0x10);
    if (!IsFinitePosition(hitPosition)) return false;

    Vec3 markerPosition = hitPosition;
    const float normalLengthSq =
        hitNormal.x * hitNormal.x + hitNormal.y * hitNormal.y +
        hitNormal.z * hitNormal.z;
    if (IsFinitePosition(hitNormal) && std::isfinite(normalLengthSq) &&
        normalLengthSq > 0.25f && normalLengthSq < 4.0f) {
        const float inverseLength = 1.0f / std::sqrt(normalLengthSq);
        constexpr float kMarkerSurfaceOffset = 0.08f;
        markerPosition.x += hitNormal.x * inverseLength * kMarkerSurfaceOffset;
        markerPosition.y += hitNormal.y * inverseLength * kMarkerSurfaceOffset;
        markerPosition.z += hitNormal.z * inverseLength * kMarkerSurfaceOffset;
    }

    const auto* prefix = static_cast<const EntityPrefixLayout*>(hitEntity);
    const int32_t modelId = prefix->modelIndex;
    const Vec3 pos = GetEntityPosition(hitEntity);
    if (modelId < 0 || modelId >= 20000 || !IsFinitePosition(pos) ||
        MatchesDeletedWorldBuilding(modelId, pos)) return false;
    *outModelId = modelId;
    *outRandomSeed = prefix->randomSeed;
    *outPosition = pos;
    *outMarkerPosition = markerPosition;
    *outEntity = hitEntity;
    return true;
}

static void HookedWorldAdd(void* entity) {
    if (entity && g_isBuildingPointerValid &&
        g_isBuildingPointerValid(entity)) {
        const auto* prefix = static_cast<const EntityPrefixLayout*>(entity);
        const Vec3 pos = GetEntityPosition(entity);
        if (prefix->modelIndex >= 0 && prefix->modelIndex < 20000 &&
            IsFinitePosition(pos) &&
            MatchesDeletedWorldBuilding(prefix->modelIndex, pos)) {
            return; // Keep this IPL building out of the world after streaming/reload.
        }
    }
    if (g_origWorldAdd) reinterpret_cast<CWorldAddRemoveFn>(g_origWorldAdd)(entity);
}

// Before the first full-matrix rotation, use the position currently displayed by
// the entity's root RenderWare frame. A ped can have a simple transform and a
// frame that has already been advanced by game processing; promoting the stale
// simple-transform coordinates would make the first rotation visibly move it.
static bool TryGetEntityRwFramePosition(void* gameEnt, Vec3* position) {
    if (!gameEnt || !position) return false;
    const auto* entity = static_cast<const EntityPrefixLayout*>(gameEnt);
    if (!entity->rwObject) return false;
    const auto* rwObject = static_cast<const RwObjectLayout*>(entity->rwObject);
    if (!rwObject->parent) return false;
    const auto* frame = static_cast<const RwFrameLayout*>(rwObject->parent);
    position->x = frame->modelling.pos.x;
    position->y = frame->modelling.pos.y;
    position->z = frame->modelling.pos.z;
    return true;
}

static bool SyncEntityRwMatrix(void* gameEnt) {
    if (!gameEnt) return false;

    const auto* entity = static_cast<const EntityPrefixLayout*>(gameEnt);
    if (!entity->rwObject) return false;

    const auto* rwObject = static_cast<const RwObjectLayout*>(entity->rwObject);
    if (!rwObject->parent) return false;

    auto* frame = static_cast<RwFrameLayout*>(rwObject->parent);
    RwMatrixStorageLayout* destination = &frame->modelling;
    const auto* placeable = static_cast<const PlaceableLayout*>(gameEnt);

    if (placeable->matrix) {
        const MatrixLayout& matrix = *placeable->matrix;
        destination->right.x = matrix.xx;
        destination->right.y = matrix.yx;
        destination->right.z = matrix.zx;
        destination->up.x = matrix.xy;
        destination->up.y = matrix.yy;
        destination->up.z = matrix.zy;
        destination->at.x = matrix.xz;
        destination->at.y = matrix.yz;
        destination->at.z = matrix.zz;
        destination->pos.x = matrix.tx;
        destination->pos.y = matrix.ty;
        destination->pos.z = matrix.tz;
    } else {
        // Mirror CSimpleTransform::UpdateRwMatrix for an upright entity.
        const float heading = placeable->transform.heading;
        const float c = std::cos(heading);
        const float s = std::sin(heading);
        destination->right.x = c;
        destination->right.y = s;
        destination->right.z = 0.0f;
        destination->up.x = -s;
        destination->up.y = c;
        destination->up.z = 0.0f;
        destination->at.x = 0.0f;
        destination->at.y = 0.0f;
        destination->at.z = 1.0f;
        destination->pos.x = placeable->transform.x;
        destination->pos.y = placeable->transform.y;
        destination->pos.z = placeable->transform.z;
    }

    // Exact flag invalidation performed by RenderWare's RwMatrixUpdate.
    destination->flags &= ~(kRwMatrixInternalIdentity | kRwMatrixTypeOrthonormal);
    return true;
}

static void ApplyEntityTransform(void* gameEnt, const Vec3& pos, const Vec3& rot,
                                 float scale, const Vec3& axisScale, bool isObject) {
    if (!gameEnt) return;
    auto* placeable = static_cast<PlaceableLayout*>(gameEnt);
    if (placeable->matrix) {
        MatrixLayout* matrix = placeable->matrix;
        const float tx = pos.x;
        const float ty = pos.y;
        const float tz = pos.z;
        if (g_matrixSetRotate) {
            g_matrixSetRotate(matrix, rot.x * kDegToRad,
                              rot.y * kDegToRad, rot.z * kDegToRad);
        }
        if (isObject) {
            // Rebuild from rotation every update so repeated edits never compound scale.
            const float sx = std::clamp(axisScale.x, 0.1f, 10.0f);
            const float sy = std::clamp(axisScale.y, 0.1f, 10.0f);
            const float sz = std::clamp(axisScale.z, 0.1f, 10.0f);
            matrix->xx *= sx; matrix->yx *= sx; matrix->zx *= sx;
            matrix->xy *= sy; matrix->yy *= sy; matrix->zy *= sy;
            matrix->xz *= sz; matrix->yz *= sz; matrix->zz *= sz;
        }
        matrix->tx = tx;
        matrix->ty = ty;
        matrix->tz = tz;
    } else {
        placeable->transform.x = pos.x;
        placeable->transform.y = pos.y;
        placeable->transform.z = pos.z;
        // CPlaceable::SetOrientation uses heading-only storage without a full matrix.
        placeable->transform.heading = rot.z * kDegToRad;
    }

    if (isObject) {
        // CObject::SetObjectScale is inline in the game headers; m_fScale is at 0x1C0.
        *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(gameEnt) +
                                  kCObjectScaleOffset) = scale;
    }
    // CEntity::UpdateRwMatrix is inline in this game build; mirror its
    // RwFrame::modelling copy before propagating the frame to child objects.
    const bool rwMatrixSync = SyncEntityRwMatrix(gameEnt);
    if (g_updateRwFrame) g_updateRwFrame(gameEnt);
    if (!rwMatrixSync) {
        const auto* entity = static_cast<const EntityPrefixLayout*>(gameEnt);
        const auto* rwObject = static_cast<const RwObjectLayout*>(entity->rwObject);
        WriteLog("WARN: RenderWare transform sync unavailable entity=%p rwObject=%p parent=%p.",
                 gameEnt, entity->rwObject, rwObject ? rwObject->parent : nullptr);
    }
}

static void RefreshStreamingInfoPointer() {
    if (!g_streamingInfoSymbolAddress) return;

    // The stock 2.10 symbol is the static CStreamingInfo array. Some adjusted
    // builds can redirect the active table, so prefer CStreamingInfo's runtime
    // array-base pointer whenever the game has populated it.
    const auto* current = reinterpret_cast<const StreamingInfoLayout*>(
        g_streamingInfoSymbolAddress);
    const char* source = "CStreaming::ms_aInfoForModel";

    if (g_streamingInfoArrayBaseSymbolAddress) {
        const auto* runtimeBase =
            *reinterpret_cast<const StreamingInfoLayout* const*>(
                g_streamingInfoArrayBaseSymbolAddress);
        if (runtimeBase) {
            current = runtimeBase;
            source = "CStreamingInfo::ms_pArrayBase";
        }
    }

    if (current != g_streamingInfoArray) {
        g_streamingInfoArray = current;
        WriteLog("Streaming info table bound (source=%s symbol=%p baseSymbol=%p array=%p).",
                 source,
                 reinterpret_cast<const void*>(g_streamingInfoSymbolAddress),
                 reinterpret_cast<const void*>(g_streamingInfoArrayBaseSymbolAddress),
                 reinterpret_cast<const void*>(g_streamingInfoArray));
    }
}

static bool IsStreamingModelLoaded(int32_t modelId) {
    // GTA SA 2.10 CStreamingInfo: status byte at +0x10, 0=not loaded, 1=loaded.
    constexpr int32_t kMaxModelInfoId = 20000;
    if (!g_streamingInfoArray || modelId < 0 || modelId >= kMaxModelInfoId) return false;
    return g_streamingInfoArray[modelId].status == 1;
}

static bool IsSampCustomObject(const WorldCommand& command) {
    if (command.type != EntityType::Object || command.source != "samp_local")
        return false;
    const bool virtualId = command.modelId <= -1000 && command.modelId >= -30000;
    const bool databaseId = command.modelId >= 18632 && command.modelId <= 19999;
    return virtualId || databaseId;
}

static bool IsKnownStockObjectModelId(int32_t modelId) {
    return std::any_of(g_catalog.All().begin(), g_catalog.All().end(),
        [&](const CatalogEntry& entry) {
            return entry.type == EntityType::Object &&
                   entry.source == "sa_stock" &&
                   entry.modelId == modelId;
        });
}

static int32_t ResolveSampBaseModelId(int32_t requestedBaseModelId) {
    constexpr int32_t kDefaultSampBaseModelId = 1225;
    if (IsKnownStockObjectModelId(requestedBaseModelId))
        return requestedBaseModelId;
    return IsKnownStockObjectModelId(kDefaultSampBaseModelId)
        ? kDefaultSampBaseModelId : -1;
}

static int32_t GetEngineModelId(const WorldCommand& command) {
    return IsSampCustomObject(command)
        ? ResolveSampBaseModelId(command.baseModelId)
        : command.modelId;
}

static bool IsSafeSampAssetName(const std::string& name, const char* extension) {
    if (name.empty() || name.find('/') != std::string::npos ||
        name.find(char(92)) != std::string::npos || name.find("..") != std::string::npos)
        return false;
    for (unsigned char ch : name) {
        if (!(std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.')) return false;
    }
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    const std::string suffix(extension);
    return lower.size() > suffix.size() &&
           lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static void DestroyLooseSampAtomic(void* atomic, void* frame) {
    if (atomic && g_rpAtomicDestroy) g_rpAtomicDestroy(atomic);
    if (frame && g_rwFrameDestroy) g_rwFrameDestroy(frame);
}

static bool EnsureSampModelTemplate(const WorldCommand& command) {
    if (!IsSampCustomObject(command) ||
        command.baseModelId < 0 || command.baseModelId >= 20000 ||
        !IsSafeSampAssetName(command.dffFile, ".dff") ||
        !IsSafeSampAssetName(command.txdFile, ".txd")) {
        WriteLog("SA-MP model rejected: invalid virtual/base ID or unsafe asset filename (id=%d base=%d).",
                 command.modelId, command.baseModelId);
        return false;
    }

    if (!IsKnownStockObjectModelId(command.baseModelId)) {
        WriteLog("SA-MP base model %d could not be resolved to a stock object model.",
                 command.baseModelId);
        return false;
    }

    const auto cached = g_sampModelAssets.find(command.modelId);
    if (cached != g_sampModelAssets.end()) return true;
    constexpr size_t kMaxCachedSampModels = 24;
    if (g_sampModelAssets.size() >= kMaxCachedSampModels) {
        WriteLog("SA-MP model cache limit reached (%zu).", kMaxCachedSampModels);
        return false;
    }

    if (!g_txdAddSlot || !g_txdLoad || !g_txdSetCurrent ||
        !g_txdPushCurrent || !g_txdPopCurrent ||
        !g_rwStreamOpen || !g_rwStreamFindChunk || !g_rwStreamClose ||
        !g_rpClumpStreamRead || !g_rpClumpDestroy || !g_getFirstAtomic ||
        !g_rpAtomicClone || !g_rpAtomicDestroy || !g_rwFrameCreate ||
        !g_rwFrameDestroy || !g_rpAtomicSetFrame ||
        !g_atomicDefaultRenderCallBack) {
        WriteLog("SA-MP model loader unavailable: one or more RenderWare/TXD symbols are missing.");
        return false;
    }

    const std::string modelsDir = g_state.dataRoot + "/SA-MP/models";
    const std::string texturesDir = g_state.dataRoot + "/SA-MP/textures";
    const std::string dffPath = modelsDir + "/" + command.dffFile;
    const std::string txdPath = texturesDir + "/" + command.txdFile;
    struct stat dffStat {};
    struct stat txdStat {};
    if (::stat(dffPath.c_str(), &dffStat) != 0 || !S_ISREG(dffStat.st_mode) ||
        dffStat.st_size <= 0 || ::stat(txdPath.c_str(), &txdStat) != 0 ||
        !S_ISREG(txdStat.st_mode) || txdStat.st_size <= 0) {
        WriteLog("SA-MP files missing or empty for id=%d (DFF=%s TXD=%s).",
                 command.modelId, dffPath.c_str(), txdPath.c_str());
        return false;
    }

    char txdName[20];
    std::snprintf(txdName, sizeof(txdName), "dmz_smp_%d", -command.modelId);
    int32_t txdSlot = g_txdFindSlot ? g_txdFindSlot(txdName) : -1;
    bool createdTxdSlot = false;
    if (txdSlot < 0) {
        txdSlot = g_txdAddSlot(txdName, "", true);
        createdTxdSlot = txdSlot >= 0;
    }
    if (txdSlot < 0 || !g_txdLoad(txdSlot, txdPath.c_str())) {
        WriteLog("SA-MP TXD load failed for id=%d (slot=%d path=%s).",
                 command.modelId, txdSlot, txdPath.c_str());
        if (createdTxdSlot && g_txdRemoveSlot) g_txdRemoveSlot(txdSlot);
        return false;
    }

    g_txdPushCurrent();
    g_txdSetCurrent(txdSlot, nullptr);
    void* stream = g_rwStreamOpen(2, 1, dffPath.c_str()); // rwSTREAMFILENAME / rwSTREAMREAD
    void* clump = nullptr;
    void* templateAtomic = nullptr;
    void* templateFrame = nullptr;
    if (stream) {
        if (g_rwStreamFindChunk(stream, 16u, nullptr, nullptr))
            clump = g_rpClumpStreamRead(stream); // rwID_CLUMP
        g_rwStreamClose(stream, nullptr);
    }
    if (clump) {
        void* firstAtomic = g_getFirstAtomic(clump);
        if (firstAtomic) templateAtomic = g_rpAtomicClone(firstAtomic);
        if (templateAtomic) {
            templateFrame = g_rwFrameCreate();
            if (!templateFrame || !g_rpAtomicSetFrame(templateAtomic, templateFrame)) {
                DestroyLooseSampAtomic(templateAtomic, templateFrame);
                templateAtomic = nullptr;
                templateFrame = nullptr;
            } else {
                // RpAtomic.renderCallBack follows RwObjectHasFrame, resource,
                // geometry, two spheres, clump pointer and clump link in ARM64.
                auto* callbackPrefix =
                    reinterpret_cast<RpAtomicCallbackPrefixLayout*>(templateAtomic);
                callbackPrefix->renderCallBack = g_atomicDefaultRenderCallBack;
            }
        }
        g_rpClumpDestroy(clump);
    }
    g_txdPopCurrent();

    if (!templateAtomic || !templateFrame) {
        WriteLog("SA-MP DFF parse/atomic creation failed for id=%d (path=%s).",
                 command.modelId, dffPath.c_str());
        if (createdTxdSlot && g_txdRemoveSlot) g_txdRemoveSlot(txdSlot);
        return false;
    }

    g_sampModelAssets.emplace(command.modelId,
                              SampModelAsset{txdSlot, templateAtomic, templateFrame});
    WriteLog("SA-MP simple model loaded: virtual=%d base=%d txdSlot=%d dff=%s txd=%s.",
             command.modelId, command.baseModelId, txdSlot,
             command.dffFile.c_str(), command.txdFile.c_str());
    return true;
}

static bool CreateSampAtomicInstance(int32_t virtualModelId,
                                     void** outAtomic, void** outFrame) {
    if (!outAtomic || !outFrame || !g_rpAtomicClone ||
        !g_rwFrameCreate || !g_rpAtomicSetFrame ||
        !g_atomicDefaultRenderCallBack) return false;
    *outAtomic = nullptr;
    *outFrame = nullptr;
    const auto it = g_sampModelAssets.find(virtualModelId);
    if (it == g_sampModelAssets.end() || !it->second.templateAtomic) return false;

    void* atomic = g_rpAtomicClone(it->second.templateAtomic);
    if (!atomic) return false;
    void* frame = g_rwFrameCreate();
    if (!frame || !g_rpAtomicSetFrame(atomic, frame)) {
        DestroyLooseSampAtomic(atomic, frame);
        return false;
    }
    auto* callbackPrefix = reinterpret_cast<RpAtomicCallbackPrefixLayout*>(atomic);
    callbackPrefix->renderCallBack = g_atomicDefaultRenderCallBack;
    *outAtomic = atomic;
    *outFrame = frame;
    return true;
}





static bool DestroyGameEntity(const LiveEntity& live) {
    if (!live.ptr) return true;
    EntityPointerValidFn isValid = nullptr;
    if (live.type == EntityType::Object) isValid = g_isObjectPointerValid;
    else if (live.type == EntityType::Vehicle) isValid = g_isVehiclePointerValid;
    // Legacy actor rows never reach runtime. Fail closed if an unknown type does.
    if (!isValid) return false;
    if (!isValid(live.ptr)) return true;
    const auto* prefix = static_cast<const EntityPrefixLayout*>(live.ptr);
    if (prefix->modelIndex != live.modelId || prefix->randomSeed != live.randomSeed)
        return true;
    if (!g_worldRemove || !g_worldRemoveRefs) return false;
    void** vtable = *reinterpret_cast<void***>(live.ptr);
    if (!vtable || !vtable[1]) return false;
    g_worldRemove(live.ptr);
    g_worldRemoveRefs(live.ptr);
    reinterpret_cast<DeleteEntityFn>(vtable[1])(live.ptr);
    if (live.ownedRwFrame && g_rwFrameDestroy)
        g_rwFrameDestroy(live.ownedRwFrame);
    return true;
}


static void FlushWorldCommands() {
    constexpr size_t kMaxWorldCommandsPerFrame = 2;
    std::array<WorldCommand, kMaxWorldCommandsPerFrame> batch {};
    size_t batchSize = 0;
    {
        std::lock_guard<std::mutex> lock(g_worldCmdMutex);
        while (batchSize < batch.size() && !g_worldCmdQueue.empty()) {
            batch[batchSize++] = std::move(g_worldCmdQueue.front());
            g_worldCmdQueue.pop_front();
        }
    }
    for (size_t index = 0; index < batchSize; ++index) {
        WorldCommand c = batch[index];
        const EntityKey packed = c.key;
        if (c.cmd == WorldCmdType::Spawn && c.generation != 0) {
            bool currentPreview = false;
            {
                std::lock_guard<std::mutex> lock(g_stateMutex);
                const auto current = std::find_if(g_state.entities.begin(), g_state.entities.end(),
                    [&](const MapEntity& entity) { return entity.key == c.key; });
                currentPreview = current != g_state.entities.end() &&
                    current->worldSpawnGeneration == c.generation &&
                    current->type == c.type && current->modelId == c.modelId;
            }
            if (!currentPreview) {
                WriteLog("Dropped stale picker preview type=%d model=%d (S%d:#%llu).",
                    static_cast<int>(c.type), c.modelId, c.key.ownerSlot,
                    static_cast<unsigned long long>(c.key.uid));
                continue;
            }
        }
        if (c.cmd == WorldCmdType::Spawn) {
            const bool isObject = c.type == EntityType::Object;
            const bool isVehicle = c.type == EntityType::Vehicle;
            const bool isSampObject = IsSampCustomObject(c);
            int32_t engineModelId = GetEngineModelId(c);
            if (isSampObject && engineModelId >= 0 && engineModelId != c.baseModelId) {
                WriteLog("WARN: SA-MP manifest base %d is not a bundled stock object; "
                         "using safe fallback base %d for virtual model %d.",
                         c.baseModelId, engineModelId, c.modelId);
                c.baseModelId = engineModelId;
                std::lock_guard<std::mutex> stateLock(g_stateMutex);
                for (MapEntity& entity : g_state.entities) {
                    if (entity.key == c.key && entity.source == "samp_local" &&
                        entity.modelId == c.modelId) {
                        entity.baseModelId = engineModelId;
                        if (g_state.backup.valid && g_state.backup.key == c.key)
                            g_state.backup.baseModelId = engineModelId;
                        SetSlotFlag(g_state.dirtySlots, c.key.ownerSlot, true);
                        break;
                    }
                }
            }
            const bool modelIdValid =
                engineModelId >= 0 && engineModelId < 20000 &&
                (isSampObject || (c.modelId >= 0 && c.modelId < 20000));
            const bool hooksReady =
                (isObject && g_worldAdd && g_cobjectCreate) ||
                (isVehicle && g_createCarForScript);
            if ((!isObject && !isVehicle) || !modelIdValid ||
                !hooksReady || !g_requestModel) {
                std::lock_guard<std::mutex> lock(g_stateMutex);
                if (g_state.hasSelection && g_state.selectedKey == c.key)
                    g_state.modelWorldSpawned = false;
                g_state.lastStatus = "Spawn dibatalkan: jenis model atau hook tidak didukung.";
                continue;
            }

            // A SA-MP virtual ID is never passed to CStreaming or CObject.
            // Its stock base ID is streamed for the engine entity/collision;
            // the custom DFF/TXD atomic is attached after CObject::Create.
            if (isSampObject && !EnsureSampModelTemplate(c)) {
                std::lock_guard<std::mutex> lock(g_stateMutex);
                if (g_state.hasSelection && g_state.selectedKey == c.key)
                    g_state.modelWorldSpawned = false;
                g_state.lastStatus =
                    "Model SA-MP gagal dimuat. Periksa DFF, TXD, base ID dan log.";
                continue;
            }

            if (!g_streamingInfoArray) {
                if (!c.modelRequestIssued) {
                    g_requestModel(engineModelId, kStreamingRequestFlags);
                    c.modelRequestIssued = true;
                }
                EnqueueWorldCommand(c);
                continue;
            }
            if (!c.modelRequestIssued) {
                const StreamingInfoLayout& info = g_streamingInfoArray[engineModelId];
                if (info.status == 1) {
                    c.modelRequestIssued = true;
                } else if (info.cdSize == 0) {
                    std::lock_guard<std::mutex> lock(g_stateMutex);
                    if (g_state.hasSelection && g_state.selectedKey == c.key)
                        g_state.modelWorldSpawned = false;
                    g_state.lastStatus = "Data streaming model dasar tidak tersedia.";
                    continue;
                } else {
                    g_requestModel(engineModelId, kStreamingRequestFlags);
                    c.modelRequestIssued = true;
                }
            }
            if (!IsStreamingModelLoaded(engineModelId)) {
                if (++c.modelLoadAttempts >= kModelStreamTimeoutFrames) {
                    std::lock_guard<std::mutex> lock(g_stateMutex);
                    if (g_state.hasSelection && g_state.selectedKey == c.key)
                        g_state.modelWorldSpawned = false;
                    g_state.lastStatus = "Model dasar gagal dimuat oleh streaming GTA.";
                } else {
                    EnqueueWorldCommand(c);
                }
                continue;
            }

            Vec3 spawnPos = c.pos;
            if (c.snapToGround && g_findGroundZ) {
                const float groundZ = g_findGroundZ(spawnPos.x, spawnPos.y);
                if (groundZ > -90.0f && std::fabs(spawnPos.z - groundZ) < 1.5f)
                    spawnPos.z = groundZ + 0.35f;
            }

            void* gameEnt = nullptr;
            void* customAtomic = nullptr;
            void* customFrame = nullptr;
            bool customFrameTransferred = false;
            bool spawnFailed = false;
            if (isObject) {
                gameEnt = g_cobjectCreate(engineModelId, true);
                if (gameEnt) {
                    auto* prefix = static_cast<EntityPrefixLayout*>(gameEnt);
                    prefix->flags |= kEntityVisibleMask;
                    if (!prefix->rwObject) {
                        void** vtable = *reinterpret_cast<void***>(gameEnt);
                        if (vtable && vtable[8])
                            reinterpret_cast<CreateRwObjectFn>(vtable[8])(gameEnt);
                    }
                    if (!prefix->rwObject) {
                        spawnFailed = true;
                        WriteLog("WARN: CObject::CreateRwObject failed for engine model=%d.", engineModelId);
                    } else if (isSampObject) {
                        const auto* baseRwObject =
                            static_cast<const RwObjectLayout*>(prefix->rwObject);
                        if (baseRwObject->type != 1) { // rpATOMIC is required for a simple object base
                            spawnFailed = true;
                            WriteLog("WARN: SA-MP base model %d is not an atomic RenderWare object (type=%u).",
                                     engineModelId, static_cast<unsigned>(baseRwObject->type));
                        } else if (!CreateSampAtomicInstance(c.modelId, &customAtomic, &customFrame)) {
                            spawnFailed = true;
                            WriteLog("WARN: SA-MP atomic clone failed for virtual model=%d.", c.modelId);
                        } else {
                            void** vtable = *reinterpret_cast<void***>(gameEnt);
                            if (!vtable || !vtable[9]) {
                                spawnFailed = true;
                                WriteLog("WARN: CEntity::DeleteRwObject unavailable for SA-MP base model=%d.",
                                         engineModelId);
                            } else {
                                // Replace only the visible RenderWare atomic. The CObject,
                                // its stock collision model, model index and pool identity
                                // remain the GTA stock base entity.
                                reinterpret_cast<EntityDeleteRwObjectFn>(vtable[9])(gameEnt);
                                prefix->rwObject = customAtomic;
                                customAtomic = nullptr; // ownership transferred to CObject
                                customFrameTransferred = true;
                                prefix->flags &= ~kEntityBackfaceCulledMask;
                                ApplyEntityTransform(gameEnt, spawnPos, c.rot, c.scale,
                                                     c.axisScale, true);
                                g_worldAdd(gameEnt);
                            }
                        }
                    } else {
                        prefix->flags &= ~kEntityBackfaceCulledMask;
                        ApplyEntityTransform(gameEnt, spawnPos, c.rot, c.scale,
                                             c.axisScale, true);
                        g_worldAdd(gameEnt);
                    }

                    if (spawnFailed) {
                        void** vtable = *reinterpret_cast<void***>(gameEnt);
                        if (vtable && vtable[1])
                            reinterpret_cast<DeleteEntityFn>(vtable[1])(gameEnt);
                        gameEnt = nullptr;
                        if (customAtomic) {
                            DestroyLooseSampAtomic(customAtomic, customFrame);
                            customAtomic = nullptr;
                            customFrame = nullptr;
                        } else if (customFrameTransferred && customFrame && g_rwFrameDestroy) {
                            g_rwFrameDestroy(customFrame);
                        }
                        customFrameTransferred = false;
                    }
                }
            } else {
                gameEnt = g_createCarForScript(engineModelId, spawnPos, 0);
                if (gameEnt)
                    ApplyEntityTransform(gameEnt, GetEntityPosition(gameEnt), c.rot,
                                         c.scale, c.axisScale, false);
            }

            if (gameEnt) {
                const auto* prefix = static_cast<const EntityPrefixLayout*>(gameEnt);
                const LiveEntity replacement {
                    gameEnt, c.type, engineModelId, prefix->randomSeed,
                    customFrameTransferred ? customFrame : nullptr
                };
                auto previous = g_liveEntities.find(packed);
                if (previous != g_liveEntities.end()) {
                    if (!DestroyGameEntity(previous->second)) {
                        if (!DestroyGameEntity(replacement))
                            WriteLog("ERROR: rejected preview replacement could not be cleaned up.");
                        std::lock_guard<std::mutex> lock(g_stateMutex);
                        if (g_state.hasSelection && g_state.selectedKey == c.key)
                            g_state.modelWorldSpawned = true;
                        continue;
                    }
                    g_liveEntities.erase(previous);
                }
                g_liveEntities[packed] = replacement;
                std::lock_guard<std::mutex> lock(g_stateMutex);
                for (MapEntity& entity : g_state.entities) {
                    if (entity.key == c.key) {
                        entity.gameEntity = gameEnt;
                        entity.liveModelId = engineModelId;
                        entity.liveType = c.type;
                        entity.pos = GetEntityPosition(gameEnt);
                        entity.baseModelId = c.baseModelId;
                        entity.dffFile = c.dffFile;
                        entity.txdFile = c.txdFile;
                        if (c.snapToGround && g_state.backup.valid &&
                            g_state.backup.key == c.key)
                            g_state.backup.pos = entity.pos;
                        break;
                    }
                }
                g_state.lastStatus = isSampObject
                    ? "Objek SA-MP berhasil dimunculkan: " + std::to_string(c.modelId)
                    : "Entitas berhasil dimunculkan: " + std::to_string(c.modelId);
            } else {
                if (customAtomic) DestroyLooseSampAtomic(customAtomic, customFrame);
                std::lock_guard<std::mutex> lock(g_stateMutex);
                if (g_state.hasSelection && g_state.selectedKey == c.key)
                    g_state.modelWorldSpawned = false;
                g_state.lastStatus = isSampObject
                    ? "Objek SA-MP gagal dibuat dari model dasar."
                    : (isObject
                        ? "Objek gagal dibuat atau RenderWare tidak tersedia."
                        : "Kendaraan gagal dimunculkan; periksa hook kendaraan.");
            }        } else if (c.cmd == WorldCmdType::UpdateTransform) {
            auto it = g_liveEntities.find(packed);
            if (it != g_liveEntities.end() && it->second.ptr)
                ApplyEntityTransform(it->second.ptr, c.pos, c.rot, c.scale,
                                     c.axisScale, c.type == EntityType::Object);
        } else if (c.cmd == WorldCmdType::Delete) {
            auto it = g_liveEntities.find(packed);
            if (it != g_liveEntities.end()) {
                if (!DestroyGameEntity(it->second)) {
                    std::lock_guard<std::mutex> lock(g_stateMutex);
                    g_state.lastStatus = "Gagal menghapus entitas dengan aman.";
                    continue;
                }
                g_liveEntities.erase(it);
            }
        }
    }
}

static void RefreshSlotList() {
    const std::string mapsDir = g_state.dataRoot + "/maps";
    const auto found = DiscoverSlotFiles(mapsDir);
    std::unordered_map<int32_t, size_t> entityCounts;
    entityCounts.reserve(g_state.entities.size());
    for (const MapEntity& entity : g_state.entities) ++entityCounts[entity.key.ownerSlot];

    g_state.slots.clear();
    for (int32_t s : found) {
        MapSlotInfo info;
        info.slot = s;
        if (!GetSlotFileInfo(mapsDir, s, info.filename, info.mappingName)) {
            info.filename = MakeSlotPath("", s);
            info.mappingName = info.filename;
        }
        info.loaded = IsSlotLoaded(g_state, s);
        info.dirty = IsSlotDirty(g_state, s);
        const auto countIt = entityCounts.find(s);
        const size_t memoryCount = countIt == entityCounts.end() ? 0 : countIt->second;
        if (info.loaded) {
            // Loaded maps may contain unsaved changes; use their live in-memory count.
            info.entityCount = memoryCount;
        } else {
            // Unloaded maps must be counted from JSON, not from the current in-memory world.
            size_t fileCount = 0;
            info.entityCount = GetSlotEntityCount(mapsDir, s, fileCount, nullptr)
                ? fileCount : memoryCount;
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
    g_callbacks.onNewSlot = [](const char* requestedName) -> bool {
        const std::string mapsDir = g_state.dataRoot + "/maps";
        const std::string mappingName = SanitizeMappingName(requestedName ? requestedName : "");
        if (mappingName.empty()) {
            g_state.lastStatus = "Nama mapping tidak valid.";
            return false;
        }
        // Re-check at commit time so a duplicate can never overwrite an existing map.
        if (MappingNameExists(mapsDir, mappingName)) {
            g_state.lastStatus = "Nama mapping sudah digunakan. Pilih nama otomatis atau nama lain.";
            return false;
        }

        const std::vector<int32_t> existing = DiscoverSlotFiles(mapsDir);
        int64_t nextSlot = 0;
        for (int32_t slot : existing) {
            nextSlot = std::max(nextSlot, static_cast<int64_t>(slot) + 1);
        }
        if (nextSlot > std::numeric_limits<int32_t>::max()) {
            g_state.lastStatus = "Batas jumlah mapping tercapai; slot baru tidak dapat dibuat.";
            return false;
        }
        const int32_t newSlot = static_cast<int32_t>(nextSlot);
        const std::vector<MapEntity> emptyEntities;
        std::string err;
        if (!SaveNamedSlotAtomic(mapsDir, newSlot, mappingName, emptyEntities, &err)) {
            g_state.lastStatus = "Gagal membuat mapping: " + err;
            WriteLog("Create mapping '%s' (slot %d) failed: %s",
                     mappingName.c_str(), newSlot, err.c_str());
            return false;
        }
        g_state.activeSlot = newSlot;
        g_state.mapSelectionSlot = newSlot;
        g_state.mapDetailView = true;
        SetSlotFlag(g_state.loadedSlots, newSlot, true);
        SetSlotFlag(g_state.dirtySlots, newSlot, false);
        g_state.hasSelection = false;
        g_state.transformControlsVisible = false;
        g_state.backup.valid = false;
        g_state.uiMode = UiMode::Rail;
        g_state.railTab = RailTab::Maps;
        g_state.lastStatus = "Mapping baru dibuat: " + mappingName + ".json";
        WriteLog("Created new mapping '%s' at slot %d.", mappingName.c_str(), newSlot);
        RefreshSlotList();
        return true;
    };

    g_callbacks.onLoadSlot = [](int32_t slot) {
        if (IsSlotLoaded(g_state, slot) && IsSlotDirty(g_state, slot)) {
            g_state.lastStatus = "Mapping memiliki perubahan belum disimpan. Simpan dulu sebelum Load ulang.";
            return;
        }
        std::string err;
        if (LoadSlotIntoWorld(g_state.dataRoot + "/maps", slot, g_state.entities, &g_state.nextUid, &err)) {
            g_state.activeSlot = slot;
            g_state.mapSelectionSlot = slot;
            g_state.mapDetailView = true;
            // Spawn commands replace live instances only after the new model
            // has loaded and the replacement entity has been created safely.
            if (g_state.hasSelection && g_state.selectedKey.ownerSlot == slot) {
                g_state.hasSelection = false;
                g_state.transformControlsVisible = false;
                g_state.backup.valid = false;
            }
            ++g_state.entitiesRevision;
            SetSlotFlag(g_state.loadedSlots, slot, true);
            SetSlotFlag(g_state.dirtySlots, slot, false);
            g_state.lastStatus = "Mapping dimuat: Slot " + std::to_string(slot);
            WriteLog("Loaded slot %d (total world entities=%zu).", slot, g_state.entities.size());
            for (const MapEntity& entity : g_state.entities) {
                if (entity.key.ownerSlot == slot) {
                    WorldCommand spawn { WorldCmdType::Spawn, entity.key, entity.type,
                                         entity.modelId, entity.pos, entity.rot, entity.scale };
                    spawn.axisScale = entity.axisScale;
                    spawn.source = entity.source;
                    spawn.baseModelId = entity.baseModelId;
                    spawn.dffFile = entity.dffFile;
                    spawn.txdFile = entity.txdFile;
                    EnqueueWorldCommand(spawn);
                }
            }
        } else {
            g_state.lastStatus = err;
            WriteLog("Load slot %d failed: %s", slot, err.c_str());
        }
        RefreshSlotList();
    };

    g_callbacks.onSaveSlot = [](int32_t slot) {
        if (!IsSlotLoaded(g_state, slot)) {
            g_state.lastStatus = "Load mapping terlebih dahulu sebelum menyimpan slot ini.";
            return;
        }
        std::string err;
        if (SaveSlotAtomic(g_state.dataRoot + "/maps", slot, g_state.entities, &err)) {
            SetSlotFlag(g_state.dirtySlots, slot, false);
            g_state.lastStatus = "Mapping disimpan: Slot " + std::to_string(slot);
            WriteLog("Saved slot %d atomically.", slot);
        } else {
            g_state.lastStatus = err;
            WriteLog("Save slot %d failed: %s", slot, err.c_str());
        }
        RefreshSlotList();
    };

    g_callbacks.onUnloadSlot = [](int32_t slot) {
        if (!IsSlotLoaded(g_state, slot)) {
            g_state.lastStatus = "Mapping ini belum dibuka.";
            return;
        }

        // Unloading is also the "save and return to map picker" action.
        // Persist first and abort the unload if the atomic save fails.
        std::string saveError;
        if (!SaveSlotAtomic(g_state.dataRoot + "/maps", slot,
                            g_state.entities, &saveError)) {
            g_state.lastStatus = "Mapping belum dapat dilepas karena gagal disimpan: " + saveError;
            WriteLog("Auto-save before unload slot %d failed: %s",
                     slot, saveError.c_str());
            return;
        }
        SetSlotFlag(g_state.dirtySlots, slot, false);
        WriteLog("Auto-saved slot %d before unload.", slot);

        for (const MapEntity& e : g_state.entities) {
            if (e.key.ownerSlot == slot) {
                EnqueueWorldCommand({ WorldCmdType::Delete, e.key, e.type, e.modelId, {}, {}, 1.0f });
            }
        }
        UnloadSlotFromWorld(slot, g_state.entities);
        ++g_state.entitiesRevision;
        SetSlotFlag(g_state.loadedSlots, slot, false);
        SetSlotFlag(g_state.dirtySlots, slot, false);
        if (g_state.hasSelection && g_state.selectedKey.ownerSlot == slot) {
            g_state.hasSelection = false;
            g_state.transformControlsVisible = false;
            g_state.modelWorldSpawned = false;
            g_state.backup.valid = false;
            g_state.uiMode = UiMode::Rail;
            g_state.railTab = RailTab::Maps;
        }
        g_state.activeSlot = slot;
        g_state.mapSelectionSlot = slot;
        g_state.mapDetailView = false;
        g_state.lastStatus = "Mapping disimpan dan dilepas. Pilih mapping lain atau buat mapping baru.";
        WriteLog("Unloaded slot %d.", slot);
        RefreshSlotList();
    };

    g_callbacks.onSpawnEntity = [](const CatalogEntry& entry) {
        if (entry.type != EntityType::Object && entry.type != EntityType::Vehicle) {
            g_state.lastStatus = "Jenis model tidak didukung; hanya objek dan kendaraan.";
            return;
        }
        if (!IsSlotLoaded(g_state, g_state.activeSlot)) {
            g_state.lastStatus = "Pilih dan Muat mapping terlebih dahulu sebelum spawn.";
            return;
        }
        if (!g_findPlayerPed || !g_hasPlayer.load(std::memory_order_relaxed)) {
            g_state.lastStatus = "Spawn dibatalkan: posisi CJ tidak tersedia.";
            return;
        }
        if (g_state.nextUid == std::numeric_limits<uint64_t>::max()) {
            g_state.lastStatus = "Batas ID entitas tercapai; mapping tidak dapat menambah objek lagi.";
            return;
        }

        // Open a dedicated picker with a real in-world preview. The first
        // matching catalog entry is spawned immediately; Previous/Next swaps
        // this same preview entity until the user confirms or cancels it.
        int32_t catalogIndex = -1;
        for (size_t i = 0; i < g_catalog.All().size(); ++i) {
            const CatalogEntry& item = g_catalog.All()[i];
            if (item.type == entry.type && item.modelId == entry.modelId &&
                item.source == entry.source) {
                catalogIndex = static_cast<int32_t>(i);
                break;
            }
        }
        if (catalogIndex < 0) {
            g_state.lastStatus = "Model awal tidak ditemukan di katalog.";
            WriteLog("WARN: initial picker model missing from catalog: %s [%d].",
                     entry.name.c_str(), entry.modelId);
            return;
        }

        const float heading = g_playerHeading.load(std::memory_order_relaxed);
        const float spawnDistance = std::clamp(g_state.spawnDistance, 1.0f, 12.0f);
        Vec3 spawnPos {
            g_playerX.load(std::memory_order_relaxed) - std::sin(heading) * spawnDistance,
            g_playerY.load(std::memory_order_relaxed) + std::cos(heading) * spawnDistance,
            g_playerZ.load(std::memory_order_relaxed)
        };
        const bool wasDirty = IsSlotDirty(g_state, g_state.activeSlot);

        MapEntity ent;
        ent.key = { g_state.activeSlot, g_state.nextUid++ };
        ent.type = entry.type;
        ent.modelId = entry.modelId;
        ent.label = entry.name;
        ent.source = entry.source;
        ent.baseModelId = entry.baseModelId;
        ent.dffFile = entry.dffFile;
        ent.txdFile = entry.txdFile;
        ent.pos = spawnPos;
        ent.rot = { 0.0f, 0.0f, heading / kDegToRad };
        ent.scale = 1.0f;
        ent.axisScale = { 1.0f, 1.0f, 1.0f };
        ent.worldSpawnGeneration = 1;
        ent.pendingPlacement = true;
        g_state.entities.push_back(ent);
        ++g_state.entitiesRevision;

        g_state.hasSelection = true;
        g_state.selectedKey = ent.key;
        g_state.pendingCatalogIndex = catalogIndex;
        g_state.modelWorldSpawned = true; // preview spawn is queued below
        g_state.transformControlsVisible = false;
        g_state.selectedCatalogIndex = -1;
        g_state.backup = { true, ent.key, ent.pos, ent.rot, ent.scale,
                           ent.axisScale, ent.type, ent.modelId, ent.label,
                           ent.source, wasDirty, ent.baseModelId, ent.dffFile,
                           ent.txdFile };

        WorldCommand preview { WorldCmdType::Spawn, ent.key, ent.type,
                               ent.modelId, ent.pos, ent.rot, ent.scale };
        preview.snapToGround = true;
        preview.axisScale = ent.axisScale;
        preview.source = ent.source;
        preview.baseModelId = ent.baseModelId;
        preview.dffFile = ent.dffFile;
        preview.txdFile = ent.txdFile;
        preview.generation = ent.worldSpawnGeneration;
        EnqueueWorldCommand(preview);

        g_state.uiMode = UiMode::Gizmo;
        g_state.lastStatus = "Preview objek muncul. Gunakan Sebelumnya/Berikutnya, lalu OKE.";
        WriteLog("Opened live catalog picker with preview %s [%d] (S%d:#%llu).",
                 ent.label.c_str(), ent.modelId, ent.key.ownerSlot,
                 static_cast<unsigned long long>(ent.key.uid));
        RefreshSlotList();
    };

    g_callbacks.onCycleCatalog = [](const CatalogEntry& entry) {
        if (!g_state.hasSelection) return;
        MapEntity* selected = FindSelectedEntity();
        if (!selected) {
            g_state.lastStatus = "Preview tidak ditemukan; buka ulang pemilihan model.";
            return;
        }

        int32_t index = -1;
        for (size_t i = 0; i < g_catalog.All().size(); ++i) {
            const CatalogEntry& item = g_catalog.All()[i];
            if (item.type == entry.type && item.modelId == entry.modelId &&
                item.source == entry.source) {
                index = static_cast<int32_t>(i);
                break;
            }
        }
        if (index < 0) {
            g_state.lastStatus = "Model tidak ditemukan di katalog.";
            WriteLog("WARN: picker candidate missing from catalog: %s [%d].",
                     entry.name.c_str(), entry.modelId);
            return;
        }

        const bool changed = selected->type != entry.type ||
                             selected->modelId != entry.modelId ||
                             selected->source != entry.source;
        g_state.pendingCatalogIndex = index;
        if (!changed) return;

        // Replace the live preview in-place. The entity key and transform stay
        // the same; only the selected model changes as the user cycles.
        selected->type = entry.type;
        selected->modelId = entry.modelId;
        selected->label = entry.name;
        selected->source = entry.source;
        selected->baseModelId = entry.baseModelId;
        selected->dffFile = entry.dffFile;
        selected->txdFile = entry.txdFile;
        ++selected->worldSpawnGeneration;
        if (selected->worldSpawnGeneration == 0) selected->worldSpawnGeneration = 1;
        WorldCommand preview { WorldCmdType::Spawn, selected->key,
                               selected->type, selected->modelId,
                               selected->pos, selected->rot, selected->scale };
        // If the first preview has not created a live entity yet, keep
        // ground snapping enabled for the newest candidate in the queue.
        preview.snapToGround = (selected->gameEntity == nullptr);
        preview.axisScale = selected->axisScale;
        preview.source = selected->source;
        preview.baseModelId = selected->baseModelId;
        preview.dffFile = selected->dffFile;
        preview.txdFile = selected->txdFile;
        preview.generation = selected->worldSpawnGeneration;
        EnqueueWorldCommand(preview);

        g_state.modelWorldSpawned = true;
        g_state.lastStatus = "Preview: " + entry.name + " [" +
                             std::to_string(entry.modelId) + "]";
        WriteLog("Live picker preview changed to %s [%d] for (S%d:#%llu).",
                 entry.name.c_str(), entry.modelId, selected->key.ownerSlot,
                 static_cast<unsigned long long>(selected->key.uid));
    };

    g_callbacks.onConfirmCatalogSelection = []() {
        MapEntity* selected = FindSelectedEntity();
        if (!selected || g_state.pendingCatalogIndex < 0 ||
            static_cast<size_t>(g_state.pendingCatalogIndex) >= g_catalog.All().size()) {
            g_state.lastStatus = "Pilih model yang valid terlebih dahulu.";
            return;
        }

        const CatalogEntry chosen =
            g_catalog.All()[static_cast<size_t>(g_state.pendingCatalogIndex)];
        const int32_t chosenEngineModelId =
            chosen.source == "samp_local"
                ? ResolveSampBaseModelId(chosen.baseModelId) : chosen.modelId;
        if (!selected->gameEntity || selected->liveType != chosen.type ||
            selected->liveModelId != chosenEngineModelId) {
            g_state.lastStatus = "Preview model belum berhasil dimuat. Tunggu sampai aktor/model berubah, lalu tekan Pilih lagi.";
            WriteLog("Picker confirm blocked: requested type=%d model=%d, live type=%d model=%d ptr=%p (S%d:#%llu).",
                     static_cast<int>(chosen.type), chosen.modelId,
                     static_cast<int>(selected->liveType), selected->liveModelId,
                     selected->gameEntity, selected->key.ownerSlot,
                     static_cast<unsigned long long>(selected->key.uid));
            return;
        }
        const bool modelChanged = selected->type != chosen.type ||
                                  selected->modelId != chosen.modelId ||
                                  selected->source != chosen.source ||
                                  selected->baseModelId != chosen.baseModelId ||
                                  selected->dffFile != chosen.dffFile ||
                                  selected->txdFile != chosen.txdFile;
        const bool wasDirty = g_state.backup.valid
            ? g_state.backup.wasDirty : IsSlotDirty(g_state, selected->key.ownerSlot);

        if (modelChanged) {
            selected->type = chosen.type;
            selected->modelId = chosen.modelId;
            selected->label = chosen.name;
            selected->source = chosen.source;
            selected->baseModelId = chosen.baseModelId;
            selected->dffFile = chosen.dffFile;
            selected->txdFile = chosen.txdFile;
        }

        if (!g_state.modelWorldSpawned || modelChanged) {
            WorldCommand preview { WorldCmdType::Spawn, selected->key,
                                   selected->type, selected->modelId,
                                   selected->pos, selected->rot, selected->scale };
            if (modelChanged) {
                ++selected->worldSpawnGeneration;
                if (selected->worldSpawnGeneration == 0) selected->worldSpawnGeneration = 1;
            }
            preview.snapToGround = (selected->gameEntity == nullptr);
            preview.axisScale = selected->axisScale;
            preview.source = selected->source;
            preview.baseModelId = selected->baseModelId;
            preview.dffFile = selected->dffFile;
            preview.txdFile = selected->txdFile;
            preview.generation = selected->worldSpawnGeneration;
            EnqueueWorldCommand(preview);
        }

        g_state.modelWorldSpawned = true;
        SetSlotFlag(g_state.dirtySlots, selected->key.ownerSlot, true);
        // After confirming a model, Cancel in the transform panel only reverts
        // transform edits; it must keep this confirmed model in the world.
        g_state.backup = { true, selected->key, selected->pos, selected->rot,
                           selected->scale, selected->axisScale,
                           selected->type, selected->modelId, selected->label,
                           selected->source, wasDirty, selected->baseModelId,
                           selected->dffFile, selected->txdFile };
        g_state.transformControlsVisible = true;
        g_state.lastStatus = "Model dipasang: " + selected->label +
                             ". Atur posisi dan ukuran objek.";
        WriteLog("Confirmed live picker preview %s [%d] for (S%d:#%llu).",
                 selected->label.c_str(), selected->modelId,
                 selected->key.ownerSlot,
                 static_cast<unsigned long long>(selected->key.uid));
        RefreshSlotList();
    };

    g_callbacks.onCancelCatalogSelection = []() {
        if (g_state.hasSelection) {
            const EntityKey target = g_state.selectedKey;
            const bool wasDirty = g_state.backup.valid
                ? g_state.backup.wasDirty : IsSlotDirty(g_state, target.ownerSlot);
            // Always enqueue Delete: a failed replacement preview may
            // leave the previous model live even when modelWorldSpawned is false.
            // Delete is safe when the preview never reached the world.
            EnqueueWorldCommand({ WorldCmdType::Delete, target,
                                  EntityType::Object, 0, {}, {}, 1.0f });
            g_state.entities.erase(
                std::remove_if(g_state.entities.begin(), g_state.entities.end(),
                               [&](const MapEntity& e) { return e.key == target; }),
                g_state.entities.end());
            ++g_state.entitiesRevision;
            SetSlotFlag(g_state.dirtySlots, target.ownerSlot, wasDirty);
        }
        g_state.hasSelection = false;
        g_state.backup.valid = false;
        g_state.pendingCatalogIndex = -1;
        g_state.modelWorldSpawned = false;
        g_state.transformControlsVisible = false;
        g_state.uiMode = UiMode::Rail;
        g_state.railTab = RailTab::Catalog;
        g_state.lastStatus = "Pemilihan model dibatalkan.";
        WriteLog("Model picker cancelled; temporary selected entity removed.");
        RefreshSlotList();
    };

    g_callbacks.onTransformChanged = [](const MapEntity& ent) {
        SetSlotFlag(g_state.dirtySlots, ent.key.ownerSlot, true);
        WorldCommand update { WorldCmdType::UpdateTransform, ent.key, ent.type,
                              ent.modelId, ent.pos, ent.rot, ent.scale };
        update.axisScale = ent.axisScale;
        EnqueueWorldCommand(update);
    };

    g_callbacks.onTransformOk = []() {
        std::string err;
        if (g_state.hasSelection &&
            SaveSlotAtomic(g_state.dataRoot + "/maps", g_state.selectedKey.ownerSlot, g_state.entities, &err)) {
            SetSlotFlag(g_state.dirtySlots, g_state.selectedKey.ownerSlot, false);
            if (MapEntity* accepted = FindSelectedEntity())
                accepted->pendingPlacement = false;
            g_state.lastStatus = "Perubahan disimpan (OK)";
            WriteLog("Transform OK saved for slot %d.", g_state.selectedKey.ownerSlot);
            g_state.backup.valid = false;
            g_state.pendingCatalogIndex = -1;
            g_state.modelWorldSpawned = true;
            g_state.transformControlsVisible = false;
            g_state.uiMode = UiMode::Rail;
            g_state.railTab = g_state.mapDetailView ? RailTab::Maps : RailTab::Catalog;
            RefreshSlotList();
        } else {
            if (err.empty()) err = "Tidak ada entitas yang dipilih untuk disimpan";
            if (g_state.hasSelection)
                SetSlotFlag(g_state.dirtySlots, g_state.selectedKey.ownerSlot, true);
            g_state.lastStatus = "Gagal menyimpan: " + err;
            WriteLog("Transform OK save failed: %s", err.c_str());
        }
    };

    g_callbacks.onTransformCancel = []() {
        const EntityKey target = g_state.selectedKey;
        bool removedNewPlacement = false;
        bool restoredExistingEntity = false;
        bool originalDirty = IsSlotDirty(g_state, target.ownerSlot);

        if (MapEntity* ent = FindSelectedEntity()) {
            const bool isNewPlacement = ent->pendingPlacement;
            if (g_state.backup.valid && g_state.backup.key == target)
                originalDirty = g_state.backup.wasDirty;

            if (isNewPlacement) {
                // The placement has not been accepted with transform OK.
                // Cancel means remove both its catalog preview and map entry.
                EnqueueWorldCommand({ WorldCmdType::Delete, target,
                                      ent->type, ent->modelId, {}, {}, 1.0f });
                g_state.entities.erase(
                    std::remove_if(g_state.entities.begin(), g_state.entities.end(),
                                   [&](const MapEntity& item) { return item.key == target; }),
                    g_state.entities.end());
                ++g_state.entitiesRevision;
                SetSlotFlag(g_state.dirtySlots, target.ownerSlot, originalDirty);
                removedNewPlacement = true;
                WriteLog("Transform cancelled; unconfirmed new placement removed (S%d:#%llu).",
                         target.ownerSlot, static_cast<unsigned long long>(target.uid));
            } else if (g_state.backup.valid && g_state.backup.key == target) {
                const TransformBackup original = g_state.backup;
                ent->pos = original.pos;
                ent->rot = original.rot;
                ent->scale = original.scale;
                ent->axisScale = original.axisScale;
                if (g_state.modelWorldSpawned) {
                    WorldCommand update { WorldCmdType::UpdateTransform, ent->key,
                                          ent->type, ent->modelId, ent->pos,
                                          ent->rot, ent->scale };
                    update.axisScale = ent->axisScale;
                    EnqueueWorldCommand(update);
                }
                SetSlotFlag(g_state.dirtySlots, ent->key.ownerSlot, original.wasDirty);
                restoredExistingEntity = true;
                WriteLog("Transform cancelled; existing map entity restored (S%d:#%llu).",
                         target.ownerSlot, static_cast<unsigned long long>(target.uid));
            }
        }

        g_state.backup.valid = false;
        g_state.pendingCatalogIndex = -1;
        g_state.hasSelection = false;
        g_state.modelWorldSpawned = false;
        g_state.transformControlsVisible = false;
        g_state.uiMode = UiMode::Rail;
        g_state.railTab = g_state.mapDetailView ? RailTab::Maps : RailTab::Catalog;
        g_state.lastStatus = removedNewPlacement
            ? "Penempatan dibatalkan; objek baru dihapus."
            : (restoredExistingEntity
                ? "Edit dibatalkan; objek mapping dikembalikan."
                : "Pengaturan dibatalkan.");
        WriteLog("Transform cancel finished (removedNew=%d restoredExisting=%d) for (S%d:#%llu).",
                 removedNewPlacement ? 1 : 0, restoredExistingEntity ? 1 : 0,
                 target.ownerSlot, static_cast<unsigned long long>(target.uid));
        RefreshSlotList();
    };

    g_callbacks.onDeleteSelected = []() {
        if (g_state.hasSelection) {
            const EntityKey target = g_state.selectedKey;
            EnqueueWorldCommand({ WorldCmdType::Delete, target, EntityType::Object, 0, {}, {}, 1.0f });
            g_state.entities.erase(
                std::remove_if(g_state.entities.begin(), g_state.entities.end(),
                               [&](const MapEntity& e) { return e.key == target; }),
                g_state.entities.end());
            ++g_state.entitiesRevision;
            SetSlotFlag(g_state.dirtySlots, target.ownerSlot, true);
            g_state.hasSelection = false;
            g_state.backup.valid = false;
            g_state.pendingCatalogIndex = -1;
            g_state.modelWorldSpawned = false;
            g_state.transformControlsVisible = false;
            g_state.uiMode = UiMode::Rail;
            g_state.railTab = g_state.mapDetailView ? RailTab::Maps : RailTab::Catalog;
            g_state.lastStatus = "Entitas dihapus";
            WriteLog("Deleted entity (S%d:#%llu).", target.ownerSlot,
                     static_cast<unsigned long long>(target.uid));
            RefreshSlotList();
        }
    };

    // UI callbacks only enqueue requests; GTA APIs run on the game thread.
    g_callbacks.onWorldPickTarget = []() {
        g_worldPickRequested.store(true, std::memory_order_release);
    };
    g_callbacks.onWorldDeleteTarget = []() {
        g_worldDeleteRequested.store(true, std::memory_order_release);
    };
    g_callbacks.onWorldUndo = []() {
        g_worldUndoRequested.store(true, std::memory_order_release);
    };
}

#if DAMZ_HAS_IMGUI
static bool LoadCrispSystemFont(ImGuiIO& io) {
    static const char* kFontCandidates[] = {
        "/system/fonts/Roboto-Medium.ttf",
        "/system/fonts/Roboto-Regular.ttf",
        "/system/fonts/DroidSans.ttf"
    };

    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 2;
    cfg.PixelSnapH = true;

    for (const char* path : kFontCandidates) {
        struct stat st {};
        if (stat(path, &st) == 0 && st.st_size > 1024) {
            ImFont* font = io.Fonts->AddFontFromFileTTF(path, 24.0f, &cfg);
            if (font) {
                WriteLog("Loaded system font: %s (24px)", path);
                return true;
            }
        }
    }

    io.Fonts->AddFontDefault();
    WriteLog("Fallback to ImGui default font.");
    return false;
}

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

static void DrawSelectionScreenMarker(float displayW, float displayH) {
    if (!g_calcScreenCoors || displayW <= 0.0f || displayH <= 0.0f) return;

    Vec3 worldPos {};
    int32_t modelId = -1;
    bool shouldDraw = false;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_state.worldTargetValid) {
            worldPos = g_state.worldTargetMarkerPos;
            modelId = g_state.worldTargetModelId;
            shouldDraw = true;
        } else if (g_state.hasSelection) {
            const auto selected = std::find_if(
                g_state.entities.begin(), g_state.entities.end(),
                [](const MapEntity& entity) {
                    return entity.key == g_state.selectedKey;
                });
            if (selected != g_state.entities.end() && selected->gameEntity) {
                // The preview's cached position is refreshed from the live
                // CEntity after spawn and on every transform update.
                worldPos = selected->pos;
                modelId = selected->modelId; // show SA-MP virtual IDs, not the stock collision base
                const float modelHeight =
                    std::max(0.1f, selected->axisScale.z) *
                    std::max(0.1f, selected->scale);
                worldPos.z += selected->type == EntityType::Vehicle
                    ? 1.0f
                    : std::clamp(modelHeight * 0.45f, 0.35f, 1.6f);
                shouldDraw = true;
            }
        }
    }

    if (!shouldDraw || !IsFinitePosition(worldPos)) return;

    Vec3 screenPos {};
    float scaleX = 0.0f;
    float scaleY = 0.0f;
    // CSprite performs GTA's own camera-space projection, so this marker is
    // anchored to the selected world entity without using C3dMarkers at all.
    if (!g_calcScreenCoors(worldPos, &screenPos, &scaleX, &scaleY, true, true))
        return;
    if (!std::isfinite(screenPos.x) || !std::isfinite(screenPos.y) ||
        !std::isfinite(screenPos.z) || screenPos.z <= 0.0f ||
        screenPos.x < -64.0f || screenPos.x > displayW + 64.0f ||
        screenPos.y < -64.0f || screenPos.y > displayH + 64.0f)
        return;

    ImDrawList* draw = ImGui::GetForegroundDrawList();
    if (!draw) return;

    const ImVec2 center(screenPos.x, screenPos.y);
    constexpr ImU32 shadow = IM_COL32(0, 0, 0, 230);
    constexpr ImU32 accent = IM_COL32(255, 224, 48, 255);
    constexpr ImU32 white = IM_COL32(255, 255, 255, 255);
    constexpr float radius = 20.0f;

    // Double outline, center point and four short brackets remain readable
    // even when the selected object itself is very small or partly obscured.
    draw->AddCircle(center, radius + 3.0f, shadow, 32, 6.0f);
    draw->AddCircle(center, radius, accent, 32, 3.0f);
    draw->AddCircleFilled(center, 4.5f, shadow, 16);
    draw->AddCircleFilled(center, 2.2f, white, 16);

    constexpr float inner = 27.0f;
    constexpr float outer = 36.0f;
    constexpr float thickness = 4.0f;
    const ImVec2 points[8] = {
        ImVec2(center.x - outer, center.y - inner),
        ImVec2(center.x - inner, center.y - inner),
        ImVec2(center.x + inner, center.y - inner),
        ImVec2(center.x + outer, center.y - inner),
        ImVec2(center.x - outer, center.y + inner),
        ImVec2(center.x - inner, center.y + inner),
        ImVec2(center.x + inner, center.y + inner),
        ImVec2(center.x + outer, center.y + inner)
    };
    draw->AddLine(points[0], points[1], shadow, thickness + 2.0f);
    draw->AddLine(points[2], points[3], shadow, thickness + 2.0f);
    draw->AddLine(points[4], points[5], shadow, thickness + 2.0f);
    draw->AddLine(points[6], points[7], shadow, thickness + 2.0f);
    draw->AddLine(points[0], points[1], accent, thickness);
    draw->AddLine(points[2], points[3], accent, thickness);
    draw->AddLine(points[4], points[5], accent, thickness);
    draw->AddLine(points[6], points[7], accent, thickness);

    char label[32];
    std::snprintf(label, sizeof(label), "MODEL ID %d", modelId);
    const ImVec2 labelSize = ImGui::CalcTextSize(label);
    const ImVec2 labelPos(center.x + 30.0f, center.y - labelSize.y * 0.5f);
    const ImVec2 labelMin(labelPos.x - 7.0f, labelPos.y - 4.0f);
    const ImVec2 labelMax(labelPos.x + labelSize.x + 7.0f,
                          labelPos.y + labelSize.y + 4.0f);
    draw->AddRectFilled(labelMin, labelMax, IM_COL32(12, 14, 22, 220), 5.0f);
    draw->AddRect(labelMin, labelMax, accent, 5.0f, 0, 1.5f);
    draw->AddText(labelPos, white, label);
}
#endif

static void UpdateSelectionMarker() {
    if (!g_placeMarkerCone) return;

    constexpr uint64_t kSelectionMarkerId = 0x444D5A4DULL; // "DMZM", stable marker identity
    Vec3 markerPos {};
    bool visible = false;
    bool worldTargetMarker = false;
    bool selectedFound = false;
    bool livePointer = false;
    bool liveValid = false;
    int32_t markerModelId = -1; // displayed model ID (virtual ID for SA-MP)
    int32_t markerEngineModelId = -1; // actual CEntity model index (stock base for SA-MP)
    EntityType markerEntityType = EntityType::Object;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_state.worldTargetValid) {
            markerPos = g_state.worldTargetMarkerPos;
            worldTargetMarker = true;
            visible = IsFinitePosition(markerPos);
            markerModelId = g_state.worldTargetModelId;
        } else if (g_state.hasSelection) {
            const auto selected = std::find_if(g_state.entities.begin(), g_state.entities.end(),
                [](const MapEntity& entity) { return entity.key == g_state.selectedKey; });
            if (selected != g_state.entities.end()) {
                selectedFound = true;
                markerEntityType = selected->type;
                markerModelId = selected->modelId;
                markerEngineModelId = selected->liveModelId >= 0
                    ? selected->liveModelId : selected->modelId;
                livePointer = selected->gameEntity != nullptr;

                if (livePointer) {
                    liveValid = selected->type == EntityType::Vehicle
                        ? (!g_isVehiclePointerValid ||
                           g_isVehiclePointerValid(selected->gameEntity))
                        : (!g_isObjectPointerValid ||
                           g_isObjectPointerValid(selected->gameEntity));
                }

                if (liveValid) {
                    const auto* livePrefix =
                        static_cast<const EntityPrefixLayout*>(selected->gameEntity);
                    const int32_t actualModelId = livePrefix->modelIndex;
                    liveValid = actualModelId == markerEngineModelId;
                    if (liveValid) {
                        // Read the live GTA entity transform, not the editor's
                        // cached placement. This keeps the beacon attached to
                        // the exact model currently rendered by the game.
                        markerPos = GetEntityPosition(selected->gameEntity);
                        const float verticalScale =
                            std::max(0.1f, selected->axisScale.z) *
                            std::max(0.1f, selected->scale);
                        const float lift = selected->type == EntityType::Vehicle
                            ? 3.0f
                            : std::clamp(1.35f + verticalScale * 0.45f,
                                         1.65f, 4.0f);
                        markerPos.z += lift;
                        visible = IsFinitePosition(markerPos);
                    }
                }
            }
        }
    }

    // Keep diagnostics lightweight: at most one marker-state line per 5 seconds.
    static int64_t lastDiagnosticMs = 0;
    const int64_t nowMs = NowMs();
    if (nowMs - lastDiagnosticMs >= 5000) {
        WriteLog("Selection marker state: worldTarget=%d selected=%d entity=%d valid=%d model=%d type=%d draw=%d pos=(%.2f,%.2f,%.2f).",
                 worldTargetMarker ? 1 : 0, selectedFound ? 1 : 0,
                 livePointer ? 1 : 0, liveValid ? 1 : 0, markerModelId,
                 static_cast<int>(markerEntityType), visible ? 1 : 0,
                 markerPos.x, markerPos.y, markerPos.z);
        lastDiagnosticMs = nowMs;
    }

    if (visible) {
        if (worldTargetMarker) {
            // Bright orange beacon marks the exact collision point selected by
            // the camera, so similarly named nearby buildings are not confused.
            g_placeMarkerCone(kSelectionMarkerId, markerPos, 1.45f,
                              255, 112, 24, 255, 1024, 0.20f, 5,
                              static_cast<uint8_t>(1));
        } else {
            // A tall, high-contrast beacon is much easier to see on small props.
            // Collision-enabled mode matches GTA's own radar 3D-marker calls.
            const float markerSize = markerEntityType == EntityType::Vehicle
                ? 1.60f : 1.35f;
            g_placeMarkerCone(kSelectionMarkerId, markerPos, markerSize,
                              255, 230, 48, 255, 1024, 0.20f, 5,
                              static_cast<uint8_t>(1));
        }
        g_lastSelectionMarkerPosition = markerPos;
        g_selectionMarkerVisible = true;
    } else if (g_selectionMarkerVisible) {
        g_placeMarkerCone(kSelectionMarkerId, g_lastSelectionMarkerPosition, 0.72f,
                          255, 230, 48, 0, 1024, 0.20f, 5,
                          static_cast<uint8_t>(1));
        g_selectionMarkerVisible = false;
    }
}

// GTA's marker pool is double-buffered by C3dMarkers::Update:
// PlaceMarkerCone sets m_bIsUsed, then Update promotes it to m_bIsActive.
// Place the marker immediately before the native Update so the next Render
// call sees an active marker in the same frame.
static void HookedC3dMarkersUpdate() {
    static std::atomic<uint32_t> hookCalls{0};
    const uint32_t callCount =
        hookCalls.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool hasPlayer = g_hasPlayer.load(std::memory_order_relaxed);
    if (callCount == 1 || (callCount % 120u) == 0u) {
        WriteLog("C3dMarkers::Update hook heartbeat: calls=%u hasPlayer=%d.",
                 callCount, hasPlayer ? 1 : 0);
    }
    if (hasPlayer) {
        UpdateSelectionMarker();
    }
    if (g_orig3dMarkersUpdate) {
        reinterpret_cast<void (*)()>(g_orig3dMarkersUpdate)();
    }
}

static void ProcessWorldEditorCommands() {
    if (g_worldPickRequested.exchange(false, std::memory_order_acq_rel)) {
        int32_t modelId = -1;
        uint16_t randomSeed = 0;
        Vec3 pos {};
        Vec3 markerPos {};
        void* entity = nullptr;
        if (PickWorldBuilding(&modelId, &randomSeed, &pos, &markerPos, &entity)) {
            g_worldSelectedBuilding = entity;
            g_worldSelectedModelId = modelId;
            g_worldSelectedRandomSeed = randomSeed;
            g_worldSelectedPosition = pos;
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_state.worldTargetValid = true;
            g_state.worldTargetModelId = modelId;
            g_state.worldTargetPos = pos;
            g_state.worldTargetMarkerPos = markerPos;
            g_state.lastStatus = "Objek ditandai langsung pada titik yang kamu bidik. Tekan Hapus Objek untuk menghapusnya.";
            WriteLog("World Editor selected building model=%d seed=%u at %.2f,%.2f,%.2f markerSurface=%.2f,%.2f,%.2f ptr=%p.",
                     modelId, randomSeed, pos.x, pos.y, pos.z,
                     markerPos.x, markerPos.y, markerPos.z, entity);
        } else {
            g_worldSelectedBuilding = nullptr;
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_state.worldTargetValid = false;
            g_state.worldTargetModelId = -1;
            g_state.lastStatus =
                "Tidak menemukan bangunan map. Arahkan kamera ke objek bawaan lalu pilih lagi.";
            WriteLog("World Editor raycast found no eligible static building.");
        }
    }

    if (g_worldDeleteRequested.exchange(false, std::memory_order_acq_rel)) {
        void* entity = g_worldSelectedBuilding;
        bool valid = entity && g_isBuildingPointerValid &&
                     g_isBuildingPointerValid(entity) && g_worldRemove;
        if (valid) {
            const auto* prefix = static_cast<const EntityPrefixLayout*>(entity);
            const Vec3 pos = GetEntityPosition(entity);
            valid = prefix->modelIndex == g_worldSelectedModelId &&
                    prefix->randomSeed == g_worldSelectedRandomSeed &&
                    IsFinitePosition(pos) &&
                    SameWorldRemoval({g_worldSelectedModelId, g_worldSelectedPosition},
                                     prefix->modelIndex, pos);
        }
        if (!valid) {
            g_worldSelectedBuilding = nullptr;
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_state.worldTargetValid = false;
            g_state.lastStatus = "Target sudah berubah atau tidak valid. Pilih objek lagi.";
        } else {
            const WorldRemovalRecord record {g_worldSelectedModelId, g_worldSelectedPosition};
            const bool duplicate = std::any_of(
                g_worldRemovalRecords.begin(), g_worldRemovalRecords.end(),
                [&](const WorldRemovalRecord& r) {
                    return SameWorldRemoval(r, record.modelId, record.pos);
                });
            std::string error;
            if (!duplicate && g_worldRemovalRecords.size() >= 4096) {
                error = "Batas 4096 penghapusan tercapai.";
            } else {
                if (!duplicate) g_worldRemovalRecords.push_back(record);
                if (!SaveWorldRemovalRecords(&error)) {
                    if (!duplicate) g_worldRemovalRecords.pop_back();
                } else {
                    // CBuilding is owned by its pool. Remove it from CWorld only;
                    // never destruct it or release its pool slot.
                    g_worldUndoStack.push_back({record, entity, g_worldSelectedRandomSeed});
                    g_worldRemove(entity);
                    WriteLog("World Editor removed building model=%d at %.2f,%.2f,%.2f (records=%zu).",
                             record.modelId, record.pos.x, record.pos.y, record.pos.z,
                             g_worldRemovalRecords.size());
                    {
                        std::lock_guard<std::mutex> lock(g_stateMutex);
                        g_state.worldTargetValid = false;
                        g_state.worldTargetModelId = -1;
                        g_state.worldRemovedCount = g_worldRemovalRecords.size();
                        g_state.lastStatus = "Objek map dihapus dan tersimpan.";
                    }
                    g_worldSelectedBuilding = nullptr;
                    entity = nullptr;
                }
            }
            if (entity) {
                std::lock_guard<std::mutex> lock(g_stateMutex);
                g_state.lastStatus = error.empty() ? "Objek tidak berhasil dihapus." : error;
            }
        }
    }

    if (g_worldUndoRequested.exchange(false, std::memory_order_acq_rel)) {
        if (g_worldRemovalRecords.empty()) {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_state.lastStatus = "Belum ada penghapusan untuk diurungkan.";
        } else {
            const WorldRemovalRecord removed = g_worldRemovalRecords.back();
            g_worldRemovalRecords.pop_back();
            std::string error;
            if (!SaveWorldRemovalRecords(&error)) {
                g_worldRemovalRecords.push_back(removed);
                std::lock_guard<std::mutex> lock(g_stateMutex);
                g_state.lastStatus = error.empty()
                    ? "Gagal menyimpan pembatalan penghapusan." : error;
            } else {
                if (!g_worldUndoStack.empty() &&
                    SameWorldRemoval(g_worldUndoStack.back().record,
                                     removed.modelId, removed.pos)) {
                    const WorldUndoEntry undo = g_worldUndoStack.back();
                    g_worldUndoStack.pop_back();
                    const bool sameLiveEntity = undo.entity && g_isBuildingPointerValid &&
                                                g_isBuildingPointerValid(undo.entity);
                    if (sameLiveEntity) {
                        const auto* prefix =
                            static_cast<const EntityPrefixLayout*>(undo.entity);
                        const Vec3 pos = GetEntityPosition(undo.entity);
                        if (prefix->modelIndex == removed.modelId &&
                            prefix->randomSeed == undo.randomSeed &&
                            SameWorldRemoval(removed, prefix->modelIndex, pos) && g_worldAdd) {
                            g_worldAdd(undo.entity);
                        }
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(g_stateMutex);
                    g_state.worldRemovedCount = g_worldRemovalRecords.size();
                    g_state.worldTargetValid = false;
                    g_state.worldTargetModelId = -1;
                    g_state.lastStatus = "Penghapusan terakhir diurungkan.";
                }
                WriteLog("World Editor undo removal model=%d at %.2f,%.2f,%.2f (records=%zu).",
                         removed.modelId, removed.pos.x, removed.pos.y,
                         removed.pos.z, g_worldRemovalRecords.size());
            }
        }
    }
}

static void HookedGameProcess() {
    // Fallback only when C3dMarkers::Update cannot be hooked.
    // Run before the game tick so its native marker update activates the entry.
    if (!g_markerUpdateHooked && g_findPlayerPed && g_findPlayerPed(-1)) {
        UpdateSelectionMarker();
    }
    if (g_origGameProcess) {
        reinterpret_cast<void (*)()>(g_origGameProcess)();
    }
    RefreshStreamingInfoPointer();
    g_lastGameTickMs.store(NowMs(), std::memory_order_relaxed);
    const bool hasPlayer = g_findPlayerPed && (g_findPlayerPed(-1) != nullptr);
    g_hasPlayer.store(hasPlayer, std::memory_order_relaxed);

    if (hasPlayer && g_findPlayerCoors) {
        const Vec3 p = g_findPlayerCoors(-1);
        g_playerX.store(p.x, std::memory_order_relaxed);
        g_playerY.store(p.y, std::memory_order_relaxed);
        g_playerZ.store(p.z, std::memory_order_relaxed);
        void* playerPed = g_findPlayerPed(-1);
        if (playerPed) {
            g_playerHeading.store(GetEntityHeading(playerPed), std::memory_order_relaxed);
        }
    }

    if (hasPlayer) {
        FlushWorldCommands();
        ProcessWorldEditorCommands();
    }
}

static bool IsActivelyInGame(int64_t& outTickDelta) {
    const int64_t lastTick = g_lastGameTickMs.load(std::memory_order_relaxed);
    outTickDelta = (lastTick > 0) ? (NowMs() - lastTick) : -1;

    // Do not expose spawn controls when the player lookup hooks are unavailable:
    // otherwise a tap would create entities around the world origin (0,0,0).
    const bool hasPlayer = g_findPlayerPed && g_findPlayerCoors &&
                           g_hasPlayer.load(std::memory_order_relaxed);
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
        w > 0 && h > 0 && eglGetCurrentContext() != EGL_NO_CONTEXT) {
        const EGLContext currentContext = eglGetCurrentContext();
        // The game can recreate its EGL context after a graphics reset or
        // activity lifecycle change. Rebuild ImGui's GL resources in that case.
        if (g_imguiReady && currentContext != g_imguiContext) {
            ImGui_ImplOpenGL3_Shutdown();
            ImGui::DestroyContext();
            g_imguiReady = false;
            g_imguiContext = EGL_NO_CONTEXT;
            WriteLog("EGL context changed; rebuilding ImGui renderer.");
        }

        GLint prevFbo = 0;
        GLboolean prevColorMask[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
        GLboolean prevDepthTest = glIsEnabled(GL_DEPTH_TEST);
        GLboolean prevStencilTest = glIsEnabled(GL_STENCIL_TEST);
        GLboolean prevCullFace = glIsEnabled(GL_CULL_FACE);
        GLboolean prevScissorTest = glIsEnabled(GL_SCISSOR_TEST);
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
            g_state.usingTtfFont = LoadCrispSystemFont(io);
            ApplyEditorTheme(g_state.uiScale, g_state.uiOpacity);
            ImGui_ImplOpenGL3_Init("#version 300 es");
            g_imguiReady = true;
            g_imguiContext = currentContext;
            WriteLog("Dear ImGui initialized (%dx%d, ttf=%d).", w, h, g_state.usingTtfFont ? 1 : 0);
        }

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
            std::vector<UiTouchRect> touchRegions;
            DrawMapEditorUi(g_state, g_catalog, g_callbacks,
                            static_cast<float>(w), static_cast<float>(h),
                            io.DeltaTime, &touchRegions);
            // Publish exact control/list hit regions. Only gestures that begin
            // inside these regions are consumed by ImGui; all other touches
            // continue to GTA's player and camera controls.
            {
                std::lock_guard<std::mutex> touchLock(g_touchCaptureRectsMutex);
                g_touchCaptureRects.swap(touchRegions);
            }
        }
        // Independent screen-space selection marker: drawn after the editor UI
        // and projected from the live entity's world coordinates.
        DrawSelectionScreenMarker(static_cast<float>(w), static_cast<float>(h));
        ImGui::Render();
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

        glBindFramebuffer(GL_FRAMEBUFFER, prevFbo);
        glColorMask(prevColorMask[0], prevColorMask[1], prevColorMask[2], prevColorMask[3]);
        if (prevDepthTest) glEnable(GL_DEPTH_TEST);
        if (prevStencilTest) glEnable(GL_STENCIL_TEST);
        if (prevCullFace) glEnable(GL_CULL_FACE);
        if (prevScissorTest) glEnable(GL_SCISSOR_TEST);
    } else if (!inGame) {
        {
            std::lock_guard<std::mutex> touchLock(g_touchCaptureRectsMutex);
            g_touchCaptureRects.clear();
        }
        {
            std::lock_guard<std::mutex> fingerLock(g_touchFingerMutex);
            // If gameplay becomes hidden while a finger is owned by ImGui,
            // hand that active gesture back to GTA on its next event. This
            // prevents orphaned DOWN/UP states in the native camera controls.
            bool pendingEditorRelease = false;
            for (auto& item : g_touchFingerStates) {
                if (item.second.route == TouchFingerState::Route::Editor) {
                    item.second.route = TouchFingerState::Route::GameHandoff;
                    pendingEditorRelease = true;
                }
            }
            g_editorPointerFinger = -1;
            if (pendingEditorRelease) {
                std::lock_guard<std::mutex> touchLock(g_touchMutex);
                if (g_touchQueue.size() < 64) {
                    g_touchQueue.push_back(QueuedTouch{1, -10000.0f, -10000.0f});
                }
            }
        }
    }
#endif

    if (g_origEglSwapBuffers) {
        return reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLSurface)>(g_origEglSwapBuffers)(display, surface);
    }
    return EGL_FALSE;
}

static bool IsTouchInsideEditorControl(int x, int y) {
    const float px = static_cast<float>(x);
    const float py = static_cast<float>(y);
    std::lock_guard<std::mutex> lock(g_touchCaptureRectsMutex);
    for (const UiTouchRect& rect : g_touchCaptureRects) {
        if (px >= rect.left && px <= rect.right &&
            py >= rect.top && py <= rect.bottom) {
            return true;
        }
    }
    return false;
}

static void QueueImGuiTouch(int action, float x, float y) {
    std::lock_guard<std::mutex> lock(g_touchMutex);
    if (g_touchQueue.size() < 64) {
        g_touchQueue.push_back(QueuedTouch{action, x, y});
    }
}

static void ForwardTouchToGame(int type, int fingerId, int x, int y) {
    if (g_origTouchEvent) {
        reinterpret_cast<void (*)(int, int, int, int)>(g_origTouchEvent)(
            type, fingerId, x, y);
    }
}

static void HookedAndTouchEvent(int type, int fingerId, int x, int y) {
    const bool overlayVisible = g_overlayVisible.load(std::memory_order_relaxed);
    bool sendToImGui = false;
    bool forwardToGame = false;
    bool replayGameDown = false;
    bool cancelEditorGesture = false;
    int startX = x;
    int startY = y;

    {
        std::lock_guard<std::mutex> lock(g_touchFingerMutex);
        auto it = g_touchFingerStates.find(fingerId);

        if (type == kTouchPush) {
            TouchFingerState state;
            state.startX = x;
            state.startY = y;

            // ImGui has one mouse pointer. Only the first finger that starts
            // on an editor control owns it; any additional finger is passed
            // straight through to GTA, even if it starts over the panel.
            const bool wantsEditor = overlayVisible &&
                IsTouchInsideEditorControl(x, y) && g_editorPointerFinger < 0;
            if (wantsEditor) {
                state.route = TouchFingerState::Route::Editor;
                g_editorPointerFinger = fingerId;
                sendToImGui = true;
            } else {
                state.route = TouchFingerState::Route::Game;
                forwardToGame = true;
            }
            g_touchFingerStates[fingerId] = state;
        } else if (it == g_touchFingerStates.end()) {
            // Unknown/missed DOWN events must not be swallowed; let GTA
            // recover its native touch state.
            forwardToGame = true;
        } else {
            TouchFingerState& state = it->second;
            if (state.route == TouchFingerState::Route::Editor &&
                (!overlayVisible ||
                 (type == kTouchMove &&
                  std::abs(x - state.startX) >= 18 &&
                  std::abs(x - state.startX) >=
                      std::abs(y - state.startY) * 1.20f))) {
                // A horizontal drag is the game's camera-look gesture. Cancel
                // the pending ImGui press outside the viewport, then replay
                // the original DOWN to GTA before forwarding the current move.
                // Vertical gestures remain available for the editor's swipe
                // scrolling and button interactions.
                state.route = TouchFingerState::Route::GameHandoff;
                cancelEditorGesture = true;
                if (g_editorPointerFinger == fingerId) g_editorPointerFinger = -1;
                startX = state.startX;
                startY = state.startY;
            }

            if (state.route == TouchFingerState::Route::Editor) {
                sendToImGui = true;
            } else {
                forwardToGame = true;
                if (state.route == TouchFingerState::Route::GameHandoff) {
                    replayGameDown = true;
                    state.route = TouchFingerState::Route::Game;
                }
            }

            if (type == kTouchRelease) {
                if (g_editorPointerFinger == fingerId) g_editorPointerFinger = -1;
                g_touchFingerStates.erase(it);
            }
        }
    }

    if (cancelEditorGesture) {
        // Releasing outside the viewport prevents a swipe from accidentally
        // activating the button where the finger originally landed.
        QueueImGuiTouch(1, -10000.0f, -10000.0f);
    }

    if (sendToImGui) {
        int action = -1;
        if (type == kTouchPush) action = 0;
        else if (type == kTouchRelease) action = 1;
        else if (type == kTouchMove) action = 2;
        if (action >= 0) {
            QueueImGuiTouch(action, static_cast<float>(x), static_cast<float>(y));
        }
        return;
    }

    if (forwardToGame) {
        if (replayGameDown) {
            ForwardTouchToGame(kTouchPush, fingerId, startX, startY);
        }
        ForwardTouchToGame(type, fingerId, x, y);
        return;
    }

    // Preserve native GTA touch behavior for any event that was not consumed.
    ForwardTouchToGame(type, fingerId, x, y);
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
    LoadWorldRemovalRecords();
    EnsureSampManifestTemplate();
    g_catalog.LoadBuiltInDefaults();
    const bool loadedStockObjects = g_catalog.LoadEmbeddedStockCatalog();
    // Stock objects are embedded; SA-MP custom models are registered separately
    // from a manifest whose DFF/TXD files are verified before entries are exposed.
    const std::string sampModels = g_state.dataRoot + "/SA-MP/models";
    const std::string sampTextures = g_state.dataRoot + "/SA-MP/textures";
    const bool loadedCustom = g_catalog.LoadSampObjectManifest(
        g_state.dataRoot + "/SA-MP/objects.csv", sampModels, sampTextures);
    SetupCallbacks();
    RefreshSlotList();

    WriteLog("OnModLoad ready (root=%s, stockObjects=%d, customCatalog=%d, entries=%zu).",
             g_state.dataRoot.c_str(), loadedStockObjects ? 1 : 0,
             loadedCustom ? 1 : 0, g_catalog.All().size());

    void* egl = dlopen("libEGL.so", RTLD_NOW);
    void* swapAddr = egl ? dlsym(egl, "eglSwapBuffers") : dlsym(RTLD_DEFAULT, "eglSwapBuffers");
    if (swapAddr && aml) {
        aml->Hook(swapAddr, reinterpret_cast<void*>(&HookedEglSwapBuffers), &g_origEglSwapBuffers);
        WriteLog("Hooked eglSwapBuffers.");
    }

    const uintptr_t gameLib = aml ? aml->GetLib("libGTASA.so") : 0;
    if (gameLib) {
        g_findPlayerPed       = reinterpret_cast<FindPlayerPedFn>(aml->GetSym(gameLib, "_Z13FindPlayerPedi"));
        g_findPlayerCoors     = reinterpret_cast<FindPlayerCoorsFn>(aml->GetSym(gameLib, "_Z15FindPlayerCoorsi"));
        g_findGroundZ         = reinterpret_cast<FindGroundZFn>(aml->GetSym(gameLib, "_ZN6CWorld19FindGroundZForCoordEff"));
        g_requestModel        = reinterpret_cast<RequestModelFn>(aml->GetSym(gameLib, "_ZN10CStreaming12RequestModelEii"));
        g_cobjectCreate       = reinterpret_cast<CObjectCreateFn>(aml->GetSym(gameLib, "_ZN7CObject6CreateEib"));
        g_createCarForScript  = reinterpret_cast<CreateCarForScriptFn>(aml->GetSym(gameLib, "_ZN8CCarCtrl18CreateCarForScriptEi7CVectorh"));
        g_worldAdd            = reinterpret_cast<CWorldAddRemoveFn>(aml->GetSym(gameLib, "_ZN6CWorld3AddEP7CEntity"));
        g_worldRemove         = reinterpret_cast<CWorldAddRemoveFn>(aml->GetSym(gameLib, "_ZN6CWorld6RemoveEP7CEntity"));
        g_isBuildingPointerValid = reinterpret_cast<EntityPointerValidFn>(
            aml->GetSym(gameLib, "_Z22IsBuildingPointerValidP9CBuilding"));
        g_find3rdPersonCamTargetVector = reinterpret_cast<Find3rdPersonCamTargetVectorFn>(
            aml->GetSym(gameLib, "_ZN7CCamera28Find3rdPersonCamTargetVectorEf7CVectorRS0_S1_"));
        g_processLineOfSight = reinterpret_cast<ProcessLineOfSightFn>(
            aml->GetSym(gameLib, "_ZN6CWorld18ProcessLineOfSightERK7CVectorS2_R9CColPointRP7CEntitybbbbbbbb"));
        g_theCamera = reinterpret_cast<void*>(aml->GetSym(gameLib, "TheCamera"));
        g_ignoreEntity = reinterpret_cast<void**>(
            aml->GetSym(gameLib, "_ZN6CWorld13pIgnoreEntityE"));
        g_worldRemoveRefs     = reinterpret_cast<CWorldAddRemoveFn>(aml->GetSym(gameLib, "_ZN6CWorld31RemoveReferencesToDeletedObjectEP7CEntity"));
        g_isObjectPointerValid = reinterpret_cast<EntityPointerValidFn>(aml->GetSym(gameLib, "_Z31IsObjectPointerValid_NotInWorldP7CObject"));
        g_isVehiclePointerValid = reinterpret_cast<EntityPointerValidFn>(aml->GetSym(gameLib, "_Z32IsVehiclePointerValid_NotInWorldP8CVehicle"));
        // The stock 2.10 export is the static table. Also resolve the runtime
        // base pointer used by CStreamingInfo's linked-list helpers; it can
        // identify a relocated table when a limit-adjuster build redirects it.
        g_streamingInfoSymbolAddress =
            aml->GetSym(gameLib, "_ZN10CStreaming16ms_aInfoForModelE");
        g_streamingInfoArrayBaseSymbolAddress =
            aml->GetSym(gameLib, "_ZN14CStreamingInfo13ms_pArrayBaseE");
        RefreshStreamingInfoPointer();
        WriteLog("Streaming info initial check (tableSymbol=%p baseSymbol=%p array=%p); retrying after game initialization.",
                 reinterpret_cast<const void*>(g_streamingInfoSymbolAddress),
                 reinterpret_cast<const void*>(g_streamingInfoArrayBaseSymbolAddress),
                 reinterpret_cast<const void*>(g_streamingInfoArray));
        g_matrixSetRotate     = reinterpret_cast<MatrixSetRotateFn>(aml->GetSym(gameLib, "_ZN7CMatrix9SetRotateEfff"));
        g_setPlaceableOrientation = reinterpret_cast<SetPlaceableOrientationFn>(
            aml->GetSym(gameLib, "_ZN10CPlaceable14SetOrientationEfff"));
        g_allocatePlaceableMatrix = reinterpret_cast<AllocatePlaceableMatrixFn>(
            aml->GetSym(gameLib, "_ZN10CPlaceable14AllocateMatrixEv"));
        g_updateRwFrame       = reinterpret_cast<UpdateEntityFn>(aml->GetSym(gameLib, "_ZN7CEntity13UpdateRwFrameEv"));
        g_placeMarkerCone = reinterpret_cast<PlaceMarkerConeFn>(
            aml->GetSym(gameLib, "_ZN10C3dMarkers15PlaceMarkerConeEyR7CVectorfhhhhtfsh"));
        g_calcScreenCoors = reinterpret_cast<CalcScreenCoorsFn>(
            aml->GetSym(gameLib, "_ZN7CSprite15CalcScreenCoorsERK5RwV3dPS0_PfS4_bb"));

        // SA-MP simple objects: one stock base model supplies collision while
        // a local RenderWare DFF atomic and TXD provide the visible model.
        g_txdAddSlot = reinterpret_cast<TxdAddSlotFn>(
            aml->GetSym(gameLib, "_ZN9CTxdStore10AddTxdSlotEPKcS1_b"));
        g_txdFindSlot = reinterpret_cast<TxdFindSlotFn>(
            aml->GetSym(gameLib, "_ZN9CTxdStore11FindTxdSlotEPKc"));
        g_txdLoad = reinterpret_cast<TxdLoadFn>(
            aml->GetSym(gameLib, "_ZN9CTxdStore7LoadTxdEiPKc"));
        g_txdRemoveSlot = reinterpret_cast<TxdRemoveSlotFn>(
            aml->GetSym(gameLib, "_ZN9CTxdStore13RemoveTxdSlotEi"));
        g_txdSetCurrent = reinterpret_cast<TxdSetCurrentFn>(
            aml->GetSym(gameLib, "_ZN9CTxdStore13SetCurrentTxdEiPKc"));
        g_txdPushCurrent = reinterpret_cast<TxdStackFn>(
            aml->GetSym(gameLib, "_ZN9CTxdStore14PushCurrentTxdEv"));
        g_txdPopCurrent = reinterpret_cast<TxdStackFn>(
            aml->GetSym(gameLib, "_ZN9CTxdStore13PopCurrentTxdEv"));
        g_rwStreamOpen = reinterpret_cast<RwStreamOpenFn>(
            aml->GetSym(gameLib, "_Z12RwStreamOpen12RwStreamType18RwStreamAccessTypePKv"));
        g_rwStreamFindChunk = reinterpret_cast<RwStreamFindChunkFn>(
            aml->GetSym(gameLib, "_Z17RwStreamFindChunkP8RwStreamjPjS1_"));
        g_rwStreamClose = reinterpret_cast<RwStreamCloseFn>(
            aml->GetSym(gameLib, "_Z13RwStreamCloseP8RwStreamPv"));
        g_rpClumpStreamRead = reinterpret_cast<RpClumpStreamReadFn>(
            aml->GetSym(gameLib, "_Z17RpClumpStreamReadP8RwStream"));
        g_rpClumpDestroy = reinterpret_cast<RpClumpDestroyFn>(
            aml->GetSym(gameLib, "_Z14RpClumpDestroyP7RpClump"));
        g_getFirstAtomic = reinterpret_cast<RpGetFirstAtomicFn>(
            aml->GetSym(gameLib, "_Z14GetFirstAtomicP7RpClump"));
        g_rpAtomicClone = reinterpret_cast<RpAtomicCloneFn>(
            aml->GetSym(gameLib, "_Z13RpAtomicCloneP8RpAtomic"));
        g_rpAtomicDestroy = reinterpret_cast<RpAtomicDestroyFn>(
            aml->GetSym(gameLib, "_Z15RpAtomicDestroyP8RpAtomic"));
        g_rwFrameCreate = reinterpret_cast<RwFrameCreateFn>(
            aml->GetSym(gameLib, "_Z13RwFrameCreatev"));
        g_rwFrameDestroy = reinterpret_cast<RwFrameDestroyFn>(
            aml->GetSym(gameLib, "_Z14RwFrameDestroyP7RwFrame"));
        g_rpAtomicSetFrame = reinterpret_cast<RpAtomicSetFrameFn>(
            aml->GetSym(gameLib, "_Z16RpAtomicSetFrameP8RpAtomicP7RwFrame"));
        g_atomicDefaultRenderCallBack = reinterpret_cast<void*>(
            aml->GetSym(gameLib, "_Z27AtomicDefaultRenderCallBackP8RpAtomic"));
        WriteLog("SA-MP loader symbols: txdAdd=%p txdLoad=%p txdCurrent=%p streamOpen=%p clumpRead=%p atomicClone=%p atomicDestroy=%p frameCreate=%p setFrame=%p renderCB=%p.",
                 reinterpret_cast<void*>(g_txdAddSlot),
                 reinterpret_cast<void*>(g_txdLoad),
                 reinterpret_cast<void*>(g_txdSetCurrent),
                 reinterpret_cast<void*>(g_rwStreamOpen),
                 reinterpret_cast<void*>(g_rpClumpStreamRead),
                 reinterpret_cast<void*>(g_rpAtomicClone),
                 reinterpret_cast<void*>(g_rpAtomicDestroy),
                 reinterpret_cast<void*>(g_rwFrameCreate),
                 reinterpret_cast<void*>(g_rpAtomicSetFrame),
                 g_atomicDefaultRenderCallBack);
        WriteLog("Screen marker projection: CalcScreenCoors=%p.",
                 reinterpret_cast<void*>(g_calcScreenCoors));
        if (!g_calcScreenCoors) {
            WriteLog("WARN: CSprite::CalcScreenCoors unavailable; screen-space selection marker disabled.");
        }

        // Hook the pool update phase, not CGame::Process after it: the native
        // 3D-marker renderer only draws entries promoted from used -> active by
        // C3dMarkers::Update. This guarantees our marker is ready before Render.
        const uintptr_t markerUpdateAddr =
            aml->GetSym(gameLib, "_ZN10C3dMarkers6UpdateEv");
        if (markerUpdateAddr && g_placeMarkerCone) {
            aml->Hook(reinterpret_cast<void*>(markerUpdateAddr),
                      reinterpret_cast<void*>(&HookedC3dMarkersUpdate),
                      &g_orig3dMarkersUpdate);
            g_markerUpdateHooked = g_orig3dMarkersUpdate != nullptr;
        }
        WriteLog("3D marker phase: placeCone=%p update=%p original=%p hooked=%d.",
                 reinterpret_cast<void*>(g_placeMarkerCone),
                 reinterpret_cast<void*>(markerUpdateAddr),
                 g_orig3dMarkersUpdate, g_markerUpdateHooked ? 1 : 0);
        if (!g_placeMarkerCone) {
            WriteLog("WARN: PlaceMarkerCone export unavailable; no world selection marker can be drawn.");
        }
        if (!g_markerUpdateHooked) {
            WriteLog("WARN: C3dMarkers::Update hook unavailable; using pre-game-tick marker fallback.");
        }
        g_userPause           = reinterpret_cast<volatile uint8_t*>(aml->GetSym(gameLib, "_ZN6CTimer11m_UserPauseE"));
        g_codePause           = reinterpret_cast<volatile uint8_t*>(aml->GetSym(gameLib, "_ZN6CTimer11m_CodePauseE"));

        WriteLog("Symbols: player=%p coors=%p groundZ=%p requestModel=%p object=%p vehicle=%p worldAdd=%p worldRemove=%p removeRefs=%p objectValid=%p vehicleValid=%p streamInfo=%p matrixRotate=%p setOrientation=%p allocateMatrix=%p updateFrame=%p",
                 reinterpret_cast<void*>(g_findPlayerPed),
                 reinterpret_cast<void*>(g_findPlayerCoors),
                 reinterpret_cast<void*>(g_findGroundZ),
                 reinterpret_cast<void*>(g_requestModel),
                 reinterpret_cast<void*>(g_cobjectCreate),
                 reinterpret_cast<void*>(g_createCarForScript),
                 reinterpret_cast<void*>(g_worldAdd),
                 reinterpret_cast<void*>(g_worldRemove),
                 reinterpret_cast<void*>(g_worldRemoveRefs),
                 reinterpret_cast<void*>(g_isObjectPointerValid),
                 reinterpret_cast<void*>(g_isVehiclePointerValid),
                 reinterpret_cast<const void*>(g_streamingInfoArray),
                 reinterpret_cast<void*>(g_matrixSetRotate),
                 reinterpret_cast<void*>(g_setPlaceableOrientation),
                 reinterpret_cast<void*>(g_allocatePlaceableMatrix),
                 reinterpret_cast<void*>(g_updateRwFrame));
        WriteLog("World Editor symbols: buildingValid=%p cameraVector=%p lineOfSight=%p camera=%p ignoreEntity=%p.",
                 reinterpret_cast<void*>(g_isBuildingPointerValid),
                 reinterpret_cast<void*>(g_find3rdPersonCamTargetVector),
                 reinterpret_cast<void*>(g_processLineOfSight), g_theCamera,
                 reinterpret_cast<void*>(g_ignoreEntity));

        const uintptr_t worldAddAddr = aml->GetSym(gameLib, "_ZN6CWorld3AddEP7CEntity");
        if (worldAddAddr && g_isBuildingPointerValid) {
            aml->Hook(reinterpret_cast<void*>(worldAddAddr),
                      reinterpret_cast<void*>(&HookedWorldAdd), &g_origWorldAdd);
            if (g_origWorldAdd) {
                g_worldAdd = reinterpret_cast<CWorldAddRemoveFn>(g_origWorldAdd);
                WriteLog("Hooked CWorld::Add for persistent static-building removals.");
            }
        } else {
            WriteLog("WARN: World Editor persistent Add hook unavailable (add=%p buildingValid=%p).",
                     reinterpret_cast<void*>(worldAddAddr),
                     reinterpret_cast<void*>(g_isBuildingPointerValid));
        }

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
