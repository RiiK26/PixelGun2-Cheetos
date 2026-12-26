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

#include "logger.h"

#ifdef ENABLE_DEBUG_LOG

  #include <atomic>
  #include <cstdarg>
  #include <cstdio>
  #include <cstring>
  #include <mutex>
  #include <string>

namespace Logger
{
  static std::mutex           g_logMutex;
  static FILE*                g_logFile   = nullptr;
  static PVOID                g_vehHandle = nullptr;
  static std::atomic<HMODULE> g_dllModule{nullptr};
  static std::atomic<FILE*>   g_crashLogFile{nullptr};
  static std::atomic_flag     g_inCrashHandler = ATOMIC_FLAG_INIT;
  static char                 g_logPath[MAX_PATH]{};

  struct CrashHandlerGuard
  {
    ~CrashHandlerGuard() { g_inCrashHandler.clear(std::memory_order_release); }
  };

  #if defined(__GNUC__) || defined(__clang__)
    #define PG2_APPEND_FMT_ATTR __attribute__((format(printf, 4, 5)))
  #else
    #define PG2_APPEND_FMT_ATTR
  #endif

  static void AppendFmt(char* buf, size_t bufSize, size_t& len, const char* fmt, ...) PG2_APPEND_FMT_ATTR;
  static void AppendFmt(char* buf, size_t bufSize, size_t& len, const char* fmt, ...)
  {
    if (!buf || len >= bufSize)
      return;

    va_list args;
    va_start(args, fmt);
    const size_t rem = bufSize - len;
    const int    n   = std::vsnprintf(buf + len, rem, fmt, args);
    va_end(args);

    if (n > 0) {
      const auto written = static_cast<size_t>(n);
      len += (written < rem) ? written : (rem - 1);
    }
  }

  #undef PG2_APPEND_FMT_ATTR

  static void GetModuleBasename(HMODULE mod, char* out, size_t outSize)
  {
    if (!out || outSize == 0)
      return;
    std::snprintf(out, outSize, "unknown");
    if (!mod)
      return;

    char        fullPath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameA(mod, fullPath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH)
      return;

    const char* lastSlash = std::strrchr(fullPath, '\\');
    const char* lastFwd   = std::strrchr(fullPath, '/');
    const char* base      = fullPath;
    if (lastSlash && lastSlash + 1 > base)
      base = lastSlash + 1;
    if (lastFwd && lastFwd + 1 > base)
      base = lastFwd + 1;

    std::snprintf(out, outSize, "%s", base);
  }

  static void
  AppendModuleLine(char* buf, size_t bufSize, size_t& len, const char* label, HMODULE mod, uintptr_t crashAddr)
  {
    const auto base   = reinterpret_cast<uintptr_t>(mod);
    const auto offset = (base != 0 && crashAddr >= base) ? (crashAddr - base) : 0;
    AppendFmt(
      buf, bufSize, len, "%-15s: 0x%016llx (offset: +0x%llX)\n", label, static_cast<unsigned long long>(base),
      static_cast<unsigned long long>(offset)
    );
  }

