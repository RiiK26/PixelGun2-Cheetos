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

#include "weapon.hpp"

#include "../../ui/menu.h"
#include "../../utils/settings_registry.h"
#include "../visual/visual.hpp"

#include <imgui.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

namespace Weapon::Aimbot
{
  enum class TargetBone : int
  {
    Head = 0,
    Neck = 1,
    Body = 2,
  };

  struct SelectedTarget
  {
    float x{0.0f};
    float y{0.0f};
    float distSq{0.0f};
  };

  static bool                                           g_enabled    = false;
  static bool                                           g_showFov    = false;
  static bool                                           g_visCheck   = true;
  static float                                          g_fov        = 120.0f;
  static float                                          g_smoothness = 3.0f;
  static int                                            g_targetBone = static_cast<int>(TargetBone::Head);

  static std::atomic<bool>                              g_shuttingDown{false};
  static uint64_t                                       g_lastSnapshotSeq = 0;
  static uintptr_t                                      g_lockedTargetKey = 0;
  static int                                            g_losMissedTicks  = 0;
  static float                                          g_remX            = 0.0f;
  static float                                          g_remY            = 0.0f;
  static std::vector<Visual::EspShared::PlayerSnapshot> g_snapshots;

  static void                                           ResetTrackingState()
  {
    g_lockedTargetKey = 0;
    g_losMissedTicks  = 0;
    g_remX            = 0.0f;
    g_remY            = 0.0f;
  }

  static bool IsGameWindowForeground()
  {
    static const DWORD kCurrentPid = GetCurrentProcessId();
    HWND               fg          = GetForegroundWindow();
    if (!fg) {
      return false;
    }
    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    return fgPid == kCurrentPid;
  }

  static bool IsTargetBoneVisible(const Visual::EspShared::PlayerSnapshot& p, TargetBone bone)
  {
    if (!std::atomic_ref<bool>(g_visCheck).load(std::memory_order_relaxed)) {
      return true;
    }
    return (bone == TargetBone::Body) ? p.bodyVisible : p.headVisible;
  }

  static bool ComputeTargetScreenPoint(
    const Visual::EspShared::PlayerSnapshot& p,
    TargetBone                               bone,
    float                                    screenWidth,
    float                                    screenHeight,
    float&                                   outX,
    float&                                   outY
  )
  {
    Visual::EspShared::ScreenBox box{};
    if (!Visual::EspShared::ComputeScreenBox(p, screenWidth, screenHeight, box)) {
      return false;
    }

    float headX = box.centerX;
    float headY = box.top + box.height * 0.12f;
    float hx    = 0.0f;
    float hy    = 0.0f;
    if (Visual::EspShared::ViewportToScreen(p.headVx, p.headVy, screenWidth, screenHeight, hx, hy)) {
      headX = hx;
      headY = hy;
    }

    switch (bone) {
    case TargetBone::Head :
      outX = headX;
      outY = headY;
      break;
    case TargetBone::Neck :
      outX = headX;
      outY = headY + box.height * 0.10f;
      break;
    case TargetBone::Body :
      outX = box.centerX;
      outY = box.top + box.height * 0.42f;
      break;
    }

    return std::isfinite(outX) && std::isfinite(outY) && outX >= 0.0f && outX <= screenWidth && outY >= 0.0f
        && outY <= screenHeight;
  }

