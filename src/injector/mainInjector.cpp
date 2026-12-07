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

#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

#ifndef PROJECT_VERSION
  #define PROJECT_VERSION "Unknown"
#endif

#define WIDEN2(x) L##x
#define WIDEN(x)  WIDEN2(x)

#ifndef DLL_NAME
  #define DLL_NAME "trainer.dll"
#endif

#ifndef INJECTOR_NAME
  #define INJECTOR_NAME "PG2_Injector.exe"
#endif

#define DLL_NAME_W      WIDEN(DLL_NAME)
#define INJECTOR_NAME_W WIDEN(INJECTOR_NAME)

namespace pg2_injector
{
  enum class ConsoleColor : WORD
  {
    Default = 7,
    Green   = 10,
    Red     = 12,
    Cyan    = 11,
    Yellow  = 14,
    Purple  = 13,
  };

  class ScopedHandle
  {
  public:
    ScopedHandle() noexcept = default;
    explicit ScopedHandle(HANDLE h) noexcept :
        m_handle(h)
    {
    }
    ~ScopedHandle() noexcept { Reset(); }

    ScopedHandle(const ScopedHandle&)            = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    ScopedHandle(ScopedHandle&& other) noexcept :
        m_handle(other.m_handle)
    {
      other.m_handle = nullptr;
    }
    ScopedHandle& operator=(ScopedHandle&& other) noexcept
    {
      if (this != &other) {
        Reset();
        m_handle       = other.m_handle;
        other.m_handle = nullptr;
      }
      return *this;
    }

    void Reset(HANDLE h = nullptr) noexcept
    {
      if (m_handle && m_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(m_handle);
      }
      m_handle = h;
    }

    [[nodiscard]] HANDLE Get() const noexcept { return m_handle; }
    [[nodiscard]] bool   IsValid() const noexcept { return m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE; }
    explicit             operator bool() const noexcept { return IsValid(); }

  private:
    HANDLE m_handle = nullptr;
  };

  class ScopedRemoteAlloc
  {
  public:
    ScopedRemoteAlloc(HANDLE hProcess, void* mem) noexcept :
        m_process(hProcess),
        m_mem(mem)
    {
    }
    ~ScopedRemoteAlloc() noexcept { Reset(); }

    ScopedRemoteAlloc(const ScopedRemoteAlloc&)            = delete;
    ScopedRemoteAlloc& operator=(const ScopedRemoteAlloc&) = delete;

    void               Reset() noexcept
    {
      if (m_process && m_mem) {
        VirtualFreeEx(m_process, m_mem, 0, MEM_RELEASE);
        m_mem = nullptr;
      }
    }

    void Release() noexcept { m_mem = nullptr; }

  private:
    HANDLE m_process = nullptr;
    void*  m_mem     = nullptr;
  };

  struct ProcessResult
  {
    DWORD        pid = 0;
    std::wstring matchedName;
  };

  struct CliOptions
  {
    bool debugMode{false};
    bool noWait{false};
    bool showHelp{false};
    int  timeoutSeconds{120};
  };

  enum class ProcessState
  {
    Alive,
    Exited,
    AccessDenied,
  };