  static bool IsReadableProtect(DWORD protect)
  {
    if ((protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
      return false;
    const DWORD baseProtect = protect & 0xFFu;
    return baseProtect == PAGE_READONLY || baseProtect == PAGE_READWRITE || baseProtect == PAGE_WRITECOPY
        || baseProtect == PAGE_EXECUTE_READ || baseProtect == PAGE_EXECUTE_READWRITE
        || baseProtect == PAGE_EXECUTE_WRITECOPY;
  }

  static LONG WINAPI CrashVectoredHandler(EXCEPTION_POINTERS* ep)
  {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) {
      return EXCEPTION_CONTINUE_SEARCH;
    }

    if (g_inCrashHandler.test_and_set(std::memory_order_acq_rel)) {
      return EXCEPTION_CONTINUE_SEARCH;
    }
    CrashHandlerGuard guard{};

    const DWORD       code = ep->ExceptionRecord->ExceptionCode;
    // Ignore benign / non-fatal exceptions (C++ EH, MSVC thread naming, breakpoints, RPC)
    if (
      code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION
      && code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_PRIV_INSTRUCTION
      && code != EXCEPTION_ARRAY_BOUNDS_EXCEEDED
    ) {
      return EXCEPTION_CONTINUE_SEARCH;
    }

    void*       addr      = ep->ExceptionRecord->ExceptionAddress;
    const auto  crashAddr = reinterpret_cast<uintptr_t>(addr);
    HMODULE     mod       = nullptr;
    static char s_modName[MAX_PATH];
    std::snprintf(s_modName, sizeof(s_modName), "unknown");
    if (
      GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        static_cast<LPCSTR>(addr), &mod
      )
      && mod
    ) {
      GetModuleBasename(mod, s_modName, sizeof(s_modName));
    }

    const HMODULE gaMod    = GetModuleHandleA("GameAssembly.dll");
    const HMODULE unityMod = GetModuleHandleA("UnityPlayer.dll");
    const HMODULE dllMod   = g_dllModule.load(std::memory_order_acquire);
    const HMODULE exeMod   = GetModuleHandleA(nullptr);

    const auto*   ctx      = ep->ContextRecord;
    static char   s_buf[8192];
    size_t        len = 0;

    AppendFmt(s_buf, sizeof(s_buf), len, "=== CRASH DETECTED ===\n");
    AppendFmt(s_buf, sizeof(s_buf), len, "%-15s: 0x%08lX\n", "Exception Code", static_cast<unsigned long>(code));
    AppendFmt(
      s_buf, sizeof(s_buf), len, "%-15s: 0x%016llx (Module: %s)\n", "Crash Address",
      static_cast<unsigned long long>(crashAddr), s_modName
    );
    AppendModuleLine(s_buf, sizeof(s_buf), len, "GameAssembly", gaMod, crashAddr);
    AppendModuleLine(s_buf, sizeof(s_buf), len, "UnityPlayer", unityMod, crashAddr);
    AppendModuleLine(s_buf, sizeof(s_buf), len, "Trainer DLL", dllMod, crashAddr);
    AppendModuleLine(s_buf, sizeof(s_buf), len, "Main Exe", exeMod, crashAddr);

    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
      const ULONG_PTR accessKind = ep->ExceptionRecord->ExceptionInformation[0];
      const ULONG_PTR targetAddr = ep->ExceptionRecord->ExceptionInformation[1];
      const char*     accessStr  = "Unknown";
      if (accessKind == 0) {
        accessStr = "Read";
      }
      else if (accessKind == 1) {
        accessStr = "Write";
      }
      else if (accessKind == 8) {
        accessStr = "DEP (Execute)";
      }
      AppendFmt(
        s_buf, sizeof(s_buf), len, "%-15s: %s of address 0x%016llx\n", "Access Type", accessStr,
        static_cast<unsigned long long>(targetAddr)
      );
    }

    AppendFmt(
      s_buf, sizeof(s_buf), len,
      "RIP: 0x%016llX  RSP: 0x%016llX  RBP: 0x%016llX\n"
      "RAX: 0x%016llX  RBX: 0x%016llX  RCX: 0x%016llX\n"
      "RDX: 0x%016llX  RSI: 0x%016llX  RDI: 0x%016llX\n"
      "R8:  0x%016llX  R9:  0x%016llX  R10: 0x%016llX\n"
      "R11: 0x%016llX  R12: 0x%016llX  R13: 0x%016llX\n"
      "R14: 0x%016llX  R15: 0x%016llX  EFL: 0x%08lX\n",
      static_cast<unsigned long long>(ctx->Rip), static_cast<unsigned long long>(ctx->Rsp),
      static_cast<unsigned long long>(ctx->Rbp), static_cast<unsigned long long>(ctx->Rax),
      static_cast<unsigned long long>(ctx->Rbx), static_cast<unsigned long long>(ctx->Rcx),
      static_cast<unsigned long long>(ctx->Rdx), static_cast<unsigned long long>(ctx->Rsi),
      static_cast<unsigned long long>(ctx->Rdi), static_cast<unsigned long long>(ctx->R8),
      static_cast<unsigned long long>(ctx->R9), static_cast<unsigned long long>(ctx->R10),
      static_cast<unsigned long long>(ctx->R11), static_cast<unsigned long long>(ctx->R12),
      static_cast<unsigned long long>(ctx->R13), static_cast<unsigned long long>(ctx->R14),
      static_cast<unsigned long long>(ctx->R15), static_cast<unsigned long>(ctx->EFlags)
    );

