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

#include "menu.h"

#include <imgui.h>
#include <imgui_impl_win32.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

namespace Menu
{
  enum class MenuAction
  {
    Up,
    Down,
    Left,
    Right,
    Confirm,
  };

  static HWND                    s_gameWindow = nullptr;
  static std::atomic<WNDPROC>    s_origWndProc{nullptr};
  static std::atomic<bool>       s_isUnicodeWindow{false};
  static std::atomic<bool>       s_unhooking{false};
  static std::atomic<int>        s_inWndProc{0};
  static bool                    s_initialized = false;
  static std::atomic<bool>       s_menuOpen{true};

  static std::mutex              s_menuMutex;
  static std::vector<MenuItem>   s_items;
  static int                     s_selectedIndex = 0;
  static int                     s_scrollOffset  = 0;
  static std::vector<int>        s_visibleIndices;
  static bool                    s_layoutDirty   = true;
  static float                   s_cachedWidth   = 250.0f;
  static float                   s_cachedFooterW = 0.0f;

  static std::mutex              s_inputMutex;
  static std::vector<MenuAction> s_inputQueue;

  static constexpr const char*   kFooterText   = "[ARROWS] Navigate | [INSERT] Hide";
  static constexpr float         kFooterHeight = 25.0f;

  struct WndProcCallGuard
  {
    WndProcCallGuard() { s_inWndProc.fetch_add(1, std::memory_order_acq_rel); }
    ~WndProcCallGuard() { s_inWndProc.fetch_sub(1, std::memory_order_release); }
  };

  void AddMenuItem(MenuItem item)
  {
    std::lock_guard<std::mutex> lock(s_menuMutex);
    s_items.push_back(std::move(item));
    s_layoutDirty = true;
  }

  void ClearMenuItems()
  {
    std::lock_guard<std::mutex> lock(s_menuMutex);
    s_items.clear();
    s_selectedIndex = 0;
    s_scrollOffset  = 0;
    s_visibleIndices.clear();
    s_layoutDirty = true;
  }

  bool                           IsOpen() { return s_menuOpen.load(std::memory_order_acquire); }

  static const std::vector<int>& RebuildVisibleIndicesLocked()
  {
    s_visibleIndices.clear();
    s_visibleIndices.reserve(s_items.size());
    bool currentHeaderExpanded = true;
    for (size_t i = 0; i < s_items.size(); ++i) {
      if (const auto* header = std::get_if<HeaderPayload>(&s_items[i].payload)) {
        currentHeaderExpanded = header->isExpanded;
        s_visibleIndices.push_back(static_cast<int>(i));
      }
      else if (currentHeaderExpanded) {
        s_visibleIndices.push_back(static_cast<int>(i));
      }
    }
    return s_visibleIndices;
  }

  static void MoveSelectionLocked(int dir)
  {
    if (s_items.empty())
      return;

    const auto& visible = RebuildVisibleIndicesLocked();
    if (visible.empty())
      return;

    auto it           = std::find(visible.begin(), visible.end(), s_selectedIndex);
    int  visibleIndex = 0;
    if (it != visible.end()) {
      visibleIndex = static_cast<int>(std::distance(visible.begin(), it));
    }

    visibleIndex += dir;
    if (visibleIndex < 0)
      visibleIndex = static_cast<int>(visible.size()) - 1;
    if (visibleIndex >= static_cast<int>(visible.size()))
      visibleIndex = 0;

    s_selectedIndex = visible[visibleIndex];
  }

  template<class... Ts>
  struct Overloaded: Ts...
  {
    using Ts::operator()...;
  };
  template<class... Ts>
  Overloaded(Ts...) -> Overloaded<Ts...>;

  template<typename T>
  static void AdjustSlider(const SliderPayload<T>& slider, MenuAction action)
  {
    if (action == MenuAction::Right) {
      *slider.value = std::min(slider.max, *slider.value + slider.step);
    }
    else if (action == MenuAction::Left) {
      *slider.value = std::max(slider.min, *slider.value - slider.step);
    }
  }

