#include "internal.hpp"
#include "../core/loader.hpp"
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#pragma comment(lib, "Comctl32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace ual::ui::taskdialog
{
    namespace
    {
        const wchar_t* const kFooter = L"<a href=\"" UAL_WIDEN(rsc_UpdateUrl) L"\">" UAL_WIDEN(rsc_UpdateUrl) L"</a>";

        // Per dialog: two threads can show one at the same time.
        struct DialogState
        {
            HWND hwnd = nullptr;
            bool countdown = false;
            bool interacted = false;
            MouseWatch mouse;
            HHOOK messageHook = nullptr; // this thread only
            HICON taskbarIcon = nullptr;
            const std::vector<ErrorAction>* actions = nullptr;
        };
        thread_local DialogState* t_countdown = nullptr; // for MessageProc

        void Unhook(DialogState& dialog)
        {
            if (!dialog.messageHook) return;
            UnhookWindowsHookEx(dialog.messageHook);
            dialog.messageHook = nullptr;
            t_countdown = nullptr;
        }

        // any user activity stops the countdown
        void StopCountdown(DialogState& dialog)
        {
            if (dialog.interacted) return;
            dialog.interacted = true;
            if (dialog.countdown)
            {
                SendMessageW(dialog.hwnd, TDM_SET_ELEMENT_TEXT, TDE_FOOTER, (LPARAM)kFooter);
                SendMessageW(dialog.hwnd, TDM_SET_PROGRESS_BAR_POS, 0, 0);
            }
            Unhook(dialog);
        }

        LRESULT CALLBACK MessageProc(int code, WPARAM wp, LPARAM lp)
        {
            if (code >= 0 && wp == PM_REMOVE && lp && t_countdown)
            {
                switch (((MSG*)lp)->message)
                {
                case WM_KEYDOWN:
                case WM_LBUTTONDOWN:
                case WM_RBUTTONDOWN:
                case WM_MBUTTONDOWN: StopCountdown(*t_countdown); break;
                }
            }
            return CallNextHookEx(nullptr, code, wp, lp);
        }

        HRESULT CALLBACK DialogProc(HWND hwnd, UINT note, WPARAM wp, LPARAM lp, LONG_PTR data)
        {
            auto& dialog = *(DialogState*)data;
            switch (note)
            {
            case TDN_CREATED:
                dialog.hwnd = hwnd;
                dialog.mouse.Start();
                if ((dialog.taskbarIcon = ExecutableIcon()) != nullptr) SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)dialog.taskbarIcon);
                if (dialog.countdown)
                {
                    SendMessageW(hwnd, TDM_SET_PROGRESS_BAR_RANGE, 0, MAKELPARAM(0, kCountdownSeconds * 10));
                    SendMessageW(hwnd, TDM_SET_PROGRESS_BAR_POS, kCountdownSeconds * 10, 0);
                    t_countdown = &dialog;
                    dialog.messageHook = SetWindowsHookExW(WH_GETMESSAGE, MessageProc, nullptr, GetCurrentThreadId());
                }
                break;
            case TDN_TIMER: // wp is ms since creation, fires about every 200 ms
                if (dialog.countdown && !dialog.interacted)
                {
                    if (dialog.mouse.Moved()) // polled, see MouseWatch
                    {
                        StopCountdown(dialog);
                        break;
                    }
                    int remainingTenths = kCountdownSeconds * 10 - (int)(wp / 100);
                    if (remainingTenths <= 0)
                    {
                        dialog.interacted = true;
                        Unhook(dialog);
                        SendMessageW(hwnd, TDM_CLICK_BUTTON, kFirstButton, 0);
                        break;
                    }
                    SendMessageW(hwnd, TDM_SET_PROGRESS_BAR_POS, remainingTenths, 0);
                    std::wstring text = L"Auto-closing in " + std::to_wstring((remainingTenths + 9) / 10) + L" seconds...";
                    SendMessageW(hwnd, TDM_SET_ELEMENT_TEXT, TDE_FOOTER, (LPARAM)text.c_str());
                }
                break;
            case TDN_BUTTON_CLICKED:
                StopCountdown(dialog);
                if (dialog.actions && (int)wp > kFirstButton && (int)wp <= kFirstButton + (int)dialog.actions->size())
                {
                    RunAction(hwnd, (*dialog.actions)[wp - kFirstButton - 1]);
                    return S_FALSE; // stays open
                }
                break;
            case TDN_HYPERLINK_CLICKED:
                OpenUrl(hwnd, (LPCWSTR)lp);
                StopCountdown(dialog);
                break;
            case TDN_DESTROYED:
                Unhook(dialog);
                if (dialog.taskbarIcon) DestroyIcon(dialog.taskbarIcon);
                dialog.taskbarIcon = nullptr;
                break;
            }
            return S_OK;
        }

        void SetMainIcon(TASKDIALOGCONFIG& tdc, PCWSTR fallback)
        {
            if (auto icon = (HICON)LoadImageW(Self().module, MAKEINTRESOURCEW(kCustomIconId), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED))
            {
                tdc.dwFlags |= TDF_USE_HICON_MAIN;
                tdc.hMainIcon = icon;
            }
            else
                tdc.pszMainIcon = fallback;
        }
    }

    bool ShowError(const std::wstring& header, const std::wstring& content, const std::vector<ErrorAction>& actions)
    {
        std::vector<TASKDIALOG_BUTTON> buttons;
        for (size_t i = 0; i < actions.size(); ++i) buttons.push_back({ kFirstButton + 1 + (int)i, actions[i].caption.c_str() });
        buttons.push_back({ kFirstButton, L"Continue" });
        TASKDIALOGCONFIG tdc{ sizeof(tdc) };
        // with actions, a row of push buttons instead of a stack of command links
        tdc.dwFlags = (actions.empty() ? TDF_USE_COMMAND_LINKS : 0) | TDF_ENABLE_HYPERLINKS | TDF_SIZE_TO_CONTENT | TDF_CAN_BE_MINIMIZED;
        tdc.pButtons = buttons.data();
        tdc.cButtons = (UINT)buttons.size();
        tdc.nDefaultButton = kFirstButton;
        tdc.pszWindowTitle = kTitle;
        tdc.pszMainInstruction = header.c_str();
        tdc.pszContent = content.c_str();
        tdc.pfCallback = DialogProc;
        SetMainIcon(tdc, TD_ERROR_ICON);
        DialogState dialog;
        dialog.actions = &actions;
        tdc.lpCallbackData = (LONG_PTR)&dialog;
        int clicked = 0;
        return SUCCEEDED(TaskDialogIndirect(&tdc, &clicked, nullptr, nullptr));
    }

    bool ChooseOverloadFolder(const std::vector<Choice>& choices, int& result)
    {
        std::vector<std::wstring> texts;
        std::vector<TASKDIALOG_BUTTON> buttons;
        texts.reserve(choices.size());
        for (size_t i = 0; i < choices.size(); ++i)
        {
            texts.push_back(L"&" + ChoiceCaptionText(choices[i]) + L"\n" + ChoiceDetailText(choices[i]));
            buttons.push_back({ kFirstButton + (int)i, texts.back().c_str() });
        }
        TASKDIALOGCONFIG tdc{ sizeof(tdc) };
        tdc.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ENABLE_HYPERLINKS | TDF_SIZE_TO_CONTENT | TDF_CAN_BE_MINIMIZED | TDF_SHOW_PROGRESS_BAR | TDF_CALLBACK_TIMER |
                      TDF_ALLOW_DIALOG_CANCELLATION; // X, Alt+F4 and Esc return IDCANCEL
        tdc.pButtons = buttons.data();
        tdc.cButtons = (UINT)buttons.size();
        tdc.nDefaultButton = kFirstButton;
        tdc.pszWindowTitle = kTitle;
        tdc.pszMainInstruction = kChooseInstruction;
        tdc.pszContent = kChooseContent;
        tdc.pszFooter = kFooter;
        tdc.pszFooterIcon = TD_INFORMATION_ICON;
        tdc.pfCallback = DialogProc;
        SetMainIcon(tdc, TD_WARNING_ICON);
        DialogState dialog;
        dialog.countdown = true;
        tdc.lpCallbackData = (LONG_PTR)&dialog;
        int clicked = 0;
        if (FAILED(TaskDialogIndirect(&tdc, &clicked, nullptr, nullptr))) return false;
        if (clicked == IDCANCEL) result = kChoiceCancelled;
        else result = clicked >= kFirstButton && clicked < kFirstButton + (int)choices.size() ? clicked - kFirstButton : -1;
        return true;
    }
}
