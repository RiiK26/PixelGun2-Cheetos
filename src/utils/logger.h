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

#pragma once

#include <windows.h>

namespace Logger
{
#ifdef ENABLE_DEBUG_LOG
  #if defined(__GNUC__) || defined(__clang__)
    #define PG2_PRINTF_FMT(fmtIdx, argIdx) __attribute__((format(printf, fmtIdx, argIdx)))
  #else
    #define PG2_PRINTF_FMT(fmtIdx, argIdx)
  #endif
  void Init(HMODULE hModule);
  void Log(const char* fmt, ...) PG2_PRINTF_FMT(1, 2);
  void Shutdown();
  #undef PG2_PRINTF_FMT
#else
  inline void Init(HMODULE) { }
  inline void Log(const char*, ...) { }
  inline void Shutdown() { }
#endif
}  // namespace Logger
