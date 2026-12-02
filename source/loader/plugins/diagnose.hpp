// Why a plugin failed to load, worked out only after LoadLibrary failed. The plugin's imports are resolved from the
// files on disk the way the Windows loader searches for them; nothing is loaded. DLLs the plugin loads by itself while
// it starts (DllMain, delay loads) are recorded by LoadWatch during its LoadLibrary.
#pragma once
#include "../ui/dialogs.hpp"
#include <windows.h>
#include <string>
#include <vector>

namespace ual::plugins
{
    struct FailedLoad
    {
        std::wstring name; // as passed to LoadLibrary
        LONG status;       // NTSTATUS
    };

    // Records the DLLs that fail to load on this thread while it exists, except the outermost load (the plugin).
    // Enable redirects kernelbase.dll's calls to LdrLoadDll for a plugin pass, Disable restores them.
    class LoadWatch
    {
    public:
        static void Enable();
        static void Disable();

        LoadWatch();
        ~LoadWatch();
        LoadWatch(const LoadWatch&) = delete;
        LoadWatch& operator=(const LoadWatch&) = delete;

        std::vector<FailedLoad> Failures() const;
    };

    // Where the Windows loader looks for a plugin's dependencies, in order.
    struct SearchPaths
    {
        std::vector<std::wstring> dirs;   // trailing backslashes
        size_t fixedDirs = SIZE_MAX;      // the PATH folders follow these
        std::vector<std::wstring> system; // folders whose DLLs belong to Windows or to a system-wide runtime

        // The game's folder, the system folder, the Windows folder, the plugin's folder (the current directory while
        // plugins load), then PATH. A SetDllDirectory folder comes second instead of the plugin's folder.
        static SearchPaths ForPlugin(const std::wstring& pluginDir);
    };

    struct LoadReport
    {
        bool show = true; // false: nothing to tell, as for a plugin of the other architecture
        std::wstring header;
        std::wstring content;
        std::vector<ui::ErrorAction> actions;
        std::wstring details; // what Copy details copies and the log gets
    };

    LoadReport ExplainLoadFailure(const std::wstring& path, DWORD error, const std::vector<FailedLoad>& runtimeFailures, const SearchPaths& search);
}