  static void SetColor(ConsoleColor color)
  {
    static HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hConsole && hConsole != INVALID_HANDLE_VALUE) {
      SetConsoleTextAttribute(hConsole, static_cast<WORD>(color));
    }
  }

  static void PrintLine(ConsoleColor color, std::string_view message)
  {
    SetColor(color);
    std::cout << message << '\n';
    SetColor(ConsoleColor::Default);
  }

  static std::string WideToUtf8(std::wstring_view wide)
  {
    if (wide.empty()) {
      return {};
    }
    const int needed =
      WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
      return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    return out;
  }

  static void PrintBanner()
  {
    const std::string          title      = std::string("PIXEL GUN 2 PC TRAINER v") + PROJECT_VERSION;
    const size_t               innerWidth = std::max<size_t>(46, title.size() + 2);
    const std::string          border(innerWidth, '-');
    const std::string          titlePad(innerWidth - title.size(), ' ');
    const std::string          emptyLine(innerWidth, ' ');
    constexpr std::string_view kSub = "       DLL Injector";
    const std::string          subPad(innerWidth > kSub.size() ? innerWidth - kSub.size() : 0, ' ');

    SetColor(ConsoleColor::Purple);
    std::cout << "\n"
              << "    +" << border << "+\n"
              << "    |" << title << titlePad << "|\n"
              << "    |" << emptyLine << "|\n"
              << "    |" << kSub << subPad << "|\n"
              << "    +" << border << "+\n"
              << std::endl;
    SetColor(ConsoleColor::Default);
  }

  static bool ContainsCaseInsensitive(std::wstring_view haystack, std::wstring_view needle) noexcept
  {
    if (needle.empty() || haystack.size() < needle.size())
      return false;

    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
      bool match = true;
      for (size_t j = 0; j < needle.size(); ++j) {
        if (std::towlower(haystack[i + j]) != std::towlower(needle[j])) {
          match = false;
          break;
        }
      }
      if (match)
        return true;
    }
    return false;
  }

  static constexpr std::array<const wchar_t*, 1> GAME_PROCESS_NAMES = {
    L"Pixel Gun 2.exe",
  };

  static bool IsExactMatch(const wchar_t* exeName) noexcept
  {
    for (const wchar_t* name : GAME_PROCESS_NAMES) {
      if (name && _wcsicmp(exeName, name) == 0) {
        return true;
      }
    }
    return false;
  }

  static bool IsPartialMatch(const wchar_t* exeName) noexcept
  {
    if (_wcsicmp(exeName, INJECTOR_NAME_W) == 0) {
      return false;
    }

    const std::wstring_view                           view(exeName);
    static constexpr std::array<std::wstring_view, 6> kExcluded = {
      L"injector", L"crash", L"updater", L"launcher", L"setup", L"uninstall",
    };
    for (std::wstring_view bad : kExcluded) {
      if (ContainsCaseInsensitive(view, bad)) {
        return false;
      }
    }

    return ContainsCaseInsensitive(view, L"pixel") && ContainsCaseInsensitive(view, L"gun")
        && ContainsCaseInsensitive(view, L".exe");
  }

  static ProcessResult FindGameProcess()
  {
    ScopedHandle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot)
      return {};

    const DWORD     selfPid = GetCurrentProcessId();
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);

    ProcessResult partialMatch;
    if (Process32FirstW(snapshot.Get(), &pe)) {
      do {
        if (pe.th32ProcessID == 0 || pe.th32ProcessID == selfPid)
          continue;

        if (IsExactMatch(pe.szExeFile)) {
          return {pe.th32ProcessID, pe.szExeFile};
        }

        if (partialMatch.pid == 0 && IsPartialMatch(pe.szExeFile)) {
          partialMatch = {pe.th32ProcessID, pe.szExeFile};
        }
      } while (Process32NextW(snapshot.Get(), &pe));
    }

    return partialMatch;
  }

  static bool IsModuleLoaded(DWORD pid, const wchar_t* moduleName)
  {
    ScopedHandle snapshot;
    for (int attempt = 0; attempt < 4; ++attempt) {
      snapshot.Reset(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid));
      if (snapshot)
        break;
      DWORD err = GetLastError();
      if (err != ERROR_BAD_LENGTH && err != ERROR_PARTIAL_COPY)
        return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    if (!snapshot)
      return false;

    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);

    if (Module32FirstW(snapshot.Get(), &me)) {
      do {
        if (_wcsicmp(me.szModule, moduleName) == 0) {
          return true;
        }
      } while (Module32NextW(snapshot.Get(), &me));
    }

    return false;
  }

  static ScopedHandle OpenProcessQuery(DWORD pid, bool& outHasSynchronize, DWORD& outErr) noexcept
  {
    outHasSynchronize = false;
    outErr            = 0;
    ScopedHandle hProc(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (hProc) {
      outHasSynchronize = true;
      return hProc;
    }

    hProc.Reset(OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pid));
    if (!hProc) {
      outErr = GetLastError();
    }
    return hProc;
  }

  static ProcessState CheckHandleState(HANDLE hProc, bool hasSynchronize) noexcept
  {
    if (!hProc) {
      return ProcessState::Exited;
    }

    if (hasSynchronize) {
      const DWORD waitRes = WaitForSingleObject(hProc, 0);
      if (waitRes == WAIT_TIMEOUT)
        return ProcessState::Alive;
      if (waitRes == WAIT_OBJECT_0)
        return ProcessState::Exited;
    }

    DWORD exitCode = 0;
    if (GetExitCodeProcess(hProc, &exitCode)) {
      return (exitCode == STILL_ACTIVE) ? ProcessState::Alive : ProcessState::Exited;
    }
    return ProcessState::Exited;
  }

  static ProcessState GetProcessState(DWORD pid) noexcept
  {
    if (pid == 0)
      return ProcessState::Exited;

    bool         hasSync = false;
    DWORD        err     = 0;
    ScopedHandle hProc   = OpenProcessQuery(pid, hasSync, err);
    if (!hProc) {
      return (err == ERROR_ACCESS_DENIED) ? ProcessState::AccessDenied : ProcessState::Exited;
    }
    return CheckHandleState(hProc.Get(), hasSync);
  }

  static void ListProcesses()
  {
    ScopedHandle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot)
      return;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);

    PrintLine(ConsoleColor::Yellow, "  [*] Listing all running processes:");

    int count = 0;
    if (Process32FirstW(snapshot.Get(), &pe)) {
      do {
        std::cout << "      PID " << pe.th32ProcessID << ": " << WideToUtf8(pe.szExeFile) << '\n';
        count++;
      } while (Process32NextW(snapshot.Get(), &pe));
    }
    std::cout << "  [*] Total: " << count << " processes" << std::endl;
  }

  static bool InjectDLL(DWORD pid, const std::wstring& dllPath)
  {
    constexpr DWORD kRequiredAccess =
      PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ;

    ScopedHandle hProcess(OpenProcess(kRequiredAccess, FALSE, pid));
    if (!hProcess) {
      hProcess.Reset(OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid));
    }

    if (!hProcess) {
      const DWORD err = GetLastError();
      PrintLine(ConsoleColor::Red, "  [!] Failed to open process (error " + std::to_string(err) + ").");
      if (err == ERROR_ACCESS_DENIED) {
        PrintLine(ConsoleColor::Red, "  [!] Access denied. Run as Administrator or in the same Wine prefix.");
      }
      return false;
    }

    BOOL selfWow64   = FALSE;
    BOOL targetWow64 = FALSE;
    if (
      IsWow64Process(GetCurrentProcess(), &selfWow64) && IsWow64Process(hProcess.Get(), &targetWow64)
      && selfWow64 != targetWow64
    ) {
      PrintLine(ConsoleColor::Red, "  [!] Target process architecture (x86 vs x64) does not match injector.");
      return false;
    }

    PrintLine(ConsoleColor::Cyan, "  [*] Process opened successfully.");

    const size_t pathSize = (dllPath.length() + 1) * sizeof(wchar_t);
    void* remoteMem       = VirtualAllocEx(hProcess.Get(), nullptr, pathSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteMem) {
      PrintLine(
        ConsoleColor::Red, "  [!] Failed to allocate memory in target (error " + std::to_string(GetLastError()) + ")."
      );
      return false;
    }
    ScopedRemoteAlloc remoteAlloc(hProcess.Get(), remoteMem);

    SIZE_T            bytesWritten = 0;
    if (
      !WriteProcessMemory(hProcess.Get(), remoteMem, dllPath.c_str(), pathSize, &bytesWritten)
      || bytesWritten != pathSize
    ) {
      PrintLine(
        ConsoleColor::Red, "  [!] Failed to write DLL path to target (error " + std::to_string(GetLastError()) + ")."
      );
      return false;
    }

    HMODULE hKernel32   = GetModuleHandleW(L"kernel32.dll");
    FARPROC loadLibrary = hKernel32 ? GetProcAddress(hKernel32, "LoadLibraryW") : nullptr;
    if (!loadLibrary) {
      PrintLine(
        ConsoleColor::Red, "  [!] Failed to resolve LoadLibraryW (error " + std::to_string(GetLastError()) + ")."
      );
      return false;
    }

    ScopedHandle hThread(CreateRemoteThread(
      hProcess.Get(), nullptr, 0, std::bit_cast<LPTHREAD_START_ROUTINE>(loadLibrary), remoteMem, 0, nullptr
    ));
    if (!hThread) {
      PrintLine(
        ConsoleColor::Red, "  [!] Failed to create remote thread (error " + std::to_string(GetLastError()) + ")."
      );
      return false;
    }

    PrintLine(ConsoleColor::Cyan, "  [*] Remote thread created, waiting for DLL load...");

    const DWORD waitResult = WaitForSingleObject(hThread.Get(), 15000);
    if (waitResult != WAIT_OBJECT_0) {
      // Do NOT free remoteMem while the remote thread may still be executing and reading it.
      remoteAlloc.Release();
      if (waitResult == WAIT_TIMEOUT) {
        PrintLine(ConsoleColor::Red, "  [!] Timed out waiting for remote LoadLibraryW thread (15s).");
      }
      else {
        PrintLine(
          ConsoleColor::Red, "  [!] WaitForSingleObject failed (result=" + std::to_string(waitResult)
                               + ", error=" + std::to_string(GetLastError()) + ")."
        );
      }
      return false;
    }

    remoteAlloc.Reset();

    DWORD exitCode = 0;
    GetExitCodeThread(hThread.Get(), &exitCode);

    // On x86_64, GetExitCodeThread truncates the 64-bit HMODULE to 32 bits; verify via module snapshot too.
    const bool loaded = (exitCode != 0) || IsModuleLoaded(pid, DLL_NAME_W);
    if (!loaded) {
      PrintLine(ConsoleColor::Red, "  [!] LoadLibraryW failed - DLL did not load in target.");
      PrintLine(ConsoleColor::Red, "  [!] Check that the DLL path is valid from the game's perspective.");
    }

    return loaded;
  }

  static bool ParseArgs(int argc, char* argv[], CliOptions& opts)
  {
    for (int i = 1; i < argc; ++i) {
      const std::string_view arg(argv[i]);
      if (arg == "--help" || arg == "-h") {
        opts.showHelp = true;
        return true;
      }
      if (arg == "--debug" || arg == "-d") {
        opts.debugMode = true;
      }
      else if (arg == "--no-wait" || arg == "-n") {
        opts.noWait = true;
      }
      else if (arg == "--timeout" || arg == "-t") {
        if (i + 1 >= argc) {
          PrintLine(ConsoleColor::Red, "  [!] Missing value for " + std::string(arg) + ".");
          return false;
        }
        const std::string_view val(argv[++i]);
        int                    parsed = 0;
        const auto [ptr, ec]          = std::from_chars(val.data(), val.data() + val.size(), parsed);
        if (ec != std::errc{} || ptr != val.data() + val.size() || parsed < 1 || parsed > 3600) {
          PrintLine(ConsoleColor::Red, "  [!] Invalid timeout (expected 1..3600 seconds): " + std::string(val));
          return false;
        }
        opts.timeoutSeconds = parsed;
      }
      else {
        PrintLine(ConsoleColor::Red, "  [!] Unknown argument: " + std::string(arg) + " (use --help)");
        return false;
      }
    }
    return true;
  }

  static void PrintHelp()
  {
    std::cout << "  Usage: " << INJECTOR_NAME << " [options]\n"
              << "    -d, --debug           List running processes while scanning\n"
              << "    -n, --no-wait         Exit immediately without pausing\n"
              << "    -t, --timeout <sec>   Wait timeout in seconds (1..3600, default: 120)\n"
              << "    -h, --help            Show this help message\n";
  }

  static std::wstring ResolveExecutablePath()
  {
    std::wstring buf(MAX_PATH, L'\0');
    while (buf.size() <= 32768) {
      const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
      if (len == 0) {
        return {};
      }
      if (len < buf.size()) {
        buf.resize(len);
        return buf;
      }
      if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        return {};
      }
      buf.resize(buf.size() * 2);
    }
    return {};
  }

  static bool ResolveDllPath(const CliOptions& opts, std::filesystem::path& outDllPath)
  {
    const std::wstring exePath = ResolveExecutablePath();
    if (exePath.empty()) {
      PrintLine(ConsoleColor::Red, "  [!] Failed to resolve injector executable path.");
      return false;
    }

    outDllPath = std::filesystem::path(exePath).parent_path() / DLL_NAME_W;
    std::error_code ec;
    if (!std::filesystem::exists(outDllPath, ec)) {
      PrintLine(ConsoleColor::Red, std::string("  [!] ") + DLL_NAME + " not found!");
      PrintLine(ConsoleColor::Red, std::string("  [!] Place ") + DLL_NAME + " next to the injector.");
      if (!opts.noWait) {
        std::cout << "\n  Press ENTER to exit..." << std::endl;
        std::cin.get();
      }
      return false;
    }

    PrintLine(ConsoleColor::Green, std::string("  [+] Found ") + DLL_NAME);
    std::cout << "  [*] DLL path: " << WideToUtf8(outDllPath.wstring()) << std::endl;
    return true;
  }

  static ProcessResult WaitForGameProcess(const CliOptions& opts)
  {
    PrintLine(
      ConsoleColor::Yellow, "  [*] Waiting for Pixel Gun 2 (timeout: " + std::to_string(opts.timeoutSeconds) + "s)..."
    );
    PrintLine(ConsoleColor::Yellow, "  [*] Scanning for: Pixel Gun 2.exe");

    if (opts.debugMode) {
      ListProcesses();
    }

    const auto start    = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::seconds(opts.timeoutSeconds);
    int        nextLogS = 10;

    while (true) {
      ProcessResult gameProc = FindGameProcess();
      if (gameProc.pid != 0) {
        return gameProc;
      }

      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        PrintLine(
          ConsoleColor::Red,
          "  [!] Timed out waiting for Pixel Gun 2 after " + std::to_string(opts.timeoutSeconds) + "s."
        );
        return {};
      }

      const int elapsedS = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(now - start).count());
      if (elapsedS >= nextLogS) {
        PrintLine(
          ConsoleColor::Yellow,
          "  [*] Still waiting... (" + std::to_string(elapsedS) + "s / " + std::to_string(opts.timeoutSeconds) + "s)"
        );
        if (nextLogS == 30) {
          PrintLine(ConsoleColor::Yellow, "  [*] Tip: If the game is running, try --debug flag to list processes.");
        }
        nextLogS += 10;
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
  }

  static bool WaitForGameAssembly(DWORD pid, int timeoutSeconds)
  {
    PrintLine(ConsoleColor::Yellow, "  [*] Waiting for GameAssembly.dll...");

    bool         hasSync = false;
    DWORD        openErr = 0;
    ScopedHandle hProc   = OpenProcessQuery(pid, hasSync, openErr);
    if (!hProc && openErr == ERROR_ACCESS_DENIED) {
      PrintLine(
        ConsoleColor::Red, "  [!] Access denied querying game process. Run as Administrator or in the same Wine prefix."
      );
      return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSeconds);
    while (!IsModuleLoaded(pid, L"GameAssembly.dll")) {
      if (hProc) {
        if (CheckHandleState(hProc.Get(), hasSync) == ProcessState::Exited) {
          PrintLine(ConsoleColor::Red, "  [!] Game process exited before GameAssembly.dll loaded.");
          return false;
        }
      }
      else if (GetProcessState(pid) == ProcessState::Exited) {
        PrintLine(ConsoleColor::Red, "  [!] Game process exited before GameAssembly.dll loaded.");
        return false;
      }

      if (std::chrono::steady_clock::now() >= deadline) {
        PrintLine(ConsoleColor::Red, "  [!] Timed out waiting for GameAssembly.dll to load.");
        return false;
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    return true;
  }
}  // namespace pg2_injector

int main(int argc, char* argv[])
{
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCP(CP_UTF8);
  SetConsoleTitleW(L"PG2 Trainer Injector");

  pg2_injector::PrintBanner();

  pg2_injector::CliOptions opts{};
  if (!pg2_injector::ParseArgs(argc, argv, opts)) {
    return 1;
  }
  if (opts.showHelp) {
    pg2_injector::PrintHelp();
    return 0;
  }

  std::filesystem::path dllPath;
  if (!pg2_injector::ResolveDllPath(opts, dllPath)) {
    return 1;
  }

  const pg2_injector::ProcessResult gameProc = pg2_injector::WaitForGameProcess(opts);
  if (gameProc.pid == 0) {
    return 1;
  }

  pg2_injector::PrintLine(
    pg2_injector::ConsoleColor::Green, "  [+] Found game process (PID: " + std::to_string(gameProc.pid) + ")"
  );
  pg2_injector::PrintLine(
    pg2_injector::ConsoleColor::Green, "  [+] Matched process name: " + pg2_injector::WideToUtf8(gameProc.matchedName)
  );

  if (!pg2_injector::WaitForGameAssembly(gameProc.pid, opts.timeoutSeconds)) {
    return 1;
  }

  pg2_injector::PrintLine(pg2_injector::ConsoleColor::Green, "  [+] GameAssembly.dll loaded");
  pg2_injector::PrintLine(pg2_injector::ConsoleColor::Yellow, "  [*] Waiting for IL2CPP initialization (3s)...");
  std::this_thread::sleep_for(std::chrono::seconds(3));

  const pg2_injector::ProcessState state = pg2_injector::GetProcessState(gameProc.pid);
  if (state == pg2_injector::ProcessState::AccessDenied) {
    pg2_injector::PrintLine(
      pg2_injector::ConsoleColor::Red,
      "  [!] Access denied querying game process. Run as Administrator or in the same Wine prefix."
    );
    return 1;
  }
  if (state == pg2_injector::ProcessState::Exited) {
    pg2_injector::PrintLine(pg2_injector::ConsoleColor::Red, "  [!] Game process exited during initialization.");
    return 1;
  }

  if (pg2_injector::IsModuleLoaded(gameProc.pid, DLL_NAME_W)) {
    pg2_injector::PrintLine(pg2_injector::ConsoleColor::Yellow, "  [!] Trainer is already injected!");
    return 0;
  }

  pg2_injector::PrintLine(pg2_injector::ConsoleColor::Cyan, std::string("  [*] Injecting ") + DLL_NAME + "...");

  const bool injected = pg2_injector::InjectDLL(gameProc.pid, dllPath.wstring());
  if (injected) {
    pg2_injector::PrintLine(pg2_injector::ConsoleColor::Green, "  [+] Injection successful!");
    pg2_injector::PrintLine(pg2_injector::ConsoleColor::Green, "  [+] Press INSERT in-game to toggle menu");
  }
  else {
    pg2_injector::PrintLine(pg2_injector::ConsoleColor::Red, "  [!] Injection failed!");
    pg2_injector::PrintLine(
      pg2_injector::ConsoleColor::Red, "  [!] Make sure you are running in the same Wine/Proton prefix as the game."
    );
    pg2_injector::PrintLine(
      pg2_injector::ConsoleColor::Red,
      std::string("  [!] On Linux, use: protontricks -c 'wine ") + INJECTOR_NAME + "' 3456950"
    );
  }

  if (!opts.noWait) {
    std::this_thread::sleep_for(std::chrono::seconds(2));
  }
  return injected ? 0 : 1;
}
