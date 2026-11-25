#pragma once

#include <windows.h>
#include <cstddef>
#include <vector>

struct IatHookSpec {
    const char* funcName;
    void*       origAddr;
    void*       hookAddr;
};

// Patches IAT & resolved delay-load IAT entries on loaded File Explorer Win32/DirectUI modules.
// Safe to call repeatedly as new modules delay-load; already-patched HMODULEs are skipped.
// Returns total number of patched modules so far.
size_t EnsureExplorerIatHooks(const std::vector<IatHookSpec>& specs);

// Atomically restores all patched IAT slots to their original pointers.
void UninstallAllIatHooks();

// Diagnostic helpers
size_t GetPatchedIatModuleCount();
size_t GetPatchedIatSlotCount();
