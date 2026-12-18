// Loads a build of the mod's dxgi.dll into this small process, to see whether its start-up gets through
// reading the settings. The mod takes the folder of the host exe as the game folder, so the ini and the log
// are the ones next to this exe. Use an ini with [Mod] Enable=0: the mod then reads the settings, writes
// its first log lines and hooks nothing.
//   loadtest <path to dxgi.dll>
#include <windows.h>

#include <cstdio>

int wmain(int argc, wchar_t** argv) {
  if (argc < 2) return 1;
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  HMODULE m = LoadLibraryW(argv[1]);
  const DWORD error = GetLastError();
  printf("LoadLibrary -> %p, error %lu\n", static_cast<void*>(m), m ? 0 : error);
  fflush(stdout);
  return m ? 0 : 2;
}
