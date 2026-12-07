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

#include "../ui/menu.h"
#include "../utils/logger.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_dx12.h>
#include <imgui_impl_win32.h>
#include <MinHook.h>

#include <algorithm>
#include <atomic>

namespace RendererHook
{
  static constexpr UINT kMaxFramesInFlight         = 16;
  static constexpr UINT kVTablePresent             = 8;
  static constexpr UINT kVTableResizeBuffers       = 13;
  static constexpr UINT kVTablePresent1            = 22;
  static constexpr UINT kVTableExecuteCommandLists = 10;

  using fn_Present                                 = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
  using fn_Present1            = HRESULT(WINAPI*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
  using fn_ResizeBuffers       = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
  using fn_ExecuteCommandLists = void(WINAPI*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

  enum class ActiveBackend
  {
    Unknown,
    DX11,
    DX12,
  };

  static fn_Present                       oPresent               = nullptr;
  static fn_Present1                      oPresent1              = nullptr;
  static fn_ResizeBuffers                 oResizeBuffers         = nullptr;
  static fn_Present                       oPresentDX12           = nullptr;
  static fn_Present1                      oPresent1DX12          = nullptr;
  static fn_ResizeBuffers                 oResizeBuffersDX12     = nullptr;
  static fn_ExecuteCommandLists           oExecuteCommandLists   = nullptr;

  static void*                            g_hookedPresentTarget  = nullptr;
  static void*                            g_hookedPresent1Target = nullptr;
  static void*                            g_hookedResizeTarget   = nullptr;

  static std::atomic<bool>                g_shuttingDown{false};
  static std::atomic<int>                 g_inFlightHooks{0};
  static std::atomic<OverlayCallback>     g_overlayCallback{nullptr};
  static ActiveBackend                    g_activeBackend      = ActiveBackend::Unknown;
  static IDXGISwapChain*                  g_pSwapChain         = nullptr;

  // DirectX 11 Device & Resources
  static ID3D11Device*                    g_pd3d11Device       = nullptr;
  static ID3D11DeviceContext*             g_pd3d11Context      = nullptr;
  static ID3D11RenderTargetView*          g_pd3d11RenderTarget = nullptr;
  static bool                             g_initializedDX11    = false;

  // DirectX 12 Device & Resources
  static ID3D12Device*                    g_pd3dDevice         = nullptr;
  static ID3D12DescriptorHeap*            g_pd3dRtvDescHeap    = nullptr;
  static ID3D12DescriptorHeap*            g_pd3dSrvDescHeap    = nullptr;
  static std::atomic<ID3D12CommandQueue*> g_capturedCommandQueue{nullptr};
  static ID3D12CommandQueue*              g_ownedCommandQueue                            = nullptr;
  static IDXGISwapChain3*                 g_pSwapChain3                                  = nullptr;
  static ID3D12GraphicsCommandList*       g_pd3dCommandList                              = nullptr;
  static ID3D12CommandAllocator*          g_commandAllocators[kMaxFramesInFlight]        = {};
  static ID3D12Resource*                  g_mainRenderTargetResource[kMaxFramesInFlight] = {};
  static UINT                             g_numFramesInFlight                            = kMaxFramesInFlight;
  static UINT                             g_rtvDescriptorSize                            = 0;
  static ID3D12Fence*                     g_fence                                        = nullptr;
  static HANDLE                           g_fenceEvent                                   = nullptr;
  static UINT64                           g_fenceLastSignaled                            = 0;
  static UINT64                           g_frameFenceValues[kMaxFramesInFlight]         = {};
  static bool                             g_initializedDX12                              = false;

  struct HookCallGuard
  {
    HookCallGuard() { g_inFlightHooks.fetch_add(1, std::memory_order_acq_rel); }
    ~HookCallGuard() { g_inFlightHooks.fetch_sub(1, std::memory_order_release); }
  };

  static bool GetSwapChainDesc(IDXGISwapChain* pSwapChain, DXGI_SWAP_CHAIN_DESC& sd)
  {
    ZeroMemory(&sd, sizeof(sd));
    if (SUCCEEDED(pSwapChain->GetDesc(&sd))) {
      return true;
    }

    IDXGISwapChain1* pSwapChain1 = nullptr;
    if (SUCCEEDED(pSwapChain->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&pSwapChain1)))) {
      DXGI_SWAP_CHAIN_DESC1 sd1;
      if (SUCCEEDED(pSwapChain1->GetDesc1(&sd1))) {
        sd.BufferCount       = sd1.BufferCount;
        sd.BufferDesc.Format = sd1.Format;
        sd.BufferDesc.Width  = sd1.Width;
        sd.BufferDesc.Height = sd1.Height;
        sd.SampleDesc        = sd1.SampleDesc;
        sd.BufferUsage       = sd1.BufferUsage;
        sd.SwapEffect        = sd1.SwapEffect;
        sd.Flags             = sd1.Flags;
        pSwapChain1->GetHwnd(&sd.OutputWindow);
        pSwapChain1->Release();
        return true;
      }
      pSwapChain1->Release();
    }
    return false;
  }

