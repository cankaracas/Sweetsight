#pragma once

#include <windows.h>
#include <unknwn.h>
#include <fstream>

class ExplorerXamlTap {
public:
    static ExplorerXamlTap& Instance();

    void InitializeFromSite(IUnknown* pSite);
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