    AppendFmt(s_buf, sizeof(s_buf), len, "--- Stack Frames ---\n");
    constexpr int            kMaxStackSlots = 32;
    const auto               rsp            = static_cast<uintptr_t>(ctx->Rsp);
    MEMORY_BASIC_INFORMATION mbi{};
    if (
      rsp != 0 && code != EXCEPTION_STACK_OVERFLOW
      && VirtualQuery(reinterpret_cast<LPCVOID>(rsp), &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_COMMIT
      && IsReadableProtect(mbi.Protect)
    ) {
      const auto regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
      for (int i = 0; i < kMaxStackSlots; ++i) {
        const uintptr_t slotAddr = rsp + static_cast<uintptr_t>(i) * sizeof(uintptr_t);
        if (slotAddr + sizeof(uintptr_t) > regionEnd)
          break;

        const auto val = *reinterpret_cast<const uintptr_t*>(slotAddr);
        if (val < 0x10000)
          continue;

        HMODULE     frameMod = nullptr;
        static char s_frameModName[MAX_PATH];
        std::snprintf(s_frameModName, sizeof(s_frameModName), "unknown");
        uintptr_t frameOff = 0;
        if (
          GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(val), &frameMod
          )
          && frameMod
        ) {
          GetModuleBasename(frameMod, s_frameModName, sizeof(s_frameModName));
          frameOff = val - reinterpret_cast<uintptr_t>(frameMod);
        }

        AppendFmt(
          s_buf, sizeof(s_buf), len, "  [%02d] 0x%016llx (%s+0x%llX)\n", i, static_cast<unsigned long long>(val),
          s_frameModName, static_cast<unsigned long long>(frameOff)
        );
      }
    }

    AppendFmt(s_buf, sizeof(s_buf), len, "%-15s: %s\n", "Log File", g_logPath[0] ? g_logPath : "PG2-Cheetos.log");
    AppendFmt(s_buf, sizeof(s_buf), len, "==============================\n");

    OutputDebugStringA(s_buf);
    if (code != EXCEPTION_STACK_OVERFLOW) {
      if (FILE* logFile = g_crashLogFile.load(std::memory_order_acquire)) {
        std::fputs(s_buf, logFile);
        std::fflush(logFile);
      }
    }

    return EXCEPTION_CONTINUE_SEARCH;
  }

  void Init(HMODULE hModule)
  {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile)
      return;

    g_dllModule.store(hModule, std::memory_order_release);

    char        path[MAX_PATH]{};
    DWORD       len     = GetModuleFileNameA(hModule, path, MAX_PATH);
    std::string logPath = "PG2-Cheetos.log";
    if (len > 0 && len < MAX_PATH) {
      logPath    = path;
      size_t dot = logPath.find_last_of('.');
      if (dot != std::string::npos) {
        logPath.replace(dot, std::string::npos, ".log");
      }
      else {
        logPath += ".log";
      }
    }

    std::snprintf(g_logPath, sizeof(g_logPath), "%s", logPath.c_str());
    g_logFile = std::fopen(logPath.c_str(), "w");
    g_crashLogFile.store(g_logFile, std::memory_order_release);
    if (!g_vehHandle) {
      g_vehHandle = AddVectoredExceptionHandler(1, CrashVectoredHandler);
    }
  }

  void Log(const char* fmt, ...)
  {
    std::lock_guard<std::mutex> lock(g_logMutex);

    char                        msg[2048];
    va_list                     args;
    va_start(args, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);

    SYSTEMTIME st{};
    GetLocalTime(&st);

    char line[2176];
    std::snprintf(line, sizeof(line), "[%02u:%02u:%02u] %s\n", st.wHour, st.wMinute, st.wSecond, msg);

    OutputDebugStringA(line);
    if (g_logFile) {
      std::fputs(line, g_logFile);
      std::fflush(g_logFile);
    }
  }

  void Shutdown()
  {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_vehHandle) {
      RemoveVectoredExceptionHandler(g_vehHandle);
      g_vehHandle = nullptr;
    }
    g_crashLogFile.store(nullptr, std::memory_order_release);
    while (g_inCrashHandler.test(std::memory_order_acquire)) {
      Sleep(0);
    }
    g_dllModule.store(nullptr, std::memory_order_release);
    g_logPath[0] = '\0';
    if (g_logFile) {
      std::fclose(g_logFile);
      g_logFile = nullptr;
    }
  }
}  // namespace Logger

#endif  // ENABLE_DEBUG_LOG
