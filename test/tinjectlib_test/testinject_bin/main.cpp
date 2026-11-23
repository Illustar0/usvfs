#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#ifdef _WIN64
static const wchar_t INJECT_LIB[] = L"testinject_dll_x64.dll";
#else
static const wchar_t INJECT_LIB[] = L"testinject_dll_x86.dll";
#endif

// The tests see only the exit code, so it reports what the injection did before the
// entry point: 10004 if InitNoQuit ran, 10003 if the dll was loaded without it.
int main()
{
  if (GetEnvironmentVariableW(L"TESTINJECT_INIT_RAN", nullptr, 0) != 0) {
    return 10004;
  }
  if (GetModuleHandleW(INJECT_LIB) != nullptr) {
    return 10003;
  }
  return 0;
}
