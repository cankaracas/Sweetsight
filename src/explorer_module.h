#pragma once

#include <windows.h>
#include <fstream>

class ExplorerController {
public:
    static ExplorerController& Instance();

    void Start();
    void Refresh();
    void Restore();
    void AppendDump(std::wofstream& out);

private:
    ExplorerController() = default;
    ~ExplorerController() = default;
    ExplorerController(const ExplorerController&) = delete;
    ExplorerController& operator=(const ExplorerController&) = delete;
};
