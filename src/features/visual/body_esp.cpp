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

#include <atomic>
#include <cstdint>
#include <unordered_map>

namespace Visual::BodyEsp
{
  enum class TypeVisualEffects : int32_t
  {
    None                     = 0,
    EnemyOutline             = 1,
    TeammateOutline          = 2,
    Invisible                = 4,
    XrayOutline              = 8,
    XrayKillCamTarget        = 16,
    XrayEquipmentTeammate    = 32,
    XrayEquipmentEnemy       = 64,
    GlowTeammate             = 128,
    GlowEnemy                = 256,
    XrayTutorialTarget       = 512,
    Invincibility            = 1024,
    ShieldEffect             = 2048,
    XrayBountyHunterTeammate = 4096,
    XrayBountyHunterEnemy    = 8192,
    GlowFriend               = 16384,
    CharacterHidden          = 32768,
    PveKnockdownOutline      = 65536,
    PveReviveOutline         = 131072,
    PveKnockdownXray         = 262144,
    PveReviveXray            = 524288,
    PveKnockdownGlow         = 1048576,
    PveReviveGlow            = 2097152,
  };

  using PlayerVisuals_ApplyVisualEffect_t = void (*)(void* self, TypeVisualEffects effect);
  using PlayerVisuals_SetVisualEffectState_t =
    void (*)(void* self, TypeVisualEffects effect, bool isActive, bool forceRebuild, const void* methodInfo);

  static bool                                             g_enabled = false;
  static std::atomic<bool>                                g_shuttingDown{false};
  static std::atomic<int>                                 g_inFlightHooks{0};
  static PlayerVisuals_ApplyVisualEffect_t                g_fnApplyVisualEffect      = nullptr;
  static PlayerVisuals_SetVisualEffectState_t             g_fnSetVisualEffectState   = nullptr;
  static PlayerVisuals_SetVisualEffectState_t             g_origSetVisualEffectState = nullptr;
  static std::unordered_map<uintptr_t, TypeVisualEffects> g_appliedXray;
  static int                                              g_internalEffectDepth = 0;

  struct HookCallGuard
  {
    HookCallGuard() { g_inFlightHooks.fetch_add(1, std::memory_order_acq_rel); }
    ~HookCallGuard() { g_inFlightHooks.fetch_sub(1, std::memory_order_release); }
  };

  struct InternalEffectGuard
  {
    InternalEffectGuard() { ++g_internalEffectDepth; }
    ~InternalEffectGuard() { --g_internalEffectDepth; }
  };

  static void ClearBodyEffectIfApplied(void* playerVisuals, uintptr_t key)
  {
    if (g_appliedXray.empty()) {
      return;
    }

    auto it = g_appliedXray.find(key);
    if (it == g_appliedXray.end()) {
      return;
    }

    const TypeVisualEffects applied = it->second;
    g_appliedXray.erase(it);

    auto setStateFn = g_origSetVisualEffectState ? g_origSetVisualEffectState : g_fnSetVisualEffectState;
    if (setStateFn && applied != TypeVisualEffects::None && EspShared::IsValidUnityObject(playerVisuals)) {
      InternalEffectGuard guard{};
      setStateFn(playerVisuals, applied, false, false, nullptr);
    }
  }

  static void HookedSetVisualEffectState(
    void* self, TypeVisualEffects effect, bool isActive, bool forceRebuild, const void* methodInfo
  )
  {
    HookCallGuard hookGuard{};
    if (
      g_shuttingDown.load(std::memory_order_acquire) || g_internalEffectDepth > 0
      || !std::atomic_ref<bool>(g_enabled).load(std::memory_order_relaxed) || !EspShared::IsValidUnityObject(self)
      || !g_origSetVisualEffectState
    ) {
      if (g_origSetVisualEffectState) {
        g_origSetVisualEffectState(self, effect, isActive, forceRebuild, methodInfo);
      }
      return;
    }

    auto it = g_appliedXray.find(reinterpret_cast<uintptr_t>(self));
    if (it == g_appliedXray.end() || it->second == TypeVisualEffects::None) {
      g_origSetVisualEffectState(self, effect, isActive, forceRebuild, methodInfo);
      return;
    }

    // Copy before calling into game code in case re-entrant hooks mutate g_appliedXray
    const TypeVisualEffects applied = it->second;

    // Prevent XrayPresentSystem (SetXrayVisible / DisableXray) from clearing our active ESP effect every frame.
    // Death/despawn still cleans up via RemoveAllVisualEffects + ClearBodyEffectIfApplied (under InternalEffectGuard).
    if (!isActive && effect == applied) {
      return;
    }

    g_origSetVisualEffectState(self, effect, isActive, forceRebuild, methodInfo);

    // Re-apply X-Ray when spawn Invincibility ends (SetImmortalEffect calls SetVisualEffectState directly)
    if (!isActive && effect == TypeVisualEffects::Invincibility) {
      InternalEffectGuard effectGuard{};
      g_origSetVisualEffectState(self, applied, false, false, nullptr);
      g_origSetVisualEffectState(self, applied, true, false, nullptr);
    }
  }

