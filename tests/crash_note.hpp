// SPDX-License-Identifier: MIT
#pragma once
#include <windows.h>
#include <dbghelp.h>

#include <cstdio>
#include <cstring>

#pragma comment(lib, "dbghelp.lib")

// Where a crash was, in the output: the script's log then says whose code it is.
inline LONG CALLBACK Crashed(EXCEPTION_POINTERS* info) {
  if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
  static LONG once = 0;
  if (InterlockedIncrement(&once) > 3) return EXCEPTION_CONTINUE_SEARCH;
  void* stack[24]{};
  const USHORT count = RtlCaptureStackBackTrace(0, 24, stack, nullptr);
  char text[4096];
  int used = std::snprintf(text, sizeof(text), "app: access violation at %p, touching %p:", info->ExceptionRecord->ExceptionAddress,
                           reinterpret_cast<void*>(info->ExceptionRecord->ExceptionInformation[1]));
  for (USHORT i = 0; i < count && used < 3800; ++i) {
    HMODULE module = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(stack[i]), &module))
      GetModuleFileNameA(module, name, MAX_PATH);
    const char* base = std::strrchr(name, '\\');
    used += std::snprintf(text + used, sizeof(text) - used, " %s+0x%llx", base ? base + 1 : name,
                          static_cast<unsigned long long>(static_cast<char*>(stack[i]) - reinterpret_cast<char*>(module)));
  }
  text[used++] = '\n';
  DWORD written = 0;
  WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text, DWORD(used), &written, nullptr);
  // The first one's dump, beside the output, in the working folder.
  const HANDLE file = once == 1 ? CreateFileW(L"crash.dmp", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr) : INVALID_HANDLE_VALUE;
  if (file != INVALID_HANDLE_VALUE) {
    MINIDUMP_EXCEPTION_INFORMATION why{GetCurrentThreadId(), info, FALSE};
    MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, MINIDUMP_TYPE(MiniDumpWithDataSegs | MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithUnloadedModules), &why, nullptr, nullptr);
    CloseHandle(file);
  }
  return EXCEPTION_CONTINUE_SEARCH;
}