  static void InteractLocked(MenuAction action, std::vector<void (*)()>& outActions)
  {
    if (s_items.empty() || s_selectedIndex < 0 || s_selectedIndex >= static_cast<int>(s_items.size()))
      return;
    auto& item = s_items[s_selectedIndex];

    std::visit(
      Overloaded{
        [&](HeaderPayload& header) {
          header.isExpanded = !header.isExpanded;
          s_layoutDirty     = true;
        },
        [&](const BoolPayload& toggle) {
          if (!toggle.value)
            return;
          if (action == MenuAction::Left) {
            *toggle.value = false;
          }
          else if (action == MenuAction::Right) {
            *toggle.value = true;
          }
          else if (action == MenuAction::Confirm) {
            *toggle.value = !(*toggle.value);
          }
        },
        [&]<typename T>(const SliderPayload<T>& slider) {
          if (!slider.value)
            return;
          AdjustSlider(slider, action);
        },
        [&](const ChoicePayload& choice) {
          if (!choice.value || choice.labels.empty())
            return;
          const int count = static_cast<int>(choice.labels.size());
          int       idx   = std::clamp(*choice.value, 0, count - 1);
          if (action == MenuAction::Left) {
            idx = (idx - 1 + count) % count;
          }
          else if (action == MenuAction::Right || action == MenuAction::Confirm) {
            idx = (idx + 1) % count;
          }
          *choice.value = idx;
        },
        [&](const ActionPayload& act) {
          if (act.action && action == MenuAction::Confirm) {
            outActions.push_back(act.action);
          }
        },
      },
      item.payload
    );
  }

