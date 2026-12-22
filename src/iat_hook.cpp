// iat_hook.cpp — CFG/XFG-safe, zero-dependency PE IAT patcher for File Explorer modules
// Never modifies executable code bytes (no inline hooks / MinHook / Detours).

#include "iat_hook.h"
#include <psapi.h>
#include <cstring>
#include <unordered_set>

namespace {

struct PatchedSlot {
    HMODULE mod;
    void**  slot;
    void*   origAddr;
};

SRWLOCK g_iatLock = SRWLOCK_INIT;
std::unordered_set<HMODULE> g_importPatchedModules;
std::vector<PatchedSlot> g_patchedSlots;

bool IsTargetExplorerModuleName(const wchar_t* fullPath) {
    if (!fullPath || !*fullPath) return false;
    const wchar_t* base = fullPath;
    for (const wchar_t* p = fullPath; *p; ++p) {
        if (*p == L'\\' || *p == L'/') base = p + 1;
    }

    static constexpr const wchar_t* kAllowlist[] = {
        L"explorerframe.dll",
        L"shell32.dll",
        L"dui70.dll",
        L"duser.dll",
        L"comctl32.dll",
        L"shlwapi.dll",
        L"propsys.dll",
        L"windows.fileexplorer.common.dll",
        L"windows.ui.fileexplorer.dll",
        L"fileexplorerextensions.dll",
        L"explorer.exe",
    };

    for (const wchar_t* allowed : kAllowlist) {
        if (_wcsicmp(base, allowed) == 0) return true;
    }
    return false;
}

bool TryPatchSlot(HMODULE mod, void** slot, void* origAddr, void* hookAddr) {
    if (!slot || !hookAddr) return false;

    DWORD oldProt = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
        return false;
    }

    void* prev = InterlockedExchangePointer(slot, hookAddr);
    DWORD dummy = 0;
    VirtualProtect(slot, sizeof(void*), oldProt, &dummy);

    g_patchedSlots.push_back(PatchedSlot{mod, slot, prev ? prev : origAddr});
    return true;
}

bool PatchImportDirectory(HMODULE mod, BYTE* base, const IMAGE_NT_HEADERS* nt, const std::vector<IatHookSpec>& specs) {
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0 || dir.Size == 0) return false;

    auto* imp = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    bool anyPatched = false;

    for (; imp->Name != 0; ++imp) {
        if (imp->FirstThunk == 0) continue;

        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        auto* oft = imp->OriginalFirstThunk
            ? reinterpret_cast<const IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk)
            : nullptr;

        for (size_t i = 0; iat[i].u1.Function != 0; ++i) {
            void** slot = reinterpret_cast<void**>(&iat[i].u1.Function);
            void* curVal = *slot;

            const char* impName = nullptr;
            if (oft && oft[i].u1.AddressOfData != 0 && !IMAGE_SNAP_BY_ORDINAL(oft[i].u1.Ordinal)) {
                auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + oft[i].u1.AddressOfData);
                impName = reinterpret_cast<const char*>(ibn->Name);
            }

            for (const auto& spec : specs) {
                if (!spec.origAddr || !spec.hookAddr) continue;
                bool addrMatch = (curVal == spec.origAddr);
                bool nameMatch = (impName && spec.funcName && _stricmp(impName, spec.funcName) == 0);
                if (addrMatch || nameMatch) {
                    if (curVal != spec.hookAddr) {
                        if (TryPatchSlot(mod, slot, curVal, spec.hookAddr)) {
                            anyPatched = true;
                        }
                    }
                    break;
                }
            }
        }
    }
    return anyPatched;
}

