/*  Copyright 2026 - RiiK
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */

#include "visual.hpp"

#include "../../utils/logger.h"
#include "../../utils/offsets.h"
#include "../../utils/resolver.h"
#include "../../utils/settings_registry.h"

#include <MinHook.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace Visual::EspShared
{
  struct Vector3
  {
    float x;
    float y;
    float z;
  };

  struct RaycastHit
  {
    Vector3  point;     // 0x00
    Vector3  normal;    // 0x0C
    uint32_t faceId;    // 0x18
    float    distance;  // 0x1C
    float    uvX;       // 0x20
    float    uvY;       // 0x24
    int32_t  collider;  // 0x28
    int32_t  pad;       // 0x2C
  };

  struct NetworkId
  {
    uint32_t raw;
  };

  enum class TeamRelation : int32_t
  {
    Unknown  = 0,
    Friendly = 1,
    Enemy    = 2,
  };

  struct TrackedPlayer
  {
    ULONGLONG lastSeenMs{0};
    ULONGLONG lastNameQueryMs{0};
    bool      hasName{false};
    char      cachedName[64]{};
  };

  struct FrameContext
  {
    void*     camera{nullptr};
    Vector3   camPos{};
    bool      hasCamPos{false};
    bool      bodyOn{false};
    bool      overlayOn{false};
    bool      nameOn{false};
    bool      healthOn{false};
    bool      needHeadCenter{false};
    bool      needHeadLos{false};
    bool      needBodyLos{false};
    ULONGLONG nowMs{0};
  };

  static bool                            g_teamCheck = true;
  static std::atomic<SnapshotConsumerFn> g_snapshotConsumer{nullptr};
  static std::atomic<bool>               g_shuttingDown{false};
  static std::atomic<int>                g_inFlightHooks{0};

  struct HookCallGuard
  {
    HookCallGuard() { g_inFlightHooks.fetch_add(1, std::memory_order_acq_rel); }
    ~HookCallGuard() { g_inFlightHooks.fetch_sub(1, std::memory_order_release); }
  };

  using PlayerVisuals_Present_t               = void (*)(void* self);
  using PlayerVisualLatePresent_LatePresent_t = void (*)(void* self, const void* runnerState, void* bus);
  using PlayerVisuals_GetIsFpsCharacter_t     = bool (*)(void* self);
  using PlayerVisuals_GetPlayerTeamRelation_t = TeamRelation (*)(void* self);
  using EcsComponentBeh_GetId_t               = NetworkId (*)(void* self);
  using MatchPresentation_TryGetGameModePlayerData_t =
    bool (*)(void* self, NetworkId entityRef, void** outPlayerStanding);
  using PlayerStanding_GetName_t      = const void* (*)(void* self);
  using HealthComponent_GetState_t    = void* (*)(void* self);
  using HealthState_GetPercentage_t   = float (*)(void* healthState);
  using Camera_GetMain_t              = void* (*)();
  using Camera_GetAllCameras_t        = void* (*)();
  using Camera_GetOrthographic_t      = bool (*)(void* camera);
  using Camera_GetDepth_t             = float (*)(void* camera);
  using Camera_WorldToViewportPoint_t = Vector3 (*)(void* camera, Vector3 position);
  using Component_GetTransform_t      = void* (*)(void* component);
  using Transform_GetPosition_t       = Vector3 (*)(void* transform);
  using Transform_GetRoot_t           = void* (*)(void* transform);
  using Physics_Linecast_t =
    bool (*)(Vector3 start, Vector3 end, RaycastHit* hitInfo, int32_t layerMask, int32_t queryTriggerInteraction);
  using RaycastHit_GetCollider_t                                                  = void* (*)(RaycastHit* hit);

  static PlayerVisuals_Present_t                      g_origPresent               = nullptr;
  static PlayerVisualLatePresent_LatePresent_t        g_origLatePresent           = nullptr;
  static PlayerVisuals_GetIsFpsCharacter_t            g_fnGetIsFpsCharacter       = nullptr;
  static PlayerVisuals_GetPlayerTeamRelation_t        g_fnGetPlayerTeamRelation   = nullptr;
  static EcsComponentBeh_GetId_t                      g_fnGetId                   = nullptr;
  static MatchPresentation_TryGetGameModePlayerData_t g_fnTryGetPlayerData        = nullptr;
  static PlayerStanding_GetName_t                     g_fnPlayerStandingGetName   = nullptr;
  static HealthComponent_GetState_t                   g_fnHealthComponentGetState = nullptr;
  static HealthState_GetPercentage_t                  g_fnHealthStateGetPct       = nullptr;
  static Camera_GetMain_t                             g_fnCameraGetMain           = nullptr;
  static Camera_GetAllCameras_t                       g_fnCameraGetAll            = nullptr;
  static Camera_GetOrthographic_t                     g_fnCameraGetOrthographic   = nullptr;
  static Camera_GetDepth_t                            g_fnCameraGetDepth          = nullptr;
  static Camera_WorldToViewportPoint_t                g_fnWorldToViewportPoint    = nullptr;
  static Component_GetTransform_t                     g_fnComponentGetTransform   = nullptr;
  static Transform_GetPosition_t                      g_fnTransformGetPosition    = nullptr;
  static Transform_GetRoot_t                          g_fnTransformGetRoot        = nullptr;
  static Physics_Linecast_t                           g_fnPhysicsLinecast         = nullptr;
  static RaycastHit_GetCollider_t                     g_fnRaycastHitGetCollider   = nullptr;

  static int32_t                                      g_offCharacterView    = offsets::kPlayerVisuals_CharacterView;
  static int32_t                                      g_offMatch            = offsets::kPlayerVisuals_Match;
  static int32_t                                      g_offHealthComponent  = offsets::kPlayerVisuals_HealthComponent;
  static int32_t                                      g_offCurrentHitboxSet = offsets::kPlayerVisuals_CurrentHitboxSet;
  static int32_t                                      g_offRenderedAlive = offsets::kPlayerVisuals_RenderedAliveState;
  static int32_t                                      g_offHeadHitbox    = offsets::kHitboxSet_AimAssistHeadHitbox;
  static int32_t    g_offPlayerName = offsets::kPlayerStanding_Profile + offsets::kParticipantProfile_Name;

  // Double-buffered snapshots: LatePresent builds into g_stagingSnapshots (lock-free),
  // swaps once into g_publishedSnapshots; RenderOverlay copies once into g_renderSnapshots.
  static std::mutex g_snapshotMutex;
  static std::vector<PlayerSnapshot>                  g_stagingSnapshots;
  static std::vector<PlayerSnapshot>                  g_publishedSnapshots;
  static std::vector<PlayerSnapshot>                  g_renderSnapshots;
  static ULONGLONG                                    g_publishedMs  = 0;
  static uint64_t                                     g_publishedSeq = 0;

  static std::unordered_map<uintptr_t, TrackedPlayer> g_trackedVisuals;
  static void*                                        g_cachedGameplayCam = nullptr;
  static ULONGLONG                                    g_lastCamRefreshMs  = 0;

  bool                                                IsValidUnityObject(const void* obj)
  {
    if (!obj) {
      return false;
    }
    const void* cachedPtr =
      *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(obj) + offsets::kUnityObject_CachedPtr);
    return cachedPtr != nullptr;
  }

  bool ViewportToScreen(float vx, float vy, float screenWidth, float screenHeight, float& outX, float& outY)
  {
    if (!std::isfinite(vx) || !std::isfinite(vy) || vx < 0.0f || vx > 1.0f || vy < 0.0f || vy > 1.0f) {
      return false;
    }
    outX = vx * screenWidth;
    outY = (1.0f - vy) * screenHeight;
    return true;
  }

  bool ComputeScreenBox(const PlayerSnapshot& p, float screenWidth, float screenHeight, ScreenBox& out, float minHeight)
  {
    if (
      !std::isfinite(p.minVx) || !std::isfinite(p.maxVx) || !std::isfinite(p.minVy) || !std::isfinite(p.maxVy)
      || p.maxVx < 0.0f || p.minVx > 1.0f || p.maxVy < 0.0f || p.minVy > 1.0f
    ) {
      return false;
    }

    const float topY      = (1.0f - p.maxVy) * screenHeight;
    const float bottomY   = (1.0f - p.minVy) * screenHeight;
    const float boxHeight = bottomY - topY;
    if (!std::isfinite(boxHeight) || boxHeight < minHeight) {
      return false;
    }

    const float centerX  = ((p.minVx + p.maxVx) * 0.5f) * screenWidth;
    const float boxWidth = boxHeight * 0.55f;
    out.left             = centerX - boxWidth * 0.5f;
    out.right            = centerX + boxWidth * 0.5f;
    out.top              = topY;
    out.bottom           = bottomY;
    out.width            = boxWidth;
    out.height           = boxHeight;
    out.centerX          = centerX;
    return true;
  }

  static bool
  HasLineOfSight(const Vector3& camPos, const Vector3& targetPos, void* feetTransform, void*& cachedTargetRoot)
  {
    if (!g_fnPhysicsLinecast) {
      return true;
    }

    const float dx   = targetPos.x - camPos.x;
    const float dy   = targetPos.y - camPos.y;
    const float dz   = targetPos.z - camPos.z;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!std::isfinite(dist) || !(dist >= 0.6f)) {
      return true;
    }

    // Start slightly ahead of the camera so the ray never clips our own local collider
    constexpr float   kStartOffset        = 0.45f;
    constexpr int32_t kDefaultRaycastMask = -5;  // Physics.DefaultRaycastLayers (~IgnoreRaycast)
    constexpr int32_t kIgnoreTriggers     = 1;   // QueryTriggerInteraction.Ignore

    const float       invDist             = 1.0f / dist;
    const Vector3     start{
      camPos.x + dx * invDist * kStartOffset,
      camPos.y + dy * invDist * kStartOffset,
      camPos.z + dz * invDist * kStartOffset,
    };

    RaycastHit hit{};
    if (!g_fnPhysicsLinecast(start, targetPos, &hit, kDefaultRaycastMask, kIgnoreTriggers)) {
      return true;
    }

    const float segLen = dist - kStartOffset;
    if (hit.distance + 0.35f >= segLen) {
      return true;
    }

    if (!cachedTargetRoot && feetTransform && g_fnTransformGetRoot) {
      cachedTargetRoot = g_fnTransformGetRoot(feetTransform);
    }

    if (cachedTargetRoot && g_fnRaycastHitGetCollider && g_fnComponentGetTransform && g_fnTransformGetRoot) {
      void* hitCol = g_fnRaycastHitGetCollider(&hit);
      if (IsValidUnityObject(hitCol)) {
        void* hitTf = g_fnComponentGetTransform(hitCol);
        if (IsValidUnityObject(hitTf) && g_fnTransformGetRoot(hitTf) == cachedTargetRoot) {
          return true;
        }
      }
    }

    return false;
  }

  static void* FindGameplayCamera(ULONGLONG nowMs)
  {
    if (IsValidUnityObject(g_cachedGameplayCam) && nowMs >= g_lastCamRefreshMs && (nowMs - g_lastCamRefreshMs) < 1000) {
      return g_cachedGameplayCam;
    }

    g_lastCamRefreshMs  = nowMs;
    g_cachedGameplayCam = nullptr;

    if (g_fnCameraGetAll && g_fnCameraGetOrthographic) {
      void* camArray = g_fnCameraGetAll();
      if (camArray) {
        const auto*   base  = static_cast<const uint8_t*>(camArray);
        const int64_t count = *reinterpret_cast<const int64_t*>(base + offsets::kIl2CppArray_Length);
        if (count > 0 && count <= 64) {
          void* const* items     = reinterpret_cast<void* const*>(base + offsets::kIl2CppArray_Items);
          void*        bestCam   = nullptr;
          float        bestDepth = 1e9f;

          for (int64_t i = 0; i < count; ++i) {
            void* cam = items[i];
            if (!IsValidUnityObject(cam) || g_fnCameraGetOrthographic(cam)) {
              continue;
            }
            const float depth = g_fnCameraGetDepth ? g_fnCameraGetDepth(cam) : 0.0f;
            if (!bestCam || depth < bestDepth) {
              bestCam   = cam;
              bestDepth = depth;
            }
          }

          if (bestCam) {
            g_cachedGameplayCam = bestCam;
            return bestCam;
          }
        }
      }
    }

    if (g_fnCameraGetMain) {
      void* mainCam = g_fnCameraGetMain();
      if (IsValidUnityObject(mainCam)) {
        g_cachedGameplayCam = mainCam;
        return mainCam;
      }
    }

    return nullptr;
  }

  static bool ReadIl2CppStringUtf8(const void* il2cppString, char* outBuf, size_t outBufSize)
  {
    if (!il2cppString || !outBuf || outBufSize == 0) {
      return false;
    }

    const auto* base = static_cast<const uint8_t*>(il2cppString);
    int32_t     len  = *reinterpret_cast<const int32_t*>(base + offsets::kIl2CppString_Length);
    if (len <= 0 || len > 128) {
      return false;
    }

    char        tmp[128 * 3 + 1];
    const auto* utf16 = reinterpret_cast<const wchar_t*>(base + offsets::kIl2CppString_Chars);
    int written = WideCharToMultiByte(CP_UTF8, 0, utf16, len, tmp, static_cast<int>(sizeof(tmp) - 1), nullptr, nullptr);
    if (written <= 0) {
      outBuf[0] = '\0';
      return false;
    }

    size_t copyLen = static_cast<size_t>(written);
    if (copyLen >= outBufSize) {
      copyLen = outBufSize - 1;
      // Back off past UTF-8 continuation bytes (10xxxxxx)
      while (copyLen > 0 && (static_cast<uint8_t>(tmp[copyLen]) & 0xC0) == 0x80) {
        --copyLen;
      }
    }

    std::memcpy(outBuf, tmp, copyLen);
    outBuf[copyLen] = '\0';
    return true;
  }

  static void
  ResolveHeadWorldPositions(void* self, const Vector3& feetWorld, Vector3& outHeadTop, Vector3& outHeadCenter)
  {
    outHeadTop    = {feetWorld.x, feetWorld.y + 2.1f, feetWorld.z};
    outHeadCenter = {feetWorld.x, feetWorld.y + 1.75f, feetWorld.z};

    if (g_offCurrentHitboxSet <= 0 || g_offHeadHitbox <= 0) {
      return;
    }

    void* hitboxSet = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(self) + g_offCurrentHitboxSet);
    if (!IsValidUnityObject(hitboxSet)) {
      return;
    }

    void* headHitbox = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(hitboxSet) + g_offHeadHitbox);
    if (!IsValidUnityObject(headHitbox)) {
      return;
    }

    void* headTransform = g_fnComponentGetTransform(headHitbox);
    if (!IsValidUnityObject(headTransform)) {
      return;
    }

    Vector3 h = g_fnTransformGetPosition(headTransform);
    if (std::isfinite(h.x) && std::isfinite(h.y) && std::isfinite(h.z) && h.y > feetWorld.y + 1.2f) {
      outHeadCenter = h;
      outHeadTop    = {h.x, h.y + 0.35f, h.z};
    }
  }

  static void EvaluatePlayerLos(
    const FrameContext& ctx,
    void*               feetTransform,
    const Vector3&      feetWorld,
    const Vector3&      headCenterWorld,
    PlayerSnapshot&     snap
  )
  {
    if ((!ctx.needHeadLos && !ctx.needBodyLos) || !snap.isEnemy || !ctx.hasCamPos || !g_fnPhysicsLinecast) {
      return;
    }

    const bool onScreen = snap.maxVx >= 0.0f && snap.minVx <= 1.0f && snap.maxVy >= 0.0f && snap.minVy <= 1.0f;
    if (!onScreen) {
      snap.headVisible = false;
      snap.bodyVisible = false;
      return;
    }

    void* targetRoot = nullptr;
    if (ctx.needHeadLos) {
      snap.headVisible = HasLineOfSight(ctx.camPos, headCenterWorld, feetTransform, targetRoot);
    }
    if (ctx.needBodyLos) {
      const Vector3 bodyWorld{
        feetWorld.x,
        feetWorld.y + (headCenterWorld.y - feetWorld.y) * 0.65f,
        feetWorld.z,
      };
      snap.bodyVisible = HasLineOfSight(ctx.camPos, bodyWorld, feetTransform, targetRoot);
    }
  }

  static float ReadPlayerHealthPct(void* self)
  {
    if (g_offHealthComponent <= 0 || !g_fnHealthComponentGetState) {
      return -1.0f;
    }

    void* healthComp = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(self) + g_offHealthComponent);
    if (!IsValidUnityObject(healthComp)) {
      return -1.0f;
    }

    // Guard against Photon Fusion throwing InvalidOperationException when NetworkBehaviour::Ptr is null
    void* netPtr =
      *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(healthComp) + offsets::kNetworkBehaviour_Ptr);
    void* statePtr = netPtr ? g_fnHealthComponentGetState(healthComp) : nullptr;
    if (!statePtr) {
      return -1.0f;
    }

    float pct = -1.0f;
    if (g_fnHealthStateGetPct) {
      pct = g_fnHealthStateGetPct(statePtr);
    }
    else {
      const auto*   sb    = static_cast<const uint8_t*>(statePtr);
      const int32_t curHp = *reinterpret_cast<const int32_t*>(sb + offsets::kHealthState_Health);
      const int32_t maxHp = *reinterpret_cast<const int32_t*>(sb + offsets::kHealthState_MaxHealth);
      if (maxHp > 0) {
        pct = static_cast<float>(curHp) / static_cast<float>(maxHp);
      }
    }

    if (pct >= 0.0f && std::isfinite(pct)) {
      return std::clamp(pct, 0.0f, 1.0f);
    }
    return -1.0f;
  }

  static void PopulatePlayerName(void* self, TrackedPlayer& tracked, ULONGLONG nowMs, char (&outName)[64])
  {
    if (
      !tracked.hasName && nowMs >= tracked.lastNameQueryMs && (nowMs - tracked.lastNameQueryMs) >= 1000 && g_fnGetId
      && g_fnTryGetPlayerData && g_offMatch > 0 && (g_fnPlayerStandingGetName || g_offPlayerName > 0)
    ) {
      tracked.lastNameQueryMs = nowMs;
      void* match             = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(self) + g_offMatch);
      if (match) {
        NetworkId id             = g_fnGetId(self);
        void*     playerStanding = nullptr;
        if (g_fnTryGetPlayerData(match, id, &playerStanding) && playerStanding) {
          const void* nameStr =
            g_fnPlayerStandingGetName
              ? g_fnPlayerStandingGetName(playerStanding)
              : *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(playerStanding) + g_offPlayerName);
          tracked.hasName = ReadIl2CppStringUtf8(nameStr, tracked.cachedName, sizeof(tracked.cachedName));
        }
      }
    }

    if (tracked.hasName) {
      std::memcpy(outName, tracked.cachedName, sizeof(outName));
    }
  }

  static void UpdatePlayerEsp(void* self, uintptr_t key, TrackedPlayer& tracked, const FrameContext& ctx)
  {
    if (g_fnGetIsFpsCharacter && g_fnGetIsFpsCharacter(self)) {
      BodyEsp::OnPlayerUpdate(self, key, false, false);
      return;
    }

    bool isAlive = true;
    if (g_offRenderedAlive > 0) {
      isAlive = *reinterpret_cast<const bool*>(static_cast<const uint8_t*>(self) + g_offRenderedAlive);
    }

    if ((!ctx.bodyOn && !ctx.overlayOn) || !isAlive) {
      BodyEsp::OnPlayerUpdate(self, key, false, false);
      return;
    }

    TeamRelation relation = g_fnGetPlayerTeamRelation ? g_fnGetPlayerTeamRelation(self) : TeamRelation::Enemy;
    const bool   isEnemy  = (relation != TeamRelation::Friendly);
    const bool   teamChk  = std::atomic_ref<bool>(g_teamCheck).load(std::memory_order_relaxed);
    if (teamChk && !isEnemy) {
      BodyEsp::OnPlayerUpdate(self, key, false, false);
      return;
    }

    BodyEsp::OnPlayerUpdate(self, key, ctx.bodyOn, isEnemy);

    if (
      !ctx.overlayOn || !ctx.camera || !g_fnWorldToViewportPoint || !g_fnComponentGetTransform
      || !g_fnTransformGetPosition
    ) {
      return;
    }

    void* bodyComponent = self;
    if (g_offCharacterView > 0) {
      void* charView = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(self) + g_offCharacterView);
      if (IsValidUnityObject(charView)) {
        bodyComponent = charView;
      }
    }
    if (!IsValidUnityObject(bodyComponent)) {
      return;
    }

    void* feetTransform = g_fnComponentGetTransform(bodyComponent);
    if (!IsValidUnityObject(feetTransform)) {
      return;
    }

    const Vector3 feetWorld = g_fnTransformGetPosition(feetTransform);
    if (!std::isfinite(feetWorld.x) || !std::isfinite(feetWorld.y) || !std::isfinite(feetWorld.z)) {
      return;
    }

    const Vector3 feetVp = g_fnWorldToViewportPoint(ctx.camera, feetWorld);
    if (!std::isfinite(feetVp.x) || !std::isfinite(feetVp.y) || !(feetVp.z > 0.01f)) {
      return;
    }

    Vector3 headWorld{};
    Vector3 headCenterWorld{};
    ResolveHeadWorldPositions(self, feetWorld, headWorld, headCenterWorld);

    const Vector3 headVp = g_fnWorldToViewportPoint(ctx.camera, headWorld);
    if (!std::isfinite(headVp.x) || !std::isfinite(headVp.y) || !(headVp.z > 0.01f)) {
      return;
    }

    const float boxH = std::abs(headVp.y - feetVp.y);
    if (!std::isfinite(boxH) || !(boxH >= 0.002f)) {
      return;
    }

    PlayerSnapshot snap{};
    snap.key     = key;
    snap.minVx   = std::min(feetVp.x, headVp.x);
    snap.maxVx   = std::max(feetVp.x, headVp.x);
    snap.minVy   = std::min(feetVp.y, headVp.y);
    snap.maxVy   = std::max(feetVp.y, headVp.y);
    snap.feetVx  = feetVp.x;
    snap.feetVy  = feetVp.y;
    snap.headVx  = headVp.x;
    snap.headVy  = headVp.y;
    snap.isEnemy = isEnemy;

    if (ctx.needHeadCenter) {
      const Vector3 headCenterVp = g_fnWorldToViewportPoint(ctx.camera, headCenterWorld);
      if (std::isfinite(headCenterVp.x) && std::isfinite(headCenterVp.y) && headCenterVp.z > 0.01f) {
        snap.headVx = headCenterVp.x;
        snap.headVy = headCenterVp.y;
      }
    }

    EvaluatePlayerLos(ctx, feetTransform, feetWorld, headCenterWorld, snap);
    if (ctx.healthOn) {
      snap.healthPct = ReadPlayerHealthPct(self);
    }
    if (ctx.nameOn) {
      PopulatePlayerName(self, tracked, ctx.nowMs, snap.name);
    }

    g_stagingSnapshots.push_back(snap);
  }

  static void HookedPlayerVisualsPresent(void* self)
  {
    HookCallGuard guard{};
    if (g_origPresent) {
      g_origPresent(self);
    }

    if (g_shuttingDown.load(std::memory_order_acquire) || !IsValidUnityObject(self)) {
      return;
    }

    const ULONGLONG nowMs = GetTickCount64();
    const auto      key   = reinterpret_cast<uintptr_t>(self);
    auto&           entry = g_trackedVisuals[key];
    entry.lastSeenMs      = nowMs;
  }

  static void HookedLatePresent(void* self, const void* runnerState, void* bus)
  {
    HookCallGuard guard{};
    if (g_origLatePresent) {
      g_origLatePresent(self, runnerState, bus);
    }

    if (g_shuttingDown.load(std::memory_order_acquire) || g_trackedVisuals.empty()) {
      return;
    }

    const bool            bodyOn     = BodyEsp::IsEnabled();
    const bool            boxOn      = BoxEsp::IsEnabled();
    const bool            nameOn     = NameEsp::IsEnabled();
    const bool            healthOn   = HealthEsp::IsEnabled();
    const bool            snaplineOn = SnaplineEsp::IsEnabled();
    const bool            headDotOn  = HeadDotEsp::IsEnabled();
    const auto            consumer   = g_snapshotConsumer.load(std::memory_order_acquire);
    const SnapshotRequest req        = consumer ? consumer() : SnapshotRequest{};
    const bool            overlayOn  = boxOn || nameOn || healthOn || snaplineOn || headDotOn || req.active;

    const ULONGLONG       nowMs      = GetTickCount64();

    // Prune stale entries first
    for (auto it = g_trackedVisuals.begin(); it != g_trackedVisuals.end();) {
      auto*      pv    = reinterpret_cast<void*>(it->first);
      const bool stale = (nowMs > it->second.lastSeenMs) && ((nowMs - it->second.lastSeenMs) > 250);
      if (stale || !IsValidUnityObject(pv)) {
        BodyEsp::OnPlayerPruned(it->first);
        it = g_trackedVisuals.erase(it);
      }
      else {
        ++it;
      }
    }

    if (g_trackedVisuals.empty()) {
      g_cachedGameplayCam = nullptr;
    }

    static bool s_wasIdle = true;
    if (!bodyOn && !overlayOn && !BodyEsp::HasActiveEffects()) {
      if (!s_wasIdle) {
        std::lock_guard<std::mutex> lock(g_snapshotMutex);
        g_publishedSnapshots.clear();
        g_publishedMs = nowMs;
        ++g_publishedSeq;
        s_wasIdle = true;
      }
      return;
    }
    s_wasIdle = false;

    FrameContext ctx{};
    ctx.camera         = overlayOn ? FindGameplayCamera(nowMs) : nullptr;
    ctx.bodyOn         = bodyOn;
    ctx.overlayOn      = overlayOn;
    ctx.nameOn         = nameOn;
    ctx.healthOn       = healthOn;
    ctx.needHeadCenter = headDotOn || req.active;
    ctx.needHeadLos    = req.needHeadLos;
    ctx.needBodyLos    = req.needBodyLos;
    ctx.nowMs          = nowMs;

    if ((ctx.needHeadLos || ctx.needBodyLos) && ctx.camera && g_fnComponentGetTransform && g_fnTransformGetPosition) {
      void* camTf = g_fnComponentGetTransform(ctx.camera);
      if (IsValidUnityObject(camTf)) {
        ctx.camPos    = g_fnTransformGetPosition(camTf);
        ctx.hasCamPos = std::isfinite(ctx.camPos.x) && std::isfinite(ctx.camPos.y) && std::isfinite(ctx.camPos.z);
      }
    }

    g_stagingSnapshots.clear();
    for (auto& [key, tracked] : g_trackedVisuals) {
      UpdatePlayerEsp(reinterpret_cast<void*>(key), key, tracked, ctx);
    }

    std::lock_guard<std::mutex> lock(g_snapshotMutex);
    g_publishedSnapshots.swap(g_stagingSnapshots);
    g_publishedMs = nowMs;
    ++g_publishedSeq;
  }

  template<typename Fn>
  static void ResolveInto(Fn& out, const Resolver::MethodSpec& spec)
  {
    auto res = Resolver::ResolveMethod(spec);
    if (!res) {
      Logger::Log("[ESP] Warning: failed to resolve %s.", spec.name ? spec.name : "method");
    }
    out = reinterpret_cast<Fn>(res.address);
  }

  static void ResolveVisualMethods()
  {
    constexpr const char* kPlayerNs   = "Psa.Core.Modules.Player.Components.Implementation";
    constexpr const char* kGameModeNs = "Psa.Core.Modules.RoundFlow.GameModes";
    constexpr const char* kUnityNs    = "UnityEngine";

    ResolveInto(
      g_fnGetIsFpsCharacter, {
                               .name       = PG2_DEBUG_STR("PlayerVisuals::get_IsFpsCharacter"),
                               .aobPattern = signatures::kPlayerVisuals_GetIsFpsCharacter,
                               .namespaze  = kPlayerNs,
                               .className  = "PlayerVisuals",
                               .methodName = "get_IsFpsCharacter",
                               .argCount   = 0,
                               .staticRva  = RVA::kPlayerVisuals_GetIsFpsCharacter,
                             }
    );
    ResolveInto(
      g_fnGetPlayerTeamRelation, {
                                   .name       = PG2_DEBUG_STR("PlayerVisuals::get_PlayerTeamRelation"),
                                   .aobPattern = signatures::kPlayerVisuals_GetPlayerTeamRelation,
                                   .namespaze  = kPlayerNs,
                                   .className  = "PlayerVisuals",
                                   .methodName = "get_PlayerTeamRelation",
                                   .argCount   = 0,
                                   .staticRva  = RVA::kPlayerVisuals_GetPlayerTeamRelation,
                                 }
    );
    ResolveInto(
      g_fnGetId, {
                   .name       = PG2_DEBUG_STR("EcsComponentBeh::get_Id"),
                   .namespaze  = "Psa.Core.Modules.Base.Ecs.Entities.Implementation",
                   .className  = "EcsComponentBeh",
                   .methodName = "get_Id",
                   .argCount   = 0,
                   .staticRva  = RVA::kEcsComponentBeh_GetId,
                 }
    );
    // MatchPresentation has two 2-arg overloads (PlayerId vs EntityRef); skip Tier 2 name-only lookup.
    ResolveInto(
      g_fnTryGetPlayerData, {
                              .name       = PG2_DEBUG_STR("MatchPresentation::TryGetGameModePlayerData(EntityRef)"),
                              .aobPattern = signatures::kMatchPresentation_TryGetGameModePlayerData,
                              .staticRva  = RVA::kMatchPresentation_TryGetGameModePlayerData,
                            }
    );
    ResolveInto(
      g_fnPlayerStandingGetName, {
                                   .name       = PG2_DEBUG_STR("PlayerStanding::get_Name"),
                                   .aobPattern = signatures::kPlayerStanding_GetName,
                                   .namespaze  = kGameModeNs,
                                   .className  = "PlayerStanding",
                                   .methodName = "get_Name",
                                   .argCount   = 0,
                                   .staticRva  = RVA::kPlayerStanding_GetName,
                                 }
    );
    ResolveInto(
      g_fnHealthComponentGetState, {
                                     .name       = PG2_DEBUG_STR("HealthComponent::get_State"),
                                     .namespaze  = "Psa.Core.Modules.Health.Components.Implementation",
                                     .className  = "HealthComponent",
                                     .methodName = "get_State",
                                     .argCount   = 0,
                                     .staticRva  = RVA::kHealthComponent_GetState,
                                   }
    );
    ResolveInto(
      g_fnHealthStateGetPct, {
                               .name       = PG2_DEBUG_STR("HealthState::get_Percentage"),
                               .aobPattern = signatures::kHealthState_GetPercentage,
                               .staticRva  = RVA::kHealthState_GetPercentage,
                             }
    );
    ResolveInto(
      g_fnCameraGetMain, {
                           .name       = PG2_DEBUG_STR("Camera::get_main"),
                           .namespaze  = kUnityNs,
                           .className  = "Camera",
                           .methodName = "get_main",
                           .argCount   = 0,
                           .staticRva  = RVA::kCamera_GetMain,
                         }
    );
    ResolveInto(
      g_fnCameraGetAll, {
                          .name       = PG2_DEBUG_STR("Camera::get_allCameras"),
                          .aobPattern = signatures::kCamera_GetAllCameras,
                          .namespaze  = kUnityNs,
                          .className  = "Camera",
                          .methodName = "get_allCameras",
                          .argCount   = 0,
                          .staticRva  = RVA::kCamera_GetAllCameras,
                        }
    );
    ResolveInto(
      g_fnCameraGetOrthographic, {
                                   .name       = PG2_DEBUG_STR("Camera::get_orthographic"),
                                   .namespaze  = kUnityNs,
                                   .className  = "Camera",
                                   .methodName = "get_orthographic",
                                   .argCount   = 0,
                                   .staticRva  = RVA::kCamera_GetOrthographic,
                                 }
    );
    ResolveInto(
      g_fnCameraGetDepth, {
                            .name       = PG2_DEBUG_STR("Camera::get_depth"),
                            .namespaze  = kUnityNs,
                            .className  = "Camera",
                            .methodName = "get_depth",
                            .argCount   = 0,
                            .staticRva  = RVA::kCamera_GetDepth,
                          }
    );
    ResolveInto(
      g_fnWorldToViewportPoint, {
                                  .name       = PG2_DEBUG_STR("Camera::WorldToViewportPoint"),
                                  .namespaze  = kUnityNs,
                                  .className  = "Camera",
                                  .methodName = "WorldToViewportPoint",
                                  .argCount   = 1,
                                  .staticRva  = RVA::kCamera_WorldToViewportPoint,
                                }
    );
    ResolveInto(
      g_fnComponentGetTransform, {
                                   .name       = PG2_DEBUG_STR("Component::get_transform"),
                                   .namespaze  = kUnityNs,
                                   .className  = "Component",
                                   .methodName = "get_transform",
                                   .argCount   = 0,
                                   .staticRva  = RVA::kComponent_GetTransform,
                                 }
    );
    ResolveInto(
      g_fnTransformGetPosition, {
                                  .name       = PG2_DEBUG_STR("Transform::get_position"),
                                  .namespaze  = kUnityNs,
                                  .className  = "Transform",
                                  .methodName = "get_position",
                                  .argCount   = 0,
                                  .staticRva  = RVA::kTransform_GetPosition,
                                }
    );
    ResolveInto(
      g_fnTransformGetRoot, {
                              .name       = PG2_DEBUG_STR("Transform::get_root"),
                              .namespaze  = kUnityNs,
                              .className  = "Transform",
                              .methodName = "get_root",
                              .argCount   = 0,
                              .staticRva  = RVA::kTransform_GetRoot,
                            }
    );
    // Physics::Linecast has multiple overloads; use Tier 1 AOB + Tier 3 RVA.
    ResolveInto(
      g_fnPhysicsLinecast,
      {
        .name       = PG2_DEBUG_STR("Physics::Linecast(Vector3,Vector3,out RaycastHit,int,QueryTriggerInteraction)"),
        .aobPattern = signatures::kPhysics_Linecast,
        .staticRva  = RVA::kPhysics_Linecast,
      }
    );
    ResolveInto(
      g_fnRaycastHitGetCollider, {
                                   .name       = PG2_DEBUG_STR("RaycastHit::get_collider"),
                                   .aobPattern = signatures::kRaycastHit_GetCollider,
                                   .namespaze  = kUnityNs,
                                   .className  = "RaycastHit",
                                   .methodName = "get_collider",
                                   .argCount   = 0,
                                   .staticRva  = RVA::kRaycastHit_GetCollider,
                                 }
    );
  }

  static void ResolveVisualFieldOffsets()
  {
    constexpr const char* kPlayerNs   = "Psa.Core.Modules.Player.Components.Implementation";
    constexpr const char* kGameModeNs = "Psa.Core.Modules.RoundFlow.GameModes";

    g_offCharacterView                = Resolver::ResolveFieldOffset({
      .name         = PG2_DEBUG_STR("PlayerVisuals::_characterView"),
      .namespaze    = kPlayerNs,
      .className    = "PlayerVisuals",
      .fieldName    = fields::kPlayerVisuals_CharacterView,
      .staticOffset = offsets::kPlayerVisuals_CharacterView,
    });
    g_offMatch                        = Resolver::ResolveFieldOffset({
      .name         = PG2_DEBUG_STR("PlayerVisuals::_match"),
      .namespaze    = kPlayerNs,
      .className    = "PlayerVisuals",
      .fieldName    = fields::kPlayerVisuals_Match,
      .staticOffset = offsets::kPlayerVisuals_Match,
    });
    g_offHealthComponent              = Resolver::ResolveFieldOffset({
      .name         = PG2_DEBUG_STR("PlayerVisuals::_healthComponent"),
      .namespaze    = kPlayerNs,
      .className    = "PlayerVisuals",
      .fieldName    = fields::kPlayerVisuals_HealthComponent,
      .staticOffset = offsets::kPlayerVisuals_HealthComponent,
    });
    g_offCurrentHitboxSet             = Resolver::ResolveFieldOffset({
      .name         = PG2_DEBUG_STR("PlayerVisuals::_currentHitboxSet"),
      .namespaze    = kPlayerNs,
      .className    = "PlayerVisuals",
      .fieldName    = fields::kPlayerVisuals_CurrentHitboxSet,
      .staticOffset = offsets::kPlayerVisuals_CurrentHitboxSet,
    });
    g_offRenderedAlive                = Resolver::ResolveFieldOffset({
      .name         = PG2_DEBUG_STR("PlayerVisuals::_renderedAliveState"),
      .namespaze    = kPlayerNs,
      .className    = "PlayerVisuals",
      .fieldName    = fields::kPlayerVisuals_RenderedAliveState,
      .staticOffset = offsets::kPlayerVisuals_RenderedAliveState,
    });
    g_offHeadHitbox                   = Resolver::ResolveFieldOffset({
      .name         = PG2_DEBUG_STR("HitboxSetComponent::AimAssistHeadHitbox"),
      .namespaze    = "Psa.Core.Modules.Characters.Components.Implementation",
      .className    = "HitboxSetComponent",
      .fieldName    = fields::kHitboxSet_AimAssistHeadHitbox,
      .staticOffset = offsets::kHitboxSet_AimAssistHeadHitbox,
    });

    int32_t offProfile                = Resolver::ResolveFieldOffset({
      .name         = PG2_DEBUG_STR("PlayerStanding::<Profile>k__BackingField"),
      .namespaze    = kGameModeNs,
      .className    = "PlayerStanding",
      .fieldName    = fields::kPlayerStanding_Profile,
      .staticOffset = offsets::kPlayerStanding_Profile,
    });
    g_offPlayerName = (offProfile >= 0) ? (offProfile + offsets::kParticipantProfile_Name)
                                        : (offsets::kPlayerStanding_Profile + offsets::kParticipantProfile_Name);
  }

  static bool CreateVisualHooks()
  {
    auto presentRes = Resolver::ResolveMethod({
      .name       = PG2_DEBUG_STR("PlayerVisuals::Present"),
      .aobPattern = signatures::kPlayerVisuals_Present,
      .namespaze  = "Psa.Core.Modules.Player.Components.Implementation",
      .className  = "PlayerVisuals",
      .methodName = "Present",
      .argCount   = 0,
      .staticRva  = RVA::kPlayerVisuals_Present,
    });
    if (!presentRes) {
      Logger::Log("[ESP] Failed to resolve PlayerVisuals::Present.");
      return false;
    }

    auto latePresentRes = Resolver::ResolveMethod({
      .name       = PG2_DEBUG_STR("PlayerVisualLatePresentSystem::LatePresent"),
      .aobPattern = signatures::kPlayerVisualLatePresent_LatePresent,
      .namespaze  = "Psa.Core.Modules.Player",
      .className  = "PlayerVisualLatePresentSystem",
      .methodName = "LatePresent",
      .argCount   = 2,
      .staticRva  = RVA::kPlayerVisualLatePresent_LatePresent,
    });
    if (!latePresentRes) {
      Logger::Log("[ESP] Failed to resolve PlayerVisualLatePresentSystem::LatePresent.");
      return false;
    }

    if (
      MH_CreateHook(
        reinterpret_cast<LPVOID>(presentRes.address), reinterpret_cast<LPVOID>(&HookedPlayerVisualsPresent),
        reinterpret_cast<LPVOID*>(&g_origPresent)
      )
      != MH_OK
    ) {
      Logger::Log("[ESP] MH_CreateHook(PlayerVisuals::Present) failed.");
      return false;
    }

    if (
      MH_CreateHook(
        reinterpret_cast<LPVOID>(latePresentRes.address), reinterpret_cast<LPVOID>(&HookedLatePresent),
        reinterpret_cast<LPVOID*>(&g_origLatePresent)
      )
      != MH_OK
    ) {
      Logger::Log("[ESP] MH_CreateHook(LatePresent) failed.");
      MH_RemoveHook(reinterpret_cast<LPVOID>(presentRes.address));
      return false;
    }

    return true;
  }

  void RegisterSettings()
  {
    auto& group = SettingsRegistry::AddGroup("visual", "-- VISUAL --", true);
    group.AddBool("esp_team_check", "Team Check", &g_teamCheck);
  }

  bool Init()
  {
    g_shuttingDown.store(false, std::memory_order_release);
    g_stagingSnapshots.reserve(32);
    g_publishedSnapshots.reserve(32);
    g_renderSnapshots.reserve(32);

    ResolveVisualMethods();
    ResolveVisualFieldOffsets();
    if (!CreateVisualHooks()) {
      return false;
    }

    Logger::Log("[ESP] Shared visual hooks initialized.");
    return true;
  }

  void SetSnapshotConsumer(SnapshotConsumerFn consumer)
  {
    g_snapshotConsumer.store(consumer, std::memory_order_release);
  }

  void Shutdown()
  {
    g_shuttingDown.store(true, std::memory_order_release);
    g_snapshotConsumer.store(nullptr, std::memory_order_release);
    for (int i = 0; i < 200 && g_inFlightHooks.load(std::memory_order_acquire) > 0; ++i) {
      Sleep(1);
    }

    std::lock_guard<std::mutex> lock(g_snapshotMutex);
    g_stagingSnapshots.clear();
    g_publishedSnapshots.clear();
    g_renderSnapshots.clear();
    g_trackedVisuals.clear();
    g_cachedGameplayCam = nullptr;
  }

  bool GetFrameSnapshots(std::vector<PlayerSnapshot>& outSnapshots, uint64_t* inOutSeq)
  {
    std::lock_guard<std::mutex> lock(g_snapshotMutex);
    const ULONGLONG             nowMs = GetTickCount64();
    const bool                  stale = (nowMs > g_publishedMs) && ((nowMs - g_publishedMs) > 150);

    if (g_publishedSnapshots.empty() || stale) {
      outSnapshots.clear();
      if (inOutSeq) {
        *inOutSeq = 0;
      }
      return true;
    }

    if (inOutSeq && *inOutSeq != 0 && *inOutSeq == g_publishedSeq) {
      return false;
    }

    if (inOutSeq) {
      *inOutSeq = g_publishedSeq;
    }
    outSnapshots = g_publishedSnapshots;
    return true;
  }

  void RenderOverlay(ImDrawList* drawList, float screenWidth, float screenHeight)
  {
    const bool anyOverlay = BoxEsp::IsEnabled() || NameEsp::IsEnabled() || HealthEsp::IsEnabled()
                         || SnaplineEsp::IsEnabled() || HeadDotEsp::IsEnabled();
    if (!drawList || screenWidth <= 1.0f || screenHeight <= 1.0f || !anyOverlay) {
      return;
    }

    GetFrameSnapshots(g_renderSnapshots);
    if (g_renderSnapshots.empty()) {
      return;
    }

    SnaplineEsp::Render(drawList, screenWidth, screenHeight, g_renderSnapshots);
    BoxEsp::Render(drawList, screenWidth, screenHeight, g_renderSnapshots);
    HealthEsp::Render(drawList, screenWidth, screenHeight, g_renderSnapshots);
    HeadDotEsp::Render(drawList, screenWidth, screenHeight, g_renderSnapshots);
    NameEsp::Render(drawList, screenWidth, screenHeight, g_renderSnapshots);
  }
}  // namespace Visual::EspShared

namespace Visual
{
  void RegisterSettings()
  {
    BodyEsp::RegisterSettings();
    BoxEsp::RegisterSettings();
    NameEsp::RegisterSettings();
    HealthEsp::RegisterSettings();
    SnaplineEsp::RegisterSettings();
    HeadDotEsp::RegisterSettings();
    EspShared::RegisterSettings();
  }

  bool Init()
  {
    BodyEsp::Init();
    return EspShared::Init();
  }

  void Shutdown()
  {
    EspShared::Shutdown();
    BodyEsp::Shutdown();
    BoxEsp::Shutdown();
    NameEsp::Shutdown();
    HealthEsp::Shutdown();
    SnaplineEsp::Shutdown();
    HeadDotEsp::Shutdown();
  }

  void RenderOverlay(ImDrawList* drawList, float screenWidth, float screenHeight)
  {
    EspShared::RenderOverlay(drawList, screenWidth, screenHeight);
  }
}  // namespace Visual
