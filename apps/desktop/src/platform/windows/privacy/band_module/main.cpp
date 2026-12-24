/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-10
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include <Windows.h>

// Packaging compatibility module retained for installer manifests.
// Software privacy covers run strictly via service-launched TokenUIAccess=1
// overlays or clean in-process WDA_EXCLUDEFROMCAPTURE windows without any
// external process injection.
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(instance);
  }
  return TRUE;
}
