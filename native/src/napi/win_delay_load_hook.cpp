// Resolves the addon's node.exe imports against the hosting process, so the
// same panfs.node loads in node.exe and in electron.exe (as node-gyp does).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <delayimp.h>
#include <string.h>

static FARPROC WINAPI loadExeHook(unsigned int event, DelayLoadInfo* info) {
    if (event != dliNotePreLoadLibrary) return nullptr;
    if (_stricmp(info->szDll, "node.exe") != 0) return nullptr;
    return reinterpret_cast<FARPROC>(GetModuleHandleW(nullptr));
}

extern "C" const PfnDliHook __pfnDliNotifyHook2 = loadExeHook;
