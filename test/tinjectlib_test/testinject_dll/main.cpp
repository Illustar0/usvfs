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

BOOL APIENTRY DllMain(HMODULE, DWORD reasonForCall, LPVOID)
{
  switch (reasonForCall) {
  case DLL_PROCESS_ATTACH: {
  } break;
  case DLL_PROCESS_DETACH: {
  } break;
  case DLL_THREAD_ATTACH: {
  } break;
  case DLL_THREAD_DETACH: {
  } break;
  }
  return TRUE;
}