bool PatchDelayImportDirectory(HMODULE mod, BYTE* base, const IMAGE_NT_HEADERS* nt, const std::vector<IatHookSpec>& specs) {
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    if (dir.VirtualAddress == 0 || dir.Size == 0) return false;

    auto* dimp = reinterpret_cast<const IMAGE_DELAYLOAD_DESCRIPTOR*>(base + dir.VirtualAddress);
    bool anyPatched = false;

    for (; dimp->DllNameRVA != 0; ++dimp) {
        if (dimp->ImportAddressTableRVA == 0) continue;

        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA*>(base + dimp->ImportAddressTableRVA);
        auto* intbl = dimp->ImportNameTableRVA
            ? reinterpret_cast<const IMAGE_THUNK_DATA*>(base + dimp->ImportNameTableRVA)
            : nullptr;

        for (size_t i = 0; iat[i].u1.Function != 0; ++i) {
            void** slot = reinterpret_cast<void**>(&iat[i].u1.Function);
            void* curVal = *slot;

            // Only match resolved delay-load slots by exact target address (if unresolved,
            // curVal points to the __delayLoadHelper2 stub inside the DLL, so don't break delay-loading!)
            const char* impName = nullptr;
            if (intbl && intbl[i].u1.AddressOfData != 0 && !IMAGE_SNAP_BY_ORDINAL(intbl[i].u1.Ordinal)) {
                auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + intbl[i].u1.AddressOfData);
                impName = reinterpret_cast<const char*>(ibn->Name);
            }

            for (const auto& spec : specs) {
                if (!spec.origAddr || !spec.hookAddr) continue;
                if (curVal == spec.origAddr) {
                    if (TryPatchSlot(mod, slot, curVal, spec.hookAddr)) {
                        anyPatched = true;
                    }
                    break;
                }
                // Note: if not resolved yet, we skip so delay-load helper runs naturally on first call;
                // subsequent EnsureExplorerIatHooks calls will catch newly resolved slots if needed.
                (void)impName;
            }
        }
    }
    return anyPatched;
}

void PatchSingleModuleLocked(HMODULE mod, const std::vector<IatHookSpec>& specs) {
    if (!mod) return;

    auto* base = reinterpret_cast<BYTE*>(mod);
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;

    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    if (g_importPatchedModules.find(mod) == g_importPatchedModules.end()) {
        PatchImportDirectory(mod, base, nt, specs);
        g_importPatchedModules.insert(mod);
    }
    // Always re-scan delay-load IAT so newly resolved delay-load slots are captured
    PatchDelayImportDirectory(mod, base, nt, specs);
}

} // namespace

size_t EnsureExplorerIatHooks(const std::vector<IatHookSpec>& specs) {
    if (specs.empty()) return 0;

    std::vector<HMODULE> mods(256);
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed)) {
        return GetPatchedIatModuleCount();
    }
    if (needed > mods.size() * sizeof(HMODULE)) {
        mods.resize(needed / sizeof(HMODULE));
        if (!EnumProcessModules(GetCurrentProcess(), mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed)) {
            return GetPatchedIatModuleCount();
        }
    }
    size_t count = needed / sizeof(HMODULE);

    AcquireSRWLockExclusive(&g_iatLock);
    for (size_t i = 0; i < count; ++i) {
        HMODULE mod = mods[i];
        if (!mod) continue;

        wchar_t path[MAX_PATH]{};
        if (GetModuleFileNameW(mod, path, MAX_PATH) == 0) continue;
        if (!IsTargetExplorerModuleName(path)) continue;

        PatchSingleModuleLocked(mod, specs);
    }
    size_t result = g_importPatchedModules.size();
    ReleaseSRWLockExclusive(&g_iatLock);
    return result;
}

void UninstallAllIatHooks() {
    AcquireSRWLockExclusive(&g_iatLock);
    for (auto it = g_patchedSlots.rbegin(); it != g_patchedSlots.rend(); ++it) {
        // Verify module is still loaded before writing to its IAT
        HMODULE checkMod = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(it->slot), &checkMod) ||
            checkMod != it->mod) {
            continue;
        }
        DWORD oldProt = 0;
        if (VirtualProtect(it->slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
            InterlockedExchangePointer(it->slot, it->origAddr);
            DWORD dummy = 0;
            VirtualProtect(it->slot, sizeof(void*), oldProt, &dummy);
        }
    }
    g_patchedSlots.clear();
    g_importPatchedModules.clear();
    ReleaseSRWLockExclusive(&g_iatLock);
}

size_t GetPatchedIatModuleCount() {
    AcquireSRWLockShared(&g_iatLock);
    size_t n = g_importPatchedModules.size();
    ReleaseSRWLockShared(&g_iatLock);
    return n;
}

size_t GetPatchedIatSlotCount() {
    AcquireSRWLockShared(&g_iatLock);
    size_t n = g_patchedSlots.size();
    ReleaseSRWLockShared(&g_iatLock);
    return n;
}
