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

#include "renderer.h"
#include "../features/visual/visual.hpp"
#include "../features/weapon/weapon.hpp"
#include "../ui/menu.h"
#include "../utils/config.h"
#include "../utils/il2cpp.h"
#include "../utils/logger.h"
#include "../utils/settings_registry.h"

#include <MinHook.h>
#include <windows.h>
#include <atomic>

static void PopulateMenuFromRegistry()
{
  Menu::ClearMenuItems();
  for (const auto& group : SettingsRegistry::GetGroups()) {
    Menu::AddMenuItem(Menu::MenuItem::Header(group.menuHeader, group.defaultExpanded));
    for (const auto& entry : group.entries) {
      switch (entry.type) {
      case SettingsRegistry::SettingType::Bool :
        if (auto* const ptr = std::get_if<bool*>(&entry.target); ptr && *ptr) {
          Menu::AddMenuItem(Menu::MenuItem::Toggle(entry.menuLabel, *ptr));
        }
        break;
      case SettingsRegistry::SettingType::Float :
        if (auto* const ptr = std::get_if<float*>(&entry.target); ptr && *ptr) {
          Menu::AddMenuItem(Menu::MenuItem::Slider(entry.menuLabel, *ptr, entry.fMin, entry.fMax, entry.fStep));
        }
        break;
      case SettingsRegistry::SettingType::Int :
        if (auto* const ptr = std::get_if<int*>(&entry.target); ptr && *ptr) {
          Menu::AddMenuItem(Menu::MenuItem::Slider(entry.menuLabel, *ptr, entry.iMin, entry.iMax, entry.iStep));
        }
        break;
      case SettingsRegistry::SettingType::Choice :
        if (auto* const ptr = std::get_if<int*>(&entry.target); ptr && *ptr && !entry.choiceLabels.empty()) {
          Menu::AddMenuItem(Menu::MenuItem::Choice(entry.menuLabel, *ptr, entry.choiceLabels));
        }
        break;
      case SettingsRegistry::SettingType::Action :
        if (auto* const fn = std::get_if<SettingsRegistry::ActionFn>(&entry.target); fn && *fn) {
          Menu::AddMenuItem(Menu::MenuItem::Action(entry.menuLabel, *fn));
        }
        break;
      }
    }
  }
}

static void RenderAllOverlays(ImDrawList* drawList, float screenWidth, float screenHeight)
{
  Visual::RenderOverlay(drawList, screenWidth, screenHeight);
  Weapon::RenderOverlay(drawList, screenWidth, screenHeight);
}

static std::atomic<bool> g_shutdownDone{false};

static void              ShutdownAll()
{
  if (g_shutdownDone.exchange(true))
    return;

  Logger::Log("[MAIN] Unloading...");
  RendererHook::SetOverlayCallback(nullptr);
  Visual::EspShared::SetSnapshotConsumer(nullptr);
  MH_DisableHook(MH_ALL_HOOKS);
  Weapon::Shutdown();
  Visual::Shutdown();
  RendererHook::Shutdown();
  Menu::Shutdown();
  MH_Uninitialize();
  Logger::Shutdown();
}

static DWORD WINAPI MainThread(LPVOID lpParam)
{
  auto* hModule = static_cast<HMODULE>(lpParam);
  Logger::Init(hModule);
  Logger::Log("[MAIN] MainThread started.");

  char        dllPathBuf[MAX_PATH]{};
  const DWORD pathLen = GetModuleFileNameA(hModule, dllPathBuf, MAX_PATH);
  if (pathLen > 0 && pathLen < MAX_PATH) {
    Config::SetConfigPath(dllPathBuf);
  }

  if (MH_Initialize() != MH_OK) {
    Logger::Log("[MAIN] Failed to initialize MinHook.");
    Logger::Shutdown();
    FreeLibraryAndExitThread(hModule, 1);
    return 1;
  }

  SettingsRegistry::Clear();
  Visual::RegisterSettings();
  Weapon::RegisterSettings();
  auto& configGroup = SettingsRegistry::AddGroup("config", "-- CONFIG --", true);
  configGroup.AddAction("Save Config", Config::Save);
  configGroup.AddAction("Load Config", Config::Load);

  Config::Load();
  PopulateMenuFromRegistry();

  if (!RendererHook::Init()) {
    Logger::Log("[MAIN] Failed to initialize RendererHook.");
    MH_Uninitialize();
    Logger::Shutdown();
    FreeLibraryAndExitThread(hModule, 1);
    return 1;
  }

  if (!IL2CPP::Init()) {
    Logger::Log("[MAIN] Warning: IL2CPP::Init() failed; using AOB/static RVA fallbacks.");
  }

  const bool visualOk = Visual::Init();
  const bool weaponOk = Weapon::Init();
  if (visualOk && weaponOk) {
    Visual::EspShared::SetSnapshotConsumer([]() -> Visual::EspShared::SnapshotRequest {
      if (!Weapon::Aimbot::IsEnabled())
        return {};
      const bool vis  = Weapon::Aimbot::IsVisCheckEnabled();
      const bool body = Weapon::Aimbot::TargetsBody();
      return {true, vis && !body, vis && body};
    });
  }
  if (visualOk || weaponOk) {
    RendererHook::SetOverlayCallback(RenderAllOverlays);
  }

  const MH_STATUS mhStatus = MH_EnableHook(MH_ALL_HOOKS);
  if (mhStatus != MH_OK) {
    Logger::Log("[MAIN] Failed to enable hooks (%d).", static_cast<int>(mhStatus));
    ShutdownAll();
    FreeLibraryAndExitThread(hModule, 1);
    return 1;
  }

  Logger::Log("[MAIN] Initialized.");
  return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved)
{
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(hModule);
    HANDLE hThread = CreateThread(nullptr, 0, MainThread, hModule, 0, nullptr);
    if (!hThread) {
      return FALSE;
    }
    CloseHandle(hThread);
  }
  else if (reason == DLL_PROCESS_DETACH && reserved == nullptr) {
    ShutdownAll();
  }
  return TRUE;
}