  static void CleanupRenderTargetDX11()
  {
    if (g_pd3d11RenderTarget) {
      g_pd3d11RenderTarget->Release();
      g_pd3d11RenderTarget = nullptr;
    }
  }

  static void CreateRenderTargetDX11(IDXGISwapChain* pSwapChain)
  {
    if (!g_pd3d11Device)
      return;
    ID3D11Texture2D* pBackBuffer = nullptr;
    if (SUCCEEDED(pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&pBackBuffer)))) {
      g_pd3d11Device->CreateRenderTargetView(pBackBuffer, nullptr, &g_pd3d11RenderTarget);
      pBackBuffer->Release();
    }
  }

  static void ReleaseDX11Objects()
  {
    CleanupRenderTargetDX11();
    if (g_pd3d11Context) {
      g_pd3d11Context->Release();
      g_pd3d11Context = nullptr;
    }
    if (g_pd3d11Device) {
      g_pd3d11Device->Release();
      g_pd3d11Device = nullptr;
    }
    if (g_activeBackend == ActiveBackend::DX11) {
      g_pSwapChain    = nullptr;
      g_activeBackend = ActiveBackend::Unknown;
    }
  }

  static bool InitDX11(IDXGISwapChain* pSwapChain)
  {
    if (FAILED(pSwapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&g_pd3d11Device))))
      return false;

    g_pd3d11Device->GetImmediateContext(&g_pd3d11Context);
    if (!g_pd3d11Context) {
      ReleaseDX11Objects();
      return false;
    }

    CreateRenderTargetDX11(pSwapChain);
    if (!g_pd3d11RenderTarget) {
      ReleaseDX11Objects();
      return false;
    }

    DXGI_SWAP_CHAIN_DESC desc;
    if (!GetSwapChainDesc(pSwapChain, desc) || !desc.OutputWindow) {
      ReleaseDX11Objects();
      return false;
    }

    if (!Menu::InitImGuiCommon(desc.OutputWindow)) {
      ReleaseDX11Objects();
      return false;
    }

    if (!ImGui_ImplDX11_Init(g_pd3d11Device, g_pd3d11Context)) {
      Menu::Shutdown();
      ReleaseDX11Objects();
      return false;
    }

    g_pSwapChain      = pSwapChain;
    g_activeBackend   = ActiveBackend::DX11;
    g_initializedDX11 = true;
    return true;
  }

  static void WaitForFenceValue(UINT64 targetValue)
  {
    if (!g_fence || targetValue == 0)
      return;
    if (g_fence->GetCompletedValue() >= targetValue)
      return;
    if (g_fenceEvent && SUCCEEDED(g_fence->SetEventOnCompletion(targetValue, g_fenceEvent))) {
      WaitForSingleObject(g_fenceEvent, 2000);
    }
  }

  static void WaitForGpuIdle()
  {
    if (!g_ownedCommandQueue || !g_fence)
      return;
    const UINT64 signalValue = ++g_fenceLastSignaled;
    if (SUCCEEDED(g_ownedCommandQueue->Signal(g_fence, signalValue))) {
      WaitForFenceValue(signalValue);
    }
  }

  static void CleanupRenderTargetDX12()
  {
    for (UINT i = 0; i < kMaxFramesInFlight; i++) {
      if (g_mainRenderTargetResource[i]) {
        g_mainRenderTargetResource[i]->Release();
        g_mainRenderTargetResource[i] = nullptr;
      }
      g_frameFenceValues[i] = 0;
    }
  }

  static bool CreateRenderTargetDX12(IDXGISwapChain* pSwapChain, ID3D12Device* pDevice)
  {
    if (!g_pd3dRtvDescHeap || !pDevice)
      return false;

    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle  = g_pd3dRtvDescHeap->GetCPUDescriptorHandleForHeapStart();
    bool                        anyCreated = false;
    for (UINT i = 0; i < g_numFramesInFlight; i++) {
      ID3D12Resource* pBackBuffer = nullptr;
      if (SUCCEEDED(pSwapChain->GetBuffer(i, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&pBackBuffer)))) {
        pDevice->CreateRenderTargetView(pBackBuffer, nullptr, rtvHandle);
        g_mainRenderTargetResource[i] = pBackBuffer;
        anyCreated                    = true;
      }
      rtvHandle.ptr += g_rtvDescriptorSize;
    }
    return anyCreated;
  }

  static void ReleaseDX12Objects()
  {
    CleanupRenderTargetDX12();
    for (UINT i = 0; i < kMaxFramesInFlight; i++) {
      if (g_commandAllocators[i]) {
        g_commandAllocators[i]->Release();
        g_commandAllocators[i] = nullptr;
      }
    }
    if (g_pd3dCommandList) {
      g_pd3dCommandList->Release();
      g_pd3dCommandList = nullptr;
    }
    if (g_pd3dRtvDescHeap) {
      g_pd3dRtvDescHeap->Release();
      g_pd3dRtvDescHeap = nullptr;
    }
    if (g_pd3dSrvDescHeap) {
      g_pd3dSrvDescHeap->Release();
      g_pd3dSrvDescHeap = nullptr;
    }
    if (g_fence) {
      g_fence->Release();
      g_fence = nullptr;
    }
    if (g_fenceEvent) {
      CloseHandle(g_fenceEvent);
      g_fenceEvent = nullptr;
    }
    if (g_pSwapChain3) {
      g_pSwapChain3->Release();
      g_pSwapChain3 = nullptr;
    }
    if (g_ownedCommandQueue) {
      g_ownedCommandQueue->Release();
      g_ownedCommandQueue = nullptr;
    }
    if (g_pd3dDevice) {
      g_pd3dDevice->Release();
      g_pd3dDevice = nullptr;
    }
    g_fenceLastSignaled = 0;
    g_rtvDescriptorSize = 0;
    g_numFramesInFlight = kMaxFramesInFlight;
    if (g_activeBackend == ActiveBackend::DX12) {
      g_pSwapChain    = nullptr;
      g_activeBackend = ActiveBackend::Unknown;
    }
  }

  static bool InitDX12(IDXGISwapChain* pSwapChain, ID3D12Device* pDevice, ID3D12CommandQueue* pQueue)
  {
    if (!pSwapChain || !pDevice || !pQueue)
      return false;

    DXGI_SWAP_CHAIN_DESC sd;
    if (!GetSwapChainDesc(pSwapChain, sd) || !sd.OutputWindow)
      return false;

    if (FAILED(pSwapChain->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&g_pSwapChain3)))) {
      ReleaseDX12Objects();
      return false;
    }

    pDevice->AddRef();
    g_pd3dDevice = pDevice;

    pQueue->AddRef();
    g_ownedCommandQueue             = pQueue;

    g_numFramesInFlight             = std::clamp<UINT>(sd.BufferCount, 1, kMaxFramesInFlight);

    D3D12_DESCRIPTOR_HEAP_DESC desc = {};
    desc.Type                       = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    desc.NumDescriptors             = g_numFramesInFlight;
    desc.Flags                      = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    desc.NodeMask                   = 0;
    if (FAILED(pDevice->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&g_pd3dRtvDescHeap)))) {
      ReleaseDX12Objects();
      return false;
    }
    g_rtvDescriptorSize                = pDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    D3D12_DESCRIPTOR_HEAP_DESC srvdesc = {};
    srvdesc.Type                       = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvdesc.NumDescriptors             = 1;
    srvdesc.Flags                      = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    srvdesc.NodeMask                   = 0;
    if (FAILED(pDevice->CreateDescriptorHeap(&srvdesc, IID_PPV_ARGS(&g_pd3dSrvDescHeap)))) {
      ReleaseDX12Objects();
      return false;
    }

    for (UINT i = 0; i < g_numFramesInFlight; i++) {
      if (
        FAILED(pDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_commandAllocators[i])))
      ) {
        ReleaseDX12Objects();
        return false;
      }
    }

    if (
      FAILED(pDevice->CreateCommandList(
        0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_commandAllocators[0], nullptr, IID_PPV_ARGS(&g_pd3dCommandList)
      ))
    ) {
      ReleaseDX12Objects();
      return false;
    }
    g_pd3dCommandList->Close();

    if (FAILED(pDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)))) {
      ReleaseDX12Objects();
      return false;
    }
    g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_fenceEvent) {
      ReleaseDX12Objects();
      return false;
    }

    if (!CreateRenderTargetDX12(pSwapChain, pDevice)) {
      ReleaseDX12Objects();
      return false;
    }

    if (!Menu::InitImGuiCommon(sd.OutputWindow)) {
      ReleaseDX12Objects();
      return false;
    }

    ImGui_ImplDX12_InitInfo info      = {};
    info.Device                       = pDevice;
    info.CommandQueue                 = g_ownedCommandQueue;
    info.NumFramesInFlight            = static_cast<int>(g_numFramesInFlight);
    info.RTVFormat                    = sd.BufferDesc.Format;
    info.DSVFormat                    = DXGI_FORMAT_UNKNOWN;
    info.SrvDescriptorHeap            = g_pd3dSrvDescHeap;
    info.LegacySingleSrvCpuDescriptor = g_pd3dSrvDescHeap->GetCPUDescriptorHandleForHeapStart();
    info.LegacySingleSrvGpuDescriptor = g_pd3dSrvDescHeap->GetGPUDescriptorHandleForHeapStart();
    if (!ImGui_ImplDX12_Init(&info)) {
      Menu::Shutdown();
      ReleaseDX12Objects();
      return false;
    }

    g_pSwapChain      = pSwapChain;
    g_activeBackend   = ActiveBackend::DX12;
    g_initializedDX12 = true;
    return true;
  }

  static void RenderUICommon(IDXGISwapChain* pSwapChain)
  {
    Menu::Render();

    const OverlayCallback cb = g_overlayCallback.load(std::memory_order_acquire);
    if (cb) {
      float    screenW = 0.0f;
      float    screenH = 0.0f;
      ImGuiIO& io      = ImGui::GetIO();
      if (io.DisplaySize.x > 0.0f && io.DisplaySize.y > 0.0f) {
        screenW = io.DisplaySize.x;
        screenH = io.DisplaySize.y;
      }
      else {
        DXGI_SWAP_CHAIN_DESC desc;
        if (GetSwapChainDesc(pSwapChain, desc)) {
          screenW = static_cast<float>(desc.BufferDesc.Width);
          screenH = static_cast<float>(desc.BufferDesc.Height);
        }
      }
      cb(ImGui::GetBackgroundDrawList(), screenW, screenH);
    }
  }

  static void RenderDX11(IDXGISwapChain* pSwapChain)
  {
    if (!g_initializedDX11 && !InitDX11(pSwapChain))
      return;

    if (!g_pd3d11Context || !g_pd3d11RenderTarget)
      return;

    if (!Menu::IsOpen() && !g_overlayCallback.load(std::memory_order_acquire))
      return;

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    RenderUICommon(pSwapChain);

    ImGui::Render();
    ImDrawData* dd = ImGui::GetDrawData();
    if (!dd || dd->TotalVtxCount == 0)
      return;

    ID3D11RenderTargetView* prevRtv = nullptr;
    ID3D11DepthStencilView* prevDsv = nullptr;
    g_pd3d11Context->OMGetRenderTargets(1, &prevRtv, &prevDsv);

    g_pd3d11Context->OMSetRenderTargets(1, &g_pd3d11RenderTarget, nullptr);
    ImGui_ImplDX11_RenderDrawData(dd);

    g_pd3d11Context->OMSetRenderTargets(1, &prevRtv, prevDsv);
    if (prevRtv)
      prevRtv->Release();
    if (prevDsv)
      prevDsv->Release();
  }

  static void RenderDX12(IDXGISwapChain* pSwapChain, ID3D12Device* pDevice, ID3D12CommandQueue* pQueue)
  {
    if (!g_initializedDX12) {
      if (!InitDX12(pSwapChain, pDevice, pQueue))
        return;
    }

    if (!g_ownedCommandQueue || !g_pd3dCommandList || !g_pSwapChain3)
      return;

    if (!Menu::IsOpen() && !g_overlayCallback.load(std::memory_order_acquire))
      return;

    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    RenderUICommon(pSwapChain);

    ImGui::Render();
    ImDrawData* dd = ImGui::GetDrawData();
    if (!dd || dd->TotalVtxCount == 0)
      return;

    const UINT backBufferIdx = g_pSwapChain3->GetCurrentBackBufferIndex();
    if (
      backBufferIdx >= g_numFramesInFlight || !g_commandAllocators[backBufferIdx]
      || !g_mainRenderTargetResource[backBufferIdx]
    ) {
      return;
    }

    WaitForFenceValue(g_frameFenceValues[backBufferIdx]);

    ID3D12CommandAllocator* commandAllocator = g_commandAllocators[backBufferIdx];
    if (FAILED(commandAllocator->Reset()))
      return;
    if (FAILED(g_pd3dCommandList->Reset(commandAllocator, nullptr)))
      return;

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource   = g_mainRenderTargetResource[backBufferIdx];
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g_pd3dCommandList->ResourceBarrier(1, &barrier);

    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = g_pd3dRtvDescHeap->GetCPUDescriptorHandleForHeapStart();
    rtvHandle.ptr += static_cast<SIZE_T>(backBufferIdx) * g_rtvDescriptorSize;
    g_pd3dCommandList->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
    g_pd3dCommandList->SetDescriptorHeaps(1, &g_pd3dSrvDescHeap);

    ImGui_ImplDX12_RenderDrawData(dd, g_pd3dCommandList);

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
    g_pd3dCommandList->ResourceBarrier(1, &barrier);
    g_pd3dCommandList->Close();

    ID3D12CommandList* ppCommandLists[] = {g_pd3dCommandList};
    g_ownedCommandQueue->ExecuteCommandLists(1, ppCommandLists);

    const UINT64 fenceVal = ++g_fenceLastSignaled;
    if (SUCCEEDED(g_ownedCommandQueue->Signal(g_fence, fenceVal))) {
      g_frameFenceValues[backBufferIdx] = fenceVal;
    }
  }

  static void RenderFrame(IDXGISwapChain* pSwapChain)
  {
    if (g_pSwapChain && pSwapChain != g_pSwapChain)
      return;

    if (g_activeBackend == ActiveBackend::DX11) {
      RenderDX11(pSwapChain);
      return;
    }
    if (g_activeBackend == ActiveBackend::DX12) {
      RenderDX12(pSwapChain, g_pd3dDevice, g_ownedCommandQueue);
      return;
    }

    ID3D11Device* pD11 = nullptr;
    if (SUCCEEDED(pSwapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&pD11)))) {
      RenderDX11(pSwapChain);
      pD11->Release();
      return;
    }

    ID3D12Device* pD12 = nullptr;
    if (SUCCEEDED(pSwapChain->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&pD12)))) {
      RenderDX12(pSwapChain, pD12, g_capturedCommandQueue.load(std::memory_order_acquire));
      pD12->Release();
      return;
    }

    ID3D12CommandQueue* pD12CommandQueue = nullptr;
    if (SUCCEEDED(pSwapChain->GetDevice(__uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&pD12CommandQueue)))) {
      if (SUCCEEDED(pD12CommandQueue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&pD12)))) {
        RenderDX12(pSwapChain, pD12, pD12CommandQueue);
        pD12->Release();
      }
      pD12CommandQueue->Release();
    }
  }

  static HRESULT WINAPI hkPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags)
  {
    HookCallGuard guard{};
    if (!g_shuttingDown.load(std::memory_order_acquire) && (Flags & DXGI_PRESENT_TEST) == 0) {
      RenderFrame(pSwapChain);
    }
    return oPresent(pSwapChain, SyncInterval, Flags);
  }

  static HRESULT WINAPI hkPresentDX12(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags)
  {
    HookCallGuard guard{};
    if (!g_shuttingDown.load(std::memory_order_acquire) && (Flags & DXGI_PRESENT_TEST) == 0) {
      RenderFrame(pSwapChain);
    }
    return oPresentDX12(pSwapChain, SyncInterval, Flags);
  }

  static HRESULT WINAPI hkPresent1(
    IDXGISwapChain1* pSwapChain, UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS* pPresentParameters
  )
  {
    HookCallGuard guard{};
    if (!g_shuttingDown.load(std::memory_order_acquire) && (PresentFlags & DXGI_PRESENT_TEST) == 0) {
      RenderFrame(pSwapChain);
    }
    return oPresent1(pSwapChain, SyncInterval, PresentFlags, pPresentParameters);
  }

  static HRESULT WINAPI hkPresent1DX12(
    IDXGISwapChain1* pSwapChain, UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS* pPresentParameters
  )
  {
    HookCallGuard guard{};
    if (!g_shuttingDown.load(std::memory_order_acquire) && (PresentFlags & DXGI_PRESENT_TEST) == 0) {
      RenderFrame(pSwapChain);
    }
    return oPresent1DX12(pSwapChain, SyncInterval, PresentFlags, pPresentParameters);
  }

  static HRESULT HandleResizeBuffers(
    fn_ResizeBuffers origFn,
    IDXGISwapChain*  pSwapChain,
    UINT             BufferCount,
    UINT             Width,
    UINT             Height,
    DXGI_FORMAT      NewFormat,
    UINT             SwapChainFlags
  )
  {
    if (g_shuttingDown.load(std::memory_order_acquire) || (g_pSwapChain && pSwapChain != g_pSwapChain)) {
      return origFn(pSwapChain, BufferCount, Width, Height, NewFormat, SwapChainFlags);
    }

    if (g_initializedDX11) {
      CleanupRenderTargetDX11();
    }
    if (g_initializedDX12) {
      WaitForGpuIdle();
      CleanupRenderTargetDX12();
    }

    const HRESULT hr = origFn(pSwapChain, BufferCount, Width, Height, NewFormat, SwapChainFlags);
    if (SUCCEEDED(hr)) {
      if (g_initializedDX11 && g_pd3d11Device) {
        CreateRenderTargetDX11(pSwapChain);
      }
      if (g_initializedDX12 && g_pd3dDevice) {
        CreateRenderTargetDX12(pSwapChain, g_pd3dDevice);
      }
    }

    return hr;
  }

  static HRESULT WINAPI hkResizeBuffers(
    IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags
  )
  {
    HookCallGuard guard{};
    return HandleResizeBuffers(oResizeBuffers, pSwapChain, BufferCount, Width, Height, NewFormat, SwapChainFlags);
  }

  static HRESULT WINAPI hkResizeBuffersDX12(
    IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags
  )
  {
    HookCallGuard guard{};
    return HandleResizeBuffers(oResizeBuffersDX12, pSwapChain, BufferCount, Width, Height, NewFormat, SwapChainFlags);
  }

  static void WINAPI
  hkExecuteCommandLists(ID3D12CommandQueue* queue, UINT NumCommandLists, ID3D12CommandList* const* ppCommandLists)
  {
    if (!g_shuttingDown.load(std::memory_order_acquire) && !g_capturedCommandQueue.load(std::memory_order_acquire)) {
      if (queue && queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        ID3D12CommandQueue* expected = nullptr;
        g_capturedCommandQueue.compare_exchange_strong(expected, queue, std::memory_order_acq_rel);
      }
    }
    oExecuteCommandLists(queue, NumCommandLists, ppCommandLists);
  }

  static void CleanupDX11()
  {
    if (g_initializedDX11) {
      ImGui_ImplDX11_Shutdown();
      g_initializedDX11 = false;
    }
    ReleaseDX11Objects();
  }

  static void CleanupDX12()
  {
    if (g_initializedDX12) {
      WaitForGpuIdle();
      ImGui_ImplDX12_Shutdown();
      g_initializedDX12 = false;
    }
    ReleaseDX12Objects();
  }

  void Shutdown()
  {
    g_shuttingDown.store(true, std::memory_order_release);
    for (int i = 0; i < 200 && g_inFlightHooks.load(std::memory_order_acquire) > 0; ++i) {
      Sleep(1);
    }
    CleanupDX11();
    CleanupDX12();
    g_capturedCommandQueue.store(nullptr, std::memory_order_release);
  }

  void SetOverlayCallback(OverlayCallback callback) { g_overlayCallback.store(callback, std::memory_order_release); }

  static HWND CreateDummyWindow(WNDCLASSEXA& wc)
  {
    wc = {sizeof(WNDCLASSEXA),
          CS_CLASSDC,
          DefWindowProcA,
          0L,
          0L,
          GetModuleHandleA(nullptr),
          nullptr,
          nullptr,
          nullptr,
          nullptr,
          "PG2_Dummy",
          nullptr};
    if (!RegisterClassExA(&wc))
      return nullptr;

    HWND hwnd =
      CreateWindowA("PG2_Dummy", "", WS_OVERLAPPEDWINDOW, 100, 100, 300, 300, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
      UnregisterClassA("PG2_Dummy", wc.hInstance);
    }
    return hwnd;
  }

  static void HookDX11VTables(HWND dummyWindow)
  {
    DXGI_SWAP_CHAIN_DESC sd              = {};
    sd.BufferCount                       = 1;
    sd.BufferDesc.Format                 = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage                       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow                      = dummyWindow;
    sd.SampleDesc.Count                  = 1;
    sd.Windowed                          = TRUE;
    sd.SwapEffect                        = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL    featureLevels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    IDXGISwapChain*      pDummySwapChain = nullptr;
    ID3D11Device*        pDummyDevice    = nullptr;
    ID3D11DeviceContext* pDummyContext   = nullptr;

    HRESULT              hr              = D3D11CreateDeviceAndSwapChain(
      nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, featureLevels, 3, D3D11_SDK_VERSION, &sd, &pDummySwapChain,
      &pDummyDevice, nullptr, &pDummyContext
    );
    if (FAILED(hr)) {
      hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, featureLevels, 3, D3D11_SDK_VERSION, &sd, &pDummySwapChain,
        &pDummyDevice, nullptr, &pDummyContext
      );
    }

    if (SUCCEEDED(hr) && pDummySwapChain) {
      void** pVTable  = *reinterpret_cast<void***>(pDummySwapChain);
      void*  pPresent = pVTable[kVTablePresent];
      if (MH_CreateHook(pPresent, reinterpret_cast<void*>(hkPresent), reinterpret_cast<void**>(&oPresent)) == MH_OK) {
        g_hookedPresentTarget = pPresent;
      }

      IDXGISwapChain1* pSwapChain1 = nullptr;
      if (
        SUCCEEDED(pDummySwapChain->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&pSwapChain1)))
      ) {
        void** pVTable1  = *reinterpret_cast<void***>(pSwapChain1);
        void*  pPresent1 = pVTable1[kVTablePresent1];
        if (
          MH_CreateHook(pPresent1, reinterpret_cast<void*>(hkPresent1), reinterpret_cast<void**>(&oPresent1)) == MH_OK
        ) {
          g_hookedPresent1Target = pPresent1;
        }
        pSwapChain1->Release();
      }

      void* pResizeBuffers = pVTable[kVTableResizeBuffers];
      if (
        MH_CreateHook(
          pResizeBuffers, reinterpret_cast<void*>(hkResizeBuffers), reinterpret_cast<void**>(&oResizeBuffers)
        )
        == MH_OK
      ) {
        g_hookedResizeTarget = pResizeBuffers;
      }

      pDummySwapChain->Release();
      pDummyDevice->Release();
      pDummyContext->Release();
    }
  }

  static void HookDX12VTables(HWND dummyWindow)
  {
    ID3D12Device* pDummyD12Device = nullptr;
    if (
      FAILED(D3D12CreateDevice(
        nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&pDummyD12Device)
      ))
    ) {
      return;
    }

    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    queueDesc.Type                     = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queueDesc.Priority                 = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    queueDesc.Flags                    = D3D12_COMMAND_QUEUE_FLAG_NONE;
    queueDesc.NodeMask                 = 0;

    ID3D12CommandQueue* pDummyQueue    = nullptr;
    if (
      SUCCEEDED(pDummyD12Device->CreateCommandQueue(
        &queueDesc, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&pDummyQueue)
      ))
    ) {
      void** pQueueVTable         = *reinterpret_cast<void***>(pDummyQueue);
      void*  pExecuteCommandLists = pQueueVTable[kVTableExecuteCommandLists];
      MH_CreateHook(
        pExecuteCommandLists, reinterpret_cast<void*>(hkExecuteCommandLists),
        reinterpret_cast<void**>(&oExecuteCommandLists)
      );

      IDXGIFactory4* pFactory = nullptr;
      if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&pFactory)))) {
        DXGI_SWAP_CHAIN_DESC1 sd1      = {};
        sd1.BufferCount                = 2;
        sd1.Width                      = 100;
        sd1.Height                     = 100;
        sd1.Format                     = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd1.BufferUsage                = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd1.SwapEffect                 = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd1.SampleDesc.Count           = 1;

        IDXGISwapChain1* pD12SwapChain = nullptr;
        if (
          SUCCEEDED(pFactory->CreateSwapChainForHwnd(pDummyQueue, dummyWindow, &sd1, nullptr, nullptr, &pD12SwapChain))
        ) {
          void** pVTable12        = *reinterpret_cast<void***>(pD12SwapChain);
          void*  pPresent12       = pVTable12[kVTablePresent];
          void*  pPresent1_12     = pVTable12[kVTablePresent1];
          void*  pResizeBuffers12 = pVTable12[kVTableResizeBuffers];

          if (pPresent12 != g_hookedPresentTarget) {
            fn_Present* out = g_hookedPresentTarget ? &oPresentDX12 : &oPresent;
            fn_Present  hk  = g_hookedPresentTarget ? hkPresentDX12 : hkPresent;
            MH_CreateHook(pPresent12, reinterpret_cast<void*>(hk), reinterpret_cast<void**>(out));
          }
          if (pPresent1_12 != g_hookedPresent1Target) {
            fn_Present1* out = g_hookedPresent1Target ? &oPresent1DX12 : &oPresent1;
            fn_Present1  hk  = g_hookedPresent1Target ? hkPresent1DX12 : hkPresent1;
            MH_CreateHook(pPresent1_12, reinterpret_cast<void*>(hk), reinterpret_cast<void**>(out));
          }
          if (pResizeBuffers12 != g_hookedResizeTarget) {
            fn_ResizeBuffers* out = g_hookedResizeTarget ? &oResizeBuffersDX12 : &oResizeBuffers;
            fn_ResizeBuffers  hk  = g_hookedResizeTarget ? hkResizeBuffersDX12 : hkResizeBuffers;
            MH_CreateHook(pResizeBuffers12, reinterpret_cast<void*>(hk), reinterpret_cast<void**>(out));
          }
          pD12SwapChain->Release();
        }
        pFactory->Release();
      }
      pDummyQueue->Release();
    }
    pDummyD12Device->Release();
  }

  bool Init()
  {
    Logger::Log("[RENDERER] Initializing hooks for DX11 and DX12...");

    WNDCLASSEXA wc          = {};
    HWND        dummyWindow = CreateDummyWindow(wc);
    if (!dummyWindow) {
      Logger::Log("[RENDERER] Failed to create dummy window.");
      return false;
    }

    HookDX11VTables(dummyWindow);
    HookDX12VTables(dummyWindow);

    DestroyWindow(dummyWindow);
    UnregisterClassA("PG2_Dummy", wc.hInstance);

    const bool hookInstalled = (oPresent != nullptr || oPresentDX12 != nullptr);
    Logger::Log(
      "[RENDERER] Renderer hooks registered: %s (Present: %p, Present1: %p, ExecuteCommandLists: %p)",
      hookInstalled ? "YES" : "NO", reinterpret_cast<void*>(oPresent), reinterpret_cast<void*>(oPresent1),
      reinterpret_cast<void*>(oExecuteCommandLists)
    );
    return hookInstalled;
  }
}  // namespace RendererHook
