#include "internal.hpp"
#include "../core/loader.hpp"
#include "../core/log.hpp"
#include <memory>
#include <shellapi.h>

namespace ual::ui
{
    std::wstring ChoiceCaptionText(const Choice& c)
    {
        return c.zip ? c.caption + L" [ZIP]" : c.caption;
    }

    std::wstring ChoiceDetailText(const Choice& c)
    {
        std::wstring s = c.path;
        for (const auto& i : c.includes) s += L" + " + i;
        return s;
    }

    HICON ExecutableIcon()
    {
        wchar_t exe[MAX_PATH];
        if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return nullptr;
        HICON icon = ExtractIconW(GetModuleHandleW(nullptr), exe, 0);
        return icon == (HICON)1 ? nullptr : icon;
    }

    void OpenUrl(HWND owner, const wchar_t* url)
    {
        if (url && (!_wcsnicmp(url, L"https://", 8) || !_wcsnicmp(url, L"http://", 7))) ShellExecuteW(owner, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
    }

    void RunAction(HWND owner, const ErrorAction& action)
    {
        switch (action.kind)
        {
            case ErrorAction::Kind::OpenUrl: OpenUrl(owner, action.target.c_str()); break;
            case ErrorAction::Kind::ShowFile:
            {
                std::wstring args = L"/select,\"" + action.target + L"\"";
                ShellExecuteW(owner, nullptr, L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
                break;
            }
            case ErrorAction::Kind::CopyText:
            {
                if (!OpenClipboard(owner)) break;
                EmptyClipboard();
                size_t bytes = (action.target.size() + 1) * sizeof(wchar_t);
                if (HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes))
                {
                    memcpy(GlobalLock(memory), action.target.c_str(), bytes);
                    GlobalUnlock(memory);
                    if (!SetClipboardData(CF_UNICODETEXT, memory)) GlobalFree(memory);
                }
                CloseClipboard();
                break;
            }
        }
    }

    void MouseWatch::Start()
    {
        GetCursorPos(&pos);
        LASTINPUTINFO li{ sizeof(li) };
        input = GetLastInputInfo(&li) ? li.dwTime : 0;
    }

    bool MouseWatch::Moved() const
    {
        POINT p;
        LASTINPUTINFO li{ sizeof(li) };
        return GetCursorPos(&p) && (p.x != pos.x || p.y != pos.y) && GetLastInputInfo(&li) && li.dwTime != input;
    }

    bool IsPackagedProcess()
    {
        using GetPackageFamilyNameFn = LONG(WINAPI*)(HANDLE, UINT32*, PWSTR);
        auto fn = (GetPackageFamilyNameFn)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetPackageFamilyName");
        UINT32 size = 0;
        return fn && fn(GetCurrentProcess(), &size, nullptr) == ERROR_INSUFFICIENT_BUFFER;
    }

    namespace
    {
        // last resort, for packaged (UWP) processes and where task dialogs fail
        void MessageBoxError(const std::wstring& header, const std::wstring& content, const std::vector<ErrorAction>& actions)
        {
            // <a href="url">label</a> -> label
            std::wstring plain;
            for (size_t i = 0; i < content.size();)
            {
                if (content.compare(i, 9, L"<a href=\"") == 0)
                {
                    size_t end = content.find(L"\">", i);
                    if (end != std::wstring::npos)
                    {
                        i = end + 2;
                        continue;
                    }
                }
                if (content.compare(i, 4, L"</a>") == 0)
                {
                    i += 4;
                    continue;
                }
                plain += content[i++];
            }
            for (const auto& a : actions)
                if (a.kind == ErrorAction::Kind::OpenUrl) plain += L"\n\n" + a.caption + L":\n" + a.target;
            std::wstring text = header;
            if (!plain.empty()) text += L"\n\n" + plain;
            MessageBoxW(nullptr, text.c_str(), kTitle, MB_OK | MB_ICONERROR);
        }

        int MessageBoxChooseOverloadFolder(const std::vector<Choice>& choices)
        {
            for (size_t i = 0; i < choices.size(); ++i)
            {
                std::wstring msg = L"Multiple folders have been specified for file overloading.\nUse this folder? Cancel quits the game.\n\n" + ChoiceCaptionText(choices[i]) + L"\n" +
                                   ChoiceDetailText(choices[i]);
                int answer = MessageBoxW(nullptr, msg.c_str(), kTitle, MB_YESNOCANCEL | MB_ICONQUESTION);
                if (answer == IDYES) return (int)i;
                if (answer == IDCANCEL) return kChoiceCancelled; // also the close button
            }
            return -1;
        }
    }

    namespace
    {
        void ShowErrorNow(const std::wstring& header, const std::wstring& content, const std::vector<ErrorAction>& actions)
        {
            if (!IsPackagedProcess())
            {
                if (GetSettings().modernUI && modern::ShowError(header, content, actions)) return;
                if (taskdialog::ShowError(header, content, actions)) return;
            }
            MessageBoxError(header, content, actions);
        }
    }

    // No window is shown under the loader lock (plugins loaded from DllMain). Any window can deadlock there,
    // e.g. when accessibility tools query it and the threads that would answer can't start.

    void ShowError(const std::wstring& header, const std::wstring& content, const std::vector<ErrorAction>& actions)
    {
        if (!LoaderLockHeldByThisThread()) return ShowErrorNow(header, content, actions);
        // the thread starts once the loader lock is released
        struct Args
        {
            std::wstring header, content;
            std::vector<ErrorAction> actions;
        };
        auto args = new Args{ header, content, actions };
        HANDLE t = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
            std::unique_ptr<Args> a((Args*)p);
            ShowErrorNow(a->header, a->content, a->actions);
            return 0;
        }, args, 0, nullptr);
        if (t) CloseHandle(t);
        else delete args;
    }

    int ChooseOverloadFolder(const std::vector<Choice>& choices)
    {
        if (choices.empty()) return -1;
        if (LoaderLockHeldByThisThread())
        {
            UAL_LOG("several update folders, but the loader lock is held (DontLoadFromDllMain=0): the first one is used without asking");
            return 0; // same as when the countdown runs out
        }
        int result = -1;
        if (!IsPackagedProcess())
        {
            if (GetSettings().modernUI && modern::ChooseOverloadFolder(choices, result)) return result;
            if (taskdialog::ChooseOverloadFolder(choices, result)) return result;
        }
        return MessageBoxChooseOverloadFolder(choices);
    }
}