  static void EmitRelativeMouseMove(LONG dx, LONG dy)
  {
    if (dx == 0 && dy == 0) {
      return;
    }

    INPUT input{};
    input.type       = INPUT_MOUSE;
    input.mi.dx      = dx;
    input.mi.dy      = dy;
    input.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &input, sizeof(INPUT));
  }

  static bool SelectTarget(
    float screenWidth, float screenHeight, float centerX, float centerY, float fov, SelectedTarget& outTarget
  )
  {
    constexpr int  kMaxLosGraceTicks = 6;
    const int      rawBone           = std::atomic_ref<int>(g_targetBone).load(std::memory_order_relaxed);
    const auto     bone              = static_cast<TargetBone>(std::clamp(rawBone, 0, 2));
    const float    fovSq             = fov * fov;
    const float    stickySq          = (fov * 1.35f) * (fov * 1.35f);

    bool           foundLocked       = false;
    bool           lockedVisibleNow  = false;
    SelectedTarget locked{centerX, centerY, stickySq};

    bool           foundBest = false;
    uintptr_t      bestKey   = 0;
    SelectedTarget best{centerX, centerY, fovSq};

    for (const auto& p : g_snapshots) {
      if (!p.isEnemy) {
        continue;
      }

      float tx = 0.0f;
      float ty = 0.0f;
      if (!ComputeTargetScreenPoint(p, bone, screenWidth, screenHeight, tx, ty)) {
        continue;
      }

      const bool  visible = IsTargetBoneVisible(p, bone);
      const float dx      = tx - centerX;
      const float dy      = ty - centerY;
      const float distSq  = dx * dx + dy * dy;

      if (g_lockedTargetKey != 0 && p.key == g_lockedTargetKey && distSq < stickySq) {
        if (visible || g_losMissedTicks < kMaxLosGraceTicks) {
          foundLocked      = true;
          lockedVisibleNow = visible;
          locked           = {tx, ty, distSq};
        }
      }

      if (visible && distSq < best.distSq) {
        bestKey   = p.key;
        best      = {tx, ty, distSq};
        foundBest = true;
      }
    }

    if (foundLocked) {
      g_losMissedTicks = lockedVisibleNow ? 0 : (g_losMissedTicks + 1);
      outTarget        = locked;
      return true;
    }

    if (foundBest) {
      g_lockedTargetKey = bestKey;
      g_losMissedTicks  = 0;
      outTarget         = best;
      return true;
    }

    return false;
  }

  static void StepAimTowardTarget(const SelectedTarget& target, float centerX, float centerY)
  {
    constexpr float kDeadzonePx  = 5.0f;
    constexpr float kSensDivisor = 6.0f;  // Keeps 1-tick step below overshoot at smoothness = 1
    constexpr float kMaxStep     = 15.0f;

    if (target.distSq < (kDeadzonePx * kDeadzonePx)) {
      g_remX = 0.0f;
      g_remY = 0.0f;
      return;
    }

    const float smooth = std::atomic_ref<float>(g_smoothness).load(std::memory_order_relaxed);
    const float denom  = std::max(1.0f, smooth) * kSensDivisor;
    const float stepX  = std::clamp((target.x - centerX) / denom, -kMaxStep, kMaxStep);
    const float stepY  = std::clamp((target.y - centerY) / denom, -kMaxStep, kMaxStep);

    g_remX += stepX;
    g_remY += stepY;
    const LONG moveX = static_cast<LONG>(std::trunc(g_remX));
    const LONG moveY = static_cast<LONG>(std::trunc(g_remY));
    g_remX -= static_cast<float>(moveX);
    g_remY -= static_cast<float>(moveY);

    EmitRelativeMouseMove(moveX, moveY);
  }

  void RegisterSettings()
  {
    auto& group = SettingsRegistry::AddGroup("weapon", "-- WEAPON --", true);
    group.AddBool("aimbot_enabled", "Aimbot", &g_enabled);
    group.AddBool("aimbot_vis_check", "Aimbot Visibility Check", &g_visCheck);
    group.AddBool("aimbot_fov_circle", "Aimbot FOV Circle", &g_showFov);
    group.AddFloat("aimbot_fov", "Aimbot FOV", &g_fov, 20.0f, 400.0f, 10.0f);
    group.AddFloat("aimbot_smoothness", "Aimbot Smoothness", &g_smoothness, 1.0f, 20.0f, 0.5f);
    group.AddChoice("aimbot_target", "Aimbot Target", &g_targetBone, {"Head", "Neck", "Body"});
  }

  bool Init()
  {
    g_shuttingDown.store(false, std::memory_order_release);
    g_snapshots.reserve(32);
    g_lastSnapshotSeq = 0;
    ResetTrackingState();
    return true;
  }

  void Shutdown()
  {
    g_shuttingDown.store(true, std::memory_order_release);
    std::atomic_ref<bool>(g_enabled).store(false, std::memory_order_relaxed);
    std::atomic_ref<bool>(g_showFov).store(false, std::memory_order_relaxed);
    g_lastSnapshotSeq = 0;
    ResetTrackingState();
  }

  bool IsEnabled() { return std::atomic_ref<bool>(g_enabled).load(std::memory_order_relaxed); }

  bool IsVisCheckEnabled() { return std::atomic_ref<bool>(g_visCheck).load(std::memory_order_relaxed); }

  bool TargetsBody()
  {
    const int rawBone = std::atomic_ref<int>(g_targetBone).load(std::memory_order_relaxed);
    return static_cast<TargetBone>(std::clamp(rawBone, 0, 2)) == TargetBone::Body;
  }

  void UpdateAndRender(ImDrawList* drawList, float screenWidth, float screenHeight)
  {
    if (g_shuttingDown.load(std::memory_order_acquire) || screenWidth <= 1.0f || screenHeight <= 1.0f) {
      return;
    }

    const float centerX = screenWidth * 0.5f;
    const float centerY = screenHeight * 0.5f;
    const float rawFov  = std::atomic_ref<float>(g_fov).load(std::memory_order_relaxed);
    const float fov     = std::clamp(rawFov, 20.0f, 400.0f);

    if (std::atomic_ref<bool>(g_showFov).load(std::memory_order_relaxed) && drawList) {
      const ImVec2 center(centerX, centerY);
      drawList->AddCircle(center, fov + 1.0f, IM_COL32(0, 0, 0, 140), 64, 1.5f);
      drawList->AddCircle(center, fov, IM_COL32(255, 255, 255, 190), 64, 1.25f);
    }

    if (!IsEnabled() || Menu::IsOpen() || !IsGameWindowForeground()) {
      g_lastSnapshotSeq = 0;
      ResetTrackingState();
      return;
    }

    if (!Visual::EspShared::GetFrameSnapshots(g_snapshots, &g_lastSnapshotSeq)) {
      return;
    }
    if (g_snapshots.empty()) {
      ResetTrackingState();
      return;
    }

    SelectedTarget target{};
    if (!SelectTarget(screenWidth, screenHeight, centerX, centerY, fov, target)) {
      ResetTrackingState();
      return;
    }

    StepAimTowardTarget(target, centerX, centerY);
  }
}  // namespace Weapon::Aimbot

namespace Weapon
{
  void RegisterSettings() { Aimbot::RegisterSettings(); }

  bool Init() { return Aimbot::Init(); }

  void Shutdown() { Aimbot::Shutdown(); }

  void RenderOverlay(ImDrawList* drawList, float screenWidth, float screenHeight)
  {
    Aimbot::UpdateAndRender(drawList, screenWidth, screenHeight);
  }
}  // namespace Weapon
