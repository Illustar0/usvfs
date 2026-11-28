#include "main.h"

void __cdecl InitNoQuit(LPVOID, size_t)
{
  // the test binary reports it in its exit code once it reaches its entry point
  SetEnvironmentVariableW(L"TESTINJECT_INIT_RAN", L"1");
}

void __cdecl InitNoParam(LPVOID userData, size_t userDataSize)
{
  ExitProcess((userData == nullptr && userDataSize == 0) ? 10001 : 20001);
}

void __cdecl InitComplexParam(LPVOID userData, size_t)
{
  LPCWSTR string = (LPCWSTR)userData;
  if (wcscmp(string, L"magic_parameter") == 0) {
    ExitProcess(10002);
  } else {
    ExitProcess(20003);
  }
}

void __cdecl InitNameOf20CharsMax(LPVOID, size_t)
{
  ExitProcess(10020);
}

namespace
{

PVOID g_breakpointHandler = nullptr;

LONG CALLBACK continueStubBreakpoint(PEXCEPTION_POINTERS info)
{
  if (info->ExceptionRecord->ExceptionCode != EXCEPTION_BREAKPOINT) {
    return EXCEPTION_CONTINUE_SEARCH;
  }

  MEMORY_BASIC_INFORMATION mbi{};
  if (::VirtualQuery(info->ExceptionRecord->ExceptionAddress, &mbi, sizeof(mbi)) !=
          sizeof(mbi) ||
      mbi.Type != MEM_PRIVATE || mbi.Protect != PAGE_EXECUTE_READ) {
    return EXCEPTION_CONTINUE_SEARCH;
  }

#ifdef _WIN64
  if (*reinterpret_cast<const BYTE*>(info->ContextRecord->Rip) == 0xcc) {
    info->ContextRecord->Rip += 1;
  }
#else
  if (*reinterpret_cast<const BYTE*>(info->ContextRecord->Eip) == 0xcc) {
    info->ContextRecord->Eip += 1;
  }
#endif
  return EXCEPTION_CONTINUE_EXECUTION;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE, DWORD reasonForCall, LPVOID reserved)
{
  switch (reasonForCall) {
  case DLL_PROCESS_ATTACH: {
    if (::GetEnvironmentVariableW(L"TESTINJECT_CONTINUE_BREAKPOINT", nullptr, 0) != 0) {
      g_breakpointHandler = ::AddVectoredExceptionHandler(1, continueStubBreakpoint);
    }
  } break;
  case DLL_PROCESS_DETACH: {
    if (reserved == nullptr && g_breakpointHandler != nullptr) {
      ::RemoveVectoredExceptionHandler(g_breakpointHandler);
      g_breakpointHandler = nullptr;
    }
  } break;
  case DLL_THREAD_ATTACH: {
  } break;
  case DLL_THREAD_DETACH: {
  } break;
  }
  return TRUE;
}