  void RegisterSettings()
  {
    auto& group = SettingsRegistry::AddGroup("visual", "-- VISUAL --", true);
    group.AddBool("esp_body", "ESP Body", &g_enabled);
  }

  bool Init()
  {
    g_shuttingDown.store(false, std::memory_order_release);
    constexpr const char* kPlayerNs   = "Psa.Core.Modules.Player.Components.Implementation";

    auto                  applyRes    = Resolver::ResolveMethod({
      .name       = PG2_DEBUG_STR("PlayerVisuals::ApplyVisualEffect"),
      .aobPattern = signatures::kPlayerVisuals_ApplyVisualEffect,
      .namespaze  = kPlayerNs,
      .className  = "PlayerVisuals",
      .methodName = "ApplyVisualEffect",
      .argCount   = 1,
      .staticRva  = RVA::kPlayerVisuals_ApplyVisualEffect,
    });

    auto                  setStateRes = Resolver::ResolveMethod({
      .name       = PG2_DEBUG_STR("PlayerVisuals::SetVisualEffectState"),
      .aobPattern = signatures::kPlayerVisuals_SetVisualEffectState,
      .namespaze  = kPlayerNs,
      .className  = "PlayerVisuals",
      .methodName = "SetVisualEffectState",
      .argCount   = 3,
      .staticRva  = RVA::kPlayerVisuals_SetVisualEffectState,
    });

    g_fnApplyVisualEffect             = reinterpret_cast<PlayerVisuals_ApplyVisualEffect_t>(applyRes.address);
    g_fnSetVisualEffectState          = reinterpret_cast<PlayerVisuals_SetVisualEffectState_t>(setStateRes.address);

    if (!g_fnApplyVisualEffect || !g_fnSetVisualEffectState) {
      Logger::Log("[BODY_ESP] Failed to resolve ApplyVisualEffect / SetVisualEffectState.");
      return false;
    }

    MH_STATUS status = MH_CreateHook(
      reinterpret_cast<LPVOID>(g_fnSetVisualEffectState), reinterpret_cast<LPVOID>(&HookedSetVisualEffectState),
      reinterpret_cast<LPVOID*>(&g_origSetVisualEffectState)
    );
    if (status != MH_OK) {
      Logger::Log("[BODY_ESP] Warning: MH_CreateHook(SetVisualEffectState) failed: %d", static_cast<int>(status));
    }

    return true;
  }

  void Shutdown()
  {
    g_shuttingDown.store(true, std::memory_order_release);
    std::atomic_ref<bool>(g_enabled).store(false, std::memory_order_relaxed);
    for (int i = 0; i < 200 && g_inFlightHooks.load(std::memory_order_acquire) > 0; ++i) {
      Sleep(1);
    }

    auto setStateFn = g_origSetVisualEffectState ? g_origSetVisualEffectState : g_fnSetVisualEffectState;
    if (setStateFn && !g_appliedXray.empty()) {
      InternalEffectGuard guard{};
      for (const auto& [key, applied] : g_appliedXray) {
        auto* pv = reinterpret_cast<void*>(key);
        if (applied != TypeVisualEffects::None && EspShared::IsValidUnityObject(pv)) {
          setStateFn(pv, applied, false, false, nullptr);
        }
      }
    }
    g_appliedXray.clear();
  }

  bool IsEnabled() { return std::atomic_ref<bool>(g_enabled).load(std::memory_order_relaxed); }

  bool HasActiveEffects() { return !g_appliedXray.empty(); }

  void OnPlayerUpdate(void* playerVisuals, uintptr_t key, bool shouldShow, bool isEnemy)
  {
    auto setStateFn = g_origSetVisualEffectState ? g_origSetVisualEffectState : g_fnSetVisualEffectState;
    if (!g_fnApplyVisualEffect || !setStateFn) {
      return;
    }

    if (!shouldShow) {
      ClearBodyEffectIfApplied(playerVisuals, key);
      return;
    }

    // XrayTutorialTarget (512) for enemies; XrayEquipmentTeammate (32) for teammates
    const TypeVisualEffects desired =
      isEnemy ? TypeVisualEffects::XrayTutorialTarget : TypeVisualEffects::XrayEquipmentTeammate;
    auto it = g_appliedXray.find(key);
    if (it != g_appliedXray.end() && it->second == desired) {
      return;
    }

    const TypeVisualEffects prev = (it != g_appliedXray.end()) ? it->second : TypeVisualEffects::None;
    {
      InternalEffectGuard guard{};
      if (prev != TypeVisualEffects::None) {
        setStateFn(playerVisuals, prev, false, false, nullptr);
      }
      g_fnApplyVisualEffect(playerVisuals, desired);
    }
    g_appliedXray[key] = desired;
  }

  void OnPlayerPruned(uintptr_t key) { g_appliedXray.erase(key); }
}  // namespace Visual::BodyEsp
