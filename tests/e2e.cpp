// End-to-end verification harness for MidKey.
//
// Developer tool, not part of the product UI. It launches the built MidKey.exe
// on a private data directory, drives the real window with Win32 messages,
// injects a real middle-button press through SendInput, and checks the text
// that arrives in a separate target edit control.

#include "core.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using namespace midkey;

namespace {

constexpr wchar_t kMainClass[] = L"MidKey.MainWindow.v1";
constexpr wchar_t kTargetClass[] = L"MidKey.E2E.Target";

enum : int {
    IDC_ENABLE_TOGGLE = 1001,
    IDC_MACRO_LIST = 1002,
    IDC_ADD_MACRO = 1003,
    IDC_DELETE_MACRO = 1004,
    IDC_NAME_EDIT = 1005,
    IDC_TRIGGER_BTN = 1006,
    IDC_TRIGGER_RESET = 1007,
    IDC_CONTENT_EDIT = 1008,
    IDC_SAVE_BTN = 1012,
    IDC_HIDE_BTN = 1013,
    IDC_ADD_VOICE_MACRO = 1014,
    IDC_VOICE_HOTKEY_BTN = 1015,
    IDC_MIC_COMBO = 1016,
    IDC_START_LISTEN = 1018,
    IDC_TRANSCRIPT_BTN = 1019,
    IDC_H5_ENABLE = 1020,
    IDC_H5_PORT = 1021,
    IDC_H5_TRANSLATE = 1022,
    IDC_TARGET_EDIT = 2001,
};

constexpr UINT kMsgShowMe = WM_APP + 20;

int g_checks = 0;
int g_failures = 0;

#define CHECK(expr)                                                                  \
    do {                                                                             \
        ++g_checks;                                                                  \
        if (!(expr)) {                                                               \
            ++g_failures;                                                            \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #expr "\n";   \
        }                                                                            \
    } while (0)

HWND g_target = nullptr;
HWND g_targetEdit = nullptr;
HFONT g_targetFont = nullptr;
int g_targetMidDown = 0;
int g_targetMidUp = 0;

std::wstring GetText(HWND hwnd) {
    // WM_GETTEXT / WM_SETTEXT are marshalled across processes; GetWindowText is not for controls.
    const LRESULT length = SendMessageW(hwnd, WM_GETTEXTLENGTH, 0, 0);
    if (length <= 0) return {};
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    const LRESULT copied = SendMessageW(hwnd, WM_GETTEXT, static_cast<WPARAM>(length + 1),
                                        reinterpret_cast<LPARAM>(text.data()));
    text.resize(copied > 0 ? static_cast<size_t>(copied) : 0);
    return text;
}

void SetText(HWND hwnd, const std::wstring& text) {
    SendMessageW(hwnd, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(text.c_str()));
}

void Pump() {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

void WaitPump(int milliseconds) {
    const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(milliseconds);
    while (GetTickCount64() < end) {
        Pump();
        Sleep(10);
    }
    Pump();
}

std::string ReadRaw(const std::wstring& path) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool SaveWindowBmp(HWND hwnd, const std::wstring& path) {
    RECT wr{};
    if (!GetWindowRect(hwnd, &wr)) return false;
    const int width = wr.right - wr.left;
    const int height = wr.bottom - wr.top;
    if (width <= 0 || height <= 0) return false;
    HDC windowDc = GetWindowDC(hwnd);
    if (!windowDc) return false;
    HDC memory = CreateCompatibleDC(windowDc);
    HBITMAP bitmap = CreateCompatibleBitmap(windowDc, width, height);
    const HGDIOBJ old = SelectObject(memory, bitmap);
    SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    Pump();
    WaitPump(80);
    BOOL printed = PrintWindow(hwnd, memory, 2 /* PW_RENDERFULLCONTENT */);
    if (!printed) printed = PrintWindow(hwnd, memory, 0);

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
    HDC screen = GetDC(nullptr);
    const int lines = GetDIBits(screen, bitmap, 0, static_cast<UINT>(height), pixels.data(), &info,
                                DIB_RGB_COLORS);
    ReleaseDC(nullptr, screen);
    SelectObject(memory, old);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(hwnd, windowDc);
    if (!printed || lines != height) return false;

    BITMAPFILEHEADER header{};
    header.bfType = 0x4D42;
    header.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    header.bfSize = header.bfOffBits + static_cast<DWORD>(pixels.size());
    std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(&header), sizeof(header));
    out.write(reinterpret_cast<const char*>(&info.bmiHeader), sizeof(BITMAPINFOHEADER));
    out.write(reinterpret_cast<const char*>(pixels.data()),
              static_cast<std::streamsize>(pixels.size()));
    return out.good();
}

HWND FindMainWindow(DWORD pid, int timeoutMs) {
    const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    while (GetTickCount64() < end) {
        HWND hwnd = FindWindowW(kMainClass, nullptr);
        if (hwnd) {
            DWORD owner = 0;
            GetWindowThreadProcessId(hwnd, &owner);
            if (owner == pid) return hwnd;
        }
        WaitPump(30);
    }
    return nullptr;
}

struct Launched {
    PROCESS_INFORMATION pi{};
    HWND hwnd = nullptr;
};

Launched LaunchMidKey(const std::wstring& exe, const std::wstring& dataDir) {
    Launched launched;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    std::wstring command = L"\"" + exe + L"\" --data-dir \"" + dataDir + L"\"";
    const std::wstring cwd = std::filesystem::path(exe).parent_path().wstring();
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, cwd.c_str(),
                        &si, &launched.pi)) {
        std::cerr << "CreateProcess failed: " << GetLastError() << "\n";
        return launched;
    }
    launched.hwnd = FindMainWindow(launched.pi.dwProcessId, 6000);
    return launched;
}

