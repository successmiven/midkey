#include "typing.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <chrono>
#include <thread>

namespace midkey {
namespace {

bool SleepInterruptible(unsigned totalMs, const std::atomic<bool>& cancel) {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + milliseconds(totalMs);
    while (true) {
        if (cancel.load(std::memory_order_acquire)) {
            return false;
        }
        const auto now = steady_clock::now();
        if (now >= deadline) {
            return true;
        }
        const auto remaining = duration_cast<milliseconds>(deadline - now).count();
        std::this_thread::sleep_for(milliseconds(remaining > 10 ? 10 : (remaining > 0 ? remaining : 1)));
    }
}

bool ForegroundIsThisProcess() {
    const HWND foreground = GetForegroundWindow();
    if (foreground == nullptr) {
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(foreground, &pid);
    return pid == GetCurrentProcessId();
}

void ReleaseHeldModifiers() {
    // The trigger chord may still be physically held (for example Ctrl+Shift+F1).
    // Clear Ctrl/Alt/Shift key state with signed key-up events so they cannot turn
    // the injected characters into shortcuts. The signature marks these as ours.
    static constexpr WORD kModifierKeys[] = {VK_LCONTROL, VK_RCONTROL, VK_LSHIFT,
                                             VK_RSHIFT,   VK_LMENU,     VK_RMENU};
    INPUT ups[6] = {};
    UINT count = 0;
    for (const WORD vk : kModifierKeys) {
        if ((GetAsyncKeyState(vk) & 0x8000) == 0) continue;
        INPUT& input = ups[count++];
        input.type = INPUT_KEYBOARD;
        input.ki.wVk = vk;
        input.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
        input.ki.dwFlags = KEYEVENTF_KEYUP;
        input.ki.dwExtraInfo = static_cast<ULONG_PTR>(kInjectionSignature);
    }
    if (count > 0) SendInput(count, ups, sizeof(INPUT));
}

}  // namespace

std::vector<KeyToken> BuildTypingPlan(std::wstring_view text) {
    std::vector<KeyToken> plan;
    plan.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t ch = text[i];
        if (ch == L'\r') {
            if (i + 1 < text.size() && text[i + 1] == L'\n') {
                ++i;
            }
            plan.push_back(KeyToken{KeyKind::Enter, 0});
        } else if (ch == L'\n') {
            plan.push_back(KeyToken{KeyKind::Enter, 0});
        } else if (ch == L'\t') {
            plan.push_back(KeyToken{KeyKind::Tab, 0});
        } else if (ch == L'\0') {
            continue;
        } else {
            plan.push_back(KeyToken{KeyKind::Unicode, ch});
        }
    }
    return plan;
}

TypingResult SendTypingPlan(const std::wstring& text, unsigned intervalMs, unsigned leadDelayMs,
                            const std::atomic<bool>& cancel, std::uintptr_t expectedForeground) {
    TypingResult result;
    if (!SleepInterruptible(leadDelayMs, cancel)) {
        result.stop = TypingStop::Cancelled;
        return result;
    }
    if (ForegroundIsThisProcess()) {
        result.stop = TypingStop::OwnWindowFocused;
        return result;
    }
    if (expectedForeground != 0 &&
        reinterpret_cast<std::uintptr_t>(GetForegroundWindow()) != expectedForeground) {
        result.stop = TypingStop::ForegroundChanged;
        return result;
    }

    ReleaseHeldModifiers();
    const std::vector<KeyToken> plan = BuildTypingPlan(text);
    for (size_t i = 0; i < plan.size(); ++i) {
        if (cancel.load(std::memory_order_acquire)) {
            result.stop = TypingStop::Cancelled;
            return result;
        }
        const KeyToken& token = plan[i];
        INPUT inputs[2] = {};
        inputs[0].type = INPUT_KEYBOARD;
        inputs[1].type = INPUT_KEYBOARD;
        inputs[0].ki.dwExtraInfo = static_cast<ULONG_PTR>(kInjectionSignature);
        inputs[1].ki.dwExtraInfo = static_cast<ULONG_PTR>(kInjectionSignature);
        if (token.kind == KeyKind::Unicode) {
            inputs[0].ki.wVk = 0;
            inputs[0].ki.wScan = static_cast<WORD>(token.ch);
            inputs[0].ki.dwFlags = KEYEVENTF_UNICODE;
            inputs[1].ki.wVk = 0;
            inputs[1].ki.wScan = static_cast<WORD>(token.ch);
            inputs[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        } else {
            const WORD vk = token.kind == KeyKind::Enter ? VK_RETURN : VK_TAB;
            const WORD scan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
            inputs[0].ki.wVk = vk;
            inputs[0].ki.wScan = scan;
            inputs[0].ki.dwFlags = 0;
            inputs[1].ki.wVk = vk;
            inputs[1].ki.wScan = scan;
            inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
        }
        const UINT sent = SendInput(2, inputs, sizeof(INPUT));
        if (sent != 2) {
            result.error = GetLastError();
            if (result.error == 0) {
                result.error = ERROR_ACCESS_DENIED;
            }
            result.stop = TypingStop::InputRejected;
            return result;
        }
        ++result.sentTokens;
        if (i + 1 < plan.size() && intervalMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(intervalMs));
        }
    }
    if (cancel.load(std::memory_order_acquire)) {
        result.stop = TypingStop::Cancelled;
        return result;
    }
    result.stop = TypingStop::Completed;
    return result;
}

}  // namespace midkey