  static LRESULT CallOrigWndProc(WNDPROC orig, HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
  {
    const bool unicode = s_isUnicodeWindow.load(std::memory_order_acquire);
    if (orig) {
      return unicode ? CallWindowProcW(orig, hWnd, msg, wParam, lParam)
                     : CallWindowProcA(orig, hWnd, msg, wParam, lParam);
    }
    return unicode ? DefWindowProcW(hWnd, msg, wParam, lParam) : DefWindowProcA(hWnd, msg, wParam, lParam);
  }

  static void EnqueueMenuAction(MenuAction action)
  {
    std::lock_guard<std::mutex> lock(s_inputMutex);
    s_inputQueue.push_back(action);
  }

  static LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
  {
    WndProcCallGuard guard{};
    WNDPROC          orig = s_origWndProc.load(std::memory_order_acquire);

    if (s_unhooking.load(std::memory_order_acquire)) {
      return CallOrigWndProc(orig, hWnd, msg, wParam, lParam);
    }

    if (msg == WM_KEYDOWN && wParam == VK_INSERT) {
      if ((lParam & (1 << 30)) == 0) {
        s_menuOpen.store(!s_menuOpen.load(std::memory_order_acquire), std::memory_order_release);
      }
      return 0;
    }
    if (msg == WM_KEYUP && wParam == VK_INSERT) {
      return 0;
    }

    if (s_menuOpen.load(std::memory_order_acquire)) {
      if (msg == WM_KEYDOWN) {
        switch (wParam) {
        case VK_UP :
          EnqueueMenuAction(MenuAction::Up);
          return 0;
        case VK_DOWN :
          EnqueueMenuAction(MenuAction::Down);
          return 0;
        case VK_LEFT :
          EnqueueMenuAction(MenuAction::Left);
          return 0;
        case VK_RIGHT :
          EnqueueMenuAction(MenuAction::Right);
          return 0;
        case VK_RETURN :
          EnqueueMenuAction(MenuAction::Confirm);
          return 0;
        default :
          break;
        }
      }
      else if (msg == WM_KEYUP) {
        switch (wParam) {
        case VK_UP :
        case VK_DOWN :
        case VK_LEFT :
        case VK_RIGHT :
        case VK_RETURN :
          return 0;
        default :
          break;
        }
      }
      else if (msg == WM_CHAR && wParam == '\r') {
        return 0;
      }
    }

    return CallOrigWndProc(orig, hWnd, msg, wParam, lParam);
  }

  static void LoadMenuFonts(ImGuiIO& io)
  {
    ImFontConfig fontConfig;
    fontConfig.OversampleH                 = 1;
    fontConfig.OversampleV                 = 1;
    fontConfig.PixelSnapH                  = true;

    static const ImWchar basicAndSymbols[] = {
      0x0020, 0x00FF,  // Basic Latin + Latin Supplement
      0x0100, 0x024F,  // Latin Extended-A & Latin Extended-B
      0x0370, 0x03FF,  // Greek and Coptic
      0x0400, 0x052F,  // Cyrillic + Cyrillic Supplement
      0x0E00, 0x0E7F,  // Thai
      0x2000, 0x20CF,  // General Punctuation, Superscripts/Subscripts, Currency
      0x2100, 0x218F,  // Letterlike Symbols, Number Forms
      0x2190, 0x22FF,  // Arrows, Mathematical Operators
      0x2300, 0x23FF,  // Miscellaneous Technical
      0x2460, 0x24FF,  // Enclosed Alphanumerics
      0x2500, 0x257F,  // Box Drawing
      0x2580, 0x259F,  // Block Elements
      0x25A0, 0x25FF,  // Geometric Shapes
      0x2600, 0x26FF,  // Miscellaneous Symbols
      0x2700, 0x27BF,  // Dingbats
      0x2B00, 0x2BFF,  // Miscellaneous Symbols and Arrows
      0x2DE0, 0x2DFF,  // Cyrillic Extended-A
      0x3000, 0x303F,  // CJK Symbols and Punctuation
      0x3040, 0x309F,  // Hiragana
      0x30A0, 0x30FF,  // Katakana
      0x31F0, 0x31FF,  // Katakana Phonetic Extensions
      0xA640, 0xA69F,  // Cyrillic Extended-B
      0xFF00, 0xFFEF,  // Halfwidth and Fullwidth Forms
      0,
    };

    static ImVector<ImWchar> combinedRanges;
    if (combinedRanges.empty()) {
      ImFontGlyphRangesBuilder builder;
      builder.AddRanges(basicAndSymbols);
      builder.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
      builder.BuildRanges(&combinedRanges);
    }

    char        winDir[MAX_PATH]{};
    DWORD       winLen = GetWindowsDirectoryA(winDir, MAX_PATH);
    std::string fontsDir =
      (winLen > 0 && winLen < MAX_PATH) ? (std::string(winDir, winLen) + "\\Fonts\\") : "C:\\Windows\\Fonts\\";

    const char* fontNames[] = {"msyh.ttc", "msyh.ttf", "msgothic.ttc", "malgun.ttf", "segoeui.ttf", "arial.ttf"};
    bool        fontLoaded  = false;
    for (const char* name : fontNames) {
      std::string fontPath = fontsDir + name;
      DWORD       fileAttr = GetFileAttributesA(fontPath.c_str());
      if (fileAttr != INVALID_FILE_ATTRIBUTES && !(fileAttr & FILE_ATTRIBUTE_DIRECTORY)) {
        if (io.Fonts->AddFontFromFileTTF(fontPath.c_str(), 16.0f, &fontConfig, combinedRanges.Data)) {
          fontLoaded = true;
          break;
        }
      }
    }

    if (!fontLoaded) {
      io.Fonts->AddFontDefault();
    }
    else {
      std::string symPath = fontsDir + "seguisym.ttf";
      DWORD       symAttr = GetFileAttributesA(symPath.c_str());
      if (symAttr != INVALID_FILE_ATTRIBUTES && !(symAttr & FILE_ATTRIBUTE_DIRECTORY)) {
        static const ImWchar symRanges[] = {0x2000, 0x2BFF, 0};
        ImFontConfig         symConfig   = fontConfig;
        symConfig.MergeMode              = true;
        io.Fonts->AddFontFromFileTTF(symPath.c_str(), 16.0f, &symConfig, symRanges);
      }
    }
  }

  bool InitImGuiCommon(HWND hWnd)
  {
    if (s_initialized)
      return true;
    if (!hWnd)
      return false;

    if (!ImGui::GetCurrentContext()) {
      ImGui::CreateContext();
    }
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    io.IniFilename = nullptr;

    LoadMenuFonts(io);

    if (!ImGui_ImplWin32_Init(hWnd)) {
      ImGui::DestroyContext();
      return false;
    }

    s_gameWindow  = hWnd;
    s_layoutDirty = true;
    s_unhooking.store(false, std::memory_order_release);
    s_initialized        = true;

    const bool isUnicode = (IsWindowUnicode(hWnd) != FALSE);
    s_isUnicodeWindow.store(isUnicode, std::memory_order_release);
    WNDPROC prev =
      isUnicode ? reinterpret_cast<WNDPROC>(SetWindowLongPtrW(hWnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(WndProc)))
                : reinterpret_cast<WNDPROC>(SetWindowLongPtrA(hWnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(WndProc)));
    s_origWndProc.store(prev, std::memory_order_release);

    return true;
  }

  static void UpdateMenuLayoutLocked(const std::string& titleStr, float padding)
  {
    RebuildVisibleIndicesLocked();

    float width  = 250.0f;
    float titleW = ImGui::CalcTextSize(titleStr.c_str()).x + padding * 2.0f;
    if (titleW > width)
      width = titleW;

    for (int idx : s_visibleIndices) {
      const auto& item  = s_items[idx];
      float       textW = ImGui::CalcTextSize(item.name.c_str()).x;
      float       valW  = 100.0f;
      if (const auto* choice = std::get_if<ChoicePayload>(&item.payload)) {
        for (const auto& lbl : choice->labels) {
          char buf[128];
          std::snprintf(buf, sizeof(buf), "< %s >", lbl.c_str());
          valW = std::max(valW, ImGui::CalcTextSize(buf).x + padding * 2.0f);
        }
      }
      float itemTotalW = textW + valW + padding;
      if (itemTotalW > width)
        width = itemTotalW;
    }

    s_cachedFooterW   = ImGui::CalcTextSize(kFooterText).x;
    float footerTotal = s_cachedFooterW + padding * 2.0f;
    if (footerTotal > width)
      width = footerTotal;

    s_cachedWidth = width;
    s_layoutDirty = false;
  }

  static void DrawMenuRow(
    ImDrawList*     drawList,
    const MenuItem& item,
    bool            isSelected,
    float           startX,
    float           currentY,
    float           width,
    float           rowHeight,
    float           padding
  )
  {
    ImU32 textColor = IM_COL32(200, 200, 200, 255);
    if (isSelected) {
      drawList->AddRectFilled(
        ImVec2(startX, currentY), ImVec2(startX + width, currentY + rowHeight), IM_COL32(80, 40, 160, 180)
      );
      textColor = IM_COL32(255, 255, 255, 255);
    }

    if (!std::holds_alternative<HeaderPayload>(item.payload)) {
      drawList->AddText(ImVec2(startX + padding, currentY + 2.0f), textColor, item.name.c_str());
    }

    std::visit(
      Overloaded{
        [&](const HeaderPayload& header) {
          char headerBuf[128];
          std::snprintf(headerBuf, sizeof(headerBuf), "%s%s", item.name.c_str(), header.isExpanded ? " [-]" : " [+]");
          const float headerW = ImGui::CalcTextSize(headerBuf).x;
          drawList->AddText(
            ImVec2(startX + (width - headerW) * 0.5f, currentY + 2.0f), IM_COL32(150, 150, 150, 255), headerBuf
          );
        },
        [&](const BoolPayload& toggle) {
          if (!toggle.value)
            return;
          const char* valStr   = *toggle.value ? "[ON]" : "[OFF]";
          ImU32       valColor = *toggle.value ? IM_COL32(50, 255, 50, 255) : IM_COL32(255, 50, 50, 255);
          drawList->AddText(ImVec2(startX + width - 60.0f, currentY + 2.0f), valColor, valStr);
        },
        [&]<typename T>(const SliderPayload<T>& slider) {
          if (!slider.value)
            return;
          char buf[32];
          if constexpr (std::is_floating_point_v<T>) {
            std::snprintf(buf, sizeof(buf), "< %.2f >", *slider.value);
          }
          else {
            std::snprintf(buf, sizeof(buf), "< %d >", *slider.value);
          }
          drawList->AddText(ImVec2(startX + width - 80.0f, currentY + 2.0f), IM_COL32(255, 255, 100, 255), buf);
        },
        [&](const ChoicePayload& choice) {
          if (!choice.value || choice.labels.empty())
            return;
          const int count = static_cast<int>(choice.labels.size());
          const int idx   = std::clamp(*choice.value, 0, count - 1);
          char      buf[128];
          std::snprintf(buf, sizeof(buf), "< %s >", choice.labels[idx].c_str());
          const float textWidth = ImGui::CalcTextSize(buf).x;
          drawList->AddText(
            ImVec2(startX + width - padding - textWidth, currentY + 2.0f), IM_COL32(255, 255, 100, 255), buf
          );
        },
        [&](const ActionPayload&) {
          drawList->AddText(ImVec2(startX + width - 80.0f, currentY + 2.0f), IM_COL32(200, 200, 200, 255), "[ENTER]");
        },
      },
      item.payload
    );
  }

  void Render()
  {
    if (!s_menuOpen.load(std::memory_order_acquire))
      return;

    auto* drawList = ImGui::GetBackgroundDrawList();
    if (!drawList)
      return;

    std::vector<MenuAction> pendingInput;
    {
      std::lock_guard<std::mutex> lock(s_inputMutex);
      pendingInput.swap(s_inputQueue);
    }

    std::vector<void (*)()> pendingActions;

#ifndef PROJECT_VERSION
  #define PROJECT_VERSION "dev"
#endif
    static const std::string titleStr  = std::string("Pixel Gun 2 Cheat v") + PROJECT_VERSION;

    constexpr float          startX    = 5.0f;
    constexpr float          startY    = 5.0f;
    constexpr float          rowHeight = 20.0f;
    constexpr float          padding   = 10.0f;
    const float              screenH   = ImGui::GetIO().DisplaySize.y;

    {
      std::lock_guard<std::mutex> lock(s_menuMutex);

      for (MenuAction action : pendingInput) {
        switch (action) {
        case MenuAction::Up :
          MoveSelectionLocked(-1);
          break;
        case MenuAction::Down :
          MoveSelectionLocked(1);
          break;
        case MenuAction::Left :
        case MenuAction::Right :
        case MenuAction::Confirm :
          InteractLocked(action, pendingActions);
          break;
        }
      }

      if (s_layoutDirty) {
        UpdateMenuLayoutLocked(titleStr, padding);
      }

      if (s_visibleIndices.empty()) {
        // Still fall through to invoke any pendingActions after unlocking.
      }
      else {
        const float width                = s_cachedWidth;
        float       availableHeight      = screenH - startY - (padding * 2.0f) - 30.0f - kFooterHeight;
        int         maxVisibleItems      = std::max(5, static_cast<int>(availableHeight / rowHeight));

        auto        it                   = std::find(s_visibleIndices.begin(), s_visibleIndices.end(), s_selectedIndex);
        int         selectedVisibleIndex = 0;
        if (it != s_visibleIndices.end()) {
          selectedVisibleIndex = static_cast<int>(std::distance(s_visibleIndices.begin(), it));
        }
        else {
          s_selectedIndex      = s_visibleIndices[0];
          selectedVisibleIndex = 0;
        }

        if (selectedVisibleIndex < s_scrollOffset) {
          s_scrollOffset = selectedVisibleIndex;
        }
        else if (selectedVisibleIndex >= s_scrollOffset + maxVisibleItems) {
          s_scrollOffset = selectedVisibleIndex - maxVisibleItems + 1;
        }

        const int maxScroll = std::max(0, static_cast<int>(s_visibleIndices.size()) - maxVisibleItems);
        if (s_scrollOffset > maxScroll) {
          s_scrollOffset = maxScroll;
        }

        const int   itemsToDraw = std::min(maxVisibleItems, static_cast<int>(s_visibleIndices.size()) - s_scrollOffset);
        const float totalHeight = itemsToDraw * rowHeight + padding * 2.0f + 30.0f;

        drawList->AddRectFilled(
          ImVec2(startX, startY), ImVec2(startX + width, startY + totalHeight), IM_COL32(20, 20, 25, 230)
        );
        drawList->AddRect(
          ImVec2(startX, startY), ImVec2(startX + width, startY + totalHeight), IM_COL32(100, 50, 200, 255), 0, 0, 2.0f
        );
        drawList->AddText(ImVec2(startX + padding, startY + padding), IM_COL32(100, 200, 255, 255), titleStr.c_str());

        float currentY = startY + padding + 30.0f;
        for (int i = 0; i < itemsToDraw; ++i) {
          const int actualIndex = s_visibleIndices[s_scrollOffset + i];
          DrawMenuRow(
            drawList, s_items[actualIndex], actualIndex == s_selectedIndex, startX, currentY, width, rowHeight, padding
          );
          currentY += rowHeight;
        }

        const float footerStartY = startY + totalHeight;
        drawList->AddRectFilled(
          ImVec2(startX, footerStartY), ImVec2(startX + width, footerStartY + kFooterHeight), IM_COL32(30, 30, 40, 230)
        );
        drawList->AddRect(
          ImVec2(startX, footerStartY), ImVec2(startX + width, footerStartY + kFooterHeight),
          IM_COL32(100, 50, 200, 255), 0, 0, 2.0f
        );
        drawList->AddText(
          ImVec2(startX + (width - s_cachedFooterW) * 0.5f, footerStartY + 5.0f), IM_COL32(150, 150, 150, 255),
          kFooterText
        );
      }
    }

    for (auto fn : pendingActions) {
      if (fn) {
        fn();
      }
    }
  }

  void Shutdown()
  {
    if (!s_initialized)
      return;

    s_unhooking.store(true, std::memory_order_release);

    WNDPROC orig = s_origWndProc.load(std::memory_order_acquire);
    if (orig && s_gameWindow) {
      if (s_isUnicodeWindow.load(std::memory_order_acquire)) {
        SetWindowLongPtrW(s_gameWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
      }
      else {
        SetWindowLongPtrA(s_gameWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
      }
    }

    for (int i = 0; i < 200 && s_inWndProc.load(std::memory_order_acquire) > 0; ++i) {
      Sleep(1);
    }

    s_origWndProc.store(nullptr, std::memory_order_release);
    s_gameWindow = nullptr;
    {
      std::lock_guard<std::mutex> lock(s_inputMutex);
      s_inputQueue.clear();
    }

    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    s_initialized = false;
  }
}  // namespace Menu