void Terminate(Launched& launched) {
    if (launched.pi.hProcess) {
        TerminateProcess(launched.pi.hProcess, 0);
        WaitForSingleObject(launched.pi.hProcess, 3000);
        CloseHandle(launched.pi.hProcess);
        launched.pi.hProcess = nullptr;
    }
    if (launched.pi.hThread) {
        CloseHandle(launched.pi.hThread);
        launched.pi.hThread = nullptr;
    }
    launched.hwnd = nullptr;
}

void ClickButton(HWND main, int id) {
    HWND button = GetDlgItem(main, id);
    if (!button) return;
    SendMessageW(main, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), reinterpret_cast<LPARAM>(button));
    Pump();
}

void SetEditAndNotify(HWND main, int editId, int notification, const std::wstring& text) {
    HWND edit = GetDlgItem(main, editId);
    if (!edit) return;
    SetText(edit, text);
    SendMessageW(main, WM_COMMAND, MAKEWPARAM(editId, notification), reinterpret_cast<LPARAM>(edit));
    Pump();
}

void SelectMacro(HWND main, int index) {
    HWND list = GetDlgItem(main, IDC_MACRO_LIST);
    if (!list) return;
    SendMessageW(list, LB_SETCURSEL, static_cast<WPARAM>(index), 0);
    SendMessageW(main, WM_COMMAND, MAKEWPARAM(IDC_MACRO_LIST, LBN_SELCHANGE),
                 reinterpret_cast<LPARAM>(list));
    Pump();
}

LRESULT CALLBACK TargetEditProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id,
                                DWORD_PTR) {
    if (msg == WM_MBUTTONDOWN) ++g_targetMidDown;
    if (msg == WM_MBUTTONUP) ++g_targetMidUp;
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, &TargetEditProc, id);
    return DefSubclassProc(hwnd, msg, wp, lp);
}

LRESULT CALLBACK TargetWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE:
            g_targetEdit = CreateWindowExW(
                0, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN |
                    ES_LEFT | ES_NOHIDESEL,
                20, 20, 100, 100, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TARGET_EDIT)),
                nullptr, nullptr);
            if (g_targetEdit) {
                g_targetFont = CreateFontW(-22, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                           DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
                SendMessageW(g_targetEdit, WM_SETFONT, reinterpret_cast<WPARAM>(g_targetFont), TRUE);
                SetWindowSubclass(g_targetEdit, &TargetEditProc, 1, 0);
            }
            return 0;
        case WM_SIZE:
            if (g_targetEdit) {
                MoveWindow(g_targetEdit, 20, 20, std::max(10, static_cast<int>(LOWORD(lp)) - 40),
                           std::max(10, static_cast<int>(HIWORD(lp)) - 40), TRUE);
            }
            return 0;
        case WM_DESTROY:
            if (g_targetFont) {
                DeleteObject(g_targetFont);
                g_targetFont = nullptr;
            }
            g_targetEdit = nullptr;
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

HWND CreateTargetWindow() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &TargetWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kTargetClass;
    RegisterClassExW(&wc);
    const int screenW = GetSystemMetrics(SM_CXSCREEN);
    const int targetW = std::min(760, std::max(420, screenW / 3));
    const int targetX = std::max(20, screenW - targetW - 40);
    HWND target = CreateWindowExW(
        WS_EX_TOPMOST, kTargetClass, L"MidKey E2E target", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        targetX, 120, targetW, 460, nullptr, nullptr, wc.hInstance, nullptr);
    if (!target) return nullptr;
    ShowWindow(target, SW_SHOW);
    Pump();
    g_target = target;
    return target;
}

