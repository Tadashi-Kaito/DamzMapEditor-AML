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
constexpr int kSpecialActorRequestFlags = 0x10; // PRIORITY_REQUEST; ped reference count keeps it resident
constexpr int kSpecialModelIdBase = 290;
constexpr int kSpecialActorSlotCount = 10;
constexpr uint16_t kSpecialActorStreamTimeoutFrames = 900;
// GTA SA Android 2.10 resource table: streamed IFP animation blocks begin at
// model ID 25575 and occupy 180 entries. Keep + prioritize a selected block.
constexpr int32_t kIfpModelIdBase = 25575;
constexpr int32_t kIfpModelBlockCount = 180;
constexpr int kAnimationStreamingRequestFlags = 0x18; // KEEP_IN_MEMORY | PRIORITY_REQUEST
constexpr uint16_t kAnimationLoopedFlag = 0x2u;
constexpr uint16_t kAnimationFinishAutoRemoveFlag = 0x8u;
constexpr size_t kMaxActorAnimationAssociations = 512;
constexpr int kAnimationAssociationGroupCount = 118;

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
    bool pluginOwned = false; // reusable after our last ped using this slot is deleted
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
// CAnimBlock on GTA SA Android 2.10: loaded is the byte at offset 0x10.
// Read this engine-owned state rather than guessing that the streaming-info
// table exposed through a global pointer is the same table used by the engine.
struct ActorAnimationBlockLayout64 {
    char name[16];
    uint8_t loaded;
    uint8_t reserved0;
    int16_t numRefs;
    int32_t animIndex;
    int32_t numAnims;
    int32_t firstAssocGroup;
};
// ARM64 CAnimBlendHierarchy layout: the IFP block owns the animation range;
// GetAnimation(name, block) returns an entry from this array.
struct ActorAnimationHierarchyLayout64 {
    uint32_t hashKey;
    uint32_t padding0;
    void* sequences;
    uint16_t sequenceCount;
    uint8_t runningCompressed;
    uint8_t padding1;
    int32_t animationBlockId;
    float totalTime;
    int32_t field14;
};
static_assert(offsetof(ActorAnimationHierarchyLayout64, sequences) == 0x08,
              "Unexpected ARM64 CAnimBlendHierarchy sequence pointer offset");
static_assert(offsetof(ActorAnimationHierarchyLayout64, sequenceCount) == 0x10,
              "Unexpected ARM64 CAnimBlendHierarchy sequence count offset");
static_assert(offsetof(ActorAnimationHierarchyLayout64, animationBlockId) == 0x14,
              "Unexpected ARM64 CAnimBlendHierarchy block id offset");
static_assert(sizeof(ActorAnimationHierarchyLayout64) == 0x20,
              "Unexpected ARM64 CAnimBlendHierarchy size");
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
static_assert(offsetof(ActorAnimationBlockLayout64, loaded) == 16, "Unexpected CAnimBlock loaded offset");
static_assert(offsetof(ActorAnimationBlockLayout64, animIndex) == 20, "Unexpected CAnimBlock animIndex offset");
static_assert(sizeof(ActorAnimationBlockLayout64) == 32, "Unexpected ARM64 CAnimBlock size");
static_assert(sizeof(MatrixLayout) == 80, "Unexpected ARM64 CMatrix size");
constexpr size_t kCObjectScaleOffset = 0x1C0; // CObject::m_fScale in GTA SA Android ARM64 2.10
constexpr uint64_t kEntityBackfaceCulledMask = 1ULL << 27; // CEntity::m_bBackfaceCulled, flags bit 27
constexpr uint64_t kEntityVisibleMask = 1ULL << 7; // CEntity::m_bIsVisible; CreateRwObject returns early when unset.
constexpr uint8_t kPedCreatedByMission = 2; // ePedCreatedBy::PED_MISSION; keep editor actors out of population cleanup.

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
using SetPedCreatedByFn     = void (*)(void*, uint8_t);
using CWorldAddRemoveFn     = void (*)(void*);
using EntityPointerValidFn  = bool (*)(void*);
using DeleteEntityFn        = void (*)(void*);
using MatrixSetRotateFn     = void (*)(void*, float, float, float);
using SetPlaceableOrientationFn = void (*)(void*, float, float, float);
using AllocatePlaceableMatrixFn = void (*)(void*);
using UpdateEntityFn        = void (*)(void*);
using AddActorAnimationFn   = void* (*)(void*, int32_t, int32_t);
using AnimBlockRefFn = void (*)(int32_t);
using GetAnimationBlockNameFn = const char* (*)(int32_t);
using GetAnimationBlockIndexFn = int32_t (*)(const char*);
using GetAnimationBlockFn = void* (*)(const char*);
using GetActorAnimationHierarchyFn = void* (*)(const char*, const void*);
using BlendActorAnimationHierarchyFn = void* (*)(void*, void*, int32_t, float);
using IsObjectInCdImageFn = bool (*)(int32_t);
using GetActorAnimationAssociationByNameFn = void* (*)(int32_t, const char*);
using PlaceMarkerConeFn     = void (*)(uint64_t, Vec3&, float, uint8_t, uint8_t, uint8_t, uint8_t, uint16_t, float, int16_t, uint8_t);
using BlendActorAnimationFn = void* (*)(void*, int32_t, int32_t, float);
using FirstActorAnimationAssociationFn = void* (*)(void*);
using NextActorAnimationAssociationFn = void* (*)(void*);
using SetActorAnimationBlendFn = void (*)(void*, float, float);

// ARM64 GTA SA 2.10 CAnimBlendAssociation layout. The two linked-list
// pointers expand RwLLLink to 16 bytes; the loop bit is m_nFlags bit 1.
struct ActorAnimationAssociationLayout64 {
    void* vtable;
    void* linkNext;
    void* linkPrevious;
    uint16_t numBlendNodes;
    int16_t animGroup;
    void* nodeArray;
    void* hierarchy;
    float blendAmount;
    float blendDelta;
    float currentTime;
    float speed;
    float timeStep;
    int16_t animationId;
    uint16_t flags;
};

static_assert(offsetof(ActorAnimationAssociationLayout64, flags) == 0x46,
              "Unexpected ARM64 CAnimBlendAssociation flags offset");

// ARM64 CAnimBlendStaticAssociation metadata used to translate an open.mp
// library/name pair into the native association group and global AnimationId.
// This is a different layout from the running CAnimBlendAssociation above.
struct ActorAnimationStaticAssociationLayout64 {
    void* vtable;
    uint16_t numBlendNodes;
    int16_t animationId;
    int16_t groupId;
    uint16_t flags;
    void* blendSequences;
    void* hierarchy;
};
static_assert(offsetof(ActorAnimationStaticAssociationLayout64, animationId) == 0x0A,
              "Unexpected ARM64 CAnimBlendStaticAssociation animation-id offset");
static_assert(offsetof(ActorAnimationStaticAssociationLayout64, groupId) == 0x0C,
              "Unexpected ARM64 CAnimBlendStaticAssociation group-id offset");
static_assert(offsetof(ActorAnimationStaticAssociationLayout64, flags) == 0x0E,
              "Unexpected ARM64 CAnimBlendStaticAssociation flags offset");
static_assert(offsetof(ActorAnimationStaticAssociationLayout64, hierarchy) == 0x18,
              "Unexpected ARM64 CAnimBlendStaticAssociation hierarchy offset");


// ARM64 GTA SA 2.10 CAnimBlendClumpData layout. The 16-byte association
// list is followed by the frame count, an aligned ped-position pointer,
// and then the actual AnimBlendFrameData array pointer.
struct ActorAnimationClumpDataLayout64 {
    void* associationListNext;
    void* associationListPrevious;
    uint32_t frameCount;
    uint32_t padding;
    void* pedPosition;
    void* frameData;
};
static_assert(offsetof(ActorAnimationClumpDataLayout64, frameCount) == 0x10,
              "Unexpected ARM64 CAnimBlendClumpData frame-count offset");
static_assert(offsetof(ActorAnimationClumpDataLayout64, pedPosition) == 0x18,
              "Unexpected ARM64 CAnimBlendClumpData ped-position offset");
static_assert(offsetof(ActorAnimationClumpDataLayout64, frameData) == 0x20,
              "Unexpected ARM64 CAnimBlendClumpData frame-array offset");

// ARM64 AnimBlendFrameData: flags, vector offset, IFrame pointer, node ID.
struct ActorAnimationFrameDataLayout64 {
    uint32_t flags;
    float offsetX;
    float offsetY;
    float offsetZ;
    void* frame;
    uint32_t nodeId;
    uint32_t padding;
};
static_assert(offsetof(ActorAnimationFrameDataLayout64, frame) == 0x10,
              "Unexpected ARM64 AnimBlendFrameData frame offset");
static_assert(offsetof(ActorAnimationFrameDataLayout64, nodeId) == 0x18,
              "Unexpected ARM64 AnimBlendFrameData node-id offset");
static_assert(sizeof(ActorAnimationFrameDataLayout64) == 0x20,
              "Unexpected ARM64 AnimBlendFrameData size");

using RenderEntityFn         = void (*)(void*);
using EntityGetOnScreenFn    = bool (*)(void*);

static EditorState g_state;
static EntityCatalog g_catalog;
static EditorUiCallbacks g_callbacks;
static std::mutex g_stateMutex;
static std::mutex g_touchMutex;
static std::mutex g_worldCmdMutex;
static std::vector<QueuedTouch> g_touchQueue;
static std::deque<WorldCommand> g_worldCmdQueue;
static std::unordered_map<EntityKey, LiveEntity, EntityKeyHash> g_liveEntities;
struct AppliedActorAnimation {
    void* entity = nullptr;
    uint64_t revision = 0;
    void* association = nullptr;
    int32_t groupId = -1;
    int32_t animationId = -1;
    void* hierarchy = nullptr;
    bool owned = false;
    float lastCurrentTime = 0.0f;
    uint64_t lastProgressFrame = 0;
    uint64_t lastAuditFrame = 0;
    bool playbackSampleInitialized = false;
    bool playbackStallLogged = false;
    bool playbackFadeLogged = false;
    bool playbackFinishedLogged = false;
};
struct OwnedActorAnimationAssociation {
    void* association = nullptr;
    int32_t groupId = -1;
    int32_t animationId = -1;
};
static std::unordered_map<EntityKey, AppliedActorAnimation, EntityKeyHash> g_appliedActorAnimations;
// Keep provenance for DAMZ-created associations while GTA is fading them out.
// BlendAnimation may return the same still-linked association on the next apply.
static std::unordered_map<void*, std::vector<OwnedActorAnimationAssociation>>
    g_ownedActorAnimationAssociations;
static std::unordered_map<EntityKey, AppliedActorAnimation, EntityKeyHash> g_reportedActorAnimationIssues;
struct ActorAnimationRemovalLock {
    void* entity = nullptr;
    Vec3 position {};
    int64_t expiresAtMs = 0;
};
static std::unordered_map<EntityKey, ActorAnimationRemovalLock, EntityKeyHash>
    g_actorAnimationRemovalLocks;
// Avoid repeating the informational log while an IFP block streams in.
static std::unordered_map<int32_t, uint64_t> g_requestedActorAnimationBlocks;
static uint64_t g_actorAnimationAuditFrame = 0;
struct AppliedActorRotation { void* entity = nullptr; Vec3 rotation {}; };
static std::unordered_map<EntityKey, AppliedActorRotation, EntityKeyHash> g_appliedActorRotations;
static bool g_selectionMarkerVisible = false;
static Vec3 g_lastSelectionMarkerPosition {};
static std::array<SpecialActorSlotState, kSpecialActorSlotCount> g_specialActorSlots {};
static std::mutex g_specialActorSlotMutex;
static std::string g_logPath;
static bool g_logSessionStarted = false;

static void* g_origEglSwapBuffers = nullptr;
static void* g_origGameProcess = nullptr;
static void* g_origTouchEvent = nullptr;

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
static SetPedCreatedByFn     g_setPedCreatedBy = nullptr;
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
static uintptr_t g_clumpOffsetSymbolAddress = 0;
static MatrixSetRotateFn     g_matrixSetRotate = nullptr;
static SetPlaceableOrientationFn g_setPlaceableOrientation = nullptr;
static AllocatePlaceableMatrixFn g_allocatePlaceableMatrix = nullptr;
static UpdateEntityFn        g_updateRwFrame = nullptr;
static PlaceMarkerConeFn     g_placeMarkerCone = nullptr;
static BlendActorAnimationFn g_blendActorAnimation = nullptr;
static FirstActorAnimationAssociationFn g_getFirstActorAnimation = nullptr;
static NextActorAnimationAssociationFn g_getNextActorAnimation = nullptr;
static SetActorAnimationBlendFn g_setActorAnimationBlend = nullptr;
static AddActorAnimationFn   g_addActorAnimation = nullptr;
static GetAnimationBlockNameFn g_getAnimationBlockName = nullptr;
static GetAnimationBlockIndexFn g_getAnimationBlockIndex = nullptr;
static GetAnimationBlockFn g_getAnimationBlock = nullptr;
static GetActorAnimationHierarchyFn g_getActorAnimationHierarchy = nullptr;
static BlendActorAnimationHierarchyFn g_blendActorAnimationHierarchy = nullptr;
static IsObjectInCdImageFn g_isObjectInCdImage = nullptr;
static GetActorAnimationAssociationByNameFn g_getActorAnimationAssociationByName = nullptr;
static AnimBlockRefFn g_addAnimBlockRef = nullptr;
static AnimBlockRefFn g_removeAnimBlockRef = nullptr;
static std::unordered_map<void*, std::vector<int32_t>> g_actorAnimationBlockRefs;
static void*                   g_origPedRender = nullptr;
static void*                   g_origEntityRender = nullptr;
static EntityGetOnScreenFn    g_getEntityOnScreen = nullptr;
static std::unordered_map<void*, uint8_t> g_actorRenderTrace;
static uint64_t g_actorAuditFrame = 0;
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

