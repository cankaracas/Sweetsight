#pragma once

#include <windows.h>
#include <unknwn.h>

class TaskbarController {
public:
    static TaskbarController& Instance();
    void InitializeFromSite(IUnknown* pSite);

private:
    TaskbarController() = default;
    ~TaskbarController() = default;
    TaskbarController(const TaskbarController&) = delete;
    TaskbarController& operator=(const TaskbarController&) = delete;
};
