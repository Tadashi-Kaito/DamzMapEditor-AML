#include "catalog.h"
#include "editor_state.h"
#include "editor_ui.h"
#include "map_storage.h"

#include <algorithm>
#include <array>
#include <android/log.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdarg>
#include <cstring>
#include <cstdio>
#include <ctime>
#include <dlfcn.h>
#include <deque>
#include <cerrno>
#include <cctype>
#include <fstream>
#include <fcntl.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <mutex>
#include <limits>
#include <sys/stat.h>
#include <unordered_map>
#include <unordered_set>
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
constexpr int kSpecialActorRequestFlags = 0x10; // PRIORITY_REQUEST; ped reference count keeps it resident
constexpr int kSpecialModelIdBase = 290;
constexpr int kSpecialActorSlotCount = 10;
constexpr uint16_t kSpecialActorStreamTimeoutFrames = 900;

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
    int32_t modelId = 0; // effective game model ID (special actors use 290..299)
    uint16_t randomSeed = 0;
    int8_t specialSlot = -1;
};

struct SpecialActorSlotState {
    int32_t sourceModelId = -1;
    uint32_t referenceCount = 0;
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
    uint16_t modelLoadAttempts = 0; // actor spawn waits for its streamed model
    int8_t specialSlot = -1;        // reserved special-character slot, if any
    bool specialRequestIssued = false;
    bool modelRequestIssued = false;
    uint64_t generation = 0; // nonzero for replaceable live catalog previews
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
struct PoolLayout {
    void* storage;
    uint8_t* flags;
    int32_t size;
    int32_t freeIndex;
    uint8_t ownsArrays;
    uint8_t dealWithNoMemory;
};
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
static_assert(offsetof(PoolLayout, flags) == 8, "Unexpected CPool flags offset");
static_assert(offsetof(PoolLayout, size) == 16, "Unexpected CPool size offset");
static_assert(offsetof(StreamingInfoLayout, status) == 16, "Unexpected CStreamingInfo status offset");
static_assert(sizeof(StreamingInfoLayout) == 20, "Unexpected CStreamingInfo size");
static_assert(sizeof(MatrixLayout) == 80, "Unexpected ARM64 CMatrix size");
constexpr size_t kCObjectScaleOffset = 0x1C0; // CObject::m_fScale in GTA SA Android ARM64 2.10
constexpr uint64_t kEntityBackfaceCulledMask = 1ULL << 27; // CEntity::m_bBackfaceCulled, flags bit 27
constexpr uint64_t kEntityVisibleMask = 1ULL << 7; // CEntity::m_bIsVisible; CreateRwObject returns early when unset.

using FindPlayerPedFn       = void* (*)(int);
using FindPlayerCoorsFn     = Vec3 (*)(int);
using FindGroundZFn         = float (*)(float, float);
using RequestModelFn        = void (*)(int, int);
using RequestSpecialCharFn   = void (*)(int, const char*, int);
using LoadAllModelsFn       = void (*)(bool);
using CObjectCreateFn       = void* (*)(int, bool);
using CreateRwObjectFn      = void (*)(void*);
using CreateCarForScriptFn  = void* (*)(int, Vec3, uint8_t);
using PopulationAddPedFn    = void* (*)(int, uint32_t, const Vec3&, bool);
using CWorldAddRemoveFn     = void (*)(void*);
using EntityPointerValidFn  = bool (*)(void*);
using DeleteEntityFn        = void (*)(void*);
using MatrixSetRotateFn     = void (*)(void*, float, float, float);
using UpdateEntityFn        = void (*)(void*);
using ObjectCoverCheckFn    = bool (*)(void*);
using LoadObjectTypesFn      = void (*)(const char*);
using LoadCollisionFileFn    = void (*)(const char*, uint8_t);
using AddImageToListFn       = int (*)(const char*, bool);

static EditorState g_state;
static EntityCatalog g_catalog;
static EditorUiCallbacks g_callbacks;
static std::mutex g_stateMutex;
static std::mutex g_touchMutex;
static std::mutex g_worldCmdMutex;
static std::vector<QueuedTouch> g_touchQueue;
static std::deque<WorldCommand> g_worldCmdQueue;
static std::unordered_map<EntityKey, LiveEntity, EntityKeyHash> g_liveEntities;
static std::unordered_set<int32_t> g_lodObjectModelIds;
static std::array<SpecialActorSlotState, kSpecialActorSlotCount> g_specialActorSlots {};
static std::mutex g_specialActorSlotMutex;
static std::string g_logPath;

static void* g_origEglSwapBuffers = nullptr;
static void* g_origGameProcess = nullptr;
static void* g_origCanBeUsedToTakeCoverBehind = nullptr;
static void* g_origTouchEvent = nullptr;
static void* g_origFileLoaderLoadLevel = nullptr;
static std::string g_sampIdeGamePath;
static std::string g_sampImgGamePath;
static std::string g_sampColGamePath;
static bool g_sampAssetsReady = false;
static bool g_sampCollisionReady = false;
static size_t g_sampColSkippedRecords = 0;
static std::atomic<bool> g_sampRegistrationAttempted{false};
static std::atomic<bool> g_sampRuntimeRegistered{false};
static LoadObjectTypesFn g_loadObjectTypes = nullptr;
static LoadCollisionFileFn g_loadCollisionFile = nullptr;
static AddImageToListFn g_addImageToList = nullptr;

// Resolved GTA SA symbols
static FindPlayerPedFn       g_findPlayerPed = nullptr;
static FindPlayerCoorsFn     g_findPlayerCoors = nullptr;
static FindGroundZFn         g_findGroundZ = nullptr;
static RequestModelFn        g_requestModel = nullptr;
static RequestSpecialCharFn   g_requestSpecialChar = nullptr;
static LoadAllModelsFn       g_loadAllModels = nullptr;
static CObjectCreateFn       g_cobjectCreate = nullptr;
static CreateCarForScriptFn  g_createCarForScript = nullptr;
static PopulationAddPedFn    g_populationAddPed = nullptr;
static CWorldAddRemoveFn     g_worldAdd = nullptr;
static CWorldAddRemoveFn     g_worldRemove = nullptr;
static CWorldAddRemoveFn     g_worldRemoveRefs = nullptr;
static EntityPointerValidFn  g_isObjectPointerValid = nullptr;
static EntityPointerValidFn  g_isVehiclePointerValid = nullptr;
static EntityPointerValidFn  g_isPedPointerValid = nullptr;
static void** g_objectPoolGlobal = nullptr;
static void** g_vehiclePoolGlobal = nullptr;
static void** g_pedPoolGlobal = nullptr;
static void** g_pedIntelligencePoolGlobal = nullptr;
static void** g_taskPoolGlobal = nullptr;
static const StreamingInfoLayout* g_streamingInfoArray = nullptr;
static uintptr_t g_streamingInfoSymbolAddress = 0;
static uintptr_t g_streamingInfoArrayBaseSymbolAddress = 0;
static MatrixSetRotateFn     g_matrixSetRotate = nullptr;
static UpdateEntityFn        g_updateRwFrame = nullptr;
static volatile uint8_t*     g_userPause = nullptr;
static volatile uint8_t*     g_codePause = nullptr;

static bool g_imguiReady = false;
static EGLContext g_imguiContext = EGL_NO_CONTEXT;
static std::atomic<int64_t> g_lastGameTickMs{0};
static std::atomic<bool> g_hasPlayer{false};
static std::atomic<bool> g_loggedLodCoverGuard{false};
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


static void BuildLodObjectModelIndex() {
    g_lodObjectModelIds.clear();
    for (const CatalogEntry& entry : g_catalog.All()) {
        if (entry.type != EntityType::Object || entry.modelName.size() < 3) continue;
        const unsigned char c0 = static_cast<unsigned char>(entry.modelName[0]);
        const unsigned char c1 = static_cast<unsigned char>(entry.modelName[1]);
        const unsigned char c2 = static_cast<unsigned char>(entry.modelName[2]);
        if (std::tolower(c0) == 'l' &&
            std::tolower(c1) == 'o' &&
            std::tolower(c2) == 'd') {
            g_lodObjectModelIds.insert(entry.modelId);
        }
    }
    // Preserve the known crash reproduction even with an incomplete external catalog.
    g_lodObjectModelIds.insert(3553);
    WriteLog("LOD object cover guard indexed %zu model(s).", g_lodObjectModelIds.size());
}

static bool HookedCanBeUsedToTakeCoverBehind(void* object) {
    if (!object) return false;
    const int32_t modelId = static_cast<const EntityPrefixLayout*>(object)->modelIndex;
    if (g_lodObjectModelIds.find(modelId) != g_lodObjectModelIds.end()) {
        if (!g_loggedLodCoverGuard.exchange(true, std::memory_order_relaxed)) {
            WriteLog("LOD_COVER_GUARD skipped cover collision lookup for model=%d.", modelId);
        }
        return false;
    }
    if (!g_origCanBeUsedToTakeCoverBehind) return false;
    return reinterpret_cast<ObjectCoverCheckFn>(g_origCanBeUsedToTakeCoverBehind)(object);
}

static bool IsSpecialActorModelId(int32_t modelId) {
    // Truth and Maccer are PED_TYPE_SPC characters stored in the extra objects
    // directory; they must be assigned to CStreaming's dedicated 290..299 slots.
    return modelId == 1 || modelId == 2;
}

static int ReserveSpecialActorSlot(int32_t sourceModelId,
                                      const StreamingInfoLayout* streamingInfo) {
    std::lock_guard<std::mutex> lock(g_specialActorSlotMutex);
    for (int slot = 0; slot < kSpecialActorSlotCount; ++slot) {
        auto& state = g_specialActorSlots[static_cast<size_t>(slot)];
        if (state.sourceModelId == sourceModelId) {
            ++state.referenceCount;
            return slot;
        }
    }
    if (!streamingInfo) return -1;
    for (int slot = 0; slot < kSpecialActorSlotCount; ++slot) {
        auto& state = g_specialActorSlots[static_cast<size_t>(slot)];
        const auto& gameSlot = streamingInfo[kSpecialModelIdBase + slot];
        // Special-character slots are shared with the game. Never replace an
        // occupied or actively requested slot owned by a mission/game system.
        if (state.referenceCount == 0 && gameSlot.status == 0 &&
            (gameSlot.flags & 0x06u) == 0) {
            state.sourceModelId = sourceModelId;
            state.referenceCount = 1;
            return slot;
        }
    }
    return -1;
}

static void ReleaseSpecialActorSlot(int slot) {
    if (slot < 0 || slot >= kSpecialActorSlotCount) return;
    std::lock_guard<std::mutex> lock(g_specialActorSlotMutex);
    auto& state = g_specialActorSlots[static_cast<size_t>(slot)];
    if (state.referenceCount > 0) --state.referenceCount;
    if (state.referenceCount == 0) state.sourceModelId = -1;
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

    const std::array<std::string, 6> directories = {
        root,
        root + "/maps",
        root + "/SA-MP",
        root + "/SA-MP/models",
        root + "/SA-MP/textures",
        root + "/SA-MP/collision"
    };

    std::string error;
    for (const std::string& directory : directories) {
        if (!EnsureDirTree(directory, &error)) {
            g_state.dataRoot = root;
            g_state.lastStatus = "Gagal menyiapkan Android_unprotected: " + error;
            WriteLog("ERROR: Android_unprotected directory setup failed: %s (package=%s fastman=%d allFiles=%d).",
                     error.c_str(), androidContext.packageName.c_str(),
                     androidContext.fastmanModified ? 1 : 0, androidContext.allFilesAccess);
            return;
        }
    }

    if (!IsDirectoryWritable(root + "/maps", &error)) {
        g_state.dataRoot = root;
        g_state.lastStatus = "Folder Android_unprotected/maps tidak bisa ditulis: " + error;
        WriteLog("ERROR: Android_unprotected map folder is not writable: %s", error.c_str());
        return;
    }

    g_state.dataRoot = root;
    // Persist diagnostics in the same writable MapEditor directory. Each
    // WriteLog call closes the file, so the last stage survives a native crash.
    g_logPath = root + "/DamzMapEditor.log";
    g_state.lastStatus = "Penyimpanan aktif: Android_unprotected/data/" +
        (androidContext.packageName.empty() ? std::string("com.rockstargames.gtasa") :
         androidContext.packageName) + "/files/DamzMods/MapEditor/maps";
    WriteLog("Using Android_unprotected map directory: %s (package=%s fastman=%d allFiles=%d).",
             (root + "/maps").c_str(), androidContext.packageName.c_str(),
             androidContext.fastmanModified ? 1 : 0, androidContext.allFilesAccess);
}
static bool IsNonEmptyRegularFile(const std::string& path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

static constexpr uint32_t kMaxSafeColDataSize = 0x8000; // CFileLoader::LoadCollisionFile uses a fixed 32 KiB buffer.

static uint32_t ReadU32LE(const unsigned char* value) {
    return static_cast<uint32_t>(value[0]) |
           (static_cast<uint32_t>(value[1]) << 8) |
           (static_cast<uint32_t>(value[2]) << 16) |
           (static_cast<uint32_t>(value[3]) << 24);
}

static bool IsSupportedColMagic(const char* value) {
    return std::memcmp(value, "COLL", 4) == 0 ||
           std::memcmp(value, "COL2", 4) == 0 ||
           std::memcmp(value, "COL3", 4) == 0 ||
           std::memcmp(value, "COL4", 4) == 0;
}

// The game's collision loader reads each COL payload into a fixed 0x8000-byte
// buffer without clamping the record size. Reject malformed archives and omit
// only records whose payload would overflow that buffer. DFF/TXD streaming is
// independent, so oversized collision records can be skipped safely.
static bool PrepareSafeCollisionFile(const std::string& sourcePath,
                                     const std::string& safePath,
                                     size_t* outSkippedRecords) {
    if (outSkippedRecords) *outSkippedRecords = 0;

    struct stat sourceStat {};
    if (::stat(sourcePath.c_str(), &sourceStat) != 0 ||
        !S_ISREG(sourceStat.st_mode) || sourceStat.st_size < 0) {
        WriteLog("SAMP_COL guard source missing or not regular: %s", sourcePath.c_str());
        return false;
    }

    std::ifstream input(sourcePath, std::ios::in | std::ios::binary);
    if (!input.is_open()) {
        WriteLog("SAMP_COL guard cannot open source: %s", sourcePath.c_str());
        return false;
    }

    const std::string tempPath = safePath + ".tmp";
    std::ofstream output(tempPath, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!output.is_open()) {
        WriteLog("SAMP_COL guard cannot create output: %s", tempPath.c_str());
        return false;
    }

    const uint64_t sourceSize = static_cast<uint64_t>(sourceStat.st_size);
    uint64_t scannedRecords = 0;
    uint64_t keptRecords = 0;
    uint64_t skippedRecords = 0;
    uint32_t maxPayloadSize = 0;
    bool valid = true;
    std::array<char, 4096> transferBuffer{};

    for (;;) {
        char header[32]{};
        input.read(header, sizeof(header));
        const std::streamsize headerBytes = input.gcount();
        if (headerBytes == 0 && input.eof()) break;
        if (headerBytes != static_cast<std::streamsize>(sizeof(header))) {
            WriteLog("SAMP_COL guard rejected truncated header at record=%llu.",
                     static_cast<unsigned long long>(scannedRecords));
            valid = false;
            break;
        }

        if (!IsSupportedColMagic(header)) {
            WriteLog("SAMP_COL guard rejected unsupported COL magic at record=%llu.",
                     static_cast<unsigned long long>(scannedRecords));
            valid = false;
            break;
        }

        const uint32_t sizeField = ReadU32LE(
            reinterpret_cast<const unsigned char*>(header + 4));
        if (sizeField < 24u) {
            WriteLog("SAMP_COL guard rejected invalid record size=%u at record=%llu.",
                     sizeField, static_cast<unsigned long long>(scannedRecords));
            valid = false;
            break;
        }

        const uint64_t payloadSize = static_cast<uint64_t>(sizeField) - 24u;
        const std::streamoff payloadOffset = input.tellg();
        if (payloadOffset < 0 ||
            static_cast<uint64_t>(payloadOffset) > sourceSize ||
            payloadSize > sourceSize - static_cast<uint64_t>(payloadOffset)) {
            WriteLog("SAMP_COL guard rejected out-of-file record extent at record=%llu size=%u.",
                     static_cast<unsigned long long>(scannedRecords), sizeField);
            valid = false;
            break;
        }

        ++scannedRecords;
        maxPayloadSize = std::max(maxPayloadSize, static_cast<uint32_t>(
            std::min<uint64_t>(payloadSize, std::numeric_limits<uint32_t>::max())));

        if (payloadSize > kMaxSafeColDataSize) {
            input.seekg(static_cast<std::streamoff>(payloadSize), std::ios::cur);
            if (!input.good()) {
                WriteLog("SAMP_COL guard failed while skipping oversized record=%llu.",
                         static_cast<unsigned long long>(scannedRecords - 1));
                valid = false;
                break;
            }
            ++skippedRecords;
            continue;
        }

        output.write(header, sizeof(header));
        uint64_t remaining = payloadSize;
        while (remaining > 0) {
            const size_t chunkSize = static_cast<size_t>(
                std::min<uint64_t>(remaining, transferBuffer.size()));
            input.read(transferBuffer.data(), static_cast<std::streamsize>(chunkSize));
            if (input.gcount() != static_cast<std::streamsize>(chunkSize)) {
                WriteLog("SAMP_COL guard rejected truncated payload at record=%llu.",
                         static_cast<unsigned long long>(scannedRecords - 1));
                valid = false;
                break;
            }
            output.write(transferBuffer.data(), static_cast<std::streamsize>(chunkSize));
            if (!output.good()) {
                valid = false;
                break;
            }
            remaining -= chunkSize;
        }
        if (!valid) break;
        ++keptRecords;
    }

    output.flush();
    if (!output.good()) valid = false;
    output.close();
    input.close();

    if (!valid || scannedRecords == 0 || keptRecords == 0) {
        ::unlink(tempPath.c_str());
        WriteLog("SAMP_COL guard disabled collision archive (valid=%d scanned=%llu kept=%llu skipped=%llu).",
                 valid ? 1 : 0,
                 static_cast<unsigned long long>(scannedRecords),
                 static_cast<unsigned long long>(keptRecords),
                 static_cast<unsigned long long>(skippedRecords));
        return false;
    }

    struct stat safeStat {};
    if (::stat(tempPath.c_str(), &safeStat) != 0 || safeStat.st_size <= 0 ||
        ::rename(tempPath.c_str(), safePath.c_str()) != 0) {
        const int renameError = errno;
        ::unlink(tempPath.c_str());
        WriteLog("SAMP_COL guard could not publish safe archive (errno=%d).", renameError);
        return false;
    }

    if (outSkippedRecords) *outSkippedRecords = static_cast<size_t>(skippedRecords);
    WriteLog("SAMP_COL guard ready (scanned=%llu kept=%llu skippedOversize=%llu maxPayload=%u limit=%u bytes=%lld path=%s).",
             static_cast<unsigned long long>(scannedRecords),
             static_cast<unsigned long long>(keptRecords),
             static_cast<unsigned long long>(skippedRecords),
             maxPayloadSize, kMaxSafeColDataSize,
             static_cast<long long>(safeStat.st_size), safePath.c_str());
    return true;
}

static std::string ParentDirectory(std::string path) {
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return {};
    if (slash == 0) return "/";
    return path.substr(0, slash);
}

// The game-side loader stores archive names in fixed-size fields. Use short
// aliases under the Android_unprotected files root, not absolute POSIX paths.
static bool EnsureGameRootAlias(const std::string& sourcePath,
                                const std::string& gameFilesRoot,
                                const char* aliasName) {
    if (!aliasName || !*aliasName || gameFilesRoot.empty()) return false;

    struct stat sourceStat {};
    if (::stat(sourcePath.c_str(), &sourceStat) != 0 ||
        !S_ISREG(sourceStat.st_mode) || sourceStat.st_size <= 0) {
        WriteLog("SAMP_STAGE alias source missing/invalid: %s", sourcePath.c_str());
        return false;
    }

    const std::string aliasPath = gameFilesRoot + "/" + aliasName;
    struct stat aliasStat {};
    if (::stat(aliasPath.c_str(), &aliasStat) == 0 &&
        aliasStat.st_dev == sourceStat.st_dev &&
        aliasStat.st_ino == sourceStat.st_ino) return true;

    if (::unlink(aliasPath.c_str()) != 0 && errno != ENOENT) {
        WriteLog("SAMP_STAGE cannot replace alias %s (errno=%d).", aliasPath.c_str(), errno);
        return false;
    }

    auto aliasMatches = [&]() {
        struct stat current {};
        return ::stat(aliasPath.c_str(), &current) == 0 &&
               S_ISREG(current.st_mode) && current.st_size == sourceStat.st_size;
    };

    if (::symlink(sourcePath.c_str(), aliasPath.c_str()) == 0) {
        if (aliasMatches()) {
            WriteLog("SAMP_STAGE short alias ready (%s, symlink).", aliasName);
            return true;
        }
        ::unlink(aliasPath.c_str());
    }
    if (::link(sourcePath.c_str(), aliasPath.c_str()) == 0) {
        if (aliasMatches()) {
            WriteLog("SAMP_STAGE short alias ready (%s, hardlink).", aliasName);
            return true;
        }
        ::unlink(aliasPath.c_str());
    }

    const std::string tempPath = aliasPath + ".tmp";
    ::unlink(tempPath.c_str());
    std::ifstream input(sourcePath, std::ios::in | std::ios::binary);
    std::ofstream output(tempPath, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!input.is_open() || !output.is_open()) {
        output.close();
        input.close();
        ::unlink(tempPath.c_str());
        WriteLog("SAMP_STAGE cannot create short alias %s.", aliasName);
        return false;
    }

    std::array<char, 64 * 1024> buffer{};
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = input.gcount();
        if (count > 0) {
            output.write(buffer.data(), count);
            if (!output.good()) break;
        }
    }
    const bool copied = input.eof() && !input.bad() && output.good();
    output.flush();
    const bool flushed = output.good();
    output.close();
    input.close();

    struct stat tempStat {};
    if (!copied || !flushed ||
        ::stat(tempPath.c_str(), &tempStat) != 0 ||
        tempStat.st_size != sourceStat.st_size ||
        ::rename(tempPath.c_str(), aliasPath.c_str()) != 0 ||
        !aliasMatches()) {
        const int copyError = errno;
        ::unlink(tempPath.c_str());
        ::unlink(aliasPath.c_str());
        WriteLog("SAMP_STAGE short alias copy failed (%s, errno=%d).",
                 aliasName, copyError);
        return false;
    }

    WriteLog("SAMP_STAGE short alias ready (%s, copied).", aliasName);
    return true;
}

static bool PrepareSampRuntimeAssets() {
    const std::string sampRoot = g_state.dataRoot + "/SA-MP";
    const std::string idePath = sampRoot + "/SAMP.ide";
    const std::string imgPath = sampRoot + "/SAMP.IMG";
    const std::string sourceColPath = sampRoot + "/collision/AllSAMPCOLs.col";
    const std::string safeColPath = sampRoot + "/collision/AllSAMPCOLs_safe.col";

    if (!IsNonEmptyRegularFile(idePath) || !IsNonEmptyRegularFile(imgPath)) {
        WriteLog("SAMP_STAGE core assets incomplete; IDE=%d IMG=%d. Runtime registration disabled.",
                 IsNonEmptyRegularFile(idePath) ? 1 : 0,
                 IsNonEmptyRegularFile(imgPath) ? 1 : 0);
        return false;
    }

    const std::string modRoot = ParentDirectory(g_state.dataRoot);
    const std::string gameFilesRoot = ParentDirectory(modRoot);
    if (gameFilesRoot.empty() ||
        !EnsureGameRootAlias(idePath, gameFilesRoot, "DMSAMP.IDE") ||
        !EnsureGameRootAlias(imgPath, gameFilesRoot, "DMSAMP.IMG")) {
        WriteLog("SAMP_STAGE short IDE/IMG aliases unavailable; runtime registration disabled.");
        return false;
    }

    g_sampColSkippedRecords = 0;
    g_sampCollisionReady = IsNonEmptyRegularFile(sourceColPath) &&
        PrepareSafeCollisionFile(sourceColPath, safeColPath, &g_sampColSkippedRecords);
    if (g_sampCollisionReady &&
        EnsureGameRootAlias(safeColPath, gameFilesRoot, "DMSAMP.COL")) {
        g_sampColGamePath = "DMSAMP.COL";
    } else {
        g_sampCollisionReady = false;
        g_sampColGamePath.clear();
        WriteLog("SAMP_STAGE warning: no safe COL alias; models will register without custom collision.");
    }

    g_sampIdeGamePath = "DMSAMP.IDE";
    g_sampImgGamePath = "DMSAMP.IMG";
    g_sampAssetsReady = true;
    WriteLog("SAMP_STAGE runtime assets ready; IDE=%s IMG=%s COL=%s skippedOversize=%zu.",
             g_sampIdeGamePath.c_str(), g_sampImgGamePath.c_str(),
             g_sampCollisionReady ? g_sampColGamePath.c_str() : "disabled",
             g_sampColSkippedRecords);
    return true;
}

static bool IsRetailGtaDat(const char* path) {
    if (!path || !*path) return false;
    std::string normalized(path);
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    const size_t slash = normalized.find_last_of('/');
    std::string basename = slash == std::string::npos
        ? normalized : normalized.substr(slash + 1);
    std::transform(basename.begin(), basename.end(), basename.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return basename == "gta.dat";
}

static void HookedFileLoaderLoadLevel(const char* datPath) {
    using LoadLevelFn = void (*)(const char*);
    const auto original = reinterpret_cast<LoadLevelFn>(g_origFileLoaderLoadLevel);
    if (!original) return;

    const bool registerSamp = g_sampAssetsReady &&
        IsRetailGtaDat(datPath) &&
        !g_sampRegistrationAttempted.exchange(true, std::memory_order_acq_rel);
    if (registerSamp) {
        if (!g_loadObjectTypes || !g_addImageToList) {
            WriteLog("SAMP_STAGE loader symbols incomplete; IDE=%p COL=%p IMG=%p.",
                     reinterpret_cast<void*>(g_loadObjectTypes),
                     reinterpret_cast<void*>(g_loadCollisionFile),
                     reinterpret_cast<void*>(g_addImageToList));
        } else {
            // Use GTA's dedicated registration APIs. Never recursively call
            // CFileLoader::LoadLevel with a generated DAT: its nested parser pass
            // can corrupt the game's loader state during startup.
            WriteLog("SAMP_STAGE registering IDE, safe COL and IMG before retail GTA.DAT.");
            g_loadObjectTypes(g_sampIdeGamePath.c_str());
            if (g_sampCollisionReady && g_loadCollisionFile && !g_sampColGamePath.empty()) {
                g_loadCollisionFile(g_sampColGamePath.c_str(), 0);
            } else {
                WriteLog("SAMP_STAGE custom collision skipped; IDE/IMG registration continues.");
            }
            const int imageIndex = g_addImageToList(g_sampImgGamePath.c_str(), true);
            if (imageIndex >= 2) {
                g_sampRuntimeRegistered.store(true, std::memory_order_release);
                WriteLog("SAMP_STAGE registration complete; IMG index=%d.", imageIndex);
            } else {
                WriteLog("SAMP_STAGE IMG registration failed; AddImageToList returned %d.", imageIndex);
            }
        }
    }

    // Always continue the original retail GTA.DAT exactly once and unchanged.
    original(datPath);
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
                if (it->specialSlot >= 0) ReleaseSpecialActorSlot(it->specialSlot);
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
                if (it->specialSlot >= 0) ReleaseSpecialActorSlot(it->specialSlot);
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
    if (g_updateRwFrame) g_updateRwFrame(gameEnt);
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

static bool DestroyGameEntity(const LiveEntity& live) {
    const auto releaseSpecialSlot = [&live]() {
        if (live.specialSlot >= 0) ReleaseSpecialActorSlot(live.specialSlot);
    };
    if (!live.ptr) {
        releaseSpecialSlot();
        return true;
    }

    EntityPointerValidFn isValid = nullptr;
    switch (live.type) {
        case EntityType::Object: isValid = g_isObjectPointerValid; break;
        case EntityType::Vehicle: isValid = g_isVehiclePointerValid; break;
        case EntityType::Actor: isValid = g_isPedPointerValid; break;
    }
    // Pool validity is checked before dereferencing the entity or its vtable:
    // the game may have removed a ped/vehicle externally (death/destruction).
    if (!isValid) return false;
    if (!isValid(live.ptr)) {
        releaseSpecialSlot();
        return true;
    }

    // Pool slots can be reused after the game removes an entity externally.
    // Match the model ID and stable per-entity random seed before touching the
    // pointer, so a reused pool slot is not deleted by this editor.
    const auto* entityPrefix = static_cast<const EntityPrefixLayout*>(live.ptr);
    if (entityPrefix->modelIndex != live.modelId ||
        entityPrefix->randomSeed != live.randomSeed) {
        releaseSpecialSlot();
        return true;
    }

    if (!g_worldRemove || !g_worldRemoveRefs) return false;
    void** vtable = *reinterpret_cast<void***>(live.ptr);
    if (!vtable || !vtable[1]) return false;

    g_worldRemove(live.ptr);
    g_worldRemoveRefs(live.ptr);
    // Itanium ABI virtual deleting destructor (vtable slot 1) dispatches to
    // the concrete CObject/CVehicle/CPed destructor and frees its GTA pool slot.
    reinterpret_cast<DeleteEntityFn>(vtable[1])(live.ptr);
    releaseSpecialSlot();
    return true;
}

static bool IsSampLocalCatalogObject(int32_t modelId) {
    const auto& entries = g_catalog.All();
    return std::any_of(entries.begin(), entries.end(), [modelId](const CatalogEntry& entry) {
        return entry.type == EntityType::Object &&
               entry.modelId == modelId &&
               entry.source == "samp_local";
    });
}

static void FlushWorldCommands() {
    // Limit entity work per game tick. Loading a large mapping must not run
    // hundreds of model requests/creations in one frame on low-end devices.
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
    if (batchSize == 0) return;

    for (size_t commandIndex = 0; commandIndex < batchSize; ++commandIndex) {
        WorldCommand c = batch[commandIndex];
        const EntityKey packed = c.key;
        if (c.cmd == WorldCmdType::Spawn && c.generation != 0) {
            bool currentPreview = false;
            {
                std::lock_guard<std::mutex> stateLock(g_stateMutex);
                const auto current = std::find_if(g_state.entities.begin(), g_state.entities.end(),
                    [&](const MapEntity& entity) { return entity.key == c.key; });
                currentPreview = current != g_state.entities.end() &&
                                 current->worldSpawnGeneration == c.generation &&
                                 current->type == c.type &&
                                 current->modelId == c.modelId;
            }
            if (!currentPreview) {
                // A special actor may already have reserved a streaming slot
                // before the user navigated to another preview. Release that
                // reference when discarding the stale command.
                if (c.specialSlot >= 0) ReleaseSpecialActorSlot(c.specialSlot);
                WriteLog("Dropped stale picker preview spawn type=%d model=%d generation=%llu (S%d:#%llu).",
                         static_cast<int>(c.type), c.modelId,
                         static_cast<unsigned long long>(c.generation),
                         c.key.ownerSlot, static_cast<unsigned long long>(c.key.uid));
                continue;
            }
        }
        if (c.cmd == WorldCmdType::Spawn) {
            // Verify every lifecycle hook before requesting a model. A failed
            // preflight must not pin models in the streaming system.
            const bool specialActor = c.type == EntityType::Actor &&
                                      IsSpecialActorModelId(c.modelId);
            std::string specialActorName;
            if (specialActor) {
                for (const CatalogEntry& item : g_catalog.All()) {
                    if (item.type == EntityType::Actor && item.modelId == c.modelId &&
                        item.source == "sa_stock") {
                        specialActorName = item.modelName;
                        break;
                    }
                }
            }
            const bool modelIdValid = c.modelId >= 0 && c.modelId < 20000;
            if (c.type == EntityType::Object && IsSampLocalCatalogObject(c.modelId) &&
                !g_sampRuntimeRegistered.load(std::memory_order_acquire)) {
                WriteLog("SPAWN_BLOCKED SA-MP model %d before runtime registration.", c.modelId);
                std::lock_guard<std::mutex> stateLock(g_stateMutex);
                if (g_state.hasSelection && g_state.selectedKey == c.key)
                    g_state.modelWorldSpawned = false;
                g_state.lastStatus = "Objek SA-MP belum terdaftar ke streaming game.";
                continue;
            }
            // Never call an entity constructor until the streaming table proves
            // the model is resident. The previous no-table fallback constructed
            // objects immediately after RequestModel and caused failed RW
            // creation / crashes while the model was still absent.
            if (!g_streamingInfoArray) {
                if (!c.modelRequestIssued && !specialActor && g_requestModel) {
                    g_requestModel(c.modelId, kStreamingRequestFlags);
                    c.modelRequestIssued = true;
                    WriteLog("MODEL_STAGE request-queued-wait-table type=%d model=%d.",
                             static_cast<int>(c.type), c.modelId);
                }
                EnqueueWorldCommand(c);
                continue;
            }
            // Ordinary models and special peds both require a valid streaming table.
            // Queue requests only. GTA's own CStreaming::Update calls
            // LoadRequestedModels() once per frame; LoadAllRequestedModels()
            // is synchronous and can block the game thread on disk I/O.
            const bool streamingHooksReady = modelIdValid &&
                (specialActor ? (g_requestSpecialChar && g_streamingInfoArray)
                              : (g_requestModel != nullptr));
            const bool specialActorDataReady = !specialActor || !specialActorName.empty();
            // Creation functions own their pool allocation. Pointer validators and
            // pool globals are for safe cleanup/diagnostics, not first-time creation.
            const bool typeHooksReady =
                (c.type == EntityType::Object && g_worldAdd && g_cobjectCreate) ||
                (c.type == EntityType::Vehicle && g_createCarForScript) ||
                (c.type == EntityType::Actor && g_populationAddPed);
            if (!streamingHooksReady || !specialActorDataReady || !typeHooksReady) {
                const char* reason = !streamingHooksReady
                    ? "hook RequestModel/LoadAllRequestedModels tidak tersedia atau model ID tidak valid"
                    : (!specialActorDataReady ? "nama model special actor tidak tersedia"
                       : (c.type == EntityType::Object ? "hook CObject::Create/CWorld::Add tidak lengkap"
                          : (c.type == EntityType::Vehicle ? "hook CCarCtrl::CreateCarForScript tidak tersedia"
                                                           : "hook CPopulation::AddPed tidak tersedia")));
                WriteLog("WARN: spawn preflight failed for id=%d: %s.", c.modelId, reason);
                std::lock_guard<std::mutex> stateLock(g_stateMutex);
                if (g_state.hasSelection && g_state.selectedKey == c.key)
                    g_state.modelWorldSpawned = false;
                g_state.lastStatus = std::string("Spawn dibatalkan: ") + reason;
                WriteLog("SPAWN_BLOCKED type=%d model=%d reason=%s (stream=%p updateFrame=%p matrixRotate=%p).",
                         static_cast<int>(c.type), c.modelId, reason,
                         reinterpret_cast<const void*>(g_streamingInfoArray),
                         reinterpret_cast<void*>(g_updateRwFrame),
                         reinterpret_cast<void*>(g_matrixSetRotate));
                continue;
            }

            // Pool allocation is delegated to CObject::Create,
            // CCarCtrl::CreateCarForScript and CPopulation::AddPed. Avoid reading
            // private CPools arrays here: stale pool layouts can incorrectly report
            // zero capacity and block every spawn on a device build.
            int effectiveModelId = c.modelId;
            int specialSlot = -1;
            if (c.type == EntityType::Actor && specialActor) {
                if (c.specialSlot < 0) {
                    c.specialSlot = static_cast<int8_t>(
                        ReserveSpecialActorSlot(c.modelId, g_streamingInfoArray));
                    if (c.specialSlot < 0) {
                        WriteLog("ACTOR_STAGE slot-unavailable model=%d; all 10 special slots are occupied.",
                                 c.modelId);
                        std::lock_guard<std::mutex> stateLock(g_stateMutex);
                        if (g_state.hasSelection && g_state.selectedKey == c.key)
                            g_state.modelWorldSpawned = false;
                        g_state.lastStatus = "Slot special actor penuh (maksimal 10 karakter khusus sekaligus).";
                        continue;
                    }
                }
                specialSlot = c.specialSlot;
                effectiveModelId = kSpecialModelIdBase + specialSlot;

                if (!c.specialRequestIssued) {
                    WriteLog("ACTOR_STAGE before-RequestSpecialChar sourceModel=%d slot=%d effectiveModel=%d name=%s flags=0x%x.",
                             c.modelId, specialSlot, effectiveModelId,
                             specialActorName.c_str(), kSpecialActorRequestFlags);
                    g_requestSpecialChar(specialSlot, specialActorName.c_str(),
                                         kSpecialActorRequestFlags);
                    c.specialRequestIssued = true;
                    // Do not synchronously flush streaming here. The native
                    // game loop advances this priority request via
                    // CStreaming::Update -> LoadRequestedModels on later frames.
                    WriteLog("ACTOR_STAGE special-request-queued sourceModel=%d slot=%d effectiveModel=%d status=%u cdSize=%u.",
                             c.modelId, specialSlot, effectiveModelId,
                             static_cast<unsigned>(g_streamingInfoArray[effectiveModelId].status),
                             static_cast<unsigned>(g_streamingInfoArray[effectiveModelId].cdSize));
                }

                const unsigned status = static_cast<unsigned>(
                    g_streamingInfoArray[effectiveModelId].status);
                const unsigned cdSize = static_cast<unsigned>(
                    g_streamingInfoArray[effectiveModelId].cdSize);
                const bool loaded = IsStreamingModelLoaded(effectiveModelId);
                WriteLog("ACTOR_STAGE special-resident-check sourceModel=%d name=%s slot=%d effectiveModel=%d status=%u cdSize=%u loaded=%d attempt=%u.",
                         c.modelId, specialActorName.c_str(), specialSlot,
                         effectiveModelId, status, cdSize, loaded ? 1 : 0,
                         static_cast<unsigned>(c.modelLoadAttempts));
                if (!loaded) {
                    if (++c.modelLoadAttempts >= kSpecialActorStreamTimeoutFrames) {
                        WriteLog("ACTOR_STAGE special-stream-timeout sourceModel=%d name=%s slot=%d effectiveModel=%d status=%u cdSize=%u.",
                                 c.modelId, specialActorName.c_str(), specialSlot,
                                 effectiveModelId, status, cdSize);
                        ReleaseSpecialActorSlot(specialSlot);
                        std::lock_guard<std::mutex> stateLock(g_stateMutex);
                        if (g_state.hasSelection && g_state.selectedKey == c.key)
                            g_state.modelWorldSpawned = false;
                        g_state.lastStatus = "Model special actor gagal dimuat; periksa aset/streaming game.";
                    } else {
                        if (c.modelLoadAttempts == 1 || (c.modelLoadAttempts % 120) == 0) {
                            WriteLog("ACTOR_STAGE waiting-special-model sourceModel=%d name=%s slot=%d frame=%u status=%u cdSize=%u.",
                                     c.modelId, specialActorName.c_str(), specialSlot,
                                     static_cast<unsigned>(c.modelLoadAttempts), status, cdSize);
                        }
                        EnqueueWorldCommand(c);
                    }
                    continue;
                }
            } else {
                // Objects, vehicles and ordinary peds must be resident before
                // their constructors run. Request once, then retry on later
                // game ticks until CStreaming reports MODEL_LOADED.
                if (!c.modelRequestIssued) {
                    WriteLog("MODEL_STAGE before-RequestModel type=%d model=%d.",
                             static_cast<int>(c.type), c.modelId);
                    g_requestModel(c.modelId, kStreamingRequestFlags);
                    c.modelRequestIssued = true;
                    if (g_streamingInfoArray) {
                        WriteLog("MODEL_STAGE request-queued type=%d model=%d flags=0x%x status=%u cdSize=%u.",
                                 static_cast<int>(c.type), c.modelId, kStreamingRequestFlags,
                                 static_cast<unsigned>(g_streamingInfoArray[c.modelId].status),
                                 static_cast<unsigned>(g_streamingInfoArray[c.modelId].cdSize));
                    } else {
                        WriteLog("MODEL_STAGE request-queued type=%d model=%d flags=0x%x; no status table, constructor fallback enabled.",
                                 static_cast<int>(c.type), c.modelId, kStreamingRequestFlags);
                    }
                }

                if (g_streamingInfoArray) {
                    const unsigned status = static_cast<unsigned>(
                        g_streamingInfoArray[c.modelId].status);
                    const bool loaded = IsStreamingModelLoaded(c.modelId);
                    if (!loaded) {
                        if (++c.modelLoadAttempts >= kSpecialActorStreamTimeoutFrames) {
                            WriteLog("MODEL_STAGE stream-timeout type=%d model=%d frames=%u status=%u cdSize=%u.",
                                     static_cast<int>(c.type), c.modelId,
                                     static_cast<unsigned>(c.modelLoadAttempts), status,
                                     static_cast<unsigned>(g_streamingInfoArray[c.modelId].cdSize));
                            std::lock_guard<std::mutex> stateLock(g_stateMutex);
                            if (g_state.hasSelection && g_state.selectedKey == c.key)
                                g_state.modelWorldSpawned = false;
                            g_state.lastStatus = IsSampLocalCatalogObject(c.modelId)
                                ? "Objek SA-MP ada di katalog, tetapi ID/model belum didaftarkan ke streaming GTA oleh loader aset."
                                : "Model gagal dimuat oleh streaming GTA; coba model lain.";
                        } else {
                            if (c.modelLoadAttempts == 1 || (c.modelLoadAttempts % 120) == 0) {
                                WriteLog("MODEL_STAGE waiting type=%d model=%d frame=%u status=%u cdSize=%u.",
                                         static_cast<int>(c.type), c.modelId,
                                         static_cast<unsigned>(c.modelLoadAttempts), status,
                                         static_cast<unsigned>(g_streamingInfoArray[c.modelId].cdSize));
                            }
                            EnqueueWorldCommand(c);
                        }
                        continue;
                    }
                    WriteLog("MODEL_STAGE resident type=%d model=%d status=%u frames=%u.",
                             static_cast<int>(c.type), c.modelId,
                             static_cast<unsigned>(c.modelLoadAttempts));
                }
            }

            Vec3 spawnPos = c.pos;
            if (c.snapToGround && g_findGroundZ) {
                const float gz = g_findGroundZ(spawnPos.x, spawnPos.y);
                if (gz > -90.0f && std::fabs(spawnPos.z - gz) < 1.5f) {
                    spawnPos.z = gz + 0.35f;
                }
            }

            void* gameEnt = nullptr;
            if (c.type == EntityType::Object) {
                gameEnt = g_cobjectCreate(c.modelId, true);
                if (gameEnt && g_worldAdd) {
                    auto* entityPrefix = static_cast<EntityPrefixLayout*>(gameEnt);
                    // CEntity::CreateRwObject exits immediately for invisible entities.
                    // The constructor/factory path used by mobile can leave this bit clear;
                    // set it before trying to instantiate the RenderWare model.
                    entityPrefix->flags |= kEntityVisibleMask;
                    // CObject::Create constructs with CreateRWObject=false in
                    // this game build; create the RenderWare instance explicitly.
                    if (!entityPrefix->rwObject) {
                        // CObject overrides CEntity::CreateRwObject at vtable slot 8.
                        void** objectVtable = *reinterpret_cast<void***>(gameEnt);
                        if (objectVtable && objectVtable[8]) {
                            reinterpret_cast<CreateRwObjectFn>(objectVtable[8])(gameEnt);
                        }
                    }
                    if (!entityPrefix->rwObject) {
                        // This object has not been inserted into CWorld yet, so
                        // free its pool slot directly without calling Remove().
                        void** failedVtable = *reinterpret_cast<void***>(gameEnt);
                        if (failedVtable && failedVtable[1])
                            reinterpret_cast<DeleteEntityFn>(failedVtable[1])(gameEnt);
                        gameEnt = nullptr;
                        WriteLog("WARN: CObject::CreateRwObject failed for id=%d.", c.modelId);
                    } else {
                        // Use GTA's existing per-entity two-sided rendering path.
                        // This does not alter global OpenGL culling state.
                        entityPrefix->flags &= ~kEntityBackfaceCulledMask;
                        ApplyEntityTransform(gameEnt, spawnPos, c.rot,
                                             c.scale, c.axisScale, true);
                        g_worldAdd(gameEnt);
                        WriteLog("Spawned OBJECT id=%d at (%.2f, %.2f, %.2f) ptr=%p",
                                 c.modelId, spawnPos.x, spawnPos.y, spawnPos.z, gameEnt);
                    }
                } else {
                    WriteLog("WARN: Failed to create OBJECT id=%d (create=%p worldAdd=%p)",
                             c.modelId, reinterpret_cast<void*>(g_cobjectCreate),
                             reinterpret_cast<void*>(g_worldAdd));
                    gameEnt = nullptr;
                    std::lock_guard<std::mutex> stateLock(g_stateMutex);
                    g_state.lastStatus = "Entitas gagal muncul di dunia game (hook tidak tersedia)";
                }
            } else if (c.type == EntityType::Vehicle) {
                if (g_createCarForScript) {
                    gameEnt = g_createCarForScript(c.modelId, spawnPos, 0);
                    if (gameEnt) {
                        // CreateCarForScript may adjust boats to their water/ground height.
                        // Preserve its final placement and only apply the editor rotation.
                        ApplyEntityTransform(gameEnt, GetEntityPosition(gameEnt), c.rot,
                                             c.scale, c.axisScale, false);
                        WriteLog("Spawned VEHICLE id=%d at (%.2f, %.2f, %.2f) ptr=%p",
                                 c.modelId, spawnPos.x, spawnPos.y, spawnPos.z, gameEnt);
                    } else {
                        WriteLog("WARN: CreateCarForScript returned null for id=%d", c.modelId);
                    }
                } else {
                    WriteLog("WARN: CreateCarForScript symbol unavailable for id=%d", c.modelId);
                }
            } else if (c.type == EntityType::Actor) {
                int pedType = specialActor ? 23 : 4; // PEDTYPE_SPECIAL for Truth/Maccer
                for (const CatalogEntry& item : g_catalog.All()) {
                    if (!specialActor && item.type == EntityType::Actor &&
                        item.modelId == c.modelId && item.source == "sa_stock") {
                        pedType = item.pedType;
                        break;
                    }
                }
                const int createPedType = PedTypeForPopulationAddPed(pedType);
                if (g_populationAddPed && createPedType >= 0) {
                    WriteLog("ACTOR_STAGE before-AddPed sourceModel=%d effectiveModel=%d specialSlot=%d pedType=%d createType=%d pos=(%.2f,%.2f,%.2f).",
                             c.modelId, effectiveModelId, specialSlot,
                             pedType, createPedType,
                             spawnPos.x, spawnPos.y, spawnPos.z);
                    gameEnt = g_populationAddPed(createPedType,
                                                 static_cast<uint32_t>(effectiveModelId),
                                                 spawnPos, false);
                    WriteLog("ACTOR_STAGE after-AddPed sourceModel=%d effectiveModel=%d result=%p.",
                             c.modelId, effectiveModelId, gameEnt);
                    if (gameEnt) {
                        WriteLog("ACTOR_STAGE before-transform sourceModel=%d entity=%p.",
                                 c.modelId, gameEnt);
                        ApplyEntityTransform(gameEnt, spawnPos, c.rot,
                                             c.scale, c.axisScale, false);
                        WriteLog("ACTOR_STAGE after-transform sourceModel=%d entity=%p.",
                                 c.modelId, gameEnt);
                        WriteLog("Spawned ACTOR sourceModel=%d effectiveModel=%d pedType=%d createType=%d specialSlot=%d at (%.2f, %.2f, %.2f) ptr=%p",
                                 c.modelId, effectiveModelId, pedType, createPedType,
                                 specialSlot, spawnPos.x, spawnPos.y, spawnPos.z, gameEnt);
                    } else {
                        WriteLog("WARN: CPopulation::AddPed returned null for sourceModel=%d effectiveModel=%d pedType=%d",
                                 c.modelId, effectiveModelId, createPedType);
                    }
                } else {
                    WriteLog("WARN: ped spawn hook unavailable or invalid pedType for id=%d type=%d",
                             c.modelId, pedType);
                }
                if (!gameEnt && specialSlot >= 0) {
                    ReleaseSpecialActorSlot(specialSlot);
                    specialSlot = -1;
                }
            }

            if (gameEnt) {
                const auto* entityPrefix = static_cast<const EntityPrefixLayout*>(gameEnt);
                const Vec3 actualPos = GetEntityPosition(gameEnt);
                const LiveEntity replacement{ gameEnt, c.type, effectiveModelId,
                                              entityPrefix->randomSeed,
                                              static_cast<int8_t>(specialSlot) };
                auto previous = g_liveEntities.find(packed);
                if (previous != g_liveEntities.end()) {
                    if (!DestroyGameEntity(previous->second)) {
                        WriteLog("WARN: replacement created but old entity could not be safely removed (model=%d); keeping old entity.",
                                 c.modelId);
                        if (!DestroyGameEntity(replacement)) {
                            WriteLog("ERROR: failed to clean up rejected replacement (model=%d).", c.modelId);
                        }
                        std::lock_guard<std::mutex> stateLock(g_stateMutex);
                        if (g_state.hasSelection && g_state.selectedKey == c.key)
                            g_state.modelWorldSpawned = true;
                        continue;
                    }
                    g_liveEntities.erase(previous);
                }
                g_liveEntities[packed] = replacement;
                std::lock_guard<std::mutex> lock(g_stateMutex);
                for (MapEntity& e : g_state.entities) {
                    if (e.key == c.key) {
                        e.gameEntity = gameEnt;
                        e.pos = actualPos;
                        // A successful initial ground-snapped preview establishes
                        // the true baseline for a later transform-cancel.
                        if (c.snapToGround && g_state.backup.valid &&
                            g_state.backup.key == c.key) {
                            g_state.backup.pos = actualPos;
                        }
                        break;
                    }
                }
                g_state.lastStatus = "Entitas berhasil dimunculkan: " + std::to_string(c.modelId);
            } else if (c.type == EntityType::Object) {
                std::lock_guard<std::mutex> stateLock(g_stateMutex);
                if (g_state.hasSelection && g_state.selectedKey == c.key)
                    g_state.modelWorldSpawned = false;
                g_state.lastStatus = "Objek gagal dibuat atau RenderWare tidak tersedia.";
            } else if (c.type == EntityType::Actor) {
                std::lock_guard<std::mutex> stateLock(g_stateMutex);
                if (g_state.hasSelection && g_state.selectedKey == c.key)
                    g_state.modelWorldSpawned = false;
                g_state.lastStatus = "Aktor gagal dimunculkan; hook CPopulation::AddPed tidak tersedia/gagal";
            } else if (c.type == EntityType::Vehicle) {
                std::lock_guard<std::mutex> stateLock(g_stateMutex);
                if (g_state.hasSelection && g_state.selectedKey == c.key)
                    g_state.modelWorldSpawned = false;
                g_state.lastStatus = "Kendaraan gagal dimunculkan; periksa hook kendaraan";
            }
        } else if (c.cmd == WorldCmdType::UpdateTransform) {
            auto it = g_liveEntities.find(packed);
            if (it != g_liveEntities.end() && it->second.ptr) {
                ApplyEntityTransform(it->second.ptr, c.pos, c.rot, c.scale,
                                     c.axisScale, c.type == EntityType::Object);
            }
        } else if (c.cmd == WorldCmdType::Delete) {
            auto it = g_liveEntities.find(packed);
            if (it != g_liveEntities.end()) {
                if (!DestroyGameEntity(it->second)) {
                    WriteLog("WARN: safe entity destruction failed (S%d:#%llu).",
                             c.key.ownerSlot, static_cast<unsigned long long>(c.key.uid));
                    std::lock_guard<std::mutex> stateLock(g_stateMutex);
                    g_state.lastStatus = "Gagal menghapus entitas dengan aman.";
                    continue;
                }
                g_liveEntities.erase(it);
                WriteLog("Removed live entity (S%d:#%llu).",
                         c.key.ownerSlot, static_cast<unsigned long long>(c.key.uid));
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
        if (entry.type == EntityType::Object && entry.source == "samp_local" &&
            !g_sampRuntimeRegistered.load(std::memory_order_acquire)) {
            g_state.lastStatus = "Aset SA-MP belum selesai didaftarkan oleh loader game.";
            WriteLog("SAMP_STAGE preview deferred: runtime registration is not complete (id=%d name=%s).",
                     entry.modelId, entry.name.c_str());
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
        g_state.backup = { true, ent.key, ent.pos, ent.rot, ent.scale, ent.axisScale,
                           ent.anim, ent.type, ent.modelId, ent.label, ent.source, wasDirty };

        WorldCommand preview { WorldCmdType::Spawn, ent.key, ent.type,
                               ent.modelId, ent.pos, ent.rot, ent.scale };
        preview.snapToGround = true;
        preview.axisScale = ent.axisScale;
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
        selected->anim = AnimMetadata{};

        ++selected->worldSpawnGeneration;
        if (selected->worldSpawnGeneration == 0) selected->worldSpawnGeneration = 1;
        WorldCommand preview { WorldCmdType::Spawn, selected->key,
                               selected->type, selected->modelId,
                               selected->pos, selected->rot, selected->scale };
        // If the first preview has not created a live entity yet, keep
        // ground snapping enabled for the newest candidate in the queue.
        preview.snapToGround = (selected->gameEntity == nullptr);
        preview.axisScale = selected->axisScale;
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
        const bool modelChanged = selected->type != chosen.type ||
                                  selected->modelId != chosen.modelId ||
                                  selected->source != chosen.source;
        const bool wasDirty = g_state.backup.valid
            ? g_state.backup.wasDirty : IsSlotDirty(g_state, selected->key.ownerSlot);

        if (modelChanged) {
            selected->type = chosen.type;
            selected->modelId = chosen.modelId;
            selected->label = chosen.name;
            selected->source = chosen.source;
            selected->anim = AnimMetadata{};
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
            preview.generation = selected->worldSpawnGeneration;
            EnqueueWorldCommand(preview);
        }

        g_state.modelWorldSpawned = true;
        SetSlotFlag(g_state.dirtySlots, selected->key.ownerSlot, true);
        // After confirming a model, Cancel in the transform panel only reverts
        // transform edits; it must keep this confirmed model in the world.
        g_state.backup = { true, selected->key, selected->pos, selected->rot,
                           selected->scale, selected->axisScale, selected->anim,
                           selected->type, selected->modelId, selected->label,
                           selected->source, wasDirty };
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
                ent->anim = original.anim;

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
#endif

static void HookedGameProcess() {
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
    const bool sampRuntimeReady = PrepareSampRuntimeAssets();
    g_catalog.LoadBuiltInDefaults();
    const bool loadedStockObjects = g_catalog.LoadEmbeddedStockCatalog();
    // Catalog choices and runtime model registration are separate. The startup
    // hook registers IDE, optional safe COL, and IMG before retail GTA.DAT.
    const bool loadedCustom = g_catalog.LoadCustomCatalogFile(
        g_state.dataRoot + "/SA-MP/catalog.csv");
    BuildLodObjectModelIndex();
    SetupCallbacks();
    RefreshSlotList();

    WriteLog("OnModLoad ready (root=%s, stockObjects=%d, customCatalog=%d, sampRuntimeAssets=%d, entries=%zu).",
             g_state.dataRoot.c_str(), loadedStockObjects ? 1 : 0,
             loadedCustom ? 1 : 0, sampRuntimeReady ? 1 : 0,
             g_catalog.All().size());
    if (loadedCustom && !sampRuntimeReady) {
        g_state.lastStatus = "Katalog SA-MP terbaca, tetapi paket runtime IDE/IMG/COL belum lengkap.";
    }

    void* egl = dlopen("libEGL.so", RTLD_NOW);
    void* swapAddr = egl ? dlsym(egl, "eglSwapBuffers") : dlsym(RTLD_DEFAULT, "eglSwapBuffers");
    if (swapAddr && aml) {
        aml->Hook(swapAddr, reinterpret_cast<void*>(&HookedEglSwapBuffers), &g_origEglSwapBuffers);
        WriteLog("Hooked eglSwapBuffers.");
    }

    const uintptr_t gameLib = aml ? aml->GetLib("libGTASA.so") : 0;
    if (gameLib) {
        if (sampRuntimeReady) {
            g_loadObjectTypes = reinterpret_cast<LoadObjectTypesFn>(
                aml->GetSym(gameLib, "_ZN11CFileLoader15LoadObjectTypesEPKc"));
            g_loadCollisionFile = reinterpret_cast<LoadCollisionFileFn>(
                aml->GetSym(gameLib, "_ZN11CFileLoader17LoadCollisionFileEPKch"));
            g_addImageToList = reinterpret_cast<AddImageToListFn>(
                aml->GetSym(gameLib, "_ZN10CStreaming14AddImageToListEPKcb"));
            const uintptr_t loadLevelAddr =
                aml->GetSym(gameLib, "_ZN11CFileLoader9LoadLevelEPKc");
            if (loadLevelAddr && g_loadObjectTypes && g_addImageToList) {
                aml->Hook(reinterpret_cast<void*>(loadLevelAddr),
                          reinterpret_cast<void*>(&HookedFileLoaderLoadLevel),
                          &g_origFileLoaderLoadLevel);
                if (g_origFileLoaderLoadLevel) {
                    WriteLog("SAMP_STAGE loader hook ready (LoadLevel=%p IDE=%p COL=%p IMG=%p).",
                             g_origFileLoaderLoadLevel,
                             reinterpret_cast<void*>(g_loadObjectTypes),
                             reinterpret_cast<void*>(g_loadCollisionFile),
                             reinterpret_cast<void*>(g_addImageToList));
                } else {
                    WriteLog("WARN: SA-MP loader hook failed; original LoadLevel pointer is null.");
                    g_sampAssetsReady = false;
                    g_state.lastStatus = "Hook loader SA-MP gagal dipasang.";
                }
            } else {
                WriteLog("WARN: SA-MP loader symbols incomplete (LoadLevel=%p IDE=%p COL=%p IMG=%p).",
                         reinterpret_cast<const void*>(loadLevelAddr),
                         reinterpret_cast<void*>(g_loadObjectTypes),
                         reinterpret_cast<void*>(g_loadCollisionFile),
                         reinterpret_cast<void*>(g_addImageToList));
                g_sampAssetsReady = false;
                g_state.lastStatus = "Symbol loader SA-MP tidak lengkap pada libGTASA.";
            }
        }
        g_findPlayerPed       = reinterpret_cast<FindPlayerPedFn>(aml->GetSym(gameLib, "_Z13FindPlayerPedi"));
        g_findPlayerCoors     = reinterpret_cast<FindPlayerCoorsFn>(aml->GetSym(gameLib, "_Z15FindPlayerCoorsi"));
        g_findGroundZ         = reinterpret_cast<FindGroundZFn>(aml->GetSym(gameLib, "_ZN6CWorld19FindGroundZForCoordEff"));
        g_requestModel        = reinterpret_cast<RequestModelFn>(aml->GetSym(gameLib, "_ZN10CStreaming12RequestModelEii"));
        g_loadAllModels       = reinterpret_cast<LoadAllModelsFn>(aml->GetSym(gameLib, "_ZN10CStreaming22LoadAllRequestedModelsEb"));
        g_requestSpecialChar  = reinterpret_cast<RequestSpecialCharFn>(
            aml->GetSym(gameLib, "_ZN10CStreaming18RequestSpecialCharEiPKci"));
        g_cobjectCreate       = reinterpret_cast<CObjectCreateFn>(aml->GetSym(gameLib, "_ZN7CObject6CreateEib"));

        const uintptr_t coverCheckAddr = aml->GetSym(gameLib, "_ZN7CObject26CanBeUsedToTakeCoverBehindEv");
        if (coverCheckAddr) {
            aml->Hook(reinterpret_cast<void*>(coverCheckAddr),
                      reinterpret_cast<void*>(&HookedCanBeUsedToTakeCoverBehind),
                      &g_origCanBeUsedToTakeCoverBehind);
            WriteLog("Hooked CObject::CanBeUsedToTakeCoverBehind (LOD safety guard).");
        } else {
            WriteLog("WARN: CObject::CanBeUsedToTakeCoverBehind symbol unavailable; LOD guard disabled.");
        }
        g_createCarForScript  = reinterpret_cast<CreateCarForScriptFn>(aml->GetSym(gameLib, "_ZN8CCarCtrl18CreateCarForScriptEi7CVectorh"));
        g_populationAddPed    = reinterpret_cast<PopulationAddPedFn>(aml->GetSym(gameLib, "_ZN11CPopulation6AddPedE8ePedTypejRK7CVectorb"));
        g_worldAdd            = reinterpret_cast<CWorldAddRemoveFn>(aml->GetSym(gameLib, "_ZN6CWorld3AddEP7CEntity"));
        g_worldRemove         = reinterpret_cast<CWorldAddRemoveFn>(aml->GetSym(gameLib, "_ZN6CWorld6RemoveEP7CEntity"));
        g_worldRemoveRefs     = reinterpret_cast<CWorldAddRemoveFn>(aml->GetSym(gameLib, "_ZN6CWorld31RemoveReferencesToDeletedObjectEP7CEntity"));
        g_isObjectPointerValid = reinterpret_cast<EntityPointerValidFn>(aml->GetSym(gameLib, "_Z31IsObjectPointerValid_NotInWorldP7CObject"));
        g_isVehiclePointerValid = reinterpret_cast<EntityPointerValidFn>(aml->GetSym(gameLib, "_Z32IsVehiclePointerValid_NotInWorldP8CVehicle"));
        g_isPedPointerValid = reinterpret_cast<EntityPointerValidFn>(aml->GetSym(gameLib, "_Z28IsPedPointerValid_NotInWorldP4CPed"));
        g_objectPoolGlobal = reinterpret_cast<void**>(aml->GetSym(gameLib, "_ZN6CPools14ms_pObjectPoolE"));
        g_vehiclePoolGlobal = reinterpret_cast<void**>(aml->GetSym(gameLib, "_ZN6CPools15ms_pVehiclePoolE"));
        g_pedPoolGlobal = reinterpret_cast<void**>(aml->GetSym(gameLib, "_ZN6CPools11ms_pPedPoolE"));
        g_pedIntelligencePoolGlobal = reinterpret_cast<void**>(aml->GetSym(gameLib, "_ZN6CPools23ms_pPedIntelligencePoolE"));
        g_taskPoolGlobal = reinterpret_cast<void**>(aml->GetSym(gameLib, "_ZN6CPools12ms_pTaskPoolE"));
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
        g_updateRwFrame       = reinterpret_cast<UpdateEntityFn>(aml->GetSym(gameLib, "_ZN7CEntity13UpdateRwFrameEv"));
        g_userPause           = reinterpret_cast<volatile uint8_t*>(aml->GetSym(gameLib, "_ZN6CTimer11m_UserPauseE"));
        g_codePause           = reinterpret_cast<volatile uint8_t*>(aml->GetSym(gameLib, "_ZN6CTimer11m_CodePauseE"));

        WriteLog("Symbols: player=%p coors=%p groundZ=%p req=%p reqSpecial=%p load=%p obj=%p car=%p ped=%p add=%p rem=%p remRefs=%p objValid=%p vehValid=%p pedValid=%p objPool=%p vehPool=%p pedPool=%p pedIntelPool=%p taskPool=%p streamInfo=%p matrixRotate=%p updateFrame=%p",
                 reinterpret_cast<void*>(g_findPlayerPed),
                 reinterpret_cast<void*>(g_findPlayerCoors),
                 reinterpret_cast<void*>(g_findGroundZ),
                 reinterpret_cast<void*>(g_requestModel),
                 reinterpret_cast<void*>(g_requestSpecialChar),
                 reinterpret_cast<void*>(g_loadAllModels),
                 reinterpret_cast<void*>(g_cobjectCreate),
                 reinterpret_cast<void*>(g_createCarForScript),
                 reinterpret_cast<void*>(g_populationAddPed),
                 reinterpret_cast<void*>(g_worldAdd),
                 reinterpret_cast<void*>(g_worldRemove),
                 reinterpret_cast<void*>(g_worldRemoveRefs),
                 reinterpret_cast<void*>(g_isObjectPointerValid),
                 reinterpret_cast<void*>(g_isVehiclePointerValid),
                 reinterpret_cast<void*>(g_isPedPointerValid),
                 reinterpret_cast<void*>(g_objectPoolGlobal),
                 reinterpret_cast<void*>(g_vehiclePoolGlobal),
                 reinterpret_cast<void*>(g_pedPoolGlobal),
                 reinterpret_cast<void*>(g_pedIntelligencePoolGlobal),
                 reinterpret_cast<void*>(g_taskPoolGlobal),
                 reinterpret_cast<const void*>(g_streamingInfoArray),
                 reinterpret_cast<void*>(g_matrixSetRotate),
                 reinterpret_cast<void*>(g_updateRwFrame));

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