bool ForceForeground(HWND target, HWND focusChild) {
    using SwitchFn = void(WINAPI*)(HWND, BOOL);
    SwitchFn switchFn = reinterpret_cast<SwitchFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SwitchToThisWindow"));
    for (int attempt = 0; attempt < 4; ++attempt) {
        HWND foreground = GetForegroundWindow();
        if (foreground == target) {
            SetFocus(focusChild);
            Pump();
            return true;
        }
        const DWORD foregroundThread = foreground ? GetWindowThreadProcessId(foreground, nullptr) : 0;
        const DWORD currentThread = GetCurrentThreadId();
        const bool attached = foregroundThread != 0 && foregroundThread != currentThread &&
                              AttachThreadInput(currentThread, foregroundThread, TRUE);
        SetWindowPos(target, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        BringWindowToTop(target);
        SetForegroundWindow(target);
        SetFocus(focusChild);
        if (attached) AttachThreadInput(currentThread, foregroundThread, FALSE);
        Pump();
        Sleep(60);
        Pump();
        if (GetForegroundWindow() == target) {
            SetFocus(focusChild);
            return true;
        }
        if (attempt >= 2 && switchFn) {
            switchFn(target, TRUE);
            Pump();
            SetFocus(focusChild);
            if (GetForegroundWindow() == target) return true;
        }
    }
    return GetForegroundWindow() == target;
}

void SendMiddleClick() {
    g_targetMidDown = 0;
    g_targetMidUp = 0;
    RECT er{};
    GetWindowRect(g_targetEdit, &er);
    SetCursorPos((er.left + er.right) / 2, (er.top + er.bottom) / 2);
    Pump();
    INPUT inputs[2] = {};
    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi.dwFlags = MOUSEEVENTF_MIDDLEDOWN;
    inputs[1].type = INPUT_MOUSE;
    inputs[1].mi.dwFlags = MOUSEEVENTF_MIDDLEUP;
    SendInput(2, inputs, sizeof(INPUT));
    Pump();
    WaitPump(1300);
}

INPUT KeyInput(WORD vk, bool down) {
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vk;
    input.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    input.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
    return input;
}

// Sends modifier downs, key down/up, and (unless keepModifiersMs > 0) modifier ups.
// With keepModifiersMs > 0 the modifiers stay physically held for that duration so the
// test can confirm the typing worker clears them before injecting characters.
void SendKeyChord(const std::vector<WORD>& modifiers, WORD key, int keepModifiersMs = 0) {
    std::vector<INPUT> sequence;
    for (const WORD modifier : modifiers) sequence.push_back(KeyInput(modifier, true));
    sequence.push_back(KeyInput(key, true));
    sequence.push_back(KeyInput(key, false));
    if (keepModifiersMs == 0) {
        for (auto it = modifiers.rbegin(); it != modifiers.rend(); ++it) {
            sequence.push_back(KeyInput(*it, false));
        }
    }
    if (!sequence.empty()) {
        SendInput(static_cast<UINT>(sequence.size()), sequence.data(), sizeof(INPUT));
    }
    Pump();
    if (keepModifiersMs > 0) {
        WaitPump(keepModifiersMs);
        std::vector<INPUT> ups;
        for (auto it = modifiers.rbegin(); it != modifiers.rend(); ++it) {
            ups.push_back(KeyInput(*it, false));
        }
        if (!ups.empty()) SendInput(static_cast<UINT>(ups.size()), ups.data(), sizeof(INPUT));
        Pump();
    }
}

void SendMouseXButtonAtTarget(WORD xbutton) {
    RECT er{};
    GetWindowRect(g_targetEdit, &er);
    SetCursorPos((er.left + er.right) / 2, (er.top + er.bottom) / 2);
    Pump();
    INPUT inputs[2] = {};
    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi.dwFlags = MOUSEEVENTF_XDOWN;
    inputs[0].mi.mouseData = xbutton;
    inputs[1].type = INPUT_MOUSE;
    inputs[1].mi.dwFlags = MOUSEEVENTF_XUP;
    inputs[1].mi.mouseData = xbutton;
    SendInput(2, inputs, sizeof(INPUT));
    Pump();
    WaitPump(1300);
}

void ClearTarget() {
    g_targetMidDown = 0;
    g_targetMidUp = 0;
    SetText(g_targetEdit, L"");
    Pump();
}

std::wstring JoinPath(const std::wstring& a, const std::wstring& b) {
    return (std::filesystem::path(a) / b).wstring();
}

}  // namespace

