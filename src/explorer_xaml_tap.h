#pragma once

#include <windows.h>
#include <unknwn.h>
#include <cstdint>
#include <fstream>

class ExplorerXamlTap {
public:
    static ExplorerXamlTap& Instance();

    // Attaches a new WinUI 3 XAML Diagnostics session and returns its unique non-zero ID
    // (returns 0 if skipped or deduplicated by COM identity).
    uint64_t InitializeFromSite(IUnknown* pSite);

    // Cleans up a session when SweetsightTapSite::SetSite(nullptr) or destructor runs.
    void DetachSession(uint64_t sessionId);

    // Coalescing event-driven scan of all live WinUIVisualDiagConnection1..128 endpoints.
    void TryAttachWinUI3TapAsync();

    void SetActive(bool active, bool isLightTheme);
    void ReapplyAll();
    void RestoreAll();
    void AppendDump(std::wofstream& out);

    bool IsAttached() const;

private:
    ExplorerXamlTap() = default;
    ~ExplorerXamlTap() = default;
    ExplorerXamlTap(const ExplorerXamlTap&) = delete;
    ExplorerXamlTap& operator=(const ExplorerXamlTap&) = delete;
};