static bool IsSpecialActorModelId(int32_t modelId) {
    if (modelId == 1 || modelId == 2 ||
        (modelId >= kSpecialModelIdBase &&
         modelId < kSpecialModelIdBase + kSpecialActorSlotCount)) {
        return true;
    }
    for (const CatalogEntry& item : g_catalog.All()) {
        if (item.type == EntityType::Actor && item.modelId == modelId &&
            (item.source == "sa_stock" || item.source == "sa_special") &&
            IsSpecialActorModelName(item.modelName)) {
            return true;
        }
    }
    return false;
}

static int ReserveSpecialActorSlot(int32_t sourceModelId,
                                   const StreamingInfoLayout* streamingInfo,
                                   int preferredSlot = -1) {
    std::lock_guard<std::mutex> lock(g_specialActorSlotMutex);
    for (int slot = 0; slot < kSpecialActorSlotCount; ++slot) {
        auto& state = g_specialActorSlots[static_cast<size_t>(slot)];
        if (state.referenceCount > 0 && state.sourceModelId == sourceModelId) {
            ++state.referenceCount;
            return slot;
        }
    }
    if (!streamingInfo) return -1;

    const auto canClaim = [&](int slot) {
        if (slot < 0 || slot >= kSpecialActorSlotCount) return false;
        const auto& state = g_specialActorSlots[static_cast<size_t>(slot)];
        const auto& gameSlot = streamingInfo[kSpecialModelIdBase + slot];
        return state.referenceCount == 0 &&
               (state.pluginOwned || gameSlot.status == 0) &&
               (gameSlot.flags & 0x06u) == 0;
    };
    const auto claim = [&](int slot) {
        auto& state = g_specialActorSlots[static_cast<size_t>(slot)];
        state.sourceModelId = sourceModelId;
        state.referenceCount = 1;
        state.pluginOwned = true;
        return slot;
    };

    // A special preview can recycle its own temporary slot after its previous
    // ped has been removed. This prevents a long browsing session from
    // consuming all ten slots even though only one preview actor is active.
    if (canClaim(preferredSlot)) return claim(preferredSlot);

    for (int slot = 0; slot < kSpecialActorSlotCount; ++slot) {
        if (canClaim(slot)) return claim(slot);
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

static bool HoldActorAnimationBlock(void* actor, int32_t blockIndex) {
    if (!actor || blockIndex < 0 || blockIndex >= kIfpModelBlockCount) return false;

    // The base ped.ifp is loaded during CAnimManager initialization and stays
    // resident for the game session. Other IFP blocks need a manager reference
    // while any DAMZ actor can still own an association from that block.
    if (blockIndex == 0) return true;

    // Match the engine's StreamAnimBlock lifecycle: request through CStreaming,
    // wait until the IFP model status is loaded, then AddAnimBlockRef. If either
    // ref API is unavailable on this game build, retain the KEEP_IN_MEMORY
    // request policy instead of calling a partially available ref pair.
    if (!g_addAnimBlockRef || !g_removeAnimBlockRef) {
        static bool loggedMissingAnimBlockRef = false;
        if (!loggedMissingAnimBlockRef) {
            WriteLog("WARN: CAnimManager animation-block ref pair unavailable (add=%p remove=%p); relying on KEEP_IN_MEMORY streaming requests.",
                     reinterpret_cast<void*>(g_addAnimBlockRef),
                     reinterpret_cast<void*>(g_removeAnimBlockRef));
            loggedMissingAnimBlockRef = true;
        }
        return true;
    }

    auto& heldBlocks = g_actorAnimationBlockRefs[actor];
    if (std::find(heldBlocks.begin(), heldBlocks.end(), blockIndex) != heldBlocks.end())
        return true;

    g_addAnimBlockRef(blockIndex);
    heldBlocks.push_back(blockIndex);
    WriteLog("Pinned actor IFP block=%d actor=%p refCount=1-per-actor.", blockIndex, actor);
    return true;
}

static void ReleaseActorAnimationBlockRefs(void* actor) {
    if (!actor) return;
    const auto held = g_actorAnimationBlockRefs.find(actor);
    if (held == g_actorAnimationBlockRefs.end()) return;

    if (g_removeAnimBlockRef) {
        for (const int32_t blockIndex : held->second) {
            if (blockIndex > 0 && blockIndex < kIfpModelBlockCount)
                g_removeAnimBlockRef(blockIndex);
        }
        WriteLog("Released %zu actor IFP block reference(s) actor=%p.",
                 held->second.size(), actor);
    } else {
        // This should not occur because PinActorAnimationBlock requires both
        // APIs, but avoid dereferencing an unavailable function if symbols change.
        WriteLog("WARN: cannot release actor IFP references; RemoveAnimBlockRef unavailable actor=%p.",
                 actor);
    }
    g_actorAnimationBlockRefs.erase(held);
}

static void ForgetActorAnimationTracking(void* actor) {
    if (!actor) return;
    g_ownedActorAnimationAssociations.erase(actor);
    for (auto it = g_appliedActorAnimations.begin(); it != g_appliedActorAnimations.end();) {
        if (it->second.entity == actor) it = g_appliedActorAnimations.erase(it);
        else ++it;
    }
    for (auto it = g_reportedActorAnimationIssues.begin();
         it != g_reportedActorAnimationIssues.end();) {
        if (it->second.entity == actor) it = g_reportedActorAnimationIssues.erase(it);
        else ++it;
    }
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
        if (live.type == EntityType::Actor) {
            g_actorRenderTrace.erase(live.ptr);
            ForgetActorAnimationTracking(live.ptr);
            ReleaseActorAnimationBlockRefs(live.ptr);
        }
        releaseSpecialSlot();
        return true;
    }

    // Pool slots can be reused after the game removes an entity externally.
    // Match the model ID and stable per-entity random seed before touching the
    // pointer, so a reused pool slot is not deleted by this editor.
    const auto* entityPrefix = static_cast<const EntityPrefixLayout*>(live.ptr);
    if (entityPrefix->modelIndex != live.modelId ||
        entityPrefix->randomSeed != live.randomSeed) {
        if (live.type == EntityType::Actor) {
            g_actorRenderTrace.erase(live.ptr);
            ForgetActorAnimationTracking(live.ptr);
            ReleaseActorAnimationBlockRefs(live.ptr);
        }
        releaseSpecialSlot();
        return true;
    }

    if (!g_worldRemove || !g_worldRemoveRefs) return false;
    void** vtable = *reinterpret_cast<void***>(live.ptr);
    if (!vtable || !vtable[1]) return false;

    g_worldRemove(live.ptr);
    g_worldRemoveRefs(live.ptr);
    if (live.type == EntityType::Actor) g_actorRenderTrace.erase(live.ptr);
    // Itanium ABI virtual deleting destructor (vtable slot 1) dispatches to
    // the concrete CObject/CVehicle/CPed destructor and frees its GTA pool slot.
    reinterpret_cast<DeleteEntityFn>(vtable[1])(live.ptr);
    if (live.type == EntityType::Actor) {
        ForgetActorAnimationTracking(live.ptr);
        ReleaseActorAnimationBlockRefs(live.ptr);
    }
    releaseSpecialSlot();
    return true;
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
            bool specialActor = c.type == EntityType::Actor &&
                                IsSpecialActorModelId(c.modelId);
            std::string specialActorName;
            if (c.type == EntityType::Actor) {
                for (const CatalogEntry& item : g_catalog.All()) {
                    if (item.type != EntityType::Actor || item.modelId != c.modelId ||
                        (item.source != "sa_stock" && item.source != "sa_special")) continue;
                    if (IsSpecialActorModelName(item.modelName)) {
                        specialActor = true;
                        specialActorName = item.modelName;
                    } else if (specialActor) {
                        specialActorName = item.modelName;
                    }
                    break;
                }
            }
            const bool modelIdValid = c.modelId >= 0 && c.modelId < 20000;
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
                (c.type == EntityType::Actor && g_populationAddPed && g_setPedCreatedBy);
            if (!streamingHooksReady || !specialActorDataReady || !typeHooksReady) {
                const char* reason = !streamingHooksReady
                    ? "hook RequestModel/LoadAllRequestedModels tidak tersedia atau model ID tidak valid"
                    : (!specialActorDataReady ? "nama model special actor tidak tersedia"
                       : (c.type == EntityType::Object ? "hook CObject::Create/CWorld::Add tidak lengkap"
                          : (c.type == EntityType::Vehicle ? "hook CCarCtrl::CreateCarForScript tidak tersedia"
                                                           : "hook CPopulation::AddPed/CPed::SetCharCreatedBy tidak tersedia")));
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
                    int preferredSlot = -1;
                    const auto previous = g_liveEntities.find(packed);
                    if (previous != g_liveEntities.end() &&
                        previous->second.type == EntityType::Actor &&
                        previous->second.specialSlot >= 0) {
                        const int candidateSlot = previous->second.specialSlot;
                        bool canRecyclePrevious = false;
                        {
                            std::lock_guard<std::mutex> slotLock(g_specialActorSlotMutex);
                            const auto& slotState =
                                g_specialActorSlots[static_cast<size_t>(candidateSlot)];
                            canRecyclePrevious = slotState.pluginOwned &&
                                slotState.referenceCount == 1 &&
                                slotState.sourceModelId != c.modelId;
                        }
                        if (canRecyclePrevious) {
                            const LiveEntity previousLive = previous->second;
                            if (DestroyGameEntity(previousLive)) {
                                g_liveEntities.erase(previous);
                                g_appliedActorAnimations.erase(packed);
                                g_reportedActorAnimationIssues.erase(packed);
                                g_appliedActorRotations.erase(packed);
                                {
                                    std::lock_guard<std::mutex> stateLock(g_stateMutex);
                                    for (MapEntity& entity : g_state.entities) {
                                        if (entity.key == c.key) {
                                            entity.gameEntity = nullptr;
                                            entity.liveModelId = -1;
                                            break;
                                        }
                                    }
                                }
                                preferredSlot = candidateSlot;
                                WriteLog("ACTOR_STAGE recycled special slot=%d from effectiveModel=%d for sourceModel=%d.",
                                         candidateSlot, previousLive.modelId, c.modelId);
                            } else {
                                WriteLog("ACTOR_STAGE could not recycle previous special slot=%d; retaining the current actor.",
                                         candidateSlot);
                            }
                        }
                    }
                    c.specialSlot = static_cast<int8_t>(
                        ReserveSpecialActorSlot(c.modelId, g_streamingInfoArray, preferredSlot));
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
                    const StreamingInfoLayout& modelStreamingInfo = g_streamingInfoArray[c.modelId];
                    WriteLog("MODEL_STAGE request-preflight type=%d model=%d info=%p status=%u flags=0x%x image=%u cdPos=%u cdSize=%u.",
                             static_cast<int>(c.type), c.modelId,
                             static_cast<const void*>(&modelStreamingInfo),
                             static_cast<unsigned>(modelStreamingInfo.status),
                             static_cast<unsigned>(modelStreamingInfo.flags),
                             static_cast<unsigned>(modelStreamingInfo.image),
                             static_cast<unsigned>(modelStreamingInfo.cdPosn),
                             static_cast<unsigned>(modelStreamingInfo.cdSize));
                    if (modelStreamingInfo.status == 1) {
                        // A model already resident in the game needs no new
                        // RequestModel call. Mark the command requested and let
                        // the normal resident check continue to entity creation.
                        c.modelRequestIssued = true;
                        WriteLog("MODEL_STAGE already-resident; skipped RequestModel type=%d model=%d.",
                                 static_cast<int>(c.type), c.modelId);
                    } else if (modelStreamingInfo.cdSize == 0) {
                        // A non-resident ordinary model without a CD directory
                        // entry cannot be streamed safely. In particular, don't
                        // pass a broken low-ID catalog entry into CStreaming.
                        WriteLog("MODEL_STAGE blocked missing-CD-entry type=%d model=%d status=%u image=%u cdPos=%u cdSize=0.",
                                 static_cast<int>(c.type), c.modelId,
                                 static_cast<unsigned>(modelStreamingInfo.status),
                                 static_cast<unsigned>(modelStreamingInfo.image),
                                 static_cast<unsigned>(modelStreamingInfo.cdPosn));
                        std::lock_guard<std::mutex> stateLock(g_stateMutex);
                        if (g_state.hasSelection && g_state.selectedKey == c.key)
                            g_state.modelWorldSpawned = false;
                        g_state.lastStatus = "Data streaming model tidak tersedia (CD entry kosong).";
                        continue;
                    } else {
                        WriteLog("MODEL_STAGE before-RequestModel type=%d model=%d info=%p status=%u flags=0x%x image=%u cdPos=%u cdSize=%u.",
                                 static_cast<int>(c.type), c.modelId,
                                 static_cast<const void*>(&modelStreamingInfo),
                                 static_cast<unsigned>(modelStreamingInfo.status),
                                 static_cast<unsigned>(modelStreamingInfo.flags),
                                 static_cast<unsigned>(modelStreamingInfo.image),
                                 static_cast<unsigned>(modelStreamingInfo.cdPosn),
                                 static_cast<unsigned>(modelStreamingInfo.cdSize));
                        g_requestModel(c.modelId, kStreamingRequestFlags);
                        c.modelRequestIssued = true;
                        const StreamingInfoLayout& requestedInfo = g_streamingInfoArray[c.modelId];
                        WriteLog("MODEL_STAGE after-RequestModel type=%d model=%d status=%u flags=0x%x image=%u cdPos=%u cdSize=%u.",
                                 static_cast<int>(c.type), c.modelId,
                                 static_cast<unsigned>(requestedInfo.status),
                                 static_cast<unsigned>(requestedInfo.flags),
                                 static_cast<unsigned>(requestedInfo.image),
                                 static_cast<unsigned>(requestedInfo.cdPosn),
                                 static_cast<unsigned>(requestedInfo.cdSize));
                    }
                    const StreamingInfoLayout& queuedInfo = g_streamingInfoArray[c.modelId];
                    WriteLog("MODEL_STAGE request-state type=%d model=%d flags=0x%x status=%u cdSize=%u.",
                             static_cast<int>(c.type), c.modelId, kStreamingRequestFlags,
                             static_cast<unsigned>(queuedInfo.status),
                             static_cast<unsigned>(queuedInfo.cdSize));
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
                            g_state.lastStatus = "Model gagal dimuat oleh streaming GTA; coba model lain.";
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
                    WriteLog("MODEL_STAGE resident type=%d model=%d streamStatus=%u attempts=%u.",
                             static_cast<int>(c.type), c.modelId,
                             static_cast<unsigned>(g_streamingInfoArray[c.modelId].status),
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
                        // AddPed creates a PED_GAME ped by default. Editor-owned actors must be
                        // mission-created so CPopulation does not cull them as ambient population.
                        // CPopulation::AddPed already inserts the ped into CWorld; do not add it twice.
                        g_setPedCreatedBy(gameEnt, kPedCreatedByMission);
                        WriteLog("ACTOR_STAGE marked mission-owned sourceModel=%d effectiveModel=%d createdBy=PED_MISSION(%u).",
                                 c.modelId, effectiveModelId,
                                 static_cast<unsigned>(kPedCreatedByMission));
                        auto* actorPrefix = static_cast<EntityPrefixLayout*>(gameEnt);
                        const uint64_t flagsBeforeRenderFix = actorPrefix->flags;
                        actorPrefix->flags |= kEntityVisibleMask;
                        if (!actorPrefix->rwObject) {
                            // CEntity::CreateRwObject exits when the visible bit is
                            // clear. AddPed normally creates the clump itself, but
                            // some mobile builds return the ped before that happens.
                            void** actorVtable = *reinterpret_cast<void***>(gameEnt);
                            if (actorVtable && actorVtable[8]) {
                                reinterpret_cast<CreateRwObjectFn>(actorVtable[8])(gameEnt);
                            }
                        }
                        WriteLog("ACTOR_STAGE render-state sourceModel=%d effectiveModel=%d visibleBefore=%d visibleAfter=%d flagsBefore=0x%llx flagsAfter=0x%llx rwObject=%p modelIndex=%d.",
                                 c.modelId, effectiveModelId,
                                 (flagsBeforeRenderFix & kEntityVisibleMask) ? 1 : 0,
                                 (actorPrefix->flags & kEntityVisibleMask) ? 1 : 0,
                                 static_cast<unsigned long long>(flagsBeforeRenderFix),
                                 static_cast<unsigned long long>(actorPrefix->flags),
                                 actorPrefix->rwObject,
                                 static_cast<int>(actorPrefix->modelIndex));
                        if (!actorPrefix->rwObject) {
                            WriteLog("WARN: actor model has no RenderWare clump after AddPed/CreateRwObject (sourceModel=%d effectiveModel=%d).",
                                     c.modelId, effectiveModelId);
                        }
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
                    g_appliedActorAnimations.erase(packed);
                    g_reportedActorAnimationIssues.erase(packed);
                    g_appliedActorRotations.erase(packed);
                }
                g_liveEntities[packed] = replacement;
                if (c.type == EntityType::Actor) g_actorRenderTrace[gameEnt] = 0;
                std::lock_guard<std::mutex> lock(g_stateMutex);
                for (MapEntity& e : g_state.entities) {
                    if (e.key == c.key) {
                        e.gameEntity = gameEnt;
                        e.liveModelId = c.modelId;
                        e.liveType = c.type;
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
                g_appliedActorAnimations.erase(packed);
                g_reportedActorAnimationIssues.erase(packed);
                g_appliedActorRotations.erase(packed);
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
        if (!selected->gameEntity || selected->liveType != chosen.type ||
            selected->liveModelId != chosen.modelId) {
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

    g_callbacks.onApplyActorAnimation = [](const EntityKey& key, const char* dict,
                                           const char* name, bool loop) {
        if (!g_state.hasSelection || !(g_state.selectedKey == key)) return;
        MapEntity* selected = FindSelectedEntity();
        if (!selected || selected->type != EntityType::Actor || !dict || !name) {
            g_state.lastStatus = "Pilih aktor terlebih dahulu untuk menerapkan animasi.";
            return;
        }
        selected->anim.dict = dict;
        selected->anim.name = name;
        selected->anim.loop = loop;
        selected->anim.removeRequested = false;
        ++selected->anim.revision;
        if (selected->anim.revision == 0) selected->anim.revision = 1;
        SetSlotFlag(g_state.dirtySlots, selected->key.ownerSlot, true);
        g_state.lastStatus = "Animasi aktor masuk antrean: " + selected->anim.name;
        WriteLog("Queued stock actor animation %s loop=%d for (S%d:#%llu).",
                 selected->anim.name.c_str(), loop ? 1 : 0, key.ownerSlot,
                 static_cast<unsigned long long>(key.uid));
    };

    g_callbacks.onRemoveActorAnimation = [](const EntityKey& key) {
        if (!g_state.hasSelection || !(g_state.selectedKey == key)) return;
        MapEntity* selected = FindSelectedEntity();
        if (!selected || selected->type != EntityType::Actor ||
            selected->anim.name.empty() || selected->anim.removeRequested) return;
        selected->anim.removeRequested = true;
        ++selected->anim.revision;
        if (selected->anim.revision == 0) selected->anim.revision = 1;
        SetSlotFlag(g_state.dirtySlots, selected->key.ownerSlot, true);
        g_state.lastStatus = "Menghapus animasi aktor...";
        WriteLog("Queued actor animation removal for (S%d:#%llu).",
                 key.ownerSlot, static_cast<unsigned long long>(key.uid));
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

static void UpdateSelectionMarker() {
    if (!g_placeMarkerCone) return;

    constexpr uint64_t kSelectionMarkerId = 0x444D5A4DULL; // "DMZM", stable marker identity
    Vec3 markerPos {};
    bool visible = false;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_state.hasSelection) {
            const auto selected = std::find_if(g_state.entities.begin(), g_state.entities.end(),
                [](const MapEntity& entity) { return entity.key == g_state.selectedKey; });
            if (selected != g_state.entities.end() && selected->gameEntity) {
                markerPos = selected->pos;
                float lift = 0.95f;
                if (selected->type == EntityType::Actor) lift = 1.15f;
                else if (selected->type == EntityType::Vehicle) lift = 1.55f;
                else lift = std::clamp(0.70f + selected->axisScale.z * selected->scale * 0.35f,
                                       0.75f, 4.0f);
                markerPos.z += lift;
                visible = true;
            }
        }
    }

    if (visible) {
        g_placeMarkerCone(kSelectionMarkerId, markerPos, 0.48f,
                          55, 220, 255, 235, 900, 0.35f, 0, 0);
        g_lastSelectionMarkerPosition = markerPos;
        g_selectionMarkerVisible = true;
    } else if (g_selectionMarkerVisible) {
        g_placeMarkerCone(kSelectionMarkerId, g_lastSelectionMarkerPosition, 0.48f,
                          55, 220, 255, 0, 900, 0.35f, 0, 0);
        g_selectionMarkerVisible = false;
    }
}

static std::vector<void*> SnapshotActorAnimationAssociations(void* clump) {
    std::vector<void*> associations;
    if (!clump || !g_getFirstActorAnimation || !g_getNextActorAnimation) return associations;

    void* association = g_getFirstActorAnimation(clump);
    for (size_t count = 0; association && count < kMaxActorAnimationAssociations; ++count) {
        associations.push_back(association);
        association = g_getNextActorAnimation(association);
    }
    return associations;
}

// Read-only validation of the Android 2.10 ARM64 RpAnimBlend clump plugin.
// CAnimManager::BlendAnimation assumes this plugin data has already been initialized.
// The game export RpAnimBlendClumpIsInitialized is not available on this build, so
// validate its published ClumpOffset slot and the known ARM64 data header instead.
static bool IsReadableRange(const void* pointer, size_t size) {
    if (!pointer || size == 0) return false;
    const uintptr_t taggedAddress = reinterpret_cast<uintptr_t>(pointer);
    const uintptr_t address = taggedAddress & static_cast<uintptr_t>(0x00FFFFFFFFFFFFFFULL);
    if (!address || address > UINTPTR_MAX - size) return false;
    const uintptr_t rangeEnd = address + size;

    FILE* maps = fopen("/proc/self/maps", "r");
    if (!maps) return false;

    bool readable = false;
    char line[512];
    while (fgets(line, sizeof(line), maps)) {
        unsigned long long start = 0, end = 0;
        char permissions[5] = {};
        if (sscanf(line, "%llx-%llx %4s", &start, &end, permissions) == 3 &&
            permissions[0] == 'r' &&
            address >= static_cast<uintptr_t>(start) &&
            rangeEnd <= static_cast<uintptr_t>(end)) {
            readable = true;
            break;
        }
    }
    fclose(maps);
    return readable;
}

static bool SafeReadMemory(void* destination, const void* source, size_t size) {
    if (!destination || !IsReadableRange(source, size)) return false;
    memcpy(destination, source, size);
    return true;
}

// Failure stages are logged numerically so a device log can distinguish an
// unsupported RenderWare object from an uninitialized animation plugin:
// 1=bad clump pointer, 2=not rpCLUMP, 3=ClumpOffset missing, 4=bad offset,
// 5=animation plugin data missing, 6=frame count unreadable, 7=bad frame count,
// 8=frame array missing/unreadable.
static bool IsActorAnimationClumpReady(void* clump, int32_t* frameCountOut,
                                       int* failureStageOut) {
    if (frameCountOut) *frameCountOut = -1;
    if (failureStageOut) *failureStageOut = 0;

    uint8_t rwType = 0xFF;
    if (!SafeReadMemory(&rwType, clump, sizeof(rwType))) {
        if (failureStageOut) *failureStageOut = 1;
        return false;
    }
    if (rwType != 2) {
        if (failureStageOut) *failureStageOut = 2;
        return false;
    }

    int32_t clumpOffset = -1;
    if (!g_clumpOffsetSymbolAddress ||
        !SafeReadMemory(&clumpOffset,
                        reinterpret_cast<const void*>(g_clumpOffsetSymbolAddress),
                        sizeof(clumpOffset))) {
        if (failureStageOut) *failureStageOut = 3;
        return false;
    }
    if (clumpOffset < 0 || clumpOffset > 0x100000) {
        if (failureStageOut) *failureStageOut = 4;
        return false;
    }

    const uintptr_t clumpAddress =
        reinterpret_cast<uintptr_t>(clump) & static_cast<uintptr_t>(0x00FFFFFFFFFFFFFFULL);
    if (!clumpAddress || clumpAddress > UINTPTR_MAX -
            static_cast<uintptr_t>(clumpOffset) - sizeof(void*)) {
        if (failureStageOut) *failureStageOut = 4;
        return false;
    }

    void* blendData = nullptr;
    const void* pluginSlot =
        reinterpret_cast<const void*>(clumpAddress + static_cast<uintptr_t>(clumpOffset));
    if (!SafeReadMemory(&blendData, pluginSlot, sizeof(blendData)) || !blendData) {
        if (failureStageOut) *failureStageOut = 5;
        return false;
    }

    const uintptr_t dataAddress =
        reinterpret_cast<uintptr_t>(blendData) & static_cast<uintptr_t>(0x00FFFFFFFFFFFFFFULL);
    if (!dataAddress || dataAddress > UINTPTR_MAX - 32u) {
        if (failureStageOut) *failureStageOut = 6;
        return false;
    }

    // CAnimBlendClumpData ARM64 header: 16-byte association list, int32 frame
    // count at +16, padding, CVector* ped position at +24, and the actual
    // AnimBlendFrameData* array at +32. Do not mistake ped position for frames.
    int32_t frameCount = -1;
    if (!SafeReadMemory(&frameCount,
                        reinterpret_cast<const void*>(dataAddress + 16u),
                        sizeof(frameCount))) {
        if (failureStageOut) *failureStageOut = 6;
        return false;
    }
    if (frameCount <= 0 || frameCount > 256) {
        if (failureStageOut) *failureStageOut = 7;
        return false;
    }

    void* frameArray = nullptr;
    if (!SafeReadMemory(&frameArray,
                        reinterpret_cast<const void*>(dataAddress + 32u),
                        sizeof(frameArray)) ||
        !frameArray) {
        if (failureStageOut) *failureStageOut = 8;
        return false;
    }

    const uintptr_t frameArrayAddress =
        reinterpret_cast<uintptr_t>(frameArray) & static_cast<uintptr_t>(0x00FFFFFFFFFFFFFFULL);
    if (!frameArrayAddress ||
        static_cast<size_t>(frameCount) >
            std::numeric_limits<size_t>::max() / sizeof(ActorAnimationFrameDataLayout64)) {
        if (failureStageOut) *failureStageOut = 8;
        return false;
    }
    const size_t frameArrayBytes =
        static_cast<size_t>(frameCount) * sizeof(ActorAnimationFrameDataLayout64);
    if (!IsReadableRange(reinterpret_cast<const void*>(frameArrayAddress), frameArrayBytes)) {
        if (failureStageOut) *failureStageOut = 8;
        return false;
    }

    if (frameCountOut) *frameCountOut = frameCount;
    return true;
}

static bool IsTrackedOwnedActorAnimation(void* actor, void* association) {
    if (!actor || !association) return false;
    const auto tracked = g_ownedActorAnimationAssociations.find(actor);
    if (tracked == g_ownedActorAnimationAssociations.end()) return false;
    const auto active = SnapshotActorAnimationAssociations(
        static_cast<const EntityPrefixLayout*>(actor)->rwObject);
    if (std::find(active.begin(), active.end(), association) == active.end())
        return false;

    const auto* current = static_cast<const ActorAnimationAssociationLayout64*>(association);
    return std::find_if(tracked->second.begin(), tracked->second.end(),
        [association, current](const OwnedActorAnimationAssociation& item) {
            // Guard against allocator address reuse: the pointer must still
            // describe the same animation group and global AnimationId.
            return item.association == association &&
                   item.groupId == static_cast<int32_t>(current->animGroup) &&
                   item.animationId == static_cast<int32_t>(current->animationId);
        }) != tracked->second.end();
}

static void RememberTrackedOwnedActorAnimation(const AppliedActorAnimation& applied) {
    if (!applied.owned || !applied.entity || !applied.association) return;
    auto& tracked = g_ownedActorAnimationAssociations[applied.entity];
    const auto found = std::find_if(tracked.begin(), tracked.end(),
        [&applied](const OwnedActorAnimationAssociation& item) {
            return item.association == applied.association;
        });
    if (found == tracked.end()) {
        tracked.push_back({applied.association, applied.groupId, applied.animationId});
    } else {
        found->groupId = applied.groupId;
        found->animationId = applied.animationId;
    }
}

static void PruneTrackedOwnedActorAnimations(void* actor, void* clump) {
    if (!actor || !clump || !g_getFirstActorAnimation || !g_getNextActorAnimation)
        return;
    const auto tracked = g_ownedActorAnimationAssociations.find(actor);
    if (tracked == g_ownedActorAnimationAssociations.end()) return;

    const std::vector<void*> active = SnapshotActorAnimationAssociations(clump);
    tracked->second.erase(
        std::remove_if(tracked->second.begin(), tracked->second.end(),
            [&active](const OwnedActorAnimationAssociation& item) {
                const auto found = std::find(active.begin(), active.end(), item.association);
                if (found == active.end()) return true;
                const auto* current =
                    static_cast<const ActorAnimationAssociationLayout64*>(item.association);
                return item.groupId != static_cast<int32_t>(current->animGroup) ||
                       item.animationId != static_cast<int32_t>(current->animationId);
            }),
        tracked->second.end());
    if (tracked->second.empty()) g_ownedActorAnimationAssociations.erase(tracked);
}

static bool SetActorAnimationLoopFlag(void* association, bool loop) {
    if (!association) return false;
    auto* layout = static_cast<ActorAnimationAssociationLayout64*>(association);
    uint16_t flags = layout->flags;
    if (loop) {
        flags = static_cast<uint16_t>((flags | kAnimationLoopedFlag) &
                                      ~kAnimationFinishAutoRemoveFlag);
    } else {
        flags = static_cast<uint16_t>((flags & ~kAnimationLoopedFlag) |
                                      kAnimationFinishAutoRemoveFlag);
    }
    layout->flags = flags;
    return true;
}

static bool FadeTrackedActorAnimation(void* clump, const AppliedActorAnimation& applied) {
    if (!applied.owned || !applied.association) return false;
    if (!g_getFirstActorAnimation || !g_getNextActorAnimation ||
        !g_setActorAnimationBlend) {
        static bool loggedMissingFadeApi = false;
        if (!loggedMissingFadeApi) {
            WriteLog("WARN: safe actor-animation fade unavailable "
                     "(first=%p next=%p setBlend=%p); previous editor animation cannot be faded; "
                     "native associations will not be removed.",
                     reinterpret_cast<void*>(g_getFirstActorAnimation),
                     reinterpret_cast<void*>(g_getNextActorAnimation),
                     reinterpret_cast<void*>(g_setActorAnimationBlend));
            loggedMissingFadeApi = true;
        }
        return false;
    }

    const std::vector<void*> associations = SnapshotActorAnimationAssociations(clump);
    if (std::find(associations.begin(), associations.end(), applied.association) ==
        associations.end()) {
        // The engine may already have completed and deleted this association.
        // Never dereference the saved pointer unless it is still linked to this clump.
        return false;
    }

    // Fade only the association owned by this editor. Do not set 0x4 here:
    // on SA it is FREEZE_LAST_FRAME, not an auto-remove flag.
    g_setActorAnimationBlend(applied.association, 0.0f, -4.0f);
    WriteLog("Faded previous DAMZ actor animation group=%d anim=%d association=%p.",
             applied.groupId, applied.animationId, applied.association);
    return true;
}

// Resolve the stock static association for an IFP animation when one exists.
// The group-based CAnimManager::BlendAnimation overload consumes metadata that
// the hierarchy overload cannot infer (partial, facial, and synchronized flags).
// Keep the raw hierarchy path for streamed/custom blocks without a stock entry.
static bool ResolveActorAnimationAssociationByName(
    const char* animationBlockName, const char* animationName, void* expectedHierarchy,
    int32_t* groupIdOut, int32_t* animationIdOut, uint16_t* associationFlagsOut) {
    if (groupIdOut) *groupIdOut = -1;
    if (animationIdOut) *animationIdOut = -1;
    if (associationFlagsOut) *associationFlagsOut = 0;
    if (!animationBlockName || !animationBlockName[0] ||
        !animationName || !animationName[0] || !expectedHierarchy ||
        !g_getAnimationBlockName || !g_getActorAnimationAssociationByName) {
        return false;
    }

    for (int32_t candidateGroup = 0;
         candidateGroup < kAnimationAssociationGroupCount; ++candidateGroup) {
        const char* candidateBlockName = g_getAnimationBlockName(candidateGroup);
        if (!candidateBlockName ||
            std::strcmp(candidateBlockName, animationBlockName) != 0) {
            continue;
        }

        void* staticAssociation =
            g_getActorAnimationAssociationByName(candidateGroup, animationName);
        ActorAnimationStaticAssociationLayout64 metadata {};
        if (!staticAssociation ||
            !SafeReadMemory(&metadata, staticAssociation, sizeof(metadata))) {
            continue;
        }

        const int32_t metadataGroupId = static_cast<int32_t>(metadata.groupId);
        const int32_t metadataAnimationId = static_cast<int32_t>(metadata.animationId);
        if (metadataGroupId != candidateGroup ||
            metadataAnimationId < 0 || metadataAnimationId >= 2500 ||
            metadata.numBlendNodes == 0 || metadata.numBlendNodes > 256 ||
            !metadata.blendSequences || metadata.hierarchy != expectedHierarchy) {
            continue;
        }

        if (groupIdOut) *groupIdOut = metadataGroupId;
        if (animationIdOut) *animationIdOut = metadataAnimationId;
        if (associationFlagsOut) *associationFlagsOut = metadata.flags;
        return true;
    }
    return false;
}

static void ApplyPendingActorAnimations() {
    const uint64_t auditFrame = ++g_actorAnimationAuditFrame;
    struct PendingAnimation {
        EntityKey key {};
        void* entity = nullptr;
        uint64_t revision = 0;
        std::string library;
        std::string encoded;
        bool loop = true;
        bool removeRequested = false;
        Vec3 mapPosition {};
    };
    std::vector<PendingAnimation> pending;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        pending.reserve(g_state.entities.size());
        for (const MapEntity& entity : g_state.entities) {
            if (entity.type != EntityType::Actor || !entity.gameEntity) continue;
            const bool hasActorAnimation =
                !entity.anim.dict.empty() && !entity.anim.name.empty();
            if (!entity.anim.removeRequested && !hasActorAnimation) continue;
            pending.push_back({entity.key, entity.gameEntity, entity.anim.revision,
                               entity.anim.dict, entity.anim.name, entity.anim.loop,
                               entity.anim.removeRequested, entity.pos});
        }
    }

    for (const PendingAnimation& item : pending) {
        const auto live = g_liveEntities.find(item.key);
        if (live == g_liveEntities.end() || live->second.ptr != item.entity ||
            live->second.type != EntityType::Actor) continue;

        const auto* actorPrefix = static_cast<const EntityPrefixLayout*>(item.entity);
        if (actorPrefix->rwObject) {
            // Keep ownership only while the exact association remains linked to
            // this actor. Never dereference a historical pointer after it is gone.
            PruneTrackedOwnedActorAnimations(item.entity, actorPrefix->rwObject);
        }

        if (item.removeRequested) {
            const auto appliedForRemoval = g_appliedActorAnimations.find(item.key);
            bool fadedOwnedAnimation = false;
            if (appliedForRemoval != g_appliedActorAnimations.end() &&
                appliedForRemoval->second.entity == item.entity) {
                AppliedActorAnimation removalAnimation = appliedForRemoval->second;
                removalAnimation.owned = removalAnimation.owned ||
                    IsTrackedOwnedActorAnimation(item.entity, removalAnimation.association);
                if (removalAnimation.owned && actorPrefix->rwObject) {
                    fadedOwnedAnimation = FadeTrackedActorAnimation(
                        actorPrefix->rwObject, removalAnimation);
                    if (fadedOwnedAnimation) {
                        RememberTrackedOwnedActorAnimation(removalAnimation);
                    }
                }
            }
            if (fadedOwnedAnimation) {
                g_actorAnimationRemovalLocks[item.key] = {
                    item.entity, item.mapPosition, NowMs() + 650
                };
            } else {
                g_actorAnimationRemovalLocks.erase(item.key);
            }
            if (appliedForRemoval != g_appliedActorAnimations.end() &&
                appliedForRemoval->second.entity == item.entity) {
                g_appliedActorAnimations.erase(appliedForRemoval);
            }
            g_reportedActorAnimationIssues.erase(item.key);

            {
                std::lock_guard<std::mutex> lock(g_stateMutex);
                for (MapEntity& entity : g_state.entities) {
                    if (!(entity.key == item.key) || entity.gameEntity != item.entity ||
                        !entity.anim.removeRequested ||
                        entity.anim.revision != item.revision) continue;
                    entity.anim.dict.clear();
                    entity.anim.name.clear();
                    entity.anim.removeRequested = false;
                    ++entity.anim.revision;
                    if (entity.anim.revision == 0) entity.anim.revision = 1;
                    SetSlotFlag(g_state.dirtySlots, entity.key.ownerSlot, true);
                    g_state.lastStatus = "Animasi dihapus. Rotasi aktor siap diatur.";
                    break;
                }
            }
            WriteLog("Actor animation removal processed faded=%d (S%d:#%llu).",
                     fadedOwnedAnimation ? 1 : 0, item.key.ownerSlot,
                     static_cast<unsigned long long>(item.key.uid));
            continue;
        }

        const bool legacyStockKey = item.library == "stock";
        if ((!legacyStockKey &&
             (!g_getActorAnimationHierarchy || !g_blendActorAnimationHierarchy)) ||
            (legacyStockKey && !g_blendActorAnimation && !g_addActorAnimation)) {
            static bool loggedMissingAnimationApi = false;
            if (!loggedMissingAnimationApi) {
                WriteLog("WARN: actor animation APIs unavailable (GetAnimation=%p BlendHierarchy=%p BlendGroup=%p AddAnimation=%p).",
                         reinterpret_cast<void*>(g_getActorAnimationHierarchy),
                         reinterpret_cast<void*>(g_blendActorAnimationHierarchy),
                         reinterpret_cast<void*>(g_blendActorAnimation),
                         reinterpret_cast<void*>(g_addActorAnimation));
                loggedMissingAnimationApi = true;
            }
            continue;
        }

        g_actorAnimationRemovalLocks.erase(item.key);
        const auto applied = g_appliedActorAnimations.find(item.key);
        bool hasPreviousApplied = applied != g_appliedActorAnimations.end() &&
                                  applied->second.entity == item.entity;
        AppliedActorAnimation previousApplied =
            hasPreviousApplied ? applied->second : AppliedActorAnimation{};
        bool wasAlreadyApplied = hasPreviousApplied &&
                                 previousApplied.revision == item.revision;
        const auto reported = g_reportedActorAnimationIssues.find(item.key);
        const bool issueAlreadyReported = reported != g_reportedActorAnimationIssues.end() &&
                                            reported->second.entity == item.entity &&
                                            reported->second.revision == item.revision;

        // One-shots are never restarted. A looping clip is also left alone while
        // its association remains linked; only restore it if GTA has removed it.
        // Sample the live association first so runtime logs prove whether the
        // clip is advancing, completing, fading, or remaining stuck.
        if (wasAlreadyApplied) {
            const auto* currentEntity = static_cast<const EntityPrefixLayout*>(item.entity);
            bool associationStillLinked = false;
            if (currentEntity->rwObject &&
                g_getFirstActorAnimation && g_getNextActorAnimation) {
                const std::vector<void*> activeAssociations =
                    SnapshotActorAnimationAssociations(currentEntity->rwObject);
                associationStillLinked = previousApplied.association &&
                    std::find(activeAssociations.begin(), activeAssociations.end(),
                              previousApplied.association) != activeAssociations.end();

                if (associationStillLinked &&
                    IsReadableRange(previousApplied.association,
                                    sizeof(ActorAnimationAssociationLayout64))) {
                    ActorAnimationAssociationLayout64 playback {};
                    if (SafeReadMemory(&playback, previousApplied.association,
                                       sizeof(playback))) {
                        if (!previousApplied.playbackSampleInitialized) {
                            previousApplied.playbackSampleInitialized = true;
                            previousApplied.lastCurrentTime = playback.currentTime;
                            previousApplied.lastProgressFrame = auditFrame;
                            previousApplied.lastAuditFrame = auditFrame;
                            WriteLog("ACTOR_ANIM_PLAYBACK started assoc=%p time=%.4f blend=%.4f "
                                     "blendDelta=%.4f speed=%.4f flags=0x%x loop=%d (S%d:#%llu).",
                                     previousApplied.association, playback.currentTime,
                                     playback.blendAmount, playback.blendDelta, playback.speed,
                                     static_cast<unsigned>(playback.flags), item.loop ? 1 : 0,
                                     item.key.ownerSlot,
                                     static_cast<unsigned long long>(item.key.uid));
                        } else if (auditFrame - previousApplied.lastAuditFrame >= 15) {
                            if (std::isfinite(playback.currentTime) &&
                                std::fabs(playback.currentTime -
                                          previousApplied.lastCurrentTime) > 0.0005f) {
                                previousApplied.lastProgressFrame = auditFrame;
                                previousApplied.playbackStallLogged = false;
                            }
                            previousApplied.lastCurrentTime = playback.currentTime;
                            previousApplied.lastAuditFrame = auditFrame;

                            float hierarchyTotalTime = -1.0f;
                            ActorAnimationHierarchyLayout64 hierarchyLayout {};
                            if (previousApplied.hierarchy &&
                                IsReadableRange(previousApplied.hierarchy,
                                                sizeof(ActorAnimationHierarchyLayout64)) &&
                                SafeReadMemory(&hierarchyLayout, previousApplied.hierarchy,
                                               sizeof(hierarchyLayout))) {
                                hierarchyTotalTime = hierarchyLayout.totalTime;
                            }

                            if (!item.loop && hierarchyTotalTime > 0.0f &&
                                playback.currentTime >= hierarchyTotalTime - 0.05f &&
                                !previousApplied.playbackFinishedLogged) {
                                previousApplied.playbackFinishedLogged = true;
                                WriteLog("ACTOR_ANIM_PLAYBACK finished assoc=%p time=%.4f total=%.4f "
                                         "blend=%.4f flags=0x%x (S%d:#%llu).",
                                         previousApplied.association, playback.currentTime,
                                         hierarchyTotalTime, playback.blendAmount,
                                         static_cast<unsigned>(playback.flags), item.key.ownerSlot,
                                         static_cast<unsigned long long>(item.key.uid));
                            } else if (playback.blendAmount <= 0.001f &&
                                       !previousApplied.playbackFadeLogged) {
                                previousApplied.playbackFadeLogged = true;
                                WriteLog("ACTOR_ANIM_PLAYBACK zero-blend assoc=%p time=%.4f "
                                         "blend=%.4f blendDelta=%.4f speed=%.4f flags=0x%x "
                                         "(S%d:#%llu).",
                                         previousApplied.association, playback.currentTime,
                                         playback.blendAmount, playback.blendDelta, playback.speed,
                                         static_cast<unsigned>(playback.flags), item.key.ownerSlot,
                                         static_cast<unsigned long long>(item.key.uid));
                            } else if (item.loop &&
                                       auditFrame - previousApplied.lastProgressFrame >= 90 &&
                                       !previousApplied.playbackStallLogged) {
                                previousApplied.playbackStallLogged = true;
                                WriteLog("ACTOR_ANIM_PLAYBACK stalled assoc=%p time=%.4f "
                                         "blend=%.4f blendDelta=%.4f speed=%.4f flags=0x%x "
                                         "lastProgressFrame=%llu frame=%llu (S%d:#%llu).",
                                         previousApplied.association, playback.currentTime,
                                         playback.blendAmount, playback.blendDelta, playback.speed,
                                         static_cast<unsigned>(playback.flags),
                                         static_cast<unsigned long long>(previousApplied.lastProgressFrame),
                                         static_cast<unsigned long long>(auditFrame),
                                         item.key.ownerSlot,
                                         static_cast<unsigned long long>(item.key.uid));
                            } else if (auditFrame % 120 == 0) {
                                WriteLog("ACTOR_ANIM_PLAYBACK tick assoc=%p time=%.4f total=%.4f "
                                         "blend=%.4f blendDelta=%.4f speed=%.4f flags=0x%x loop=%d "
                                         "(S%d:#%llu).",
                                         previousApplied.association, playback.currentTime,
                                         hierarchyTotalTime, playback.blendAmount,
                                         playback.blendDelta, playback.speed,
                                         static_cast<unsigned>(playback.flags), item.loop ? 1 : 0,
                                         item.key.ownerSlot,
                                         static_cast<unsigned long long>(item.key.uid));
                            }
                        }
                    }
                }
            }
            g_appliedActorAnimations[item.key] = previousApplied;

            if (!item.loop) continue;
            if (associationStillLinked) continue;
            g_appliedActorAnimations.erase(item.key);
            hasPreviousApplied = false;
            wasAlreadyApplied = false;
        }

        int32_t groupId = -1;
        int32_t animationId = -1;
        std::string animationBlockStorage;
        if (legacyStockKey) {
            // This legacy preset previously made preview actors enter a skinned-frame
            // crash path on the tested Android build. Keep reading other old keys,
            // but refuse this known unstable clip even when it is present in a saved map.
            if (item.encoded == "0:153") {
                if (!issueAlreadyReported) {
                    WriteLog("WARN: rejected legacy actor animation key 0:153 (known unstable clip) (S%d:#%llu).",
                             item.key.ownerSlot,
                             static_cast<unsigned long long>(item.key.uid));
                    g_reportedActorAnimationIssues[item.key] = {item.entity, item.revision};
                }
                continue;
            }
            if (std::sscanf(item.encoded.c_str(), "%d:%d", &groupId, &animationId) != 2 ||
                groupId < 0 || groupId >= 118 || animationId < 0 || animationId >= 2500) {
                if (!issueAlreadyReported) {
                    WriteLog("WARN: invalid legacy stock actor animation key '%s' for (S%d:#%llu).",
                             item.encoded.c_str(), item.key.ownerSlot,
                             static_cast<unsigned long long>(item.key.uid));
                    g_reportedActorAnimationIssues[item.key] = {item.entity, item.revision};
                }
                continue;
            }
        } else {
            const auto isToken = [](const std::string& value, size_t maxLength) {
                if (value.empty() || value.size() > maxLength) return false;
                for (unsigned char ch : value) {
                    const bool alpha = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
                    const bool digit = ch >= '0' && ch <= '9';
                    if (!alpha && !digit && ch != '_') return false;
                }
                return true;
            };
            if (!isToken(item.library, 15) || !isToken(item.encoded, 31)) {
                if (!issueAlreadyReported) {
                    WriteLog("WARN: invalid actor animation library/name pair library='%s' name='%s' (S%d:#%llu).",
                             item.library.c_str(), item.encoded.c_str(), item.key.ownerSlot,
                             static_cast<unsigned long long>(item.key.uid));
                    g_reportedActorAnimationIssues[item.key] = {item.entity, item.revision};
                }
                continue;
            }
            animationBlockStorage = item.library;
        }

        // Legacy map files store groupId:globalAnimationId. New presets store an
        // IFP library + animation name. Resolve the hierarchy from the loaded
        // block, then prefer the stock static association when it exists so
        // GTA can apply its per-animation body/facial/movement metadata.
        if (!g_getAnimationBlockIndex || !g_getAnimationBlock ||
            (legacyStockKey && !g_getAnimationBlockName) ||
            (!legacyStockKey &&
             (!g_getActorAnimationHierarchy || !g_blendActorAnimationHierarchy))) {
            if (!issueAlreadyReported) {
                WriteLog("WARN: CAnimManager animation-block/hierarchy APIs unavailable "
                         "(GetAnimBlockIndex=%p GetAnimBlock=%p GetAnimation=%p BlendHierarchy=%p).",
                         reinterpret_cast<void*>(g_getAnimationBlockIndex),
                         reinterpret_cast<void*>(g_getAnimationBlock),
                         reinterpret_cast<void*>(g_getActorAnimationHierarchy),
                         reinterpret_cast<void*>(g_blendActorAnimationHierarchy));
                g_reportedActorAnimationIssues[item.key] = {item.entity, item.revision};
            }
            continue;
        }
        if (legacyStockKey) {
            const char* resolvedBlockName = g_getAnimationBlockName(groupId);
            if (!resolvedBlockName || !resolvedBlockName[0]) {
                if (!issueAlreadyReported) {
                    WriteLog("WARN: CAnimManager::GetAnimBlockName returned an empty name for legacy group=%d (S%d:#%llu).",
                             groupId, item.key.ownerSlot,
                             static_cast<unsigned long long>(item.key.uid));
                    g_reportedActorAnimationIssues[item.key] = {item.entity, item.revision};
                }
                continue;
            }
            animationBlockStorage = resolvedBlockName;
        }
        const char* animationBlockName = animationBlockStorage.c_str();
        const int32_t animationBlockIndex = g_getAnimationBlockIndex(animationBlockName);
        if (animationBlockIndex < 0 || animationBlockIndex >= kIfpModelBlockCount) {
            if (!issueAlreadyReported) {
                WriteLog("WARN: invalid animation block index=%d for group=%d blockName=%s (S%d:#%llu).",
                         animationBlockIndex, groupId, animationBlockName, item.key.ownerSlot,
                         static_cast<unsigned long long>(item.key.uid));
                g_reportedActorAnimationIssues[item.key] = {item.entity, item.revision};
            }
            continue;
        }
        const int32_t animationModelId = kIfpModelIdBase + animationBlockIndex;
        // ped.ifp is loaded directly by CAnimManager::LoadAnimFiles().
        // For streamed IFPs, use GTA's own CAnimBlock::m_loaded and
        // CStreaming::IsObjectInCdImage APIs. The latter is important on
        // adjusted builds where ms_pArrayBase can differ from the static
        // ms_aInfoForModel symbol; reading cdSize through the wrong mirror
        // rejects every non-ped animation before the engine can stream it.
        const bool isBuiltInPedBlock = std::strcmp(animationBlockName, "ped") == 0;
        bool animationBlockLoaded = isBuiltInPedBlock;
        bool animationBlockStateKnown = isBuiltInPedBlock;
        ActorAnimationBlockLayout64 blockLayout {};
        void* animationBlock = g_getAnimationBlock(animationBlockName);
        if (animationBlock &&
            IsReadableRange(animationBlock, sizeof(ActorAnimationBlockLayout64)) &&
            SafeReadMemory(&blockLayout, animationBlock, sizeof(blockLayout))) {
            if (!isBuiltInPedBlock) {
                animationBlockLoaded = blockLayout.loaded != 0;
                animationBlockStateKnown = true;
            }
        }

        const StreamingInfoLayout* rawAnimationInfo = nullptr;
        if (!isBuiltInPedBlock && !g_streamingInfoArray) RefreshStreamingInfoPointer();
        if (!isBuiltInPedBlock && g_streamingInfoArray) {
            const StreamingInfoLayout* candidate = &g_streamingInfoArray[animationModelId];
            if (IsReadableRange(candidate, sizeof(StreamingInfoLayout)))
                rawAnimationInfo = candidate;
        }

        if (!animationBlock) {
            if (!issueAlreadyReported) {
                WriteLog("WARN: CAnimManager::GetAnimationBlock returned null for library=%s index=%d (S%d:#%llu).",
                         animationBlockName, animationBlockIndex, item.key.ownerSlot,
                         static_cast<unsigned long long>(item.key.uid));
                g_reportedActorAnimationIssues[item.key] = {item.entity, item.revision};
            }
            continue;
        }

        if (isBuiltInPedBlock) {
            static bool loggedBuiltInPedBlock = false;
            if (!loggedBuiltInPedBlock) {
                WriteLog("ACTOR_ANIM_BLOCK built-in blockName=ped block=%d; using CAnimManager-loaded base ped.ifp.",
                         animationBlockIndex);
                loggedBuiltInPedBlock = true;
            }
        } else if (!animationBlockLoaded) {
            // Mirror CAnimManager::StreamAnimBlock: request the IFP model even
            // when IsObjectInCdImage/raw CStreamingInfo report no archive entry.
            // Those metadata mirrors are diagnostic only on this Android build;
            // using them as a hard gate leaves non-ped blocks permanently unloaded.
            const bool archiveReported = g_isObjectInCdImage
                ? g_isObjectInCdImage(animationModelId)
                : (rawAnimationInfo && rawAnimationInfo->cdSize != 0);
            if (g_requestModel) {
                const auto requestLog = g_requestedActorAnimationBlocks.find(animationBlockIndex);
                const bool firstRequest = requestLog == g_requestedActorAnimationBlocks.end();
                const bool reportRequest = firstRequest ||
                    auditFrame - requestLog->second >= 120;
                g_requestModel(animationModelId, kAnimationStreamingRequestFlags);
                if (reportRequest) {
                    g_requestedActorAnimationBlocks[animationBlockIndex] = auditFrame;
                    WriteLog("ACTOR_ANIM_BLOCK request-submitted group=%d blockName=%s block=%d model=%d "
                             "loaded=%d stateKnown=%d archiveReported=%d rawStatus=%d rawCdSize=%u "
                             "flags=0x%x frame=%llu.",
                             groupId, animationBlockName, animationBlockIndex, animationModelId,
                             static_cast<int>(animationBlockLoaded),
                             static_cast<int>(animationBlockStateKnown),
                             static_cast<int>(archiveReported),
                             rawAnimationInfo ? static_cast<int>(rawAnimationInfo->status) : -1,
                             rawAnimationInfo ? rawAnimationInfo->cdSize : 0u,
                             kAnimationStreamingRequestFlags,
                             static_cast<unsigned long long>(auditFrame));
                }
            } else if (!issueAlreadyReported) {
                WriteLog("WARN: actor animation streaming API unavailable; cannot request IFP "
                         "group=%d blockName=%s block=%d model=%d (S%d:#%llu).",
                         groupId, animationBlockName, animationBlockIndex, animationModelId,
                         item.key.ownerSlot,
                         static_cast<unsigned long long>(item.key.uid));
                g_reportedActorAnimationIssues[item.key] = {item.entity, item.revision};
            }
            // CGame::Process runs streaming work on the next tick. Wait until
            // CAnimBlock::loaded is set before resolving a hierarchy by name.
            continue;
        } else if (g_requestedActorAnimationBlocks.erase(animationBlockIndex) != 0) {
            WriteLog("ACTOR_ANIM_BLOCK ready group=%d blockName=%s block=%d model=%d loaded=%d refs=%d.",
                     groupId, animationBlockName, animationBlockIndex, animationModelId,
                     static_cast<int>(blockLayout.loaded), static_cast<int>(blockLayout.numRefs));
        }

        if (!HoldActorAnimationBlock(item.entity, animationBlockIndex)) {
            if (!issueAlreadyReported) {
                WriteLog("WARN: could not retain IFP block=%d for actor=%p; animation not applied (S%d:#%llu).",
                         animationBlockIndex, item.entity, item.key.ownerSlot,
                         static_cast<unsigned long long>(item.key.uid));
                g_reportedActorAnimationIssues[item.key] = {item.entity, item.revision};
            }
            continue;
        }

        const auto* entityPrefix = static_cast<const EntityPrefixLayout*>(item.entity);
        if (!entityPrefix->rwObject) {
            if (!issueAlreadyReported) {
                WriteLog("WARN: actor animation skipped; RpClump is null (entity=%p S%d:#%llu).",
                         item.entity, item.key.ownerSlot,
                         static_cast<unsigned long long>(item.key.uid));
                g_reportedActorAnimationIssues[item.key] = {item.entity, item.revision};
            }
            continue;
        }

        int32_t clumpFrameCount = -1;
        int clumpFailureStage = 0;
        if (!IsActorAnimationClumpReady(entityPrefix->rwObject,
                                         &clumpFrameCount, &clumpFailureStage)) {
            if (!issueAlreadyReported) {
                WriteLog("WARN: actor animation blocked; RpAnimBlend clump is not ready "
                         "(clump=%p stage=%d group=%d anim=%d S%d:#%llu).",
                         entityPrefix->rwObject, clumpFailureStage, groupId, animationId,
                         item.key.ownerSlot, static_cast<unsigned long long>(item.key.uid));
                g_reportedActorAnimationIssues[item.key] = {item.entity, item.revision};
            }
            continue;
        }

        void* animationHierarchy = nullptr;
        if (!legacyStockKey) {
            WriteLog("ACTOR_ANIM_HIERARCHY before-name-query library=%s block=%p blockIndex=%d name=%s actor=%p clump=%p (S%d:#%llu).",
                     animationBlockName, animationBlock, animationBlockIndex,
                     item.encoded.c_str(), item.entity, entityPrefix->rwObject,
                     item.key.ownerSlot,
                     static_cast<unsigned long long>(item.key.uid));
            animationHierarchy =
                g_getActorAnimationHierarchy(item.encoded.c_str(), animationBlock);
            WriteLog("ACTOR_ANIM_HIERARCHY after-name-query library=%s name=%s hierarchy=%p.",
                     animationBlockName, item.encoded.c_str(), animationHierarchy);

            ActorAnimationHierarchyLayout64 hierarchyLayout {};
            if (!animationHierarchy ||
                !IsReadableRange(animationHierarchy, sizeof(ActorAnimationHierarchyLayout64)) ||
                !SafeReadMemory(&hierarchyLayout, animationHierarchy, sizeof(hierarchyLayout)) ||
                !hierarchyLayout.sequences ||
                hierarchyLayout.sequenceCount == 0 ||
                hierarchyLayout.sequenceCount > 256 ||
                hierarchyLayout.animationBlockId != animationBlockIndex) {
                if (!issueAlreadyReported) {
                    WriteLog("WARN: animation name not found or hierarchy invalid library=%s name=%s hierarchy=%p sequences=%u blockId=%d expectedBlock=%d (S%d:#%llu).",
                             animationBlockName, item.encoded.c_str(), animationHierarchy,
                             static_cast<unsigned>(hierarchyLayout.sequenceCount),
                             hierarchyLayout.animationBlockId, animationBlockIndex,
                             item.key.ownerSlot,
                             static_cast<unsigned long long>(item.key.uid));
                    g_reportedActorAnimationIssues[item.key] = {item.entity, item.revision};
                }
                continue;
            }
        }

        bool hasStaticAssociationMetadata = false;
        uint16_t staticAssociationFlags = 0;
        if (!legacyStockKey) {
            hasStaticAssociationMetadata = ResolveActorAnimationAssociationByName(
                animationBlockName, item.encoded.c_str(), animationHierarchy,
                &groupId, &animationId, &staticAssociationFlags);
            if (hasStaticAssociationMetadata) {
                WriteLog("ACTOR_ANIM_METADATA matched block=%s name=%s group=%d anim=%d "
                         "staticFlags=0x%x; using stock association semantics.",
                         animationBlockName, item.encoded.c_str(), groupId, animationId,
                         static_cast<unsigned>(staticAssociationFlags));
            }
        }
        const bool useNativeGroupBlend =
            hasStaticAssociationMetadata && g_blendActorAnimation;

        const bool samePreviousAnimation = hasPreviousApplied &&
            (animationHierarchy
                ? previousApplied.hierarchy == animationHierarchy
                : (g_blendActorAnimation &&
                   previousApplied.groupId == groupId &&
                   previousApplied.animationId == animationId));
        if (hasPreviousApplied && !wasAlreadyApplied && !samePreviousAnimation) {
            previousApplied.owned = previousApplied.owned ||
                IsTrackedOwnedActorAnimation(item.entity, previousApplied.association);
            if (previousApplied.owned &&
                FadeTrackedActorAnimation(entityPrefix->rwObject, previousApplied)) {
                RememberTrackedOwnedActorAnimation(previousApplied);
            }
            g_appliedActorAnimations.erase(item.key);
        }

        const std::vector<void*> associationsBefore =
            SnapshotActorAnimationAssociations(entityPrefix->rwObject);
        void* association = nullptr;
        const char* animationApi = "none";
        if (animationHierarchy && useNativeGroupBlend) {
            WriteLog("ACTOR_ANIM_APPLY before-stock-group-blend library=%s name=%s group=%d anim=%d "
                     "staticFlags=0x%x clump=%p (S%d:#%llu).",
                     animationBlockName, item.encoded.c_str(), groupId, animationId,
                     static_cast<unsigned>(staticAssociationFlags), entityPrefix->rwObject,
                     item.key.ownerSlot, static_cast<unsigned long long>(item.key.uid));
            association = g_blendActorAnimation(
                entityPrefix->rwObject, groupId, animationId, 4.0f);
            WriteLog("ACTOR_ANIM_APPLY after-stock-group-blend library=%s name=%s association=%p.",
                     animationBlockName, item.encoded.c_str(), association);
            animationApi = "BlendAnimation(group metadata)";
        } else if (animationHierarchy && g_blendActorAnimationHierarchy) {
            const int32_t hierarchyFlags = item.loop
                ? static_cast<int32_t>(kAnimationLoopedFlag)
                : static_cast<int32_t>(kAnimationFinishAutoRemoveFlag);
            WriteLog("ACTOR_ANIM_APPLY before-hierarchy-blend library=%s name=%s hierarchy=%p flags=0x%x clump=%p (S%d:#%llu).",
                     animationBlockName, item.encoded.c_str(), animationHierarchy,
                     static_cast<unsigned>(hierarchyFlags), entityPrefix->rwObject,
                     item.key.ownerSlot, static_cast<unsigned long long>(item.key.uid));
            association = g_blendActorAnimationHierarchy(
                entityPrefix->rwObject, animationHierarchy, hierarchyFlags, 4.0f);
            WriteLog("ACTOR_ANIM_APPLY after-hierarchy-blend library=%s name=%s association=%p.",
                     animationBlockName, item.encoded.c_str(), association);
            animationApi = "BlendAnimation(hierarchy)";
        } else if (legacyStockKey && g_blendActorAnimation) {
            WriteLog("ACTOR_ANIM_APPLY before-group-blend group=%d anim=%d clump=%p loop=%d (S%d:#%llu).",
                     groupId, animationId, entityPrefix->rwObject, item.loop ? 1 : 0,
                     item.key.ownerSlot, static_cast<unsigned long long>(item.key.uid));
            association = g_blendActorAnimation(entityPrefix->rwObject, groupId, animationId, 4.0f);
            WriteLog("ACTOR_ANIM_APPLY after-group-blend group=%d anim=%d association=%p.",
                     groupId, animationId, association);
            animationApi = "BlendAnimation(group)";
        } else if (legacyStockKey && !wasAlreadyApplied && g_addActorAnimation) {
            association = g_addActorAnimation(entityPrefix->rwObject, groupId, animationId);
            animationApi = "AddAnimation fallback";
        }

        if (association) {
            const bool loopFlagSet = SetActorAnimationLoopFlag(association, item.loop);
            if (!loopFlagSet) {
                WriteLog("WARN: could not set actor animation loop flag group=%d anim=%d (S%d:#%llu).",
                         groupId, animationId, item.key.ownerSlot,
                         static_cast<unsigned long long>(item.key.uid));
            }
            const bool associationExistedBefore =
                std::find(associationsBefore.begin(), associationsBefore.end(), association) !=
                associationsBefore.end();
            const bool wasPreviouslyOwned =
                (hasPreviousApplied && previousApplied.association == association &&
                 previousApplied.owned) ||
                IsTrackedOwnedActorAnimation(item.entity, association);
            const bool usedBlendAnimation =
                (animationHierarchy && useNativeGroupBlend) ||
                (animationHierarchy && g_blendActorAnimationHierarchy) ||
                (!animationHierarchy && legacyStockKey && g_blendActorAnimation);
            const bool owned = (usedBlendAnimation && !associationExistedBefore) ||
                               wasPreviouslyOwned ||
                               (!usedBlendAnimation && legacyStockKey && g_addActorAnimation);
            const AppliedActorAnimation appliedAnimation {
                item.entity, item.revision, association, groupId, animationId,
                animationHierarchy, owned
            };
            g_appliedActorAnimations[item.key] = appliedAnimation;
            if (owned) RememberTrackedOwnedActorAnimation(appliedAnimation);
            g_reportedActorAnimationIssues.erase(item.key);
            if (!wasAlreadyApplied) {
                WriteLog("Applied actor animation via %s group=%d anim=%d loop=%d loopFlag=%d owned=%d "
                         "(S%d:#%llu association=%p).",
                         animationApi, groupId, animationId, item.loop ? 1 : 0,
                         loopFlagSet ? 1 : 0, owned ? 1 : 0,
                         item.key.ownerSlot, static_cast<unsigned long long>(item.key.uid),
                         association);
            }
        } else if (!issueAlreadyReported && !(wasAlreadyApplied && !g_blendActorAnimation)) {
            WriteLog("WARN: actor animation unavailable via %s library=%s name=%s group=%d anim=%d loop=%d (S%d:#%llu).",
                     animationApi, animationBlockName, item.encoded.c_str(), groupId, animationId,
                     item.loop ? 1 : 0, item.key.ownerSlot,
                     static_cast<unsigned long long>(item.key.uid));
            g_reportedActorAnimationIssues[item.key] = {item.entity, item.revision};
        }
    }
}

static void ApplyPendingActorRotations() {
    if (!g_setPlaceableOrientation && !g_matrixSetRotate) {
        static bool loggedMissingOrientationApi = false;
        if (!loggedMissingOrientationApi) {
            WriteLog("WARN: actor orientation APIs unavailable (SetOrientation=%p SetRotate=%p).",
                     reinterpret_cast<void*>(g_setPlaceableOrientation),
                     reinterpret_cast<void*>(g_matrixSetRotate));
            loggedMissingOrientationApi = true;
        }
        return;
    }

    struct PendingRotation {
        EntityKey key {};
        void* entity = nullptr;
        Vec3 rotation {};
        Vec3 placement {};
        bool keepAtMapPlacement = false;
    };
    std::vector<PendingRotation> pending;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        pending.reserve(g_state.entities.size());
        for (const MapEntity& entity : g_state.entities) {
            if (entity.type != EntityType::Actor || !entity.gameEntity) continue;
            const bool hasRotation = std::fabs(entity.rot.x) >= 0.001f ||
                                     std::fabs(entity.rot.y) >= 0.001f ||
                                     std::fabs(entity.rot.z) >= 0.001f;
            const auto applied = g_appliedActorRotations.find(entity.key);
            const bool wasControlled = applied != g_appliedActorRotations.end() &&
                                       applied->second.entity == entity.gameEntity;
            const bool hasAnimation =
                !entity.anim.dict.empty() && !entity.anim.name.empty();
            bool keepAtMapPlacement = hasAnimation;
            Vec3 placementPosition = entity.pos;
            const auto removalLock = g_actorAnimationRemovalLocks.find(entity.key);
            if (removalLock != g_actorAnimationRemovalLocks.end()) {
                if (removalLock->second.entity == entity.gameEntity &&
                    NowMs() < removalLock->second.expiresAtMs) {
                    keepAtMapPlacement = true;
                    placementPosition = removalLock->second.position;
                } else {
                    g_actorAnimationRemovalLocks.erase(removalLock);
                }
            }
            if (!hasRotation && !wasControlled && !keepAtMapPlacement) continue;
            pending.push_back({entity.key, entity.gameEntity, entity.rot,
                               placementPosition, keepAtMapPlacement});
        }
    }

    for (const PendingRotation& item : pending) {
        const auto live = g_liveEntities.find(item.key);
        if (live == g_liveEntities.end() || live->second.ptr != item.entity ||
            live->second.type != EntityType::Actor) continue;

        // Static actors only need their orientation changed on demand. While an
        // editor animation is selected, however, restore the saved map placement
        // after GTA processes the animation so root motion cannot move the preview.
        const auto lastAppliedRotation = g_appliedActorRotations.find(item.key);
        const bool unchangedRotation =
            lastAppliedRotation != g_appliedActorRotations.end() &&
            lastAppliedRotation->second.entity == item.entity &&
            std::fabs(lastAppliedRotation->second.rotation.x - item.rotation.x) < 0.001f &&
            std::fabs(lastAppliedRotation->second.rotation.y - item.rotation.y) < 0.001f &&
            std::fabs(lastAppliedRotation->second.rotation.z - item.rotation.z) < 0.001f;
        auto* placeable = static_cast<PlaceableLayout*>(item.entity);
        if (unchangedRotation) {
            // GTA can change the ped root transform while an animation is active.
            // Keep the mapping position fixed for animated previews/removal fades,
            // but always reassert the editor-owned orientation after CGame::Process.
            // Static actors continue to follow the live RenderWare frame position.
            const float rx = item.rotation.x * kDegToRad;
            const float ry = item.rotation.y * kDegToRad;
            const float rz = item.rotation.z * kDegToRad;
            Vec3 reassertFramePosition {};
            const bool hasReassertFramePosition =
                TryGetEntityRwFramePosition(item.entity, &reassertFramePosition);
            const Vec3 reassertPosition = item.keepAtMapPlacement
                ? item.placement
                : (hasReassertFramePosition
                    ? reassertFramePosition : GetEntityPosition(item.entity));

            const bool yawOnlyReassertion = !placeable->matrix &&
                std::fabs(item.rotation.x) < 0.001f &&
                std::fabs(item.rotation.y) < 0.001f;
            if (yawOnlyReassertion) {
                placeable->transform.heading = item.rotation.z * kDegToRad;
            } else if (g_setPlaceableOrientation != nullptr) {
                g_setPlaceableOrientation(item.entity, rx, ry, rz);
            } else if (placeable->matrix && g_matrixSetRotate) {
                // CMatrix::SetRotate resets translation, so restore it below.
                g_matrixSetRotate(placeable->matrix, rx, ry, rz);
            } else {
                placeable->transform.heading = item.rotation.z * kDegToRad;
            }

            placeable = static_cast<PlaceableLayout*>(item.entity);
            if (placeable->matrix) {
                placeable->matrix->tx = reassertPosition.x;
                placeable->matrix->ty = reassertPosition.y;
                placeable->matrix->tz = reassertPosition.z;
            } else {
                placeable->transform.x = reassertPosition.x;
                placeable->transform.y = reassertPosition.y;
                placeable->transform.z = reassertPosition.z;
            }
            SyncEntityRwMatrix(item.entity);
            if (g_updateRwFrame) g_updateRwFrame(item.entity);
            continue;
        }
        const bool hadFullMatrix = placeable->matrix != nullptr;
        // Left/right rotation changes yaw only. Keep the ped on its existing
        // CSimpleTransform path instead of allocating a new CMatrix on the first
        // click; matrix promotion is reserved for pitch/roll edits.
        const bool yawOnlySimpleTransform = !placeable->matrix &&
            std::fabs(item.rotation.x) < 0.001f &&
            std::fabs(item.rotation.y) < 0.001f;
        // Pitch/roll needs a full matrix. Animated actors use their saved mapping
        // position; static actors preserve their current world placement.
        if (!yawOnlySimpleTransform && !placeable->matrix && g_allocatePlaceableMatrix) {
            const Vec3 simplePosition {
                placeable->transform.x, placeable->transform.y, placeable->transform.z
            };
            Vec3 framePosition {};
            const bool hasFramePosition =
                TryGetEntityRwFramePosition(item.entity, &framePosition);
            const Vec3 placementPosition = item.keepAtMapPlacement
                ? item.placement
                : (hasFramePosition ? framePosition : simplePosition);
            g_allocatePlaceableMatrix(item.entity);
            placeable = static_cast<PlaceableLayout*>(item.entity);
            if (placeable->matrix) {
                placeable->matrix->tx = placementPosition.x;
                placeable->matrix->ty = placementPosition.y;
                placeable->matrix->tz = placementPosition.z;
                WriteLog("ACTOR_ROTATION matrix allocated; placement source=%s simple=(%.2f,%.2f,%.2f) frame=(%.2f,%.2f,%.2f) applied=(%.2f,%.2f,%.2f) (S%d:#%llu).",
                         item.keepAtMapPlacement ? "map placement"
                             : (hasFramePosition ? "RenderWare frame" : "simple transform"),
                         simplePosition.x, simplePosition.y, simplePosition.z,
                         framePosition.x, framePosition.y, framePosition.z,
                         placementPosition.x, placementPosition.y, placementPosition.z,
                         item.key.ownerSlot,
                         static_cast<unsigned long long>(item.key.uid));
            } else {
                WriteLog("WARN: actor AllocateMatrix left matrix null (S%d:#%llu).",
                         item.key.ownerSlot,
                         static_cast<unsigned long long>(item.key.uid));
            }
        }

        // Animated previews are anchored to MapEntity::pos by design. For actors
        // without an editor animation, retain the previous live-frame position path.
        Vec3 liveFramePosition {};
        const bool hasLiveFramePosition =
            TryGetEntityRwFramePosition(item.entity, &liveFramePosition);
        const Vec3 positionBeforeOrientation = item.keepAtMapPlacement
            ? item.placement
            : (hasLiveFramePosition ? liveFramePosition : GetEntityPosition(item.entity));
        const char* positionSource = item.keepAtMapPlacement
            ? "map placement"
            : (hasLiveFramePosition ? "RenderWare root frame" : "CPlaceable fallback");
        const float rx = item.rotation.x * kDegToRad;
        const float ry = item.rotation.y * kDegToRad;
        const float rz = item.rotation.z * kDegToRad;
        const char* orientationApi = yawOnlySimpleTransform
            ? "CSimpleTransform::heading"
            : (g_setPlaceableOrientation ? "CPlaceable::SetOrientation" : "CMatrix::SetRotate");
        if (yawOnlySimpleTransform) {
            // This is the normal Putar Kiri/Kanan path. Updating heading directly
            // avoids the one-time AllocateMatrix transition that displaced the ped.
            placeable->transform.heading = rz;
        } else if (g_setPlaceableOrientation) {
            g_setPlaceableOrientation(item.entity, rx, ry, rz);
        } else if (placeable->matrix && g_matrixSetRotate) {
            // CMatrix::SetRotate resets its translation to (0,0,0).
            g_matrixSetRotate(placeable->matrix, rx, ry, rz);
        } else {
            // Heading-only fallback is valid only while CPlaceable has no full matrix.
            // Once a matrix exists, keep its orientation as the sole source of truth.
            placeable->transform.heading = rz;
        }

        const Vec3 positionAfterOrientation = GetEntityPosition(item.entity);
        const Vec3 positionCorrection {
            positionBeforeOrientation.x - positionAfterOrientation.x,
            positionBeforeOrientation.y - positionAfterOrientation.y,
            positionBeforeOrientation.z - positionAfterOrientation.z
        };
        if (placeable->matrix) {
            placeable->matrix->tx = positionBeforeOrientation.x;
            placeable->matrix->ty = positionBeforeOrientation.y;
            placeable->matrix->tz = positionBeforeOrientation.z;
        } else {
            placeable->transform.x = positionBeforeOrientation.x;
            placeable->transform.y = positionBeforeOrientation.y;
            placeable->transform.z = positionBeforeOrientation.z;
        }
        if (std::fabs(positionCorrection.x) >= 0.001f ||
            std::fabs(positionCorrection.y) >= 0.001f ||
            std::fabs(positionCorrection.z) >= 0.001f) {
            WriteLog("ACTOR_ROTATION restored position after orientation API delta=(%.3f,%.3f,%.3f) (S%d:#%llu).",
                     positionCorrection.x, positionCorrection.y, positionCorrection.z,
                     item.key.ownerSlot,
                     static_cast<unsigned long long>(item.key.uid));
        }
        // CEntity::UpdateRwMatrix is inline on Android 2.10. Copy CMatrix into
        // the clump parent frame explicitly before updating attached frame objects.
        const bool rwMatrixSync = SyncEntityRwMatrix(item.entity);
        if (g_updateRwFrame) g_updateRwFrame(item.entity);

        const auto previous = g_appliedActorRotations.find(item.key);
        const bool changed = previous == g_appliedActorRotations.end() ||
            previous->second.entity != item.entity ||
            std::fabs(previous->second.rotation.x - item.rotation.x) >= 0.001f ||
            std::fabs(previous->second.rotation.y - item.rotation.y) >= 0.001f ||
            std::fabs(previous->second.rotation.z - item.rotation.z) >= 0.001f;
        const bool hasRotation = std::fabs(item.rotation.x) >= 0.001f ||
                                 std::fabs(item.rotation.y) >= 0.001f ||
                                 std::fabs(item.rotation.z) >= 0.001f;
        if (hasRotation) {
            g_appliedActorRotations[item.key] = {item.entity, item.rotation};
        } else {
            // A one-time zero orientation is enough; then let ped AI resume its
            // normal heading instead of pinning the actor at zero forever.
            g_appliedActorRotations.erase(item.key);
        }
        if (changed) {
            const Vec3 appliedPosition = GetEntityPosition(item.entity);
            const MatrixLayout* appliedMatrix = placeable->matrix;
            WriteLog("Applied actor orientation deg=(%.2f,%.2f,%.2f) matrix=%p promoted=%d yawOnlySimple=%d api=%s posSource=%s rwMatrixSync=%d positionCorrection=(%.3f,%.3f,%.3f) forward=(%.3f,%.3f,%.3f) pos=(%.2f,%.2f,%.2f) (S%d:#%llu).",
                     item.rotation.x, item.rotation.y, item.rotation.z,
                     static_cast<void*>(placeable->matrix),
                     (!hadFullMatrix && placeable->matrix) ? 1 : 0,
                     yawOnlySimpleTransform ? 1 : 0,
                     orientationApi,
                     positionSource,
                     rwMatrixSync ? 1 : 0,
                     positionCorrection.x, positionCorrection.y, positionCorrection.z,
                     appliedMatrix ? appliedMatrix->xy : 0.0f,
                     appliedMatrix ? appliedMatrix->yy : 1.0f,
                     appliedMatrix ? appliedMatrix->zy : 0.0f,
                     appliedPosition.x, appliedPosition.y, appliedPosition.z,
                     item.key.ownerSlot,
                     static_cast<unsigned long long>(item.key.uid));
        }
    }
}

static void HookedPedRender(void* ped) {
    const auto trace = g_actorRenderTrace.find(ped);
    if (trace != g_actorRenderTrace.end() && (trace->second & 0x01u) == 0) {
        trace->second |= 0x01u;
        const auto* prefix = static_cast<const EntityPrefixLayout*>(ped);
        const Vec3 pos = GetEntityPosition(ped);
        WriteLog("ACTOR_RENDER CPed::Render entered ptr=%p model=%d visible=%d rwObject=%p pos=(%.2f,%.2f,%.2f).",
                 ped, static_cast<int>(prefix->modelIndex),
                 (prefix->flags & kEntityVisibleMask) ? 1 : 0,
                 prefix->rwObject, pos.x, pos.y, pos.z);
    }
    if (g_origPedRender) reinterpret_cast<RenderEntityFn>(g_origPedRender)(ped);
}

static void HookedEntityRender(void* entity) {
    const auto trace = g_actorRenderTrace.find(entity);
    if (trace != g_actorRenderTrace.end() && (trace->second & 0x02u) == 0) {
        trace->second |= 0x02u;
        const auto* prefix = static_cast<const EntityPrefixLayout*>(entity);
        const int rwType = prefix->rwObject
            ? static_cast<int>(*static_cast<const uint8_t*>(prefix->rwObject)) : -1;
        const Vec3 pos = GetEntityPosition(entity);
        WriteLog("ACTOR_RENDER CEntity::Render reached ptr=%p model=%d rwObject=%p rwType=%d flags=0x%llx pos=(%.2f,%.2f,%.2f).",
                 entity, static_cast<int>(prefix->modelIndex), prefix->rwObject,
                 rwType, static_cast<unsigned long long>(prefix->flags),
                 pos.x, pos.y, pos.z);
    }
    if (g_origEntityRender) reinterpret_cast<RenderEntityFn>(g_origEntityRender)(entity);
}

static void AuditLiveActors() {
    const uint64_t frame = ++g_actorAuditFrame;
    if (frame != 1 && frame != 60 && frame != 180 && frame != 600) return;

    for (const auto& [ped, renderTrace] : g_actorRenderTrace) {
        if (!ped) continue;
        const int poolValid = g_isPedPointerValid
            ? (g_isPedPointerValid(ped) ? 1 : 0) : -1;
        if (poolValid != 1) {
            WriteLog("ACTOR_AUDIT frame=%llu ptr=%p poolValid=%d renderTrace=0x%x; dereference skipped.",
                     static_cast<unsigned long long>(frame), ped, poolValid,
                     static_cast<unsigned>(renderTrace));
            // Only release when the pool validator positively confirms the ped
            // is gone. An unavailable validator (-1) is not proof of deletion.
            if (poolValid == 0) {
                ForgetActorAnimationTracking(ped);
                ReleaseActorAnimationBlockRefs(ped);
            }
            continue;
        }

        const auto* prefix = static_cast<const EntityPrefixLayout*>(ped);
        const Vec3 pos = GetEntityPosition(ped);
        const int onScreen = g_getEntityOnScreen
            ? (g_getEntityOnScreen(ped) ? 1 : 0) : -1;
        const int rwType = prefix->rwObject
            ? static_cast<int>(*static_cast<const uint8_t*>(prefix->rwObject)) : -1;
        WriteLog("ACTOR_AUDIT frame=%llu ptr=%p poolValid=%d model=%d seed=%u visible=%d rwObject=%p rwType=%d onScreen=%d renderTrace=0x%x pos=(%.2f,%.2f,%.2f).",
                 static_cast<unsigned long long>(frame), ped, poolValid,
                 static_cast<int>(prefix->modelIndex),
                 static_cast<unsigned>(prefix->randomSeed),
                 (prefix->flags & kEntityVisibleMask) ? 1 : 0,
                 prefix->rwObject, rwType, onScreen,
                 static_cast<unsigned>(renderTrace), pos.x, pos.y, pos.z);
    }
}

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
        ApplyPendingActorAnimations();
        ApplyPendingActorRotations();
        UpdateSelectionMarker();
        AuditLiveActors();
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
    g_catalog.LoadBuiltInDefaults();
    const bool loadedStockObjects = g_catalog.LoadEmbeddedStockCatalog();
    // Stock catalog data is embedded into the plugin at build time. No catalog files are needed on the device.
    const bool loadedCustom = false;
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
        g_loadAllModels       = reinterpret_cast<LoadAllModelsFn>(aml->GetSym(gameLib, "_ZN10CStreaming22LoadAllRequestedModelsEb"));
        g_requestSpecialChar  = reinterpret_cast<RequestSpecialCharFn>(
            aml->GetSym(gameLib, "_ZN10CStreaming18RequestSpecialCharEiPKci"));
        g_cobjectCreate       = reinterpret_cast<CObjectCreateFn>(aml->GetSym(gameLib, "_ZN7CObject6CreateEib"));
        g_createCarForScript  = reinterpret_cast<CreateCarForScriptFn>(aml->GetSym(gameLib, "_ZN8CCarCtrl18CreateCarForScriptEi7CVectorh"));
        g_populationAddPed    = reinterpret_cast<PopulationAddPedFn>(aml->GetSym(gameLib, "_ZN11CPopulation6AddPedE8ePedTypejRK7CVectorb"));
        g_setPedCreatedBy     = reinterpret_cast<SetPedCreatedByFn>(aml->GetSym(gameLib, "_ZN4CPed16SetCharCreatedByEh"));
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
        g_clumpOffsetSymbolAddress = aml->GetSym(gameLib, "ClumpOffset");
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
        g_blendActorAnimation = reinterpret_cast<BlendActorAnimationFn>(
            aml->GetSym(gameLib, "_ZN12CAnimManager14BlendAnimationEP7RpClump12AssocGroupId11AnimationIdf"));
        g_getFirstActorAnimation = reinterpret_cast<FirstActorAnimationAssociationFn>(
            aml->GetSym(gameLib, "_Z35RpAnimBlendClumpGetFirstAssociationP7RpClump"));
        g_getNextActorAnimation = reinterpret_cast<NextActorAnimationAssociationFn>(
            aml->GetSym(gameLib, "_Z29RpAnimBlendGetNextAssociationP21CAnimBlendAssociation"));
        g_setActorAnimationBlend = reinterpret_cast<SetActorAnimationBlendFn>(
            aml->GetSym(gameLib, "_ZN21CAnimBlendAssociation8SetBlendEff"));
        g_addActorAnimation = reinterpret_cast<AddActorAnimationFn>(
            aml->GetSym(gameLib, "_ZN12CAnimManager12AddAnimationEP7RpClump12AssocGroupId11AnimationId"));
        g_getAnimationBlockName = reinterpret_cast<GetAnimationBlockNameFn>(
            aml->GetSym(gameLib, "_ZN12CAnimManager16GetAnimBlockNameE12AssocGroupId"));
        g_getAnimationBlockIndex = reinterpret_cast<GetAnimationBlockIndexFn>(
            aml->GetSym(gameLib, "_ZN12CAnimManager22GetAnimationBlockIndexEPKc"));
        g_getAnimationBlock = reinterpret_cast<GetAnimationBlockFn>(
            aml->GetSym(gameLib, "_ZN12CAnimManager17GetAnimationBlockEPKc"));
        g_getActorAnimationHierarchy = reinterpret_cast<GetActorAnimationHierarchyFn>(
            aml->GetSym(gameLib, "_ZN12CAnimManager12GetAnimationEPKcPK10CAnimBlock"));
        g_blendActorAnimationHierarchy = reinterpret_cast<BlendActorAnimationHierarchyFn>(
            aml->GetSym(gameLib, "_ZN12CAnimManager14BlendAnimationEP7RpClumpP19CAnimBlendHierarchyif"));
        g_isObjectInCdImage = reinterpret_cast<IsObjectInCdImageFn>(
            aml->GetSym(gameLib, "_ZN10CStreaming17IsObjectInCdImageEi"));
        g_getActorAnimationAssociationByName =
            reinterpret_cast<GetActorAnimationAssociationByNameFn>(
                aml->GetSym(gameLib, "_ZN12CAnimManager18GetAnimAssociationE12AssocGroupIdPKc"));
        g_addAnimBlockRef = reinterpret_cast<AnimBlockRefFn>(
            aml->GetSym(gameLib, "_ZN12CAnimManager15AddAnimBlockRefEi"));
        g_removeAnimBlockRef = reinterpret_cast<AnimBlockRefFn>(
            aml->GetSym(gameLib, "_ZN12CAnimManager18RemoveAnimBlockRefEi"));
        WriteLog("Actor animation symbol resolution (BlendAnimation=%p AddAnimation=%p GetAnimBlockName=%p GetAnimationBlockIndex=%p AddAnimBlockRef=%p RemoveAnimBlockRef=%p).",
                 reinterpret_cast<void*>(g_blendActorAnimation),
                 reinterpret_cast<void*>(g_addActorAnimation),
                 reinterpret_cast<void*>(g_getAnimationBlockName),
                 reinterpret_cast<void*>(g_getAnimationBlockIndex),
                 reinterpret_cast<void*>(g_addAnimBlockRef),
                 reinterpret_cast<void*>(g_removeAnimBlockRef));
        WriteLog("Actor animation IFP APIs (GetAnimationBlock=%p GetAnimationByName=%p BlendHierarchy=%p IsObjectInCdImage=%p).",
                 reinterpret_cast<void*>(g_getAnimationBlock),
                 reinterpret_cast<void*>(g_getActorAnimationHierarchy),
                 reinterpret_cast<void*>(g_blendActorAnimationHierarchy),
                 reinterpret_cast<void*>(g_isObjectInCdImage));
        WriteLog("Actor animation name resolver (GetAnimAssociationByName=%p).",
                 reinterpret_cast<void*>(g_getActorAnimationAssociationByName));
        WriteLog("Actor animation association APIs (first=%p next=%p setBlend=%p).",
                 reinterpret_cast<void*>(g_getFirstActorAnimation),
                 reinterpret_cast<void*>(g_getNextActorAnimation),
                 reinterpret_cast<void*>(g_setActorAnimationBlend));

        g_getEntityOnScreen = reinterpret_cast<EntityGetOnScreenFn>(
            aml->GetSym(gameLib, "_ZN7CEntity13GetIsOnScreenEv"));

        const uintptr_t entityRenderAddr = aml->GetSym(gameLib, "_ZN7CEntity6RenderEv");
        const uintptr_t pedRenderAddr = aml->GetSym(gameLib, "_ZN4CPed6RenderEv");
        if (entityRenderAddr) {
            aml->Hook(reinterpret_cast<void*>(entityRenderAddr),
                      reinterpret_cast<void*>(&HookedEntityRender), &g_origEntityRender);
        }
        if (pedRenderAddr) {
            aml->Hook(reinterpret_cast<void*>(pedRenderAddr),
                      reinterpret_cast<void*>(&HookedPedRender), &g_origPedRender);
        }
        WriteLog("Actor render diagnostics hooks (CPed::Render=%p CEntity::Render=%p GetIsOnScreen=%p).",
                 reinterpret_cast<void*>(pedRenderAddr),
                 reinterpret_cast<void*>(entityRenderAddr),
                 reinterpret_cast<void*>(g_getEntityOnScreen));
        g_userPause           = reinterpret_cast<volatile uint8_t*>(aml->GetSym(gameLib, "_ZN6CTimer11m_UserPauseE"));
        g_codePause           = reinterpret_cast<volatile uint8_t*>(aml->GetSym(gameLib, "_ZN6CTimer11m_CodePauseE"));

        WriteLog("Symbols: player=%p coors=%p groundZ=%p req=%p reqSpecial=%p load=%p obj=%p car=%p ped=%p setPedCreatedBy=%p add=%p rem=%p remRefs=%p objValid=%p vehValid=%p pedValid=%p objPool=%p vehPool=%p pedPool=%p pedIntelPool=%p taskPool=%p streamInfo=%p matrixRotate=%p setOrientation=%p allocateMatrix=%p updateFrame=%p blendAnimation=%p addAnimation=%p getAnimBlockIndex=%p",
                 reinterpret_cast<void*>(g_findPlayerPed),
                 reinterpret_cast<void*>(g_findPlayerCoors),
                 reinterpret_cast<void*>(g_findGroundZ),
                 reinterpret_cast<void*>(g_requestModel),
                 reinterpret_cast<void*>(g_requestSpecialChar),
                 reinterpret_cast<void*>(g_loadAllModels),
                 reinterpret_cast<void*>(g_cobjectCreate),
                 reinterpret_cast<void*>(g_createCarForScript),
                 reinterpret_cast<void*>(g_populationAddPed),
                 reinterpret_cast<void*>(g_setPedCreatedBy),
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
                 reinterpret_cast<void*>(g_setPlaceableOrientation),
                 reinterpret_cast<void*>(g_allocatePlaceableMatrix),
                 
                 reinterpret_cast<void*>(g_updateRwFrame),
                 reinterpret_cast<void*>(g_blendActorAnimation),
                 reinterpret_cast<void*>(g_addActorAnimation),
                 reinterpret_cast<void*>(g_getAnimationBlockIndex));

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