int main(int argc, char** argv) {
    std::wstring exePath = L"H:\\shell\\midkey\\dist\\MidKey.exe";
    std::wstring dataDir = L"H:\\shell\\midkey\\build\\e2e-data";
    std::wstring docsDir = L"H:\\shell\\midkey\\docs";
    auto argToWide = [](const char* arg, std::wstring& out) {
        const int n = MultiByteToWideChar(CP_UTF8, 0, arg, -1, nullptr, 0);
        if (n > 0) {
            out.resize(static_cast<size_t>(n - 1));
            MultiByteToWideChar(CP_UTF8, 0, arg, -1, out.data(), n);
        }
    };
    if (argc >= 2) argToWide(argv[1], exePath);
    if (argc >= 3) argToWide(argv[2], dataDir);
    if (argc >= 4) argToWide(argv[3], docsDir);

    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(dataDir), ec);
    std::filesystem::create_directories(std::filesystem::path(dataDir), ec);
    std::filesystem::create_directories(std::filesystem::path(docsDir), ec);

    const std::wstring settingsFile = SettingsPath(dataDir);
    const std::wstring firstName = L"多行文本";
    const std::wstring firstText = L"你好，世界！\r\n第二行：😀 & <tag>";
    const std::wstring secondName = L"命令";
    const std::wstring secondText = L"echo 你好 & whoami";

    // --- Session 1: first run, configure through the UI, verify plain JSON. ----------------
    Launched session = LaunchMidKey(exePath, dataDir);
    CHECK(session.hwnd != nullptr);
    if (!session.hwnd) return 1;
    WaitPump(400);
    HWND main = session.hwnd;
    HWND list = GetDlgItem(main, IDC_MACRO_LIST);
    HWND nameEdit = GetDlgItem(main, IDC_NAME_EDIT);
    HWND contentEdit = GetDlgItem(main, IDC_CONTENT_EDIT);
    CHECK(list && nameEdit && contentEdit);
    if (!list || !nameEdit || !contentEdit) {
        Terminate(session);
        return 1;
    }
    CHECK(SendMessageW(list, LB_GETCOUNT, 0, 0) == 2);
    CHECK(SendMessageW(list, LB_GETCURSEL, 0, 0) == 0);
    CHECK(GetText(nameEdit) == L"宏 1");
    CHECK(GetText(contentEdit).empty());
    WaitPump(150);
    CHECK(SaveWindowBmp(main, JoinPath(docsDir, L"screenshot-empty.bmp")));

    SetEditAndNotify(main, IDC_NAME_EDIT, EN_CHANGE, firstName);
    SetEditAndNotify(main, IDC_CONTENT_EDIT, EN_CHANGE, firstText);
    CHECK(GetText(nameEdit) == firstName);
    CHECK(GetText(contentEdit) == firstText);

    SelectMacro(main, 1);
    CHECK(GetText(nameEdit) == L"宏 2");
    CHECK(GetText(contentEdit).empty());
    SetEditAndNotify(main, IDC_NAME_EDIT, EN_CHANGE, secondName);
    SetEditAndNotify(main, IDC_CONTENT_EDIT, EN_CHANGE, secondText);
    CHECK(GetText(nameEdit) == secondName);
    CHECK(GetText(contentEdit) == secondText);

    ClickButton(main, IDC_SAVE_BTN);
    WaitPump(300);
    CHECK(std::filesystem::exists(std::filesystem::path(settingsFile)));
    const std::string raw = ReadRaw(settingsFile);
    CHECK(!raw.empty());
    CHECK(raw.find("\"version\": 1") != std::string::npos);
    CHECK(raw.find("\"enabled\": true") != std::string::npos);
    CHECK(raw.find("\"activeIndex\": 1") != std::string::npos);
    // Macro text is stored directly as readable UTF-8 JSON (no encryption, no base64).
    CHECK(raw.find(Utf8Encode(secondText)) != std::string::npos);
    CHECK(raw.find(Utf8Encode(L"你好，世界！")) != std::string::npos);
    CHECK(raw.find("\\r\\n") != std::string::npos);

    const LoadOutcome stored = LoadSettings(settingsFile);
    CHECK(stored.loaded);
    CHECK(stored.error.empty());
    CHECK(stored.settings.enabled);
    CHECK(stored.settings.activeIndex == 1);
    CHECK(stored.settings.intervalMs == kDefaultIntervalMs);
    CHECK(stored.settings.macros.size() == 2);
    if (stored.settings.macros.size() == 2) {
        CHECK(stored.settings.macros[0].name == firstName);
        CHECK(stored.settings.macros[0].text == firstText);
        CHECK(stored.settings.macros[1].name == secondName);
        CHECK(stored.settings.macros[1].text == secondText);
    }
    Terminate(session);
    WaitPump(200);

    // --- Session 2: restart, UI restore, screenshots, real hook + SendInput. ----------------
    session = LaunchMidKey(exePath, dataDir);
    CHECK(session.hwnd != nullptr);
    if (!session.hwnd) return 1;
    WaitPump(500);
    main = session.hwnd;
    list = GetDlgItem(main, IDC_MACRO_LIST);
    nameEdit = GetDlgItem(main, IDC_NAME_EDIT);
    contentEdit = GetDlgItem(main, IDC_CONTENT_EDIT);
    CHECK(list && nameEdit && contentEdit);
    if (!list || !nameEdit || !contentEdit) {
        Terminate(session);
        return 1;
    }
    CHECK(SendMessageW(list, LB_GETCOUNT, 0, 0) == 2);
    CHECK(SendMessageW(list, LB_GETCURSEL, 0, 0) == 1);
    CHECK(GetText(nameEdit) == secondName);
    CHECK(GetText(contentEdit) == secondText);

    SelectMacro(main, 0);
    CHECK(GetText(nameEdit) == firstName);
    CHECK(GetText(contentEdit) == firstText);
    ClickButton(main, IDC_SAVE_BTN);
    WaitPump(3000);
    CHECK(SaveWindowBmp(main, JoinPath(docsDir, L"screenshot-main.bmp")));

    SelectMacro(main, 1);
    CHECK(GetText(nameEdit) == secondName);
    CHECK(GetText(contentEdit) == secondText);
    ClickButton(main, IDC_SAVE_BTN);
    WaitPump(3000);
    CHECK(SaveWindowBmp(main, JoinPath(docsDir, L"screenshot-command.bmp")));

    // Create the target while MidKey is still foreground. This reproduces the reported
    // problem: middle-clicking over another window must activate that window and type,
    // even though MidKey currently owns the foreground.
    CHECK(CreateTargetWindow() != nullptr);
    if (!g_target || !g_targetEdit) {
        Terminate(session);
        return 1;
    }
    // Give the target edit focus once (its normal state in real use), then switch back
    // to MidKey so the target window is visible but inactive when the mouse is pressed.
    CHECK(ForceForeground(g_target, g_targetEdit));
    WaitPump(120);
    ForceForeground(main, contentEdit);
    WaitPump(150);
    CHECK(GetForegroundWindow() == main);
    ClearTarget();
    SendMiddleClick();
    CHECK(g_targetMidDown == 0);
    CHECK(g_targetMidUp == 0);
    CHECK(GetText(g_targetEdit) == secondText);
    CHECK(GetForegroundWindow() == g_target);

    // A2. Target foreground, mouse-middle still works.
    ForceForeground(g_target, g_targetEdit);
    ClearTarget();
    SendMiddleClick();
    CHECK(g_targetMidDown == 0);
    CHECK(g_targetMidUp == 0);
    CHECK(GetText(g_targetEdit) == secondText);

    // B. Disabled: the middle button passes through and nothing is typed.
    ClickButton(main, IDC_ENABLE_TOGGLE);
    ClearTarget();
    SendMiddleClick();
    CHECK(g_targetMidDown >= 1);
    CHECK(g_targetMidUp >= 1);
    CHECK(GetText(g_targetEdit).empty());

    // C. Re-enabled: works again.
    ClickButton(main, IDC_ENABLE_TOGGLE);
    ClearTarget();
    SendMiddleClick();
    CHECK(g_targetMidDown == 0);
    CHECK(g_targetMidUp == 0);
    CHECK(GetText(g_targetEdit) == secondText);

    // D. Capture a single keyboard key (F8), save it, and use it as the global trigger.
    HWND triggerBtn = GetDlgItem(main, IDC_TRIGGER_BTN);
    CHECK(triggerBtn != nullptr);
    ClickButton(main, IDC_TRIGGER_BTN);
    WaitPump(100);
    SendKeyChord({}, VK_F8);
    WaitPump(250);
    CHECK(GetText(triggerBtn) == L"F8");
    ClickButton(main, IDC_SAVE_BTN);
    WaitPump(200);
    {
        const LoadOutcome keySettings = LoadSettings(settingsFile);
        CHECK(keySettings.loaded);
        CHECK(keySettings.settings.trigger.type == TriggerType::Keyboard);
        CHECK(keySettings.settings.trigger.modifiers == 0);
        CHECK(keySettings.settings.trigger.key == VK_F8);
        CHECK(ReadRaw(settingsFile).find("\"trigger\": {\"type\": \"keyboard\", \"modifiers\": 0, \"key\": 119}") !=
              std::string::npos);
    }
    ForceForeground(g_target, g_targetEdit);
    ClearTarget();
    SendKeyChord({}, VK_F8);
    WaitPump(1300);
    CHECK(GetText(g_targetEdit) == secondText);

    // E. Capture a combination (Ctrl+Shift+F1), save it, and trigger while the
    //    modifiers are still physically held. The worker must clear them first.
    ClickButton(main, IDC_TRIGGER_BTN);
    WaitPump(100);
    SendKeyChord({VK_CONTROL, VK_SHIFT}, VK_F1);
    WaitPump(250);
    CHECK(GetText(triggerBtn) == L"Ctrl + Shift + F1");
    ClickButton(main, IDC_SAVE_BTN);
    WaitPump(200);
    {
        const LoadOutcome combo = LoadSettings(settingsFile);
        CHECK(combo.loaded);
        CHECK(combo.settings.trigger.type == TriggerType::Keyboard);
        CHECK(combo.settings.trigger.modifiers == (kTriggerModCtrl | kTriggerModShift));
        CHECK(combo.settings.trigger.key == VK_F1);
        CHECK(ReadRaw(settingsFile).find("\"trigger\": {\"type\": \"keyboard\", \"modifiers\": 5, \"key\": 112}") !=
              std::string::npos);
    }
    ForceForeground(g_target, g_targetEdit);
    ClearTarget();
    SendKeyChord({VK_CONTROL, VK_SHIFT}, VK_F1, 900);  // keep Ctrl+Shift held across typing
    WaitPump(400);
    CHECK(GetText(g_targetEdit) == secondText);
    CHECK(GetForegroundWindow() == g_target);

    // F1 without Ctrl+Shift must not fire the combination binding.
    ClearTarget();
    SendKeyChord({}, VK_F1);
    WaitPump(400);
    CHECK(GetText(g_targetEdit).empty());

    // F. Restore the default mouse-middle trigger and verify persistence.
    ClickButton(main, IDC_TRIGGER_RESET);
    WaitPump(150);
    CHECK(GetText(triggerBtn) == L"鼠标中键");
    ClickButton(main, IDC_SAVE_BTN);
    WaitPump(200);
    {
        const LoadOutcome restored = LoadSettings(settingsFile);
        CHECK(restored.loaded);
        CHECK(restored.settings.trigger == TriggerBinding{});
        CHECK(ReadRaw(settingsFile).find("\"trigger\": {\"type\": \"mouse-middle\", \"modifiers\": 0, \"key\": 0}") !=
              std::string::npos);
    }

    // F2. Capture mouse side button 1 as a replacement trigger, use it, then reset again.
    ClickButton(main, IDC_TRIGGER_BTN);
    WaitPump(100);
    SendMouseXButtonAtTarget(XBUTTON1);
    WaitPump(200);
    CHECK(GetText(triggerBtn) == L"鼠标侧键 1");
    ClickButton(main, IDC_SAVE_BTN);
    WaitPump(200);
    {
        const LoadOutcome side = LoadSettings(settingsFile);
        CHECK(side.loaded);
        CHECK(side.settings.trigger.type == TriggerType::MouseX1);
        CHECK(side.settings.trigger.modifiers == 0);
        CHECK(side.settings.trigger.key == 0);
        CHECK(ReadRaw(settingsFile).find("\"trigger\": {\"type\": \"mouse-x1\"") != std::string::npos);
    }
    ForceForeground(g_target, g_targetEdit);
    ClearTarget();
    SendMouseXButtonAtTarget(XBUTTON1);
    CHECK(GetText(g_targetEdit) == secondText);
    ClickButton(main, IDC_TRIGGER_RESET);
    WaitPump(150);
    CHECK(GetText(triggerBtn) == L"鼠标中键");
    ClickButton(main, IDC_SAVE_BTN);
    WaitPump(200);

    // G. Mouse-middle works again after the reset, then test the multiline Unicode macro.
    ForceForeground(g_target, g_targetEdit);
    ClearTarget();
    SendMiddleClick();
    CHECK(GetText(g_targetEdit) == secondText);
    SelectMacro(main, 0);
    ClearTarget();
    SendMiddleClick();
    CHECK(g_targetMidDown == 0);
    CHECK(g_targetMidUp == 0);
    CHECK(GetText(g_targetEdit) == firstText);

    // G2. 语音面板：新增语音宏 -> 麦克风右侧有「开始监听」「实时转录」两个按钮，
    //     H5 复选框 / 端口输入框 / 翻译复选框存在；勾选 H5 起本地 HTTP 服务、改端口生效。
    ClickButton(main, IDC_ADD_VOICE_MACRO);
    WaitPump(150);
    CHECK(SendMessageW(list, LB_GETCOUNT, 0, 0) == 3);
    {
        HWND startListen = GetDlgItem(main, IDC_START_LISTEN);
        HWND transcript = GetDlgItem(main, IDC_TRANSCRIPT_BTN);
        HWND h5Check = GetDlgItem(main, IDC_H5_ENABLE);
        HWND h5Port = GetDlgItem(main, IDC_H5_PORT);
        HWND h5Trans = GetDlgItem(main, IDC_H5_TRANSLATE);
        HWND voiceHotkey = GetDlgItem(main, IDC_VOICE_HOTKEY_BTN);
        HWND micCombo = GetDlgItem(main, IDC_MIC_COMBO);
        CHECK(startListen && transcript && h5Check && h5Port && h5Trans && voiceHotkey && micCombo);
        if (startListen && transcript && h5Check && h5Port && h5Trans) {
            CHECK(IsWindowVisible(startListen));
            CHECK(IsWindowVisible(transcript));
            CHECK(IsWindowVisible(h5Check));
            CHECK(IsWindowVisible(h5Port));
            CHECK(IsWindowVisible(h5Trans));
            CHECK(GetText(startListen) == L"开始监听");
            CHECK(GetText(transcript) == L"实时转录");
            // 布局：两个按钮在麦克风下拉的右侧，且互不重叠。
            RECT rcCombo{}, rcListen{}, rcTrans{}, rcH5{};
            GetWindowRect(micCombo, &rcCombo);
            GetWindowRect(startListen, &rcListen);
            GetWindowRect(transcript, &rcTrans);
            GetWindowRect(h5Check, &rcH5);
            CHECK(rcListen.left >= rcCombo.right);
            CHECK(rcTrans.left >= rcListen.right);
            CHECK(rcListen.bottom <= rcH5.top + 1 || rcTrans.bottom <= rcH5.top + 1 || rcH5.top >= rcCombo.bottom);
            // 未勾选 H5 时端口/翻译禁用；勾选后启用服务。
            CHECK(!IsWindowEnabled(h5Port));
            CHECK(!IsWindowEnabled(h5Trans));
            CHECK(SendMessageW(h5Check, BM_SETCHECK, BST_CHECKED, 0) == 0);
            SendMessageW(h5Check, BM_SETCHECK, BST_CHECKED, 0);
            SendMessageW(main, WM_COMMAND, MAKEWPARAM(IDC_H5_ENABLE, BN_CLICKED),
                         reinterpret_cast<LPARAM>(h5Check));
            WaitPump(200);
            CHECK(IsWindowEnabled(h5Port));
            CHECK(IsWindowEnabled(h5Trans));
            CHECK(GetText(h5Port) == L"8765");
            // 自定义端口 18765 并保存。
            SetText(h5Port, L"18765");
            SendMessageW(main, WM_COMMAND, MAKEWPARAM(IDC_H5_PORT, EN_CHANGE), reinterpret_cast<LPARAM>(h5Port));
            WaitPump(300);
            const LoadOutcome h5Saved = LoadSettings(settingsFile);  // 尚未点保存
            (void)h5Saved;
            ClickButton(main, IDC_SAVE_BTN);
            WaitPump(300);
            const LoadOutcome afterH5 = LoadSettings(settingsFile);
            CHECK(afterH5.loaded);
            CHECK(afterH5.settings.voice.h5Enabled);
            CHECK(afterH5.settings.voice.h5Port == 18765);
            CHECK(!afterH5.settings.voice.h5Translate);
            CHECK(afterH5.settings.macros.size() == 3);
            if (afterH5.settings.macros.size() == 3) {
                CHECK(afterH5.settings.macros[2].kind == MacroKind::Voice);
            }
            // 本地 H5 服务：GET /api/state 返回 JSON，GET / 返回字幕页。
            auto httpGet = [](const char* request, std::string& response) {
                WSADATA wsa{};
                WSAStartup(MAKEWORD(2, 2), &wsa);
                SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                bool ok = false;
                if (sock != INVALID_SOCKET) {
                    sockaddr_in addr{};
                    addr.sin_family = AF_INET;
                    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                    addr.sin_port = htons(18765);
                    if (connect(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
                        send(sock, request, static_cast<int>(strlen(request)), 0);
                        char buf[4096];
                        for (;;) {
                            const int n = recv(sock, buf, sizeof(buf), 0);
                            if (n <= 0) break;
                            response.append(buf, static_cast<size_t>(n));
                            if (response.size() > 200000) break;
                        }
                        ok = true;
                    }
                    closesocket(sock);
                }
                WSACleanup();
                return ok;
            };
            std::string stateResp, pageResp;
            CHECK(httpGet("GET /api/state HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", stateResp));
            CHECK(stateResp.find("HTTP/1.1 200 OK") != std::string::npos);
            CHECK(stateResp.find("\"original\"") != std::string::npos);
            CHECK(httpGet("GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", pageResp));
            CHECK(pageResp.find("<!DOCTYPE html>") != std::string::npos);
            CHECK(pageResp.find("/api/state") != std::string::npos);
            // 取消勾选 H5：服务停止。
            SendMessageW(h5Check, BM_SETCHECK, BST_UNCHECKED, 0);
            SendMessageW(main, WM_COMMAND, MAKEWPARAM(IDC_H5_ENABLE, BN_CLICKED),
                         reinterpret_cast<LPARAM>(h5Check));
            WaitPump(200);
            std::string afterResp;
            CHECK(!httpGet("GET /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", afterResp));
            CHECK(!IsWindowEnabled(h5Port));
            // 重新勾选并恢复端口 8765，保存。
            SetText(h5Port, L"8765");
            SendMessageW(main, WM_COMMAND, MAKEWPARAM(IDC_H5_PORT, EN_CHANGE), reinterpret_cast<LPARAM>(h5Port));
            WaitPump(150);
            SendMessageW(h5Check, BM_SETCHECK, BST_CHECKED, 0);
            SendMessageW(main, WM_COMMAND, MAKEWPARAM(IDC_H5_ENABLE, BN_CLICKED),
                         reinterpret_cast<LPARAM>(h5Check));
            WaitPump(200);
            CHECK(GetText(h5Port) == L"8765");
            // 实时转录窗口：点击「实时转录」打开独立窗口（多行 EDIT）；再点关闭。
            ClickButton(main, IDC_TRANSCRIPT_BTN);
            WaitPump(300);
            HWND tw = FindWindowW(L"MidKey.Transcript.v1", nullptr);
            CHECK(tw != nullptr);
            if (tw) {
                HWND edit = GetDlgItem(tw, 3001);
                CHECK(edit != nullptr);
                if (edit) {
                    const LONG_PTR style = GetWindowLongPtrW(edit, GWL_STYLE);
                    CHECK((style & ES_MULTILINE) != 0);
                    CHECK((style & ES_READONLY) == 0);
                    SendMessageW(edit, WM_CHAR, L'A', 0);
                    WaitPump(100);
                    CHECK(GetText(edit).find(L"A") != std::wstring::npos);
                }
            }
            ClickButton(main, IDC_TRANSCRIPT_BTN);
            WaitPump(200);
            CHECK(FindWindowW(L"MidKey.Transcript.v1", nullptr) == nullptr);
        }
    }
    // 快捷键唯一性：不同宏之间绑定的快捷键不可相同（触发键 <-> 语音热键 互斥拒绝）。
    // 选中语音宏，读取它的默认热键名，再尝试把触发键设为同一个组合。
    SelectMacro(main, 2);
    {
        HWND voiceHotkey = GetDlgItem(main, IDC_VOICE_HOTKEY_BTN);
        CHECK(voiceHotkey != nullptr);
        const std::wstring engineHotkey = GetText(voiceHotkey);
        CHECK(!engineHotkey.empty() && engineHotkey != L"请按下新热键…");
        CHECK(engineHotkey == L"Ctrl + Alt + 空格");  // 新语音宏默认热键：Ctrl+Alt+空格
        ClickButton(main, IDC_TRIGGER_BTN);
        WaitPump(100);
        // 触发键尝试设为与语音宏热键相同的 Ctrl+Alt+空格：应被拒绝并恢复原显示。
        SendKeyChord({VK_CONTROL, VK_MENU}, VK_SPACE);
        WaitPump(300);
        CHECK(GetText(triggerBtn) == L"鼠标中键");
        // 改为不冲突的组合 Ctrl+Shift+F12：应被接受。
        ClickButton(main, IDC_TRIGGER_BTN);
        WaitPump(100);
        SendKeyChord({VK_CONTROL, VK_SHIFT}, VK_F12);
        WaitPump(300);
        CHECK(GetText(triggerBtn) == L"Ctrl + Shift + F12");
        // 现在把语音热键改成与文本触发键相同的 Ctrl+Shift+F12，应被拒绝。
        ClickButton(main, IDC_VOICE_HOTKEY_BTN);
        WaitPump(150);
        CHECK(GetText(voiceHotkey) == L"请按下新热键…");
        SendKeyChord({VK_CONTROL, VK_SHIFT}, VK_F12);
        WaitPump(300);
        CHECK(GetText(voiceHotkey) != L"Ctrl + Shift + F12");  // 拒绝并恢复原热键
        CHECK(GetText(voiceHotkey) == engineHotkey);
        // 再新增一个语音宏：默认热键必须避开已占用的 Ctrl+Shift+F12 与第一个语音宏的热键。
        ClickButton(main, IDC_ADD_VOICE_MACRO);
        WaitPump(200);
        CHECK(SendMessageW(list, LB_GETCOUNT, 0, 0) == 4);
        const std::wstring secondVoiceHotkey = GetText(voiceHotkey);
        CHECK(!secondVoiceHotkey.empty());
        // 把第二个语音宏的热键改成与第一个语音宏相同，应被拒绝。
        const std::wstring firstKbLabel = engineHotkey;
        // 选中第一个语音宏（索引 2），记下其热键，再回第二个语音宏（索引 3）去试。
        SelectMacro(main, 2);
        WaitPump(100);
        const std::wstring hotkeyA = GetText(voiceHotkey);
        SelectMacro(main, 3);
        WaitPump(100);
        CHECK(GetText(voiceHotkey) == secondVoiceHotkey);
        CHECK(hotkeyA == L"Ctrl + Alt + 空格");
        // 自动避开占用的热键：不是 Ctrl+Alt+空格 也不是被触发键占用的 Ctrl+Shift+F12。
        CHECK(secondVoiceHotkey != L"Ctrl + Alt + 空格");
        CHECK(secondVoiceHotkey != L"Ctrl + Shift + F12");
        CHECK(!secondVoiceHotkey.empty());
        ClickButton(main, IDC_VOICE_HOTKEY_BTN);
        WaitPump(150);
        // 把第二个语音宏改成与第一个语音宏相同的 Ctrl+Alt+空格：应被拒绝并恢复。
        SendKeyChord({VK_CONTROL, VK_MENU}, VK_SPACE);
        WaitPump(300);
        CHECK(GetText(voiceHotkey) == secondVoiceHotkey);
        // 改成被触发键（Ctrl+Shift+F12）占用的组合也应被拒绝。
        ClickButton(main, IDC_VOICE_HOTKEY_BTN);
        WaitPump(150);
        SendKeyChord({VK_CONTROL, VK_SHIFT}, VK_F12);
        WaitPump(300);
        CHECK(GetText(voiceHotkey) == secondVoiceHotkey);
        (void)firstKbLabel;
        // 清理：触发键恢复为中键，验证所有热键互不相同，然后保存。
        ClickButton(main, IDC_TRIGGER_RESET);
        WaitPump(150);
        CHECK(GetText(triggerBtn) == L"鼠标中键");
        ClickButton(main, IDC_SAVE_BTN);
        WaitPump(300);
        const LoadOutcome finalState = LoadSettings(settingsFile);
        CHECK(finalState.loaded);
        CHECK(finalState.settings.trigger == TriggerBinding{});
        CHECK(finalState.settings.macros.size() == 4);
        {
            bool allDistinct = true;
            for (size_t i = 0; i < finalState.settings.macros.size(); ++i) {
                const Macro& a = finalState.settings.macros[i];
                if (a.kind == MacroKind::Voice &&
                    finalState.settings.trigger.type == TriggerType::Keyboard &&
                    finalState.settings.trigger.modifiers == a.voiceHotkey.modifiers &&
                    finalState.settings.trigger.key == a.voiceHotkey.key) {
                    allDistinct = false;
                }
                for (size_t j = i + 1; j < finalState.settings.macros.size(); ++j) {
                    const Macro& b = finalState.settings.macros[j];
                    if (a.kind == MacroKind::Voice && b.kind == MacroKind::Voice &&
                        a.voiceHotkey.modifiers == b.voiceHotkey.modifiers &&
                        a.voiceHotkey.key == b.voiceHotkey.key) {
                        allDistinct = false;
                    }
                }
            }
            CHECK(allDistinct);
        }
        // 保存后选中第一个文本宏（索引 0），并隐藏托盘、继续 H 段中间键触发。
        SelectMacro(main, 0);
        WaitPump(100);
        // 把触发键设回鼠标中键已生效，不额外保存；当前选中索引 0 的文本宏。
        // 注意：G2 段新增的语音宏修改了 macros，dist 保存列表现在是 4 个宏；H 段仍期望文本宏 0 触发。
    }

    // H. Hide to tray while the target is foreground; the hook keeps working.
    ForceForeground(g_target, g_targetEdit);
    ClickButton(main, IDC_HIDE_BTN);
    WaitPump(250);
    CHECK(!IsWindowVisible(main));
    {
        NOTIFYICONIDENTIFIER ident{};
        ident.cbSize = sizeof(ident);
        ident.hWnd = main;
        ident.uID = 1;
        RECT iconRect{};
        CHECK(Shell_NotifyIconGetRect(&ident, &iconRect) == S_OK);
    }
    ClearTarget();
    SendMiddleClick();
    CHECK(GetText(g_targetEdit) == firstText);

    // I. Empty new macro: nothing is armed, so a middle click passes through.
    PostMessageW(main, kMsgShowMe, 0, 0);
    WaitPump(300);
    CHECK(IsWindowVisible(main));
    ClickButton(main, IDC_ADD_MACRO);
    CHECK(SendMessageW(list, LB_GETCOUNT, 0, 0) == 5);
    CHECK(SendMessageW(list, LB_GETCURSEL, 0, 0) == 4);
    CHECK(GetText(nameEdit) == L"新宏 1");
    CHECK(GetText(contentEdit).empty());
    ForceForeground(g_target, g_targetEdit);
    ClearTarget();
    SendMiddleClick();
    CHECK(g_targetMidDown >= 1);
    CHECK(g_targetMidUp >= 1);
    CHECK(GetText(g_targetEdit).empty());

    Terminate(session);
    if (g_target) {
        DestroyWindow(g_target);
        Pump();
    }

    std::cout << "e2e checks=" << g_checks << " failures=" << g_failures << "\n";
    return g_failures == 0 ? 0 : 1;
}
