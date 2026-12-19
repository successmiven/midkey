#include "core.h"
#include "typing.h"
#include "voice.h"
#include "h5.h"
#include "records.h"
#include "resource.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <objidl.h>

#include <algorithm>
using std::max;
using std::min;
#include <gdiplus.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif
#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif
#ifndef DWMWA_TEXT_COLOR
#define DWMWA_TEXT_COLOR 36
#endif

using namespace midkey;

namespace {

namespace gp = Gdiplus;

constexpr wchar_t kWindowClass[] = L"MidKey.MainWindow.v1";
constexpr wchar_t kSingleMutex[] = L"Local\\MidKey.SingleInstance.v1";
constexpr wchar_t kUiFontFace[] = L"Microsoft YaHei UI";

constexpr UINT kMsgTrigger = WM_APP + 1;
constexpr UINT kMsgTypingDone = WM_APP + 2;
constexpr UINT kMsgTriggerCaptured = WM_APP + 3;
constexpr UINT kMsgVoiceRecognized = WM_APP + 5;
constexpr UINT kMsgVoiceStart = WM_APP + 6;
constexpr UINT kMsgVoiceStop = WM_APP + 7;
constexpr UINT kMsgVoiceCancel = WM_APP + 8;
constexpr UINT kMsgVoiceInterim = WM_APP + 9;
constexpr UINT kMsgVoiceHotkeyCaptured = WM_APP + 11;
constexpr UINT kMsgTray = WM_APP + 10;
constexpr UINT kMsgTranslateDone = WM_APP + 12;
constexpr UINT kMsgShowMe = WM_APP + 20;
constexpr UINT kMsgStartupWarn = WM_APP + 21;

constexpr UINT_PTR kTimerNotice = 1;
constexpr UINT_PTR kTimerTrackForeground = 3;
// 连续监听时单个识别会话的最长时长：到点强制收尾并重启引擎会话续听。
// 云端会话在 5–8 分钟后可能不再返回结果（既不给结束标记也不断开），只靠
// SessionFinished/EngineExited 发现不了，所以按本地时长兜底重启识别进程。
constexpr ULONGLONG kListenSessionMaxMs = 5ull * 60ull * 1000ull;
constexpr UINT kTrayIconId = 1;
constexpr unsigned kLeadDelayMs = 80;
constexpr wchar_t kVoiceHudClass[] = L"MidKey.VoiceHud.v1";

// 语音录制的下限：少于 0.2 秒（16 kHz mono 16 bit）视为误按。
constexpr size_t kMinVoicePcmBytes = 16000 * 2 / 5;
// 整段录音 RMS 低于 -90 dBFS 说明麦克风只有数字静音（被禁用/未授权）。
constexpr double kSilentPcmDbfs = -90.0;

enum : int {
    IDC_ENABLE_TOGGLE = 1001,
    IDC_MACRO_LIST = 1002,
    IDC_ADD_MACRO = 1003,
    IDC_DELETE_MACRO = 1004,
    IDC_NAME_EDIT = 1005,
    IDC_TRIGGER_BTN = 1006,
    IDC_TRIGGER_RESET = 1007,
    IDC_CONTENT_EDIT = 1008,
    IDC_RHYTHM_FAST = 1009,
    IDC_RHYTHM_BALANCED = 1010,
    IDC_RHYTHM_STABLE = 1011,
    IDC_SAVE_BTN = 1012,
    IDC_HIDE_BTN = 1013,
    IDC_ADD_VOICE_MACRO = 1014,
    IDC_VOICE_HOTKEY_BTN = 1015,
    IDC_MIC_COMBO = 1016,
    // 1017 保留给已移除的“最长录音秒数”输入框（旧脚本里可能还引用）。
    IDC_START_LISTEN = 1018,
    IDC_TRANSCRIPT_BTN = 1019,
    IDC_H5_ENABLE = 1020,
    IDC_H5_PORT = 1021,
    IDC_H5_TRANSLATE = 1022,
    IDC_HUD_CHECK = 1023,
    IDC_RECORDS_BTN = 1024,
    IDC_OLLAMA_BTN = 1025,
};

constexpr wchar_t kTranscriptClass[] = L"MidKey.Transcript.v1";
constexpr int IDC_TRANSCRIPT_EDIT = 3001;

// 识别记录管理窗口。
constexpr wchar_t kRecordsClass[] = L"MidKey.Records.v1";
// Ollama 翻译设置对话框。
constexpr wchar_t kOllamaDialogClass[] = L"MidKey.OllamaDialog.v1";
enum : int {
    IDC_OLLAMA_URL = 3201,
    IDC_OLLAMA_MODEL = 3202,
    IDC_OLLAMA_KEY = 3203,
    IDC_OLLAMA_OK = 3204,
    IDC_OLLAMA_CANCEL = 3205,
    IDC_RECORDS_LIST = 3101,
    IDC_RECORDS_EXPORT_TXT = 3102,
    IDC_RECORDS_EXPORT_JSON = 3103,
    IDC_RECORDS_WITH_TIME = 3104,
    IDC_RECORDS_DELETE = 3105,
    IDC_RECORDS_CLEAR = 3106,
    IDC_RECORDS_REFRESH = 3107,
    IDC_RECORDS_STATUS = 3108,
};
// 记录文本写入数据库的间隔：同一分钟内持续更新同一行，跨分钟后开新行。
constexpr ULONGLONG kRecordSaveIntervalMs = 1000;

// 翻译节流：原文（字幕页显示的那一段）稳定这么久之后才请求翻译，避免逐字改一次就重翻一次。
constexpr ULONGLONG kTranslateSettleMs = 800;

enum : UINT {
    IDC_TRAY_SHOW = 4101,
    IDC_TRAY_TOGGLE = 4102,
    IDC_TRAY_EXIT = 4103,
    IDC_TRAY_VOICE = 4104,
};

namespace Col {
const gp::Color Bg(255, 243, 241, 236);
const gp::Color Surface(255, 255, 254, 251);
const gp::Color Field(255, 246, 244, 239);
const gp::Color FieldHover(255, 239, 235, 227);
const gp::Color FieldPressed(255, 233, 228, 219);
const gp::Color Ink(255, 32, 30, 26);
const gp::Color Muted(255, 107, 102, 94);
const gp::Color Subtle(255, 140, 133, 122);
const gp::Color Border(255, 223, 218, 209);
const gp::Color BorderStrong(255, 201, 194, 183);
const gp::Color Accent(255, 184, 67, 36);
const gp::Color AccentHover(255, 162, 56, 29);
const gp::Color AccentPressed(255, 142, 47, 24);
const gp::Color AccentSoft(255, 248, 232, 225);
const gp::Color AccentSoftHover(255, 244, 217, 206);
const gp::Color AccentInk(255, 150, 50, 26);
const gp::Color Success(255, 46, 125, 91);
const gp::Color Warning(255, 178, 106, 22);
const gp::Color Danger(255, 180, 35, 24);
const gp::Color TrackOff(255, 207, 201, 191);
const gp::Color TrackOffHover(255, 186, 179, 168);
const gp::Color White(255, 255, 255, 255);
const gp::Color WhiteWarm(255, 255, 251, 246);
}  // namespace Col

RECT RectXYWH(int x, int y, int w, int h) { return RECT{x, y, x + w, y + h}; }

gp::RectF ToRectF(const RECT& r) {
    return gp::RectF(static_cast<float>(r.left), static_cast<float>(r.top),
                     static_cast<float>(r.right - r.left), static_cast<float>(r.bottom - r.top));
}

void FillRectColor(gp::Graphics& g, const gp::Color& color, const RECT& r) {
    gp::SolidBrush brush(color);
    g.FillRectangle(&brush, static_cast<INT>(r.left), static_cast<INT>(r.top),
                    static_cast<INT>(r.right - r.left), static_cast<INT>(r.bottom - r.top));
}

void AddRoundPath(gp::GraphicsPath& path, const gp::RectF& r, float radius) {
    const float rr = max(0.0f, min(radius, min(r.Width, r.Height) / 2.0f));
    if (rr <= 0.0f) {
        path.AddRectangle(r);
        return;
    }
    const float d = rr * 2.0f;
    const float x = r.X;
    const float y = r.Y;
    const float w = r.Width;
    const float h = r.Height;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void FillRounded(gp::Graphics& g, const gp::Color& color, const gp::RectF& r, float radius) {
    if (r.Width <= 0.0f || r.Height <= 0.0f) return;
    if (radius <= 0.0f) {
        gp::SolidBrush brush(color);
        g.FillRectangle(&brush, r);
        return;
    }
    gp::GraphicsPath path;
    AddRoundPath(path, r, radius);
    gp::SolidBrush brush(color);
    g.FillPath(&brush, &path);
}

void DrawRounded(gp::Graphics& g, const gp::Color& color, const gp::RectF& r, float radius,
                 float width) {
    if (r.Width <= 0.0f || r.Height <= 0.0f) return;
    gp::GraphicsPath path;
    AddRoundPath(path, r, radius);
    gp::Pen pen(color, width);
    g.DrawPath(&pen, &path);
}

void FillCircle(gp::Graphics& g, const gp::Color& color, float cx, float cy, float r) {
    gp::SolidBrush brush(color);
    g.FillEllipse(&brush, cx - r, cy - r, r * 2.0f, r * 2.0f);
}

void DrawLabel(gp::Graphics& g, std::wstring_view text, const gp::Font& font,
               const gp::Color& color, const gp::RectF& rect,
               gp::StringAlignment align = gp::StringAlignmentNear,
               gp::StringAlignment lineAlign = gp::StringAlignmentCenter, bool ellipsis = true) {
    if (text.empty() || rect.Width <= 0.0f) return;
    gp::StringFormat format(gp::StringFormat::GenericTypographic());
    format.SetAlignment(align);
    format.SetLineAlignment(lineAlign);
    format.SetTrimming(ellipsis ? gp::StringTrimmingEllipsisCharacter : gp::StringTrimmingNone);
    format.SetFormatFlags(format.GetFormatFlags() | gp::StringFormatFlagsNoWrap);
    gp::SolidBrush brush(color);
    g.DrawString(text.data(), static_cast<INT>(text.size()), &font, rect, &format, &brush);
}

std::wstring GetControlText(HWND control) {
    const int length = GetWindowTextLengthW(control);
    if (length <= 0) return {};
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    const int copied = GetWindowTextW(control, text.data(), length + 1);
    text.resize(copied > 0 ? static_cast<size_t>(copied) : 0);
    return text;
}

BOOL AdjustWindowForDpi(RECT* rect, DWORD style, BOOL menu, DWORD exStyle, UINT dpi) {
    using Fn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    static Fn fn = []() -> Fn {
        HMODULE user32 = GetModuleHandleW(L"user32.dll");
        return user32 ? reinterpret_cast<Fn>(GetProcAddress(user32, "AdjustWindowRectExForDpi"))
                      : nullptr;
    }();
    if (fn) return fn(rect, style, menu, exStyle, dpi);
    return AdjustWindowRectEx(rect, style, menu, exStyle);
}

struct Fonts {
    std::unique_ptr<gp::FontFamily> family;
    std::unique_ptr<gp::Font> title;
    std::unique_ptr<gp::Font> subtitle;
    std::unique_ptr<gp::Font> section;
    std::unique_ptr<gp::Font> body;
    std::unique_ptr<gp::Font> bodyBold;
    std::unique_ptr<gp::Font> smallText;
    std::unique_ptr<gp::Font> button;
    std::unique_ptr<gp::Font> rhythm;
    std::unique_ptr<gp::Font> rhythmBold;
    std::unique_ptr<gp::Font> listName;
    std::unique_ptr<gp::Font> listMeta;
};

struct StatusView {
    std::wstring text;
    gp::Color dot;
};

bool IsPureModifierKey(DWORD vk) {
    return vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_SHIFT ||
           vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_MENU || vk == VK_LMENU ||
           vk == VK_RMENU || vk == VK_LWIN || vk == VK_RWIN;
}

// 小键盘数字键在 NumLock 关闭时，Windows 会把它们的虚拟键码换成编辑/方向键
// （Num1 -> End、Num2 -> ↓ …）。录制热键时 NumLock 开、触发时 NumLock 关（或反过来），
// 键码就对不上，表现为“热键时灵时不灵 / 设置后不生效”。这里给出双向别名。
uint32_t NumpadAliasOf(uint32_t vk) {
    switch (vk) {
        case VK_NUMPAD0: return VK_INSERT;
        case VK_NUMPAD1: return VK_END;
        case VK_NUMPAD2: return VK_DOWN;
        case VK_NUMPAD3: return VK_NEXT;
        case VK_NUMPAD4: return VK_LEFT;
        case VK_NUMPAD5: return VK_CLEAR;
        case VK_NUMPAD6: return VK_RIGHT;
        case VK_NUMPAD7: return VK_HOME;
        case VK_NUMPAD8: return VK_UP;
        case VK_NUMPAD9: return VK_PRIOR;
        case VK_DECIMAL: return VK_DELETE;
        case VK_INSERT: return VK_NUMPAD0;
        case VK_END: return VK_NUMPAD1;
        case VK_DOWN: return VK_NUMPAD2;
        case VK_NEXT: return VK_NUMPAD3;
        case VK_LEFT: return VK_NUMPAD4;
        case VK_CLEAR: return VK_NUMPAD5;
        case VK_RIGHT: return VK_NUMPAD6;
        case VK_HOME: return VK_NUMPAD7;
        case VK_UP: return VK_NUMPAD8;
        case VK_PRIOR: return VK_NUMPAD9;
        case VK_DELETE: return VK_DECIMAL;
        default: return 0;
    }
}

// 物理按键是否就是热键主键：键码直接相等；或键码是 NumLock 别名、且这次按键不是
// 扩展键（主键盘的 End/方向键带 LLKHF_EXTENDED，小键盘不带），避免误触主键盘。
bool KeyMatchesHotkey(DWORD vk, const KBDLLHOOKSTRUCT* info, uint32_t hotkeyVk) {
    if (vk == hotkeyVk) return true;
    if (vk == 0) return false;
    const uint32_t alias = NumpadAliasOf(hotkeyVk);
    if (alias == 0 || vk != alias) return false;
    return info == nullptr || (info->flags & LLKHF_EXTENDED) == 0;
}

uint32_t ModifiersFromHeldKeys(const std::array<bool, 256>& held) {
    uint32_t mods = 0;
    if (held[VK_LCONTROL] || held[VK_RCONTROL]) mods |= kTriggerModCtrl;
    if (held[VK_LMENU] || held[VK_RMENU]) mods |= kTriggerModAlt;
    if (held[VK_LSHIFT] || held[VK_RSHIFT]) mods |= kTriggerModShift;
    return mods;
}

// 语音热键专用：rightAlt 为 true 时只认右 Alt（不计左 Alt），其余修饰键左右都认。
uint32_t VoiceModifiersFromHeldKeys(const std::array<bool, 256>& held,
                                    const VoiceHotkey& hotkey) {
    uint32_t mods = 0;
    if (held[VK_LCONTROL] || held[VK_RCONTROL]) mods |= kTriggerModCtrl;
    if (hotkey.rightAlt) {
        if (held[VK_RMENU]) mods |= kTriggerModAlt;
    } else if (held[VK_LMENU] || held[VK_RMENU]) {
        mods |= kTriggerModAlt;
    }
    if (held[VK_LSHIFT] || held[VK_RSHIFT]) mods |= kTriggerModShift;
    return mods;
}

// 语音热键匹配用的修饰键状态：直接问系统“此刻哪些键是按下的”，而不是依赖钩子
// 自己维护的 heldKeys_。低级钩子可能漏收按键事件（例如程序未以管理员运行时收不到
// 提权窗口上的按键、注入的键盘事件、或某次钩子超时），一旦 heldKeys_ 漏了一次
// 按下/松开，就会永久错位，表现正是“只有默认组合有效、自定义热键不响应”。
uint32_t VoiceModifiersFromSystem(const VoiceHotkey& hotkey) {
    uint32_t mods = 0;
    // 除了 L/R 具体键，也查 VK_CONTROL/VK_SHIFT/VK_MENU 通用码：某些驱动、远程桌面
    // 或输入法注入只在通用码上体现按键状态；漏掉它们会导致带修饰键的自定义热键失灵。
    const bool ctrl = (GetAsyncKeyState(VK_LCONTROL) & 0x8000) ||
                      (GetAsyncKeyState(VK_RCONTROL) & 0x8000) ||
                      (GetAsyncKeyState(VK_CONTROL) & 0x8000);
    if (ctrl) mods |= kTriggerModCtrl;
    const bool leftAlt = (GetAsyncKeyState(VK_LMENU) & 0x8000) ||
                         (GetAsyncKeyState(VK_MENU) & 0x8000);
    const bool rightAlt = (GetAsyncKeyState(VK_RMENU) & 0x8000) != 0;
    if (hotkey.rightAlt) {
        if (rightAlt) mods |= kTriggerModAlt;
    } else if (leftAlt || rightAlt) {
        mods |= kTriggerModAlt;
    }
    const bool shift = (GetAsyncKeyState(VK_LSHIFT) & 0x8000) ||
                       (GetAsyncKeyState(VK_RSHIFT) & 0x8000) ||
                       (GetAsyncKeyState(VK_SHIFT) & 0x8000);
    if (shift) mods |= kTriggerModShift;
    return mods;
}

// 直接向系统查询当前按下的修饰键（Ctrl / Alt / Shift）。
uint32_t ModifiersFromSystem() {
    uint32_t mods = 0;
    if ((GetAsyncKeyState(VK_LCONTROL) & 0x8000) || (GetAsyncKeyState(VK_RCONTROL) & 0x8000) ||
        (GetAsyncKeyState(VK_CONTROL) & 0x8000)) {
        mods |= kTriggerModCtrl;
    }
    if ((GetAsyncKeyState(VK_LMENU) & 0x8000) || (GetAsyncKeyState(VK_RMENU) & 0x8000) ||
        (GetAsyncKeyState(VK_MENU) & 0x8000)) {
        mods |= kTriggerModAlt;
    }
    if ((GetAsyncKeyState(VK_LSHIFT) & 0x8000) || (GetAsyncKeyState(VK_RSHIFT) & 0x8000) ||
        (GetAsyncKeyState(VK_SHIFT) & 0x8000)) {
        mods |= kTriggerModShift;
    }
    return mods;
}

// 语音宏热键显示文本：Ctrl + Alt + 空格（rightAlt 时写“右 Alt”）。
// text 是否是从整句 seen 的某个词边界（拉丁词前有空格 / 中日韩字符从开头或紧接标点）开始的
// 后缀。引擎在句子中间切段时 [finished: 1] 会只给出后半句，用这个判断来识别。
bool IsWholeWordSuffix(std::wstring_view seen, std::wstring_view text) {
    if (text.empty() || text.size() >= seen.size()) return false;
    const size_t pos = seen.find(text);
    if (pos == std::wstring_view::npos) return false;
    if (pos == 0) return true;
    const wchar_t prev = seen[pos - 1];
    const wchar_t first = text[0];
    // 英文单词：必须在前一个字符是空白或标点时才认为是新句子开始。
    if ((first >= L'A' && first <= L'Z') || (first >= L'a' && first <= L'z')) {
        return prev == L' ' || prev == L',' || prev == L'.' || prev == L';' || prev == L'!';
    }
    return true;
}

std::wstring VoiceHotkeyDisplay(const VoiceHotkey& h, std::wstring_view keyName) {
    std::wstring text;
    if (h.modifiers & kTriggerModCtrl) text += L"Ctrl + ";
    if (h.modifiers & kTriggerModAlt) text += h.rightAlt ? L"右 Alt + " : L"Alt + ";
    if (h.modifiers & kTriggerModShift) text += L"Shift + ";
    text += keyName;
    return text;
}

class App {
public:
    App(HINSTANCE instance, std::wstring dataDir);
    ~App();

    bool Create();
    int Run(int nCmdShow);

private:
    enum class NoticeKind { None, Info, Success, Warning, Error };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK VoiceHudProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK TranscriptProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK MouseHookProc(int code, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK KeyboardHookProc(int code, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK HoverSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                              UINT_PTR id, DWORD_PTR ref);
    static LRESULT CALLBACK ContentEditSubclass(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                                UINT_PTR id, DWORD_PTR ref);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    int S(int dip) const { return MulDiv(dip, static_cast<int>(dpi_), 96); }
    Macro* ActiveMacro();
    const Macro* ActiveMacro() const;
    bool ActiveValid() const;

    void CreateGdiObjects();
    void DestroyGdiObjects();
    void CreateFonts();
    void CreateGdiFonts();
    void ApplyFontsToChildren();
    bool CreateControls();
    void ApplyDwmStyle();

    void LayoutChildren();
    void LoadInitialSettings();
    void RefreshMacroList();
    void LoadMacroIntoUi();
    void UpdateToggleButton();
    void UpdateArmed();
    void UpdateTitle();
    void UpdateTrayTip();
    void InvalidateFooter();

    void OnPaint();
    void PaintScene(gp::Graphics& g, int width, int height);
    void DrawLogo(gp::Graphics& g, const gp::RectF& rect);
    void OnDrawItem(const DRAWITEMSTRUCT* item);
    void DrawMacroItem(gp::Graphics& g, const DRAWITEMSTRUCT& item, const RECT& r);
    void PaintContentHint(HWND edit);
    StatusView ComputeStatus() const;

    void OnCommand(int id, int code, HWND control);
    void OnNameChanged();
    void OnNameKillFocus();
    void OnContentChanged();
    void OnMacroSelection();
    void OnAddMacro();
    void OnAddVoiceMacro();
    void StartVoiceHotkeyCapture();
    void OnVoiceHotkeyCaptured();
    void OnDeleteMacro();
    void OnRhythm(int id);
    void MarkDirty();
    void SetEnabled(bool enabled);
    void OnHookTrigger(HWND hookTarget);
    bool ActivateTargetWindow(HWND target);
    void StartTyping(std::wstring text, HWND targetForeground);
    void OnTypingDone();

    // 语音宏（豆包输入法自带 SAMI 流式识别引擎）
    void StartVoiceRecording();
    void StopVoiceRecording(bool recognize);
    void CancelVoiceRecording();
    void OnVoiceRecognized();
    void OnVoiceInterim();
    void OnVoiceCancel();
    static void VoicePcmCallback(void* user, const unsigned char* pcm, size_t bytes);
    static void VoiceInterimCallback(void* user, const std::wstring& text);
    static void VoiceSnapshotCallback(void* user, const StreamSnapshot& snapshot);
    void OnVoiceHudPaint();
    void PositionVoiceHud();
    void SendTranslation(const std::wstring& source);
    void FlushPendingTranslation(bool force);
    void ResetTranslationState();
    // 识别记录（SQLite，每分钟一条）
    void SaveRecordSnapshot(const std::wstring& fullText, bool force);
    void UpdateTranscriptTitle();
    void OnOllamaSettingsButton();
    static LRESULT CALLBACK OllamaDialogProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void OnRecordsButton();
    void OpenRecordsWindow();
    void CloseRecordsWindow();
    void RefreshRecordsList();
    void ExportRecords(bool asJson);
    void DeleteSelectedRecords();
    void ClearAllRecords();
    void SetRecordsStatus(const std::wstring& text);
    std::vector<RecordRow> SelectedRecords() const;
    void DrawRecordItem(gp::Graphics& g, const DRAWITEMSTRUCT& item, const RECT& r);
    static LRESULT CALLBACK RecordsProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void UpdateVoiceHud();
    void DestroyVoiceHud();
    void ApplyVoicePanelVisibility();
    void LoadVoicePanelFromMacro();
    void LoadH5ControlsFromSettings();
    void OnVoiceMaxSecondsChanged();
    void OnMicSelectionChanged();
    void OnStartListenClicked();
    void StartListenMode();
    void OnTranscriptButton();
    void OpenTranscriptWindow();
    void CloseTranscriptWindow();
    void DestroyTranscriptWindow();
    void UpdateTranscriptWindow(const std::wstring& fullText);
    void ApplyH5Server(bool showErrors);
    void PushH5State();
    void RequestTranslation(const std::wstring& stableText, bool force);
    void OnTranslateDone();
    void OnTrackTimer();
    void ContinueListenAfterRound();
    HWND FindExternalTargetWindow() const;
    bool IsOwnWindow(HWND w) const;
    std::wstring WindowTitleOf(HWND w) const;
    void UpdateH5Controls();
    bool VoiceHotkeyTaken(const VoiceHotkey& hotkey, size_t ignoreMacro) const;
    std::wstring VoiceHotkeyText(const VoiceHotkey& hotkey) const;
    std::wstring MacroListMeta(const Macro& m) const;
    std::wstring TriggerText() const;
    std::wstring KeyDisplayName(uint32_t vk) const;
    void UpdateTriggerButton();
    void StartTriggerCapture();
    void CancelTriggerCapture();
    void OnTriggerCaptured();
    void OnResetTrigger();
    void RefreshTriggerChrome();
    bool SaveInternal(bool showErrors);
    bool TrySaveIfDirty(bool showErrors);
    void OnCloseRequest();
    void OnHideButton();
    void OnDestroy();
    void OnDpiChanged(WPARAM wp, LPARAM lp);

    void SetNotice(NoticeKind kind, std::wstring text, UINT timeoutMs);
    void ClearNotice();
    void ShowStartupWarning();

    bool IsOwnInputContext(POINT pt) const;
    bool IsOwnForeground() const;
    void InstallHooks();
    void AddTrayIcon();
    void RemoveTrayIcon();
    void ShowBalloon(const wchar_t* title, const wchar_t* text);
    void ShowTrayMenu();
    void ShowMainWindow();
    void HideToTray();

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    std::wstring dataDir_;
    std::wstring settingsPath_;
    UINT dpi_ = 96;
    UINT taskbarCreatedMsg_ = 0;
    bool controlsCreated_ = false;

    HBRUSH fieldBrush_ = nullptr;
    HBRUSH surfaceBrush_ = nullptr;
    HFONT fontName_ = nullptr;
    HFONT fontContent_ = nullptr;
    HFONT fontHint_ = nullptr;
    std::unique_ptr<Fonts> fonts_;

    HHOOK mouseHook_ = nullptr;
    HHOOK keyboardHook_ = nullptr;
    bool hookFailed_ = false;
    DWORD hookError_ = 0;
    HICON iconBig_ = nullptr;
    HICON iconSmall_ = nullptr;
    HACCEL accelerator_ = nullptr;

    Settings settings_;
    bool loadingUi_ = false;
    bool dirty_ = false;

    std::atomic<bool> enabledAtomic_{true};
    std::atomic<bool> armed_{false};
    std::atomic<bool> typing_{false};
    std::atomic<bool> typingCancel_{false};
    std::thread typingThread_;
    std::mutex resultMutex_;
    TypingResult pendingResult_;
    bool swallowingUp_ = false;
    DWORD swallowingKeyUp_ = 0;
    DWORD swallowingVoiceKeyUp_ = 0;
    bool voiceKeyHeld_ = false;
    DWORD voiceKeyVk_ = 0;
    DWORD voiceKeyScan_ = 0;      // 热键主键按下时的扫描码（松开时按物理键匹配）
    bool voiceKeyExtended_ = false;

    // 语音宏录制 / 流式识别状态。钩子与消息都在 UI 线程，工作线程只通过 atomic + 消息回传。
    PcmRecorder voiceRecorder_;
    std::unique_ptr<DoubaoStream> voiceStream_;
    std::thread voiceThread_;
    std::atomic<bool> voiceBusy_{false};
    std::atomic<bool> voiceCancel_{false};
    bool voiceRecording_ = false;
    bool voiceStopping_ = false;  // 已松开热键、正在等引擎收尾（此时仍算录音中）
    bool voiceListening_ = false; // 「开始监听」连续监听中（再点一次停止；Esc 也可停止）
    bool voiceListenStopPending_ = false;  // 连续监听里已停止喂送，等引擎给出最终结果
    bool voiceAutoRestart_ = false;        // 本次停止是自动重启会话（云端结束/引擎退出/5 分钟上限），不是用户点的
    bool voiceListenStopOnKeyUp_ = false;  // 连续监听中按了语音热键：按住继续、松开停止；
                                           // 但若是按语音热键启动的连续监听，松键不应立刻停
    bool voiceStartedByHotkeyHold_ = false;  // 本次连续监听是否由按住热键启动（松键不立即停止）
    std::wstring lastExternalTitle_;         // 最近一次外部窗口标题（用于“开始监听”时提示目标）
    HWND voiceTarget_ = nullptr;
    int voiceMacroIndex_ = -1;
    ULONGLONG voiceStartTick_ = 0;
    std::mutex voiceMutex_;
    std::wstring voiceResultText_;
    std::wstring voiceResultError_;
    std::wstring voiceInterimText_;   // 引擎最新累计文本（results[0]）
    std::wstring voiceStableText_;    // 已定稿前缀（不再被引擎改写）
    bool voiceInterimDirty_ = false;
    std::atomic<bool> voiceInterimPosted_{false};  // kMsgVoiceInterim 是否已在消息队列中（合并刷新）
    unsigned long long voiceLastSentAudioMs_ = 0;  // 听写期间用于静音判定
    // 实时字幕小窗（只在录音/识别期间显示）。
    HWND voiceHud_ = nullptr;
    bool voiceHudShown_ = false;
    std::wstring voiceHudText_;
    // 实时转录窗口（独立顶层窗口，用户可随时手动修改文本）。
    HWND transcriptWnd_ = nullptr;
    HWND transcriptEdit_ = nullptr;
    std::wstring transcriptBase_;   // 程序上次写入文本框的文本（引擎累计显示文本）
    std::wstring transcriptOurs_;   // 最近一次合并后的文本
    // 标题栏统计：字数 = 当前累积文本的字符数；速度 = 字数 / 累计说话时长（个/秒）。
    ULONGLONG transcriptStartTick_ = 0;  // 本次开始监听/录音的时刻（0 = 未在计时）
    ULONGLONG transcriptSpokenMs_ = 0;   // 之前各轮已说完的时长
    ULONGLONG transcriptTitleTick_ = 0;  // 上次刷新标题的时刻（限频，避免频繁重绘标题栏）
    size_t transcriptTitleChars_ = 0;    // 上次显示在标题里的字数
    double transcriptTitleRate_ = 0.0;   // 上次显示在标题里的速度
    // 一次监听 = 一个引擎会话（真实引擎会一直累积输出到停止监听）；
    // 再次开始监听时把上次已识别的文本作为前缀接上（转录窗口里已有的内容不被清空）。
    std::wstring voiceSessionPrefix_;  // 本轮引擎会话开始前的累计文本
    std::wstring hudText_;             // HUD 显示用：前缀 + 本轮实时文本
    std::wstring fullRoundSeen_;       // 本轮实时帧里出现过的最大累计文本（防 [finished: 1] 只给后半句）
    // 输出到 H5 的本地字幕服务与 Ollama 翻译。
    H5Server h5Server_;
    H5State h5State_;
    std::thread translateThread_;
    std::atomic<bool> translateCancel_{false};
    bool translateRunning_ = false;
    std::wstring translateRequestText_;
    std::wstring translateRequestStable_;
    std::wstring translateLastStable_;   // 最近一次要求翻译的原文
    std::wstring translateLastSource_;   // 最近一次真正发出去的原文
    std::wstring translateLastNorm_;     // 上次原文去掉标点/空白后的样子（只有标点差异不算变化）
    std::wstring translatePendingSource_; // 还没送去翻译的候选原文
    ULONGLONG translatePendingTick_ = 0;  // 候选原文最近一次变化的时刻
    std::wstring translateResult_;
    std::wstring translateError_;
    std::wstring pendingTranslateResult_;
    std::wstring pendingTranslateSource_;
    std::wstring pendingTranslateError_;
    bool pendingTranslateOk_ = false;
    int translateGeneration_ = 0;
    bool translateEnabled_ = false;
    int translateTick_ = 0;  // 翻译轮询（在 kTimerTrackForeground 中检查 OnTranslateDone）
    bool voiceHotkeyCapturing_ = false;
    bool voiceHotkeyCaptureQueued_ = false;
    std::vector<MicDeviceInfo> micDevices_;
    bool loadingVoiceUi_ = false;
    HWND startListenBtn_ = nullptr;
    HWND transcriptBtn_ = nullptr;
    HWND h5Check_ = nullptr;
    HWND h5PortEdit_ = nullptr;
    HWND h5TranslateCheck_ = nullptr;
    HWND hudCheck_ = nullptr;
    HWND recordsBtn_ = nullptr;
    HWND ollamaBtn_ = nullptr;
    RECT rcOllamaBtn_{};
    RECT rcHudCheck_{};
    RECT rcRecordsBtn_{};
    // 识别记录：<数据目录>\records.db，每分钟一条（北京时间）。
    RecordStore recordStore_;
    MinuteSplitter recordSplitter_;          // 把累计全文切成每分钟新增的内容
    std::wstring recordDbPath_;
    ULONGLONG recordLastSaveTick_ = 0;
    std::wstring recordLastSaved_;
    HWND recordsWnd_ = nullptr;
    HWND recordsList_ = nullptr;
    HWND recordsWithTimeCheck_ = nullptr;
    HWND recordsStatus_ = nullptr;
    std::vector<RecordRow> recordsRows_;   // 当前列表里的记录（与列表框行号一一对应）
    bool loadingH5Ui_ = false;
    bool h5TranslateActive_ = false;  // 当前 H5 是否在翻译（翻译复选框 && H5 开启）
    unsigned long long translateRequestSerial_ = 0;  // 每次发起翻译自增，防过期结果覆盖

    // Trigger-key capture. Low-level hooks run on this UI thread, so plain fields are safe.
    bool recordingTrigger_ = false;
    bool triggerCaptureQueued_ = false;
    bool pendingCaptureCanceled_ = false;
    TriggerType pendingCaptureType_ = TriggerType::MouseMiddle;
    uint32_t pendingCaptureModifiers_ = 0;
    uint32_t pendingCaptureKey_ = 0;
    bool pendingVoiceCaptureCanceled_ = false;
    uint32_t pendingVoiceCaptureMods_ = 0;
    uint32_t pendingVoiceCaptureKey_ = 0;
    bool pendingVoiceCaptureRightAlt_ = false;
    std::array<bool, 256> heldKeys_{};  // modifier keys observed by the keyboard hook

    bool trayAdded_ = false;
    bool trayBalloonShown_ = false;
    std::set<UINT_PTR> hoverButtons_;

    std::wstring notice_;
    NoticeKind noticeKind_ = NoticeKind::None;
    std::wstring startupWarning_;

    // Child controls.
    HWND toggleBtn_ = nullptr;
    HWND macroList_ = nullptr;
    HWND addBtn_ = nullptr;
    HWND deleteBtn_ = nullptr;
    HWND nameEdit_ = nullptr;
    HWND triggerBtn_ = nullptr;
    HWND resetTriggerBtn_ = nullptr;
    HWND contentEdit_ = nullptr;
    HWND rhythmBtn_[3] = {};
    HWND saveBtn_ = nullptr;
    HWND hideBtn_ = nullptr;
    HWND addVoiceBtn_ = nullptr;
    HWND voiceHotkeyBtn_ = nullptr;
    HWND micCombo_ = nullptr;
    HWND voiceMaxEdit_ = nullptr;  // 已不再创建：取消了最长录音时间限制（保留字段以免旧布局引用崩溃）

    // Layout rectangles (physical pixels, recomputed in LayoutChildren).
    RECT rcLogo_{};
    RECT rcToggle_{};
    RECT rcLeftCard_{};
    RECT rcRightCard_{};
    RECT rcList_{};
    RECT rcAdd_{};
    RECT rcAddVoice_{};
    RECT rcDelete_{};
    RECT rcNameBox_{};
    RECT rcContentLabel_{};
    RECT rcCount_{};
    RECT rcContentBox_{};
    RECT rcVoiceHotkey_{};
    RECT rcVoiceHotkeyLabel_{};
    RECT rcMicCombo_{};
    RECT rcMicLabel_{};
    RECT rcStartListen_{};
    RECT rcTranscript_{};
    RECT rcH5Check_{};
    RECT rcH5Port_{};
    RECT rcH5Translate_{};
    RECT rcH5Hint_{};
    RECT rcVoiceHint_{};
    RECT rcTrigger_{};
    RECT rcResetTrigger_{};
    RECT rcTriggerHint_{};
    bool triggerHintVisible_ = false;
    RECT rcOptions_{};
    RECT rcRhythm_[3] = {};
    RECT rcHint_{};
    bool hintVisible_ = false;
    RECT rcSave_{};
    RECT rcHide_{};
    RECT rcFooter_{};
};

App* g_app = nullptr;

}  // namespace

namespace {

App::App(HINSTANCE instance, std::wstring dataDir)
    : instance_(instance), dataDir_(std::move(dataDir)) {
    g_app = this;
}

App::~App() {
    if (hwnd_ != nullptr) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    if (typingThread_.joinable()) {
        typingCancel_.store(true, std::memory_order_release);
        typingThread_.join();
    }
    voiceCancel_.store(true, std::memory_order_release);
    voiceRecorder_.Cancel();
    if (voiceStream_) voiceStream_->Cancel();
    if (voiceThread_.joinable()) voiceThread_.join();
    translateCancel_.store(true, std::memory_order_release);
    if (translateThread_.joinable()) translateThread_.join();
    h5Server_.Stop();
    DestroyTranscriptWindow();
    DestroyVoiceHud();
    DestroyGdiObjects();
    fonts_.reset();
    if (accelerator_) {
        DestroyAcceleratorTable(accelerator_);
        accelerator_ = nullptr;
    }
    if (g_app == this) g_app = nullptr;
}

void App::CreateGdiObjects() {
    fieldBrush_ = CreateSolidBrush(RGB(246, 244, 239));
    surfaceBrush_ = CreateSolidBrush(RGB(255, 254, 251));
}

void App::DestroyGdiObjects() {
    if (fontName_) { DeleteObject(fontName_); fontName_ = nullptr; }
    if (fontContent_) { DeleteObject(fontContent_); fontContent_ = nullptr; }
    if (fontHint_) { DeleteObject(fontHint_); fontHint_ = nullptr; }
    if (fieldBrush_) { DeleteObject(fieldBrush_); fieldBrush_ = nullptr; }
    if (surfaceBrush_) { DeleteObject(surfaceBrush_); surfaceBrush_ = nullptr; }
}

void App::CreateFonts() {
    auto created = std::make_unique<Fonts>();
    created->family = std::make_unique<gp::FontFamily>(kUiFontFace);
    if (created->family->GetLastStatus() != gp::Ok) {
        created->family = std::make_unique<gp::FontFamily>(L"Microsoft YaHei");
    }
    if (created->family->GetLastStatus() != gp::Ok) {
        created->family = std::make_unique<gp::FontFamily>(L"Segoe UI");
    }
    auto make = [&](int px, INT style) {
        return std::make_unique<gp::Font>(created->family.get(), static_cast<gp::REAL>(S(px)),
                                          style, gp::UnitPixel);
    };
    created->title = make(24, gp::FontStyleBold);
    created->subtitle = make(14, gp::FontStyleRegular);
    created->section = make(17, gp::FontStyleBold);
    created->body = make(15, gp::FontStyleRegular);
    created->bodyBold = make(15, gp::FontStyleBold);
    created->smallText = make(13, gp::FontStyleRegular);
    created->button = make(14, gp::FontStyleBold);
    created->rhythm = make(14, gp::FontStyleRegular);
    created->rhythmBold = make(14, gp::FontStyleBold);
    created->listName = make(15, gp::FontStyleBold);
    created->listMeta = make(13, gp::FontStyleRegular);
    fonts_ = std::move(created);
}

void App::CreateGdiFonts() {
    if (fontName_) { DeleteObject(fontName_); fontName_ = nullptr; }
    if (fontContent_) { DeleteObject(fontContent_); fontContent_ = nullptr; }
    if (fontHint_) { DeleteObject(fontHint_); fontHint_ = nullptr; }
    fontName_ = CreateFontW(-S(15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            DEFAULT_PITCH | FF_DONTCARE, kUiFontFace);
    fontContent_ = CreateFontW(-S(16), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                               DEFAULT_PITCH | FF_DONTCARE, kUiFontFace);
    fontHint_ = CreateFontW(-S(15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            DEFAULT_PITCH | FF_DONTCARE, kUiFontFace);
}

void App::ApplyFontsToChildren() {
    if (nameEdit_) SendMessageW(nameEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(fontName_), TRUE);
    if (contentEdit_) {
        SendMessageW(contentEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(fontContent_), TRUE);
    }
    if (micCombo_) SendMessageW(micCombo_, WM_SETFONT, reinterpret_cast<WPARAM>(fontName_), TRUE);
    for (HWND check : {h5Check_, h5TranslateCheck_, hudCheck_}) {
        if (check) SendMessageW(check, WM_SETFONT, reinterpret_cast<WPARAM>(fontName_), TRUE);
    }
    if (h5PortEdit_) SendMessageW(h5PortEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(fontName_), TRUE);
}

bool App::Create() {
    if (dataDir_.empty()) dataDir_ = DefaultDataDir();
    settingsPath_ = SettingsPath(dataDir_);
    taskbarCreatedMsg_ = RegisterWindowMessageW(L"TaskbarCreated");
    CreateGdiObjects();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &App::WndProc;
    wc.hInstance = instance_;
    wc.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(IDI_APPICON));
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), 0));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;

    WNDCLASSEXW hudWc{};
    hudWc.cbSize = sizeof(hudWc);
    hudWc.style = CS_HREDRAW | CS_VREDRAW;
    hudWc.lpfnWndProc = &App::VoiceHudProc;
    hudWc.hInstance = instance_;
    hudWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    hudWc.lpszClassName = kVoiceHudClass;
    if (!RegisterClassExW(&hudWc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;

    WNDCLASSEXW twc{};
    twc.cbSize = sizeof(twc);
    twc.style = CS_HREDRAW | CS_VREDRAW;
    twc.lpfnWndProc = &App::TranscriptProc;
    twc.hInstance = instance_;
    twc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    twc.hbrBackground = CreateSolidBrush(RGB(246, 244, 239));
    twc.lpszClassName = kTranscriptClass;
    if (!RegisterClassExW(&twc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        DeleteObject(twc.hbrBackground);
        return false;
    }

    WNDCLASSEXW rwc{};
    rwc.cbSize = sizeof(rwc);
    rwc.style = CS_HREDRAW | CS_VREDRAW;
    rwc.lpfnWndProc = &App::RecordsProc;
    rwc.hInstance = instance_;
    rwc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    rwc.hbrBackground = CreateSolidBrush(RGB(246, 244, 239));
    rwc.lpszClassName = kRecordsClass;
    if (!RegisterClassExW(&rwc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        DeleteObject(rwc.hbrBackground);
        return false;
    }

    WNDCLASSEXW owc{};
    owc.cbSize = sizeof(owc);
    owc.style = CS_HREDRAW | CS_VREDRAW;
    owc.lpfnWndProc = &App::OllamaDialogProc;
    owc.hInstance = instance_;
    owc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    owc.hbrBackground = CreateSolidBrush(RGB(246, 244, 239));
    owc.lpszClassName = kOllamaDialogClass;
    if (!RegisterClassExW(&owc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        DeleteObject(owc.hbrBackground);
        return false;
    }

    dpi_ = GetDpiForSystem();
    if (dpi_ == 0) dpi_ = 96;
    const DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    const DWORD exStyle = WS_EX_APPWINDOW;
    RECT wr = RectXYWH(0, 0, MulDiv(940, static_cast<int>(dpi_), 96),
                       MulDiv(710, static_cast<int>(dpi_), 96));
    AdjustWindowForDpi(&wr, style, FALSE, exStyle, dpi_);
    const int ww = wr.right - wr.left;
    const int wh = wr.bottom - wr.top;
    POINT cursor{};
    GetCursorPos(&cursor);
    HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    int wx = 0;
    int wy = 0;
    if (GetMonitorInfoW(monitor, &mi)) {
        wx = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - ww) / 2;
        wy = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - wh) / 2;
    }

    hwnd_ = CreateWindowExW(exStyle, kWindowClass, kAppName, style, wx, wy, ww, wh, nullptr,
                            nullptr, instance_, this);
    if (!hwnd_) return false;
    const UINT actualDpi = GetDpiForWindow(hwnd_);
    if (actualDpi != 0) dpi_ = actualDpi;
    ApplyDwmStyle();

    iconBig_ = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
                                             GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON),
                                             0));
    iconSmall_ = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), 0));
    if (iconBig_) SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(iconBig_));
    if (iconSmall_) {
        SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(iconSmall_));
    }

    CreateFonts();
    CreateGdiFonts();
    micDevices_ = ListMicDevices();
    if (!CreateControls()) return false;

    // 识别记录库：<数据目录>\records.db。打不开不影响识别，只是不记录。
    std::error_code ec;
    std::filesystem::create_directories(dataDir_, ec);
    recordDbPath_ = (std::filesystem::path(dataDir_) / L"records.db").wstring();
    std::wstring recordError;
    if (!recordStore_.Open(recordDbPath_, &recordError)) {
        startupWarning_ = L"识别记录数据库无法打开，本次运行不会保存识别记录。\n\n" + recordError;
        recordDbPath_.clear();
    }

    ACCEL accel{};
    accel.fVirt = FVIRTKEY | FCONTROL;
    accel.key = 'S';
    accel.cmd = IDC_SAVE_BTN;
    accelerator_ = CreateAcceleratorTableW(&accel, 1);

    LoadInitialSettings();
    InstallHooks();
    AddTrayIcon();
    UpdateTitle();
    UpdateTrayTip();
    return true;
}

void App::ApplyDwmStyle() {
    const int corner = 2;  // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd_, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    const COLORREF caption = RGB(243, 241, 236);
    const COLORREF text = RGB(32, 30, 26);
    const COLORREF border = RGB(223, 218, 209);
    DwmSetWindowAttribute(hwnd_, DWMWA_CAPTION_COLOR, &caption, sizeof(caption));
    DwmSetWindowAttribute(hwnd_, DWMWA_TEXT_COLOR, &text, sizeof(text));
    DwmSetWindowAttribute(hwnd_, DWMWA_BORDER_COLOR, &border, sizeof(border));
}

bool App::CreateControls() {
    auto makeButton = [&](int id, const wchar_t* text) -> HWND {
        HWND button = CreateWindowExW(0, L"BUTTON", text,
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 10,
                                      10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                      instance_, nullptr);
        if (button) SetWindowSubclass(button, &App::HoverSubclassProc, static_cast<UINT_PTR>(id),
                                      reinterpret_cast<DWORD_PTR>(this));
        return button;
    };

    toggleBtn_ = makeButton(IDC_ENABLE_TOGGLE, L"已启用");
    macroList_ = CreateWindowExW(
        0, L"LISTBOX", nullptr,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_OWNERDRAWFIXED | LBS_NOTIFY |
            LBS_HASSTRINGS | LBS_NOINTEGRALHEIGHT,
        0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_MACRO_LIST)),
        instance_, nullptr);
    addBtn_ = makeButton(IDC_ADD_MACRO, L"新增文本宏");
    addVoiceBtn_ = makeButton(IDC_ADD_VOICE_MACRO, L"新增语音宏");
    deleteBtn_ = makeButton(IDC_DELETE_MACRO, L"删除");
    nameEdit_ = CreateWindowExW(
        0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | ES_LEFT, 0, 0, 10, 10,
        hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_NAME_EDIT)), instance_, nullptr);
    triggerBtn_ = makeButton(IDC_TRIGGER_BTN, L"鼠标中键");
    resetTriggerBtn_ = makeButton(IDC_TRIGGER_RESET, L"恢复默认");
    contentEdit_ = CreateWindowExW(
        0, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | ES_LEFT,
        0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CONTENT_EDIT)),
        instance_, nullptr);
    rhythmBtn_[0] = makeButton(IDC_RHYTHM_FAST, L"快速 3 ms");
    rhythmBtn_[1] = makeButton(IDC_RHYTHM_BALANCED, L"均衡 10 ms");
    rhythmBtn_[2] = makeButton(IDC_RHYTHM_STABLE, L"稳定 25 ms");
    saveBtn_ = makeButton(IDC_SAVE_BTN, L"保存设置");
    hideBtn_ = makeButton(IDC_HIDE_BTN, L"隐藏到托盘");
    voiceHotkeyBtn_ = makeButton(IDC_VOICE_HOTKEY_BTN, L"Ctrl + Alt + 空格");
    micCombo_ = CreateWindowExW(0, L"COMBOBOX", L"",
                                WS_CHILD | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST,
                                0, 0, 10, 10, hwnd_,
                                reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_MIC_COMBO)),
                                instance_, nullptr);
    // 麦克风下拉右侧：「开始监听」连续监听按钮、实时转录窗口按钮。
    startListenBtn_ = makeButton(IDC_START_LISTEN, L"开始监听");
    transcriptBtn_ = makeButton(IDC_TRANSCRIPT_BTN, L"实时转录");
    // 输出到 H5：复选框 + 端口输入框 + 翻译复选框。
    h5Check_ = CreateWindowExW(0, L"BUTTON", L"输出到 H5 字幕页",
                               WS_CHILD | WS_TABSTOP | BS_AUTOCHECKBOX, 0, 0, 10, 10, hwnd_,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_H5_ENABLE)),
                               instance_, nullptr);
    h5PortEdit_ = CreateWindowExW(0, L"EDIT", L"8765", WS_CHILD | WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL,
                                  0, 0, 10, 10, hwnd_,
                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_H5_PORT)),
                                  instance_, nullptr);
    h5TranslateCheck_ = CreateWindowExW(0, L"BUTTON", L"翻译（Ollama 双语）",
                                        WS_CHILD | WS_TABSTOP | BS_AUTOCHECKBOX, 0, 0, 10, 10, hwnd_,
                                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_H5_TRANSLATE)),
                                        instance_, nullptr);
    // 录音/监听期间是否显示屏幕右上角的实时字幕小窗。
    hudCheck_ = CreateWindowExW(0, L"BUTTON", L"显示右上角监听窗口",
                                WS_CHILD | WS_TABSTOP | BS_AUTOCHECKBOX, 0, 0, 10, 10, hwnd_,
                                reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_HUD_CHECK)),
                                instance_, nullptr);
    // 识别记录管理（SQLite，每分钟一条；可导出 TXT / JSON）。
    recordsBtn_ = makeButton(IDC_RECORDS_BTN, L"识别记录");
    // Ollama 翻译设置（地址 / 模型 / Key）。
    ollamaBtn_ = makeButton(IDC_OLLAMA_BTN, L"设置");

    if (!toggleBtn_ || !macroList_ || !addBtn_ || !addVoiceBtn_ || !deleteBtn_ || !nameEdit_ ||
        !triggerBtn_ || !resetTriggerBtn_ || !contentEdit_ || !rhythmBtn_[0] || !rhythmBtn_[1] ||
        !rhythmBtn_[2] || !saveBtn_ || !hideBtn_ || !voiceHotkeyBtn_ || !micCombo_ ||
        !startListenBtn_ || !transcriptBtn_ || !h5Check_ || !h5PortEdit_ || !h5TranslateCheck_ ||
        !hudCheck_ || !recordsBtn_ || !ollamaBtn_) {
        return false;
    }
    SendMessageW(h5PortEdit_, EM_SETLIMITTEXT, 5, 0);
    SendMessageW(nameEdit_, EM_SETLIMITTEXT, static_cast<WPARAM>(kMaxNameChars), 0);
    SendMessageW(nameEdit_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"例如：登录命令"));
    SendMessageW(contentEdit_, EM_SETLIMITTEXT, static_cast<WPARAM>(kMaxTextUnits), 0);
    SetWindowSubclass(contentEdit_, &App::ContentEditSubclass, 1,
                      reinterpret_cast<DWORD_PTR>(this));
    SendMessageW(macroList_, LB_SETITEMHEIGHT, 0, S(58));

    ApplyFontsToChildren();
    controlsCreated_ = true;
    LayoutChildren();
    LoadH5ControlsFromSettings();
    return true;
}

void App::LayoutChildren() {
    if (!controlsCreated_) return;
    RECT client{};
    GetClientRect(hwnd_, &client);
    const int W = client.right;
    const int H = client.bottom;
    if (W <= 0 || H <= 0) return;

    const int pad = S(28);
    const int gap = S(18);
    // 右侧语音面板需要的最小高度约 460（从卡片顶到底部按钮行）；
    // 窗口最小高度 680，因此 H - 88 已足够；保留 max 兜底小屏。
    const int leftW = S(244);
    const int cardTop = S(104);
    // 右侧语音面板到最底一行提示约 cardTop+364dip；窗口最小 680 时 cardBottom=592、
    // 触发键行从 H-88-58-12-34=488 开始，语音面板底部（≈468）仍在其上方。
    const int cardBottom = max(cardTop + S(300), H - S(88));

    rcLogo_ = RectXYWH(pad, S(22), S(44), S(44));
    rcToggle_ = RectXYWH(W - pad - S(132), S(26), S(132), S(40));
    rcLeftCard_ = RectXYWH(pad, cardTop, leftW, cardBottom - cardTop);
    const int rightX = pad + leftW + gap;
    const int rightW = max(S(480), W - pad - rightX);
    rcRightCard_ = RectXYWH(rightX, cardTop, rightW, cardBottom - cardTop);

    // Left column: list + add text / add voice / delete.
    const int smallBtnH = S(34);
    rcDelete_ = RectXYWH(pad + S(14), cardBottom - S(14) - smallBtnH, leftW - S(28), smallBtnH);
    const int addY = rcDelete_.top - S(6) - smallBtnH;
    const int halfW = (leftW - S(28) - S(6)) / 2;
    rcAdd_ = RectXYWH(pad + S(14), addY, halfW, smallBtnH);
    rcAddVoice_ = RectXYWH(rcAdd_.right + S(6), addY, halfW, smallBtnH);
    rcList_ = RECT{pad + S(10), cardTop + S(56), pad + leftW - S(10), addY - S(10)};

    // Right column: editor.
    const int rx = rightX + S(24);
    const int rr = rightX + rightW - S(24);
    rcNameBox_ = RECT{rx, cardTop + S(80), rr, cardTop + S(116)};
    rcContentLabel_ = RectXYWH(rx, cardTop + S(136), S(120), S(22));
    rcCount_ = RectXYWH(rr - S(110), cardTop + S(136), S(110), S(22));

    const int optionsY = cardBottom - S(58);
    const int optionsH = S(34);
    const int triggerY = optionsY - S(12) - optionsH;
    rcContentBox_ = RECT{rx, cardTop + S(164), rr, triggerY - S(16)};
    // 窗口最小高度 680 时 cardBottom = 592（dip），触发键行 triggerY = 488；
    // 语音面板底部提示约在 cardTop+364 = 468，位于触发键行上方，不重叠。
    rcOptions_ = RectXYWH(rx, optionsY, rr - rx, optionsH);
    int rhythmX = rx + S(64) + S(14);
    const int rhythmW[3] = {S(96), S(108), S(108)};
    for (int i = 0; i < 3; ++i) {
        rcRhythm_[i] = RectXYWH(rhythmX, optionsY, rhythmW[i], optionsH);
        rhythmX += rhythmW[i] + S(6);
    }
    rcHint_ = RECT{rhythmX + S(6), optionsY, rr, optionsY + optionsH};
    hintVisible_ = (rcHint_.right - rcHint_.left) >= S(110);

    // 语音宏专属面板（与文本内容框占用同一块右侧区域，按宏类型切换显示）。
    // 已去掉“最长录音秒数”输入框：按住说话松开即止，连续监听时一直识别到手动停止。
    // 竖直排布从“语音识别”标题（cardTop+136..158）下方开始，逐行留 4–8dip 间距，
    // 在窗口最小高度 680 时整块面板仍位于触发键行上方，不会与标题或底部按钮重叠。
    rcVoiceHotkeyLabel_ = RectXYWH(rx, cardTop + S(162), min(rr - rx, S(420)), S(20));
    rcVoiceHotkey_ = RectXYWH(rx, cardTop + S(186), min(rr - rx, S(360)), S(36));
    rcMicLabel_ = RectXYWH(rx, cardTop + S(230), min(rr - rx, S(420)), S(20));
    const int micRowY = cardTop + S(254);
    const int micBtnW = S(96);
    const int micBtnGap = S(8);
    const int micRowW = rr - rx;
    const int micComboW = max(S(180), min(micRowW - S(24) - micBtnW * 2, S(330)));
    rcMicCombo_ = RectXYWH(rx, micRowY, micComboW, S(240));
    rcStartListen_ = RectXYWH(rcMicCombo_.right + S(12), micRowY, micBtnW, S(34));
    rcTranscript_ = RectXYWH(rcStartListen_.right + micBtnGap, micRowY, micBtnW, S(34));
    const int h5RowY = cardTop + S(296);
    rcH5Check_ = RectXYWH(rx, h5RowY, S(170), S(24));
    rcH5Port_ = RectXYWH(rcH5Check_.right + S(8), h5RowY, S(66), S(24));
    const int availW = rr - static_cast<int>(rcH5Port_.right) - S(8);
    const int translateW = min(S(200), max(S(120), availW));
    // 「翻译（Ollama 双语）」右侧留出「设置」按钮的位置。
    rcH5Translate_ = RectXYWH(rcH5Port_.right + S(8), h5RowY, translateW, S(24));
    rcOllamaBtn_ = RectXYWH(rcH5Translate_.right + S(6), h5RowY - S(2), S(56), S(28));
    rcH5Hint_ = RectXYWH(rx, h5RowY + S(28), rr - rx, S(18));
    rcHudCheck_ = RectXYWH(rx, h5RowY + S(48), min(rr - rx, S(200)), S(24));
    rcRecordsBtn_ = RectXYWH(rcHudCheck_.right + S(10), h5RowY + S(45), S(96), S(30));
    rcVoiceHint_ = RectXYWH(rx, h5RowY + S(74), rr - rx, S(18));

    // Trigger binding row sits between the editor and the rhythm selector.
    rcTrigger_ = RectXYWH(rx + S(64) + S(14), triggerY, S(210), optionsH);
    rcResetTrigger_ = RectXYWH(rcTrigger_.right + S(8), triggerY, S(92), optionsH);
    rcTriggerHint_ = RECT{rcResetTrigger_.right + S(10), triggerY, rr, triggerY + optionsH};
    triggerHintVisible_ = (rcTriggerHint_.right - rcTriggerHint_.left) >= S(110);

    // Footer.
    const int footerY = H - S(64);
    const int footerH = S(40);
    rcSave_ = RectXYWH(W - pad - S(126), footerY, S(126), footerH);
    rcHide_ = RectXYWH(rcSave_.left - S(10) - S(136), footerY, S(136), footerH);
    rcFooter_ = RECT{0, cardBottom, W, H};

    auto move = [](HWND w, const RECT& r) {
        if (w) MoveWindow(w, r.left, r.top, r.right - r.left, r.bottom - r.top, TRUE);
    };
    move(toggleBtn_, rcToggle_);
    move(macroList_, rcList_);
    move(addBtn_, rcAdd_);
    move(addVoiceBtn_, rcAddVoice_);
    move(deleteBtn_, rcDelete_);
    move(triggerBtn_, rcTrigger_);
    move(resetTriggerBtn_, rcResetTrigger_);
    move(rhythmBtn_[0], rcRhythm_[0]);
    move(rhythmBtn_[1], rcRhythm_[1]);
    move(rhythmBtn_[2], rcRhythm_[2]);
    move(saveBtn_, rcSave_);
    move(hideBtn_, rcHide_);
    move(voiceHotkeyBtn_, rcVoiceHotkey_);
    move(micCombo_, rcMicCombo_);
    move(startListenBtn_, rcStartListen_);
    move(transcriptBtn_, rcTranscript_);
    move(h5Check_, rcH5Check_);
    move(h5PortEdit_, rcH5Port_);
    move(h5TranslateCheck_, rcH5Translate_);
    move(ollamaBtn_, rcOllamaBtn_);
    move(hudCheck_, rcHudCheck_);
    move(recordsBtn_, rcRecordsBtn_);

    if (nameEdit_) {
        MoveWindow(nameEdit_, rcNameBox_.left + S(12), rcNameBox_.top + S(6),
                   (rcNameBox_.right - rcNameBox_.left) - S(24), (rcNameBox_.bottom - rcNameBox_.top) - S(12),
                   TRUE);
    }
    if (contentEdit_) {
        MoveWindow(contentEdit_, rcContentBox_.left + S(14), rcContentBox_.top + S(10),
                   (rcContentBox_.right - rcContentBox_.left) - S(28),
                   (rcContentBox_.bottom - rcContentBox_.top) - S(20), TRUE);
    }
    if (macroList_) SendMessageW(macroList_, LB_SETITEMHEIGHT, 0, S(58));
}

void App::UpdateTitle() {
    if (!hwnd_) return;
    SetWindowTextW(hwnd_, dirty_ ? (std::wstring(kAppName) + L" · 未保存").c_str() : kAppName);
}

void App::InvalidateFooter() {
    if (!hwnd_) return;
    InvalidateRect(hwnd_, &rcFooter_, FALSE);
}

void App::ClearNotice() {
    if (hwnd_) KillTimer(hwnd_, kTimerNotice);
    notice_.clear();
    noticeKind_ = NoticeKind::None;
}

void App::SetNotice(NoticeKind kind, std::wstring text, UINT timeoutMs) {
    if (hwnd_) KillTimer(hwnd_, kTimerNotice);
    noticeKind_ = kind;
    notice_ = std::move(text);
    if (hwnd_ && timeoutMs > 0) SetTimer(hwnd_, kTimerNotice, timeoutMs, nullptr);
    InvalidateFooter();
}

bool App::ActiveValid() const {
    return settings_.activeIndex >= 0 &&
           static_cast<size_t>(settings_.activeIndex) < settings_.macros.size();
}

Macro* App::ActiveMacro() {
    return ActiveValid() ? &settings_.macros[static_cast<size_t>(settings_.activeIndex)] : nullptr;
}

const Macro* App::ActiveMacro() const {
    return ActiveValid() ? &settings_.macros[static_cast<size_t>(settings_.activeIndex)] : nullptr;
}

void App::LoadInitialSettings() {
    LoadOutcome outcome = LoadSettings(settingsPath_);
    if (outcome.loaded) {
        settings_ = std::move(outcome.settings);
        dirty_ = false;
    } else {
        settings_ = MakeDefaultSettings();
        dirty_ = false;
        if (!outcome.error.empty()) {
            startupWarning_ = L"读取配置失败：" + outcome.error +
                              L"\n\n已载入默认设置；原配置文件保留为 settings.json.bak。";
            std::wstring backup = settingsPath_ + L".bak";
            CopyFileW(settingsPath_.c_str(), backup.c_str(), FALSE);
        }
    }
    if (!ActiveValid()) settings_.activeIndex = 0;
    enabledAtomic_.store(settings_.enabled, std::memory_order_release);
    RefreshMacroList();
    LoadMacroIntoUi();
    UpdateToggleButton();
    UpdateTriggerButton();
    UpdateArmed();
    dirty_ = false;
    UpdateTitle();
    LoadH5ControlsFromSettings();
    ApplyH5Server(false);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void App::RefreshMacroList() {
    if (!macroList_) return;
    const int oldTop = static_cast<int>(SendMessageW(macroList_, LB_GETTOPINDEX, 0, 0));
    SendMessageW(macroList_, LB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < settings_.macros.size(); ++i) {
        const std::wstring& name = settings_.macros[i].name;
        const std::wstring label = name.empty() ? L"未命名宏" : name;
        SendMessageW(macroList_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        SendMessageW(macroList_, LB_SETITEMDATA, static_cast<WPARAM>(i), static_cast<LPARAM>(i));
    }
    const int active = static_cast<int>(settings_.activeIndex);
    SendMessageW(macroList_, LB_SETCURSEL, static_cast<WPARAM>(active), 0);
    int top = oldTop;
    if (active < top) top = active;
    const int itemH = max(1, S(58));
    const int page = max(1, static_cast<int>(rcList_.bottom - rcList_.top) / itemH);
    if (active >= top + page) top = active - page + 1;
    if (top < 0) top = 0;
    SendMessageW(macroList_, LB_SETTOPINDEX, static_cast<WPARAM>(top), 0);
    InvalidateRect(macroList_, nullptr, FALSE);
}

void App::LoadMacroIntoUi() {
    if (!nameEdit_ || !contentEdit_) return;
    loadingUi_ = true;
    if (const Macro* m = ActiveMacro()) {
        SetWindowTextW(nameEdit_, m->name.c_str());
        SetWindowTextW(contentEdit_, m->text.c_str());
        SendMessageW(contentEdit_, EM_SETSEL, static_cast<WPARAM>(-1), static_cast<LPARAM>(-1));
    } else {
        SetWindowTextW(nameEdit_, L"");
        SetWindowTextW(contentEdit_, L"");
    }
    loadingUi_ = false;
    LoadVoicePanelFromMacro();
    InvalidateRect(macroList_, nullptr, FALSE);
    InvalidateRect(hwnd_, nullptr, FALSE);
    InvalidateRect(nameEdit_, nullptr, TRUE);
    InvalidateRect(contentEdit_, nullptr, TRUE);
}

// 只在当前宏是语音宏时显示语音面板（热键、麦克风、最长录音时间），否则显示文本内容框。
void App::ApplyVoicePanelVisibility() {
    const Macro* m = ActiveMacro();
    const bool isVoice = m != nullptr && m->kind == MacroKind::Voice;
    if (contentEdit_) ShowWindow(contentEdit_, isVoice ? SW_HIDE : SW_SHOW);
    if (voiceHotkeyBtn_) ShowWindow(voiceHotkeyBtn_, isVoice ? SW_SHOW : SW_HIDE);
    if (micCombo_) ShowWindow(micCombo_, isVoice ? SW_SHOW : SW_HIDE);
    if (startListenBtn_) ShowWindow(startListenBtn_, isVoice ? SW_SHOW : SW_HIDE);
    if (transcriptBtn_) ShowWindow(transcriptBtn_, isVoice ? SW_SHOW : SW_HIDE);
    if (h5Check_) ShowWindow(h5Check_, isVoice ? SW_SHOW : SW_HIDE);
    if (h5PortEdit_) ShowWindow(h5PortEdit_, isVoice ? SW_SHOW : SW_HIDE);
    if (h5TranslateCheck_) ShowWindow(h5TranslateCheck_, isVoice ? SW_SHOW : SW_HIDE);
    if (hudCheck_) ShowWindow(hudCheck_, isVoice ? SW_SHOW : SW_HIDE);
    if (recordsBtn_) ShowWindow(recordsBtn_, isVoice ? SW_SHOW : SW_HIDE);
    if (ollamaBtn_) ShowWindow(ollamaBtn_, isVoice ? SW_SHOW : SW_HIDE);
}

void App::LoadVoicePanelFromMacro() {
    const Macro* m = ActiveMacro();
    const bool isVoice = m != nullptr && m->kind == MacroKind::Voice;
    ApplyVoicePanelVisibility();
    if (!isVoice) return;

    loadingVoiceUi_ = true;
    if (voiceHotkeyBtn_) {
        SetWindowTextW(voiceHotkeyBtn_,
                       voiceHotkeyCapturing_ ? L"请按下新热键…"
                                             : VoiceHotkeyText(m->voiceHotkey).c_str());
    }
    if (startListenBtn_) {
        SetWindowTextW(startListenBtn_, voiceListening_ ? L"停止监听" : L"开始监听");
        InvalidateRect(startListenBtn_, nullptr, TRUE);
    }
    if (micCombo_) {
        SendMessageW(micCombo_, CB_RESETCONTENT, 0, 0);
        micDevices_ = ListMicDevices();  // 每次切到语音宏时刷新（设备可能热插拔）
        const int defaultIndex = static_cast<int>(SendMessageW(
            micCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"系统默认麦克风")));
        SendMessageW(micCombo_, CB_SETITEMDATA, static_cast<WPARAM>(defaultIndex), 0u);
        int selected = 0;
        int items = 1;
        for (const MicDeviceInfo& d : micDevices_) {
            const int idx = static_cast<int>(SendMessageW(
                micCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(d.name.c_str())));
            if (idx < 0) continue;
            SendMessageW(micCombo_, CB_SETITEMDATA, static_cast<WPARAM>(idx),
                         static_cast<LPARAM>(idx));
            if (items == 1 && !m->micDevice.empty() && EqualsNoCase(d.name, m->micDevice)) {
                selected = items;
            }
            ++items;
        }
        // 存档里的设备当前不存在：仍展示占位项，避免误改。
        if (!m->micDevice.empty() && selected == 0) {
            const std::wstring missing = m->micDevice + L"（当前不可用）";
            const int idx = static_cast<int>(SendMessageW(
                micCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(missing.c_str())));
            if (idx >= 0) {
                SendMessageW(micCombo_, CB_SETITEMDATA, static_cast<WPARAM>(idx),
                             static_cast<LPARAM>(idx));
                selected = idx;
            }
        }
        SendMessageW(micCombo_, CB_SETCURSEL, static_cast<WPARAM>(selected), 0);
    }
    loadingVoiceUi_ = false;
}

void App::LoadH5ControlsFromSettings() {
    loadingH5Ui_ = true;
    if (h5Check_) SendMessageW(h5Check_, BM_SETCHECK,
                               settings_.voice.h5Enabled ? BST_CHECKED : BST_UNCHECKED, 0);
    if (h5TranslateCheck_) SendMessageW(h5TranslateCheck_, BM_SETCHECK,
                                        settings_.voice.h5Translate ? BST_CHECKED : BST_UNCHECKED, 0);
    if (hudCheck_) SendMessageW(hudCheck_, BM_SETCHECK,
                                settings_.voice.showHud ? BST_CHECKED : BST_UNCHECKED, 0);
    if (h5PortEdit_) {
        const std::wstring port = std::to_wstring(settings_.voice.h5Port);
        SetWindowTextW(h5PortEdit_, port.c_str());
    }
    loadingH5Ui_ = false;
    UpdateH5Controls();
}

void App::UpdateH5Controls() {
    const bool h5 = settings_.voice.h5Enabled;
    if (h5TranslateCheck_) EnableWindow(h5TranslateCheck_, h5 ? TRUE : FALSE);
    if (h5PortEdit_) EnableWindow(h5PortEdit_, h5 ? TRUE : FALSE);
    if (h5TranslateCheck_) InvalidateRect(h5TranslateCheck_, nullptr, TRUE);
    if (ollamaBtn_) InvalidateRect(ollamaBtn_, nullptr, TRUE);
    if (h5Check_) InvalidateRect(h5Check_, nullptr, TRUE);
}

void App::UpdateToggleButton() {
    if (!toggleBtn_) return;
    SetWindowTextW(toggleBtn_, settings_.enabled ? L"已启用" : L"已暂停");
    InvalidateRect(toggleBtn_, nullptr, TRUE);
}

std::wstring App::KeyDisplayName(uint32_t vk) const {
    switch (vk) {
        case VK_SPACE: return L"空格";
        case VK_RETURN: return L"回车";
        case VK_TAB: return L"Tab";
        case VK_ESCAPE: return L"Esc";
        case VK_BACK: return L"Backspace";
        case VK_INSERT: return L"Insert";
        case VK_DELETE: return L"Delete";
        case VK_HOME: return L"Home";
        case VK_END: return L"End";
        case VK_PRIOR: return L"PageUp";
        case VK_NEXT: return L"PageDown";
        case VK_UP: return L"↑";
        case VK_DOWN: return L"↓";
        case VK_LEFT: return L"←";
        case VK_RIGHT: return L"→";
        case VK_CAPITAL: return L"CapsLock";
        case VK_NUMLOCK: return L"NumLock";
        case VK_SCROLL: return L"ScrollLock";
        case VK_SNAPSHOT: return L"PrintScreen";
        default:
            break;
    }
    const UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    LONG keyNameParam = static_cast<LONG>((scan & 0xFFu) << 16);
    if ((scan & 0xFF00u) != 0) keyNameParam |= (1L << 24);
    wchar_t name[64] = {};
    if (GetKeyNameTextW(keyNameParam, name, static_cast<int>(sizeof(name) / sizeof(name[0]))) > 0) {
        return name;
    }
    return L"按键 " + std::to_wstring(vk);
}

std::wstring App::TriggerText() const {
    const TriggerBinding& t = settings_.trigger;
    std::wstring text;
    if (t.modifiers & kTriggerModCtrl) text += L"Ctrl + ";
    if (t.modifiers & kTriggerModAlt) text += L"Alt + ";
    if (t.modifiers & kTriggerModShift) text += L"Shift + ";
    switch (t.type) {
        case TriggerType::MouseMiddle: text += L"鼠标中键"; break;
        case TriggerType::MouseX1: text += L"鼠标侧键 1"; break;
        case TriggerType::MouseX2: text += L"鼠标侧键 2"; break;
        case TriggerType::Keyboard: text += KeyDisplayName(t.key); break;
    }
    return text;
}

void App::UpdateTriggerButton() {
    if (!triggerBtn_) return;
    const std::wstring label = recordingTrigger_ ? L"请按下新按键或组合键…" : TriggerText();
    SetWindowTextW(triggerBtn_, label.c_str());
    InvalidateRect(triggerBtn_, nullptr, TRUE);
}

void App::RefreshTriggerChrome() {
    if (triggerBtn_) InvalidateRect(triggerBtn_, nullptr, TRUE);
    if (resetTriggerBtn_) InvalidateRect(resetTriggerBtn_, nullptr, TRUE);
    InvalidateFooter();
}

void App::StartTriggerCapture() {
    if (recordingTrigger_) return;
    if (voiceHotkeyCapturing_) {
        // 两个录制状态互斥：切换去录制触发键时，先取消语音热键录制并恢复按钮文字。
        voiceHotkeyCapturing_ = false;
        voiceHotkeyCaptureQueued_ = false;
        pendingVoiceCaptureCanceled_ = false;
        if (voiceHotkeyBtn_) {
            if (const Macro* m = ActiveMacro()) {
                SetWindowTextW(voiceHotkeyBtn_, VoiceHotkeyText(m->voiceHotkey).c_str());
            }
            InvalidateRect(voiceHotkeyBtn_, nullptr, TRUE);
        }
    }
    for (const DWORD vk : {VK_LCONTROL, VK_RCONTROL, VK_LSHIFT, VK_RSHIFT, VK_LMENU, VK_RMENU}) {
        heldKeys_[vk] = (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
    }
    recordingTrigger_ = true;
    triggerCaptureQueued_ = false;
    pendingCaptureCanceled_ = false;
    ClearNotice();
    UpdateTriggerButton();
    InvalidateFooter();
}

void App::CancelTriggerCapture() {
    if (!recordingTrigger_) return;
    recordingTrigger_ = false;
    triggerCaptureQueued_ = false;
    pendingCaptureCanceled_ = false;
    UpdateTriggerButton();
    InvalidateFooter();
    SetNotice(NoticeKind::Info, L"已取消按键设置。", 1800);
}

void App::OnTriggerCaptured() {
    if (!recordingTrigger_) return;
    recordingTrigger_ = false;
    triggerCaptureQueued_ = false;
    if (pendingCaptureCanceled_) {
        UpdateTriggerButton();
        InvalidateFooter();
        SetNotice(NoticeKind::Info, L"已取消按键设置。", 1800);
        return;
    }
    TriggerBinding binding;
    binding.type = pendingCaptureType_;
    binding.modifiers = pendingCaptureModifiers_;
    binding.key = pendingCaptureKey_;
    if (binding.type == TriggerType::Keyboard && IsPureModifierKey(binding.key)) {
        UpdateTriggerButton();
        return;
    }
    // 当前选中的是语音宏：「触发按键」录到的组合直接作为这个语音宏的语音热键。
    // 语音宏不走文本触发键（文本触发键只对文本宏生效），所以这里单独处理并立即保存。
    if (Macro* vm = ActiveMacro(); vm != nullptr && vm->kind == MacroKind::Voice) {
        UpdateTriggerButton();
        if (binding.type != TriggerType::Keyboard) {
            SetNotice(NoticeKind::Warning, L"语音宏只能用键盘组合键触发（修饰键 + 按键）。", 3600);
            return;
        }
        if (binding.modifiers == 0) {
            SetNotice(NoticeKind::Warning, L"语音热键必须包含至少一个修饰键（Ctrl / Alt / Shift）。",
                      3200);
            return;
        }
        VoiceHotkey h;
        h.modifiers = binding.modifiers;
        h.key = binding.key;
        h.rightAlt = false;
        const size_t self = static_cast<size_t>(settings_.activeIndex);
        if (VoiceHotkeyTaken(h, self)) {
            SetNotice(NoticeKind::Warning,
                      L"快捷键「" + VoiceHotkeyText(h) + L"」已被其它宏占用，换一个组合。", 3600);
            return;
        }
        vm->voiceHotkey = h;
        if (voiceHotkeyBtn_) {
            SetWindowTextW(voiceHotkeyBtn_, VoiceHotkeyText(h).c_str());
            InvalidateRect(voiceHotkeyBtn_, nullptr, TRUE);
        }
        MarkDirty();
        UpdateArmed();
        InvalidateRect(macroList_, nullptr, FALSE);
        if (SaveInternal(false)) {
            SetNotice(NoticeKind::Success,
                      L"语音热键已设为并保存：" + VoiceHotkeyText(h) + L"（按住说话，松开识别）", 3200);
        }
        return;
    }
    if (binding.type != TriggerType::Keyboard) binding.key = 0;
    // 不同的宏之间绑定的快捷键不可以相同：文本触发键也不能与任何语音宏的热键相同。
    if (binding.type == TriggerType::Keyboard) {
        for (const Macro& m : settings_.macros) {
            if (m.kind == MacroKind::Voice && m.voiceHotkey.modifiers == binding.modifiers &&
                m.voiceHotkey.key == binding.key) {
                UpdateTriggerButton();
                InvalidateFooter();
                SetNotice(NoticeKind::Warning,
                          L"触发键与语音宏「" + (m.name.empty() ? L"未命名宏" : m.name) +
                              L"」的热键相同，请换一个按键。",
                          3600);
                return;
            }
        }
    }
    settings_.trigger = binding;
    UpdateTriggerButton();
    MarkDirty();
    UpdateArmed();
    RefreshTriggerChrome();
    SetNotice(NoticeKind::Success, L"触发按键已设为：" + TriggerText(), 2800);
}

void App::OnResetTrigger() {
    if (recordingTrigger_) {
        recordingTrigger_ = false;
        triggerCaptureQueued_ = false;
        pendingCaptureCanceled_ = false;
    }
    const bool changed = settings_.trigger != TriggerBinding{};
    if (changed) {
        settings_.trigger = TriggerBinding{};
        MarkDirty();
        UpdateArmed();
    }
    UpdateTriggerButton();
    RefreshTriggerChrome();
    if (!changed) ClearNotice();
    SetNotice(NoticeKind::Success, L"已恢复默认触发键：鼠标中键。", 2600);
}

void App::UpdateArmed() {
    const Macro* p = ActiveMacro();
    const bool hasText = p != nullptr && p->kind == MacroKind::Text && !p->text.empty();
    const bool canTrigger = settings_.enabled && !typing_.load(std::memory_order_acquire) && hasText;
    armed_.store(canTrigger, std::memory_order_release);
}

void App::UpdateTrayTip() {
    if (!trayAdded_ || !hwnd_) return;
    std::wstring tip = std::wstring(kAppName) + L" · ";
    if (hookFailed_) {
        tip += L"监听失败";
    } else if (!settings_.enabled) {
        tip += L"已暂停";
    } else {
        tip += L"已启用";
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_TIP;
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

int App::Run(int nCmdShow) {
    ShowWindow(hwnd_, nCmdShow);
    UpdateWindow(hwnd_);
    if (contentEdit_) SetFocus(contentEdit_);
    if (!startupWarning_.empty()) PostMessageW(hwnd_, kMsgStartupWarn, 0, 0);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (accelerator_ && TranslateAcceleratorW(hwnd_, accelerator_, &msg)) continue;
        if (IsDialogMessageW(hwnd_, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

void App::ShowStartupWarning() {
    if (startupWarning_.empty()) return;
    const std::wstring message = startupWarning_;
    startupWarning_.clear();
    MessageBoxW(hwnd_, message.c_str(), kAppName, MB_OK | MB_ICONWARNING);
}

void App::OnDpiChanged(WPARAM wp, LPARAM lp) {
    const UINT newDpi = HIWORD(wp);
    if (newDpi != 0) dpi_ = newDpi;
    CreateFonts();
    CreateGdiFonts();
    ApplyFontsToChildren();
    const RECT* suggested = reinterpret_cast<const RECT*>(lp);
    if (suggested) {
        SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                     suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    LayoutChildren();
    RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

// ---------------------------------------------------------------------------
// Message handling
// ---------------------------------------------------------------------------

LRESULT CALLBACK App::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    App* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        self = static_cast<App*>(cs->lpCreateParams);
        if (self) {
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    } else {
        self = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    const LRESULT result = self ? self->HandleMessage(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    if (msg == WM_NCDESTROY && self) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        self->hwnd_ = nullptr;
    }
    return result;
}

LRESULT App::HandleMessage(HWND /*hwnd*/, UINT msg, WPARAM wp, LPARAM lp) {
    if (taskbarCreatedMsg_ != 0 && msg == taskbarCreatedMsg_) {
        trayAdded_ = false;
        AddTrayIcon();
        return 0;
    }
    switch (msg) {
        case kMsgTrigger:
            OnHookTrigger(reinterpret_cast<HWND>(lp));
            return 0;
        case kMsgTypingDone:
            OnTypingDone();
            return 0;
        case kMsgTriggerCaptured:
            OnTriggerCaptured();
            return 0;
        case kMsgVoiceHotkeyCaptured:
            OnVoiceHotkeyCaptured();
            return 0;
        case kMsgVoiceRecognized:
            OnVoiceRecognized();
            return 0;
        case kMsgVoiceStart:
            {
                const int index = static_cast<int>(wp);
                if (index >= 0 && static_cast<size_t>(index) < settings_.macros.size()) {
                    voiceMacroIndex_ = index;
                }
                StartVoiceRecording();
            }
            return 0;
        case kMsgVoiceStop:
            StopVoiceRecording(true);
            return 0;
        case kMsgVoiceCancel:
            if (wp == static_cast<WPARAM>(WM_APP + 100)) {
                // 录音/识别期间又按了语音热键：切换为“按住说话、松开停止”。
                if (voiceRecording_ && !voiceStopping_) {
                    voiceListenStopOnKeyUp_ = true;
                } else {
                    OnVoiceCancel();
                }
            } else if (voiceListening_ && voiceRecording_ && !voiceStopping_) {
                // 连续监听中按 Esc：停止监听并识别（不丢弃已说的话）。
                StopVoiceRecording(true);
            } else {
                OnVoiceCancel();
            }
            return 0;
        case kMsgVoiceInterim:
            OnVoiceInterim();
            return 0;
        case kMsgTranslateDone:
            OnTranslateDone();
            return 0;
        case kMsgTray:
            {
                const UINT ev = LOWORD(lp);
                if (ev == WM_LBUTTONUP || ev == WM_LBUTTONDBLCLK) {
                    ShowMainWindow();
                } else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
                    ShowTrayMenu();
                }
            }
            return 0;
        case kMsgShowMe:
            ShowMainWindow();
            return 0;
        case kMsgStartupWarn:
            ShowStartupWarning();
            return 0;
        case WM_COMMAND:
            OnCommand(LOWORD(wp), HIWORD(wp), reinterpret_cast<HWND>(lp));
            return 0;
        case WM_DRAWITEM:
            OnDrawItem(reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
            return TRUE;
        case WM_PAINT:
            OnPaint();
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                LayoutChildren();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        case WM_DPICHANGED:
            OnDpiChanged(wp, lp);
            return 0;
        case WM_GETMINMAXINFO:
            {
                auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
                UINT dpi = dpi_;
                if (dpi == 0) dpi = 96;
                RECT r = RectXYWH(0, 0, MulDiv(840, static_cast<int>(dpi), 96),
                                  MulDiv(680, static_cast<int>(dpi), 96));
                AdjustWindowForDpi(&r, static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_STYLE)), FALSE,
                                   static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_EXSTYLE)), dpi);
                mmi->ptMinTrackSize.x = r.right - r.left;
                mmi->ptMinTrackSize.y = r.bottom - r.top;
            }
            return 0;
        case WM_TIMER:
            if (wp == kTimerNotice) {
                KillTimer(hwnd_, kTimerNotice);
                notice_.clear();
                noticeKind_ = NoticeKind::None;
                InvalidateFooter();
            } else if (wp == kTimerTrackForeground) {
                OnTrackTimer();
            }
            return 0;
        case WM_CTLCOLOREDIT:
            {
                HDC dc = reinterpret_cast<HDC>(wp);
                SetTextColor(dc, RGB(32, 30, 26));
                SetBkColor(dc, RGB(246, 244, 239));
                return reinterpret_cast<LRESULT>(fieldBrush_);
            }
        case WM_CTLCOLORSTATIC:
            {
                // 复选框文字：透明（使用卡片底色），避免出现一块与卡片不同的灰底。
                HDC dc = reinterpret_cast<HDC>(wp);
                SetTextColor(dc, RGB(32, 30, 26));
                SetBkMode(dc, TRANSPARENT);
                SetBkColor(dc, RGB(255, 254, 251));
                return reinterpret_cast<LRESULT>(surfaceBrush_);
            }
        case WM_CTLCOLORLISTBOX:
            {
                HDC dc = reinterpret_cast<HDC>(wp);
                SetTextColor(dc, RGB(32, 30, 26));
                SetBkColor(dc, RGB(255, 254, 251));
                return reinterpret_cast<LRESULT>(surfaceBrush_);
            }
        case WM_CTLCOLORBTN:
            return reinterpret_cast<LRESULT>(surfaceBrush_);
        case WM_CLOSE:
            OnCloseRequest();
            return 0;
        case WM_QUERYENDSESSION:
            if (dirty_) SaveInternal(false);
            return TRUE;
        case WM_ENDSESSION:
            if (wp && dirty_) SaveInternal(false);
            return 0;
        case WM_DESTROY:
            OnDestroy();
            return 0;
        default:
            return DefWindowProcW(hwnd_, msg, wp, lp);
    }
}

void App::OnDestroy() {
    RemoveTrayIcon();
    if (mouseHook_) {
        UnhookWindowsHookEx(mouseHook_);
        mouseHook_ = nullptr;
    }
    if (keyboardHook_) {
        UnhookWindowsHookEx(keyboardHook_);
        keyboardHook_ = nullptr;
    }
    if (hwnd_) KillTimer(hwnd_, kTimerNotice);
    if (hwnd_) KillTimer(hwnd_, kTimerTrackForeground);
    typingCancel_.store(true, std::memory_order_release);
    if (typingThread_.joinable()) typingThread_.join();
    typing_.store(false, std::memory_order_release);
    voiceRecording_ = false;
    voiceStopping_ = false;
    voiceListening_ = false;
    voiceCancel_.store(true, std::memory_order_release);
    voiceRecorder_.Cancel();
    if (voiceStream_) voiceStream_->Cancel();
    if (voiceThread_.joinable()) voiceThread_.join();
    translateCancel_.store(true, std::memory_order_release);
    if (translateThread_.joinable()) translateThread_.join();
    h5Server_.Stop();
    CloseRecordsWindow();
    recordStore_.Close();
    DestroyTranscriptWindow();
    DestroyVoiceHud();
    if (accelerator_) {
        DestroyAcceleratorTable(accelerator_);
        accelerator_ = nullptr;
    }
    DestroyGdiObjects();
    fonts_.reset();
    if (g_app == this) g_app = nullptr;
    PostQuitMessage(0);
}

void App::OnCloseRequest() {
    if (!TrySaveIfDirty(true)) return;
    HideToTray();
}

void App::OnHideButton() {
    if (!TrySaveIfDirty(true)) return;
    HideToTray();
}

// ---------------------------------------------------------------------------
// Mouse hook, tray and visibility
// ---------------------------------------------------------------------------

bool App::IsOwnInputContext(POINT pt) const {
    // Only the window under the cursor matters for mouse triggers. The foreground
    // window may still be MidKey itself while the user presses the mouse over a
    // different application (for example right after clicking Save).
    const HWND under = WindowFromPoint(pt);
    if (under != nullptr) {
        DWORD pid = 0;
        GetWindowThreadProcessId(under, &pid);
        if (pid == GetCurrentProcessId()) return true;
    }
    return false;
}

bool App::IsOwnForeground() const {
    const HWND foreground = GetForegroundWindow();
    if (foreground == nullptr) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(foreground, &pid);
    return pid == GetCurrentProcessId();
}

void App::InstallHooks() {
    mouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, &App::MouseHookProc, GetModuleHandleW(nullptr), 0);
    keyboardHook_ =
        SetWindowsHookExW(WH_KEYBOARD_LL, &App::KeyboardHookProc, GetModuleHandleW(nullptr), 0);
    hookFailed_ = mouseHook_ == nullptr || keyboardHook_ == nullptr;
    hookError_ = 0;
    if (hookFailed_) {
        hookError_ = GetLastError();
        if (hookError_ == 0) hookError_ = ERROR_GEN_FAILURE;
    }
    InvalidateFooter();
    UpdateTrayTip();
}

LRESULT CALLBACK App::MouseHookProc(int code, WPARAM wp, LPARAM lp) {
    App* app = g_app;
    if (code == HC_ACTION && app != nullptr) {
        const auto* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
        const bool down = wp == WM_MBUTTONDOWN || wp == WM_XBUTTONDOWN;
        const bool up = wp == WM_MBUTTONUP || wp == WM_XBUTTONUP;
        if (down || up) {
            TriggerType button = TriggerType::MouseMiddle;
            if (wp == WM_XBUTTONDOWN || wp == WM_XBUTTONUP) {
                const WORD xbutton = HIWORD(info->mouseData);
                if (xbutton == XBUTTON1) {
                    button = TriggerType::MouseX1;
                } else if (xbutton == XBUTTON2) {
                    button = TriggerType::MouseX2;
                } else {
                    return CallNextHookEx(nullptr, code, wp, lp);
                }
            }

            if (app->recordingTrigger_) {
                if (down) {
                    if (!app->triggerCaptureQueued_) {
                        app->triggerCaptureQueued_ = true;
                        app->pendingCaptureCanceled_ = false;
                        app->pendingCaptureType_ = button;
                        app->pendingCaptureModifiers_ = ModifiersFromHeldKeys(app->heldKeys_);
                        app->pendingCaptureKey_ = 0;
                        app->swallowingUp_ = true;
                        if (app->hwnd_ != nullptr) PostMessageW(app->hwnd_, kMsgTriggerCaptured, 0, 0);
                    }
                    return 1;
                }
                if (app->swallowingUp_) {
                    app->swallowingUp_ = false;
                    return 1;
                }
                return CallNextHookEx(nullptr, code, wp, lp);
            }

            if (up) {
                if (app->swallowingUp_) {
                    app->swallowingUp_ = false;
                    return 1;
                }
                return CallNextHookEx(nullptr, code, wp, lp);
            }

            // Button-down outside capture mode.
            const TriggerBinding binding = app->settings_.trigger;
            if (binding.type != button || !app->enabledAtomic_.load(std::memory_order_acquire)) {
                return CallNextHookEx(nullptr, code, wp, lp);
            }
            if (app->IsOwnInputContext(info->pt)) {
                return CallNextHookEx(nullptr, code, wp, lp);
            }
            if (ModifiersFromHeldKeys(app->heldKeys_) != binding.modifiers) {
                return CallNextHookEx(nullptr, code, wp, lp);
            }
            if (app->typing_.load(std::memory_order_acquire)) {
                app->swallowingUp_ = true;
                return 1;
            }
            if (app->armed_.load(std::memory_order_acquire)) {
                app->swallowingUp_ = true;
                HWND under = WindowFromPoint(info->pt);
                HWND target = under ? GetAncestor(under, GA_ROOT) : nullptr;
                if (app->hwnd_ != nullptr) {
                    PostMessageW(app->hwnd_, kMsgTrigger, 0, reinterpret_cast<LPARAM>(target));
                }
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

LRESULT CALLBACK App::KeyboardHookProc(int code, WPARAM wp, LPARAM lp) {
    App* app = g_app;
    if (code != HC_ACTION || app == nullptr) return CallNextHookEx(nullptr, code, wp, lp);
    const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
    if (info->dwExtraInfo == static_cast<ULONG_PTR>(kInjectionSignature)) {
        return CallNextHookEx(nullptr, code, wp, lp);  // our own typed characters
    }
    const bool isDown = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
    const bool isUp = wp == WM_KEYUP || wp == WM_SYSKEYUP;
    if (!isDown && !isUp) return CallNextHookEx(nullptr, code, wp, lp);
    const DWORD vk = info->vkCode;
    if (vk < 256) {
        if (isDown) {
            app->heldKeys_[vk] = true;
        } else {
            app->heldKeys_[vk] = false;
        }
    }

    if (app->recordingTrigger_) {
        if (isDown && !IsPureModifierKey(vk) && !app->triggerCaptureQueued_) {
            if (vk == VK_ESCAPE && ModifiersFromHeldKeys(app->heldKeys_) == 0) {
                app->triggerCaptureQueued_ = true;
                app->pendingCaptureCanceled_ = true;
                if (app->hwnd_ != nullptr) PostMessageW(app->hwnd_, kMsgTriggerCaptured, 0, 0);
            } else {
                app->triggerCaptureQueued_ = true;
                app->pendingCaptureCanceled_ = false;
                app->pendingCaptureType_ = TriggerType::Keyboard;
                const uint32_t hookMods = ModifiersFromHeldKeys(app->heldKeys_);
                const uint32_t sysMods = ModifiersFromSystem();
                app->pendingCaptureModifiers_ = hookMods != 0 ? hookMods : sysMods;
                app->pendingCaptureKey_ = vk;
                if (app->hwnd_ != nullptr) PostMessageW(app->hwnd_, kMsgTriggerCaptured, 0, 0);
            }
        }
        return 1;  // swallow all keys while waiting for a new binding / finishing the capture
    }

    // 语音宏热键录制：等待按下新的“修饰键 + 主键”组合。
    if (app->voiceHotkeyCapturing_) {
        if (isDown && !IsPureModifierKey(vk) && !app->voiceHotkeyCaptureQueued_) {
            if (vk == VK_ESCAPE && ModifiersFromHeldKeys(app->heldKeys_) == 0) {
                app->voiceHotkeyCaptureQueued_ = true;
                app->pendingVoiceCaptureCanceled_ = true;
                if (app->hwnd_ != nullptr) PostMessageW(app->hwnd_, kMsgVoiceHotkeyCaptured, 0, 0);
            } else {
                app->voiceHotkeyCaptureQueued_ = true;
                app->pendingVoiceCaptureCanceled_ = false;
                app->pendingVoiceCaptureKey_ = vk;
                app->pendingVoiceCaptureMods_ = ModifiersFromSystem();
                app->pendingVoiceCaptureRightAlt_ =
                    (GetAsyncKeyState(VK_RMENU) & 0x8000) != 0 &&
                    (GetAsyncKeyState(VK_LMENU) & 0x8000) == 0;
                if (app->hwnd_ != nullptr) {
                    PostMessageW(app->hwnd_, kMsgVoiceHotkeyCaptured, 0, 0);
                }
            }
        }
        return 1;
    }

    // 语音宏热键：按住说话（按下开始实时录音识别，松开结束并等待最终矫正结果）。
    if (isUp) {
        if (app->voiceKeyHeld_ && vk == app->voiceKeyVk_) {
            app->voiceKeyHeld_ = false;
            // 连续监听期间按住语音热键是“临时按住说话”：松开时只结束按住段，不停止监听。
            if (!app->voiceListening_) {
                if (app->hwnd_ != nullptr) PostMessageW(app->hwnd_, kMsgVoiceStop, 0, 0);
            }
            return 1;
        }
        // 主键松开：键码可能因 NumLock 状态与按下时不同，改按扫描码判断同一个物理键。
        if (app->voiceKeyHeld_ && vk != app->voiceKeyVk_ && info->scanCode == app->voiceKeyScan_ &&
            ((info->flags & LLKHF_EXTENDED) != 0) == app->voiceKeyExtended_) {
            app->voiceKeyHeld_ = false;
            if (!app->voiceListening_) {
                if (app->hwnd_ != nullptr) PostMessageW(app->hwnd_, kMsgVoiceStop, 0, 0);
            }
            return 1;
        }
        if (app->swallowingVoiceKeyUp_ == vk) {
            app->swallowingVoiceKeyUp_ = 0;
            return 1;
        }
    } else {
        // 录音/识别中按 Esc：连续监听 => 停止并识别；按住说话 => 取消。
        if ((app->voiceRecording_ || app->voiceStopping_) && vk == VK_ESCAPE &&
            ModifiersFromHeldKeys(app->heldKeys_) == 0) {
            app->swallowingVoiceKeyUp_ = vk;
            if (app->hwnd_ != nullptr) PostMessageW(app->hwnd_, kMsgVoiceCancel, 0, 0);
            return 1;
        }
        // 正在等待“触发按键”录制时 Esc 取消；语音热键正在录制时 Esc 取消（都已在上面分支处理）。
        if (vk != 0 && app->settings_.enabled && app->settings_.voice.enabled) {
            const int count = static_cast<int>(app->settings_.macros.size());
            for (int i = 0; i < count; ++i) {
                const Macro& m = app->settings_.macros[static_cast<size_t>(i)];
                if (m.kind != MacroKind::Voice) continue;
                if (!KeyMatchesHotkey(vk, info, m.voiceHotkey.key)) continue;
                // 修饰键状态直接向系统查询（按住热键时修饰键仍处于按下状态），
                // 不再依赖钩子维护的 heldKeys_，避免漏事件后自定义热键永久失效；
                // 同时把钩子自己记录的状态作为兜底（系统查询偶尔会在钩子内滞后）。
                const uint32_t systemMods = VoiceModifiersFromSystem(m.voiceHotkey);
                const uint32_t hookMods = VoiceModifiersFromHeldKeys(app->heldKeys_, m.voiceHotkey);
                if (systemMods != m.voiceHotkey.modifiers && hookMods != m.voiceHotkey.modifiers) {
                    continue;
                }
                if (app->voiceKeyHeld_ && app->voiceKeyVk_ == m.voiceHotkey.key) return 1;  // 自动重复
                app->voiceKeyHeld_ = true;
                app->voiceKeyVk_ = m.voiceHotkey.key;
                app->voiceKeyScan_ = info->scanCode;
                app->voiceKeyExtended_ = (info->flags & LLKHF_EXTENDED) != 0;
                if (app->voiceListening_) {
                    // 连续监听中按住语音热键：如果正在录音就继续，松键不停止（仍由按钮/Esc 控制），
                    // 只是把本次按压标记为热键按住，避免被重复触发。
                    return 1;
                }
                if (app->voiceRecording_ || app->voiceStopping_ ||
                    app->voiceBusy_.load(std::memory_order_acquire)) {
                    if (app->hwnd_ != nullptr) {
                        PostMessageW(app->hwnd_, kMsgVoiceCancel, WM_APP + 100, 0);
                    }
                } else if (app->hwnd_ != nullptr) {
                    PostMessageW(app->hwnd_, kMsgVoiceStart, static_cast<WPARAM>(i), 0);
                }
                return 1;
            }
        }
    }

    if (isUp) {
        if (app->swallowingKeyUp_ == vk) {
            app->swallowingKeyUp_ = 0;
            return 1;
        }
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    if (app->swallowingKeyUp_ == vk) return 1;  // auto-repeat of the swallowed trigger key

    const TriggerBinding& binding = app->settings_.trigger;
    if (binding.type != TriggerType::Keyboard || !KeyMatchesHotkey(vk, info, binding.key)) {
        return CallNextHookEx(nullptr, code, wp, lp);
    }
    if (!app->enabledAtomic_.load(std::memory_order_acquire)) {
        return CallNextHookEx(nullptr, code, wp, lp);
    }
    if (app->IsOwnForeground()) return CallNextHookEx(nullptr, code, wp, lp);
    if (ModifiersFromHeldKeys(app->heldKeys_) != binding.modifiers &&
        ModifiersFromSystem() != binding.modifiers) {
        return CallNextHookEx(nullptr, code, wp, lp);
    }
    if (app->typing_.load(std::memory_order_acquire)) {
        app->swallowingKeyUp_ = vk;
        return 1;
    }
    if (app->armed_.load(std::memory_order_acquire)) {
        app->swallowingKeyUp_ = vk;
        const HWND foreground = GetForegroundWindow();
        if (app->hwnd_ != nullptr) {
            PostMessageW(app->hwnd_, kMsgTrigger, 0, reinterpret_cast<LPARAM>(foreground));
        }
        return 1;
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

void App::AddTrayIcon() {
    if (trayAdded_ || hwnd_ == nullptr) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kMsgTray;
    nid.hIcon = iconSmall_ ? iconSmall_ : LoadIconW(nullptr, IDI_APPLICATION);
    wcsncpy_s(nid.szTip, kAppName, _TRUNCATE);
    if (Shell_NotifyIconW(NIM_ADD, &nid)) {
        trayAdded_ = true;
        UpdateTrayTip();
    }
}

void App::RemoveTrayIcon() {
    if (!trayAdded_ || hwnd_ == nullptr) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    trayAdded_ = false;
}

void App::ShowBalloon(const wchar_t* title, const wchar_t* text) {
    if (!trayAdded_ || hwnd_ == nullptr) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME;
    wcsncpy_s(nid.szInfoTitle, title ? title : L"", _TRUNCATE);
    wcsncpy_s(nid.szInfo, text ? text : L"", _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void App::HideToTray() {
    if (!trayAdded_) AddTrayIcon();
    if (!trayAdded_) {
        ShowWindow(hwnd_, SW_MINIMIZE);
        return;
    }
    ShowWindow(hwnd_, SW_HIDE);
    if (!trayBalloonShown_) {
        trayBalloonShown_ = true;
        ShowBalloon((std::wstring(kAppName) + L"仍在运行").c_str(),
                    L"右键托盘图标可暂停、显示主界面或退出。");
    }
}

void App::ShowMainWindow() {
    if (!hwnd_) return;
    if (!IsWindowVisible(hwnd_)) {
        ShowWindow(hwnd_, SW_SHOWNORMAL);
    } else if (IsIconic(hwnd_)) {
        ShowWindow(hwnd_, SW_RESTORE);
    }
    SetForegroundWindow(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void App::ShowTrayMenu() {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, IDC_TRAY_SHOW, L"显示主界面");
    AppendMenuW(menu, MF_STRING | (settings_.enabled ? MF_CHECKED : 0), IDC_TRAY_TOGGLE,
                L"启用自动输入");
    AppendMenuW(menu, MF_STRING | (settings_.voice.enabled ? MF_CHECKED : 0), IDC_TRAY_VOICE,
                L"启用语音宏");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDC_TRAY_EXIT, L"退出");
    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd_);
    const UINT command = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY |
                                                  TPM_TOPALIGN,
                                        pt.x, pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    if (command == IDC_TRAY_SHOW) {
        ShowMainWindow();
    } else if (command == IDC_TRAY_TOGGLE) {
        SetEnabled(!settings_.enabled);
        if (dirty_) SaveInternal(false);
    } else if (command == IDC_TRAY_VOICE) {
        settings_.voice.enabled = !settings_.voice.enabled;
        if (!settings_.voice.enabled) CancelVoiceRecording();
        dirty_ = true;
        SaveInternal(false);
        SetNotice(NoticeKind::Success,
                  settings_.voice.enabled ? L"已启用语音宏。" : L"已停用语音宏。", 2600);
        InvalidateRect(hwnd_, nullptr, FALSE);
    } else if (command == IDC_TRAY_EXIT) {
        if (!TrySaveIfDirty(true)) {
            ShowMainWindow();
            return;
        }
        DestroyWindow(hwnd_);
    }
}

// ---------------------------------------------------------------------------
// Editing actions
// ---------------------------------------------------------------------------

void App::OnCommand(int id, int code, HWND /*control*/) {
    switch (id) {
        case IDC_TRIGGER_BTN:
            if (code == BN_CLICKED) {
                if (recordingTrigger_) {
                    CancelTriggerCapture();
                } else {
                    StartTriggerCapture();
                }
            }
            break;
        case IDC_TRIGGER_RESET:
            if (code == BN_CLICKED) OnResetTrigger();
            break;
        case IDC_VOICE_HOTKEY_BTN:
            if (code == BN_CLICKED) {
                if (voiceHotkeyCapturing_) {
                    voiceHotkeyCapturing_ = false;
                    voiceHotkeyCaptureQueued_ = false;
                    pendingVoiceCaptureCanceled_ = false;
                    if (const Macro* m = ActiveMacro()) {
                        if (voiceHotkeyBtn_) {
                            SetWindowTextW(voiceHotkeyBtn_, VoiceHotkeyText(m->voiceHotkey).c_str());
                            InvalidateRect(voiceHotkeyBtn_, nullptr, TRUE);
                        }
                    }
                    SetNotice(NoticeKind::Info, L"已取消语音热键设置。", 1800);
                } else {
                    StartVoiceHotkeyCapture();
                }
            }
            break;
        case IDC_MIC_COMBO:
            if (code == CBN_SELCHANGE) OnMicSelectionChanged();
            break;
        case IDC_START_LISTEN:
            if (code == BN_CLICKED) OnStartListenClicked();
            break;
        case IDC_TRANSCRIPT_BTN:
            if (code == BN_CLICKED) OnTranscriptButton();
            break;
        case IDC_H5_ENABLE:
            if (code == BN_CLICKED && !loadingH5Ui_) {
                settings_.voice.h5Enabled = SendMessageW(h5Check_, BM_GETCHECK, 0, 0) == BST_CHECKED;
                MarkDirty();
                UpdateH5Controls();
                ApplyH5Server(true);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        case IDC_H5_PORT:
            if (code == EN_CHANGE && !loadingH5Ui_) {
                const std::wstring text = GetControlText(h5PortEdit_);
                unsigned value = 0;
                bool ok = !text.empty();
                for (const wchar_t ch : text) {
                    if (ch < L'0' || ch > L'9') { ok = false; break; }
                    value = value * 10u + static_cast<unsigned>(ch - L'0');
                    if (value > 99999u) { ok = false; break; }
                }
                if (ok && value >= kMinH5Port && value <= kMaxH5Port) {
                    if (settings_.voice.h5Port != value) {
                        settings_.voice.h5Port = value;
                        MarkDirty();
                        ApplyH5Server(true);
                    }
                }
            }
            break;
        case IDC_RECORDS_BTN:
            if (code == BN_CLICKED) OnRecordsButton();
            break;
        case IDC_OLLAMA_BTN:
            if (code == BN_CLICKED) OnOllamaSettingsButton();
            break;
        case IDC_HUD_CHECK:
            if (code == BN_CLICKED && !loadingH5Ui_) {
                settings_.voice.showHud = SendMessageW(hudCheck_, BM_GETCHECK, 0, 0) == BST_CHECKED;
                MarkDirty();
                // 正在录音/监听时立即生效：关掉就隐藏右上角小窗，打开就重新显示。
                if (settings_.voice.showHud) {
                    if (voiceRecording_ || voiceStopping_) {
                        PositionVoiceHud();
                        ShowWindow(voiceHud_, SW_SHOWNOACTIVATE);
                        UpdateVoiceHud();
                    }
                } else if (voiceHud_ != nullptr && IsWindow(voiceHud_)) {
                    ShowWindow(voiceHud_, SW_HIDE);
                }
                if (hudCheck_) InvalidateRect(hudCheck_, nullptr, TRUE);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        case IDC_H5_TRANSLATE:
            if (code == BN_CLICKED && !loadingH5Ui_) {
                settings_.voice.h5Translate =
                    SendMessageW(h5TranslateCheck_, BM_GETCHECK, 0, 0) == BST_CHECKED;
                MarkDirty();
                UpdateH5Controls();
                ApplyH5Server(true);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        case IDC_ADD_VOICE_MACRO:
            if (code == BN_CLICKED) OnAddVoiceMacro();
            break;
        case IDC_ENABLE_TOGGLE:
            if (code == BN_CLICKED) SetEnabled(!settings_.enabled);
            break;
        case IDC_MACRO_LIST:
            if (code == LBN_SELCHANGE) OnMacroSelection();
            break;
        case IDC_ADD_MACRO:
            if (code == BN_CLICKED) OnAddMacro();
            break;
        case IDC_DELETE_MACRO:
            if (code == BN_CLICKED) OnDeleteMacro();
            break;
        case IDC_NAME_EDIT:
            if (code == EN_CHANGE) {
                if (!loadingUi_) OnNameChanged();
            } else if (code == EN_KILLFOCUS) {
                if (!loadingUi_) OnNameKillFocus();
            } else if (code == EN_SETFOCUS) {
                InvalidateRect(hwnd_, &rcNameBox_, FALSE);
            }
            break;
        case IDC_CONTENT_EDIT:
            if (code == EN_CHANGE) {
                InvalidateRect(contentEdit_, nullptr, FALSE);
                if (!loadingUi_) OnContentChanged();
            } else if (code == EN_SETFOCUS || code == EN_KILLFOCUS) {
                InvalidateRect(hwnd_, &rcContentBox_, FALSE);
            }
            break;
        case IDC_RHYTHM_FAST:
        case IDC_RHYTHM_BALANCED:
        case IDC_RHYTHM_STABLE:
            if (code == BN_CLICKED) OnRhythm(id);
            break;
        case IDC_SAVE_BTN:
            if (code == BN_CLICKED) SaveInternal(true);
            break;
        case IDC_HIDE_BTN:
            if (code == BN_CLICKED) OnHideButton();
            break;
        default:
            break;
    }
}

void App::OnNameChanged() {
    Macro* p = ActiveMacro();
    if (!p) return;
    p->name = GetControlText(nameEdit_);
    RefreshMacroList();
    MarkDirty();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void App::OnNameKillFocus() {
    Macro* p = ActiveMacro();
    if (!p) return;
    const std::wstring current = GetControlText(nameEdit_);
    const std::wstring trimmed = Trim(current);
    if (trimmed != current) {
        loadingUi_ = true;
        SetWindowTextW(nameEdit_, trimmed.c_str());
        loadingUi_ = false;
        p = ActiveMacro();
        if (p) p->name = trimmed;
        RefreshMacroList();
        MarkDirty();
    }
}

void App::OnContentChanged() {
    Macro* p = ActiveMacro();
    if (!p) return;
    p->text = GetControlText(contentEdit_);
    MarkDirty();
    UpdateArmed();
    InvalidateRect(macroList_, nullptr, FALSE);
    InvalidateRect(hwnd_, nullptr, FALSE);
    InvalidateRect(contentEdit_, nullptr, FALSE);
}

void App::OnMacroSelection() {
    const int sel = static_cast<int>(SendMessageW(macroList_, LB_GETCURSEL, 0, 0));
    if (sel < 0 || static_cast<size_t>(sel) >= settings_.macros.size()) return;
    if (sel == settings_.activeIndex) return;
    settings_.activeIndex = sel;
    LoadMacroIntoUi();
    MarkDirty();
    UpdateArmed();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void App::OnAddMacro() {
    if (settings_.macros.size() >= kMaxMacros) {
        SetNotice(NoticeKind::Warning, L"最多只能添加 50 个宏。", 2600);
        return;
    }
    int suffix = 1;
    std::wstring name;
    do {
        name = L"新宏 " + std::to_wstring(suffix++);
        const bool exists = std::any_of(settings_.macros.begin(), settings_.macros.end(),
                                        [&](const Macro& p) { return EqualsNoCase(p.name, name); });
        if (!exists) break;
    } while (true);
    settings_.macros.push_back(Macro{name, L""});
    settings_.activeIndex = static_cast<int>(settings_.macros.size()) - 1;
    RefreshMacroList();
    LoadMacroIntoUi();
    MarkDirty();
    UpdateArmed();
    SetFocus(nameEdit_);
    SendMessageW(nameEdit_, EM_SETSEL, 0, -1);
}

// 新增语音宏：类型与文本宏不同，带独立的语音热键、麦克风和最长录音秒数。
void App::OnAddVoiceMacro() {
    if (settings_.macros.size() >= kMaxMacros) {
        SetNotice(NoticeKind::Warning, L"最多只能添加 50 个宏。", 2600);
        return;
    }
    // 选一个尚未被占用的默认语音热键（Ctrl+Alt+空格 → Shift+空格 → Ctrl+Shift+Alt+空格 → F 系列）。
    auto taken = [this](const VoiceHotkey& h) { return VoiceHotkeyTaken(h, static_cast<size_t>(-1)); };
    // 候选热键：Ctrl+Alt+空格 → Alt+Shift+空格 → Ctrl+Shift+Alt+空格 → Ctrl+Alt+F9..F12 →
    // Ctrl+Shift+F9..F12 → Alt+F9..F12（全部避开默认鼠标中键与常见输入法组合）。
    std::vector<VoiceHotkey> candidates = {
        VoiceHotkey{kTriggerModCtrl | kTriggerModAlt, VK_SPACE, false},
        VoiceHotkey{kTriggerModShift | kTriggerModAlt, VK_SPACE, false},
        VoiceHotkey{kTriggerModCtrl | kTriggerModShift | kTriggerModAlt, VK_SPACE, false},
    };
    for (const uint32_t mods : {kTriggerModCtrl | kTriggerModAlt, kTriggerModCtrl | kTriggerModShift,
                                kTriggerModAlt}) {
        for (const uint32_t vk : {static_cast<uint32_t>(VK_F9), static_cast<uint32_t>(VK_F10),
                                  static_cast<uint32_t>(VK_F11), static_cast<uint32_t>(VK_F12)}) {
            candidates.push_back(VoiceHotkey{mods, vk, false});
        }
    }
    VoiceHotkey hotkey = candidates[0];
    for (const VoiceHotkey& c : candidates) {
        if (!taken(c)) {
            hotkey = c;
            break;
        }
    }
    if (taken(hotkey)) {
        SetNotice(NoticeKind::Warning, L"默认语音热键已被占用，请先修改其他语音宏的热键。", 3200);
        return;
    }
    int suffix = 1;
    std::wstring name;
    do {
        name = L"语音宏 " + std::to_wstring(suffix++);
        const bool exists = std::any_of(settings_.macros.begin(), settings_.macros.end(),
                                        [&](const Macro& p) { return EqualsNoCase(p.name, name); });
        if (!exists) break;
    } while (true);
    Macro m;
    m.name = name;
    m.kind = MacroKind::Voice;
    m.voiceHotkey = hotkey;
    m.micDevice.clear();
    m.maxRecordSeconds = kDefaultVoiceRecordSeconds;
    settings_.macros.push_back(std::move(m));
    settings_.activeIndex = static_cast<int>(settings_.macros.size()) - 1;
    RefreshMacroList();
    LoadMacroIntoUi();
    MarkDirty();
    UpdateArmed();
    SetFocus(nameEdit_);
    SendMessageW(nameEdit_, EM_SETSEL, 0, -1);
    SetNotice(NoticeKind::Info,
              L"已新增语音宏：按住「" + VoiceHotkeyText(hotkey) + L"」说话，松开后识别并键入。",
              4200);
}

void App::StartVoiceHotkeyCapture() {
    if (voiceHotkeyCapturing_) return;
    Macro* m = ActiveMacro();
    if (!m || m->kind != MacroKind::Voice) return;
    if (voiceRecording_ || voiceStopping_ || voiceBusy_.load(std::memory_order_acquire)) {
        SetNotice(NoticeKind::Info, L"请先结束正在进行的录音/识别，再设置语音热键。", 2600);
        return;
    }
    for (const DWORD vk : {VK_LCONTROL, VK_RCONTROL, VK_LSHIFT, VK_RSHIFT, VK_LMENU, VK_RMENU}) {
        heldKeys_[vk] = (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
    }
    voiceHotkeyCapturing_ = true;
    voiceHotkeyCaptureQueued_ = false;
    pendingVoiceCaptureCanceled_ = false;
    ClearNotice();
    if (voiceHotkeyBtn_) {
        SetWindowTextW(voiceHotkeyBtn_, L"请按下新热键…");
        InvalidateRect(voiceHotkeyBtn_, nullptr, TRUE);
    }
    InvalidateFooter();
}

void App::OnVoiceHotkeyCaptured() {
    if (!voiceHotkeyCapturing_) return;
    voiceHotkeyCapturing_ = false;
    voiceHotkeyCaptureQueued_ = false;
    Macro* m = ActiveMacro();
    if (!m || m->kind != MacroKind::Voice) {
        if (voiceHotkeyBtn_) InvalidateRect(voiceHotkeyBtn_, nullptr, TRUE);
        return;
    }
    if (pendingVoiceCaptureCanceled_) {
        if (voiceHotkeyBtn_) {
            SetWindowTextW(voiceHotkeyBtn_, VoiceHotkeyText(m->voiceHotkey).c_str());
            InvalidateRect(voiceHotkeyBtn_, nullptr, TRUE);
        }
        SetNotice(NoticeKind::Info, L"已取消语音热键设置。", 1800);
        return;
    }
    VoiceHotkey h;
    h.modifiers = pendingVoiceCaptureMods_;
    h.key = pendingVoiceCaptureKey_;
    h.rightAlt = (h.modifiers & kTriggerModAlt) != 0 && pendingVoiceCaptureRightAlt_;
    if (h.modifiers == 0) {
        if (voiceHotkeyBtn_) {
            SetWindowTextW(voiceHotkeyBtn_, VoiceHotkeyText(m->voiceHotkey).c_str());
            InvalidateRect(voiceHotkeyBtn_, nullptr, TRUE);
        }
        SetNotice(NoticeKind::Warning, L"语音热键必须包含至少一个修饰键（Ctrl / Alt / Shift）。", 3200);
        return;
    }
    const size_t self = static_cast<size_t>(settings_.activeIndex);
    // 不同的宏之间绑定的快捷键不可以相同：与其它语音宏或文本触发键冲突时直接拒绝。
    if (VoiceHotkeyTaken(h, self)) {
        if (voiceHotkeyBtn_) {
            SetWindowTextW(voiceHotkeyBtn_, VoiceHotkeyText(m->voiceHotkey).c_str());
            InvalidateRect(voiceHotkeyBtn_, nullptr, TRUE);
        }
        if (settings_.trigger.type == TriggerType::Keyboard &&
            settings_.trigger.modifiers == h.modifiers && settings_.trigger.key == h.key) {
            SetNotice(NoticeKind::Warning,
                      L"快捷键「" + VoiceHotkeyText(h) + L"」已被文本宏触发键占用，换一个组合。", 3600);
        } else {
            SetNotice(NoticeKind::Warning,
                      L"快捷键「" + VoiceHotkeyText(h) + L"」已被其它宏占用，换一个组合。", 3600);
        }
        return;
    }
    m->voiceHotkey = h;
    if (voiceHotkeyBtn_) {
        SetWindowTextW(voiceHotkeyBtn_, VoiceHotkeyText(h).c_str());
        InvalidateRect(voiceHotkeyBtn_, nullptr, TRUE);
    }
    MarkDirty();
    UpdateArmed();
    InvalidateRect(macroList_, nullptr, FALSE);
    // 录制完立即写盘：以前只标脏、要点“保存”才落盘，程序重启后热键又变回旧的，
    // 看起来就是“设置了不生效”。保存失败时保留脏标记，由用户稍后手动保存。
    if (SaveInternal(false)) {
        SetNotice(NoticeKind::Success, L"语音热键已设为并保存：" + VoiceHotkeyText(h) + L"（立即生效）",
                  2800);
    }
}

// 语音热键是否已被其它宏（或文本宏的键盘触发键）占用；ignoreMacro 是当前正在编辑的宏自身。
bool App::VoiceHotkeyTaken(const VoiceHotkey& hotkey, size_t ignoreMacro) const {
    if (settings_.trigger.type == TriggerType::Keyboard &&
        settings_.trigger.modifiers == hotkey.modifiers && settings_.trigger.key == hotkey.key) {
        return true;
    }
    for (size_t i = 0; i < settings_.macros.size(); ++i) {
        if (i == ignoreMacro) continue;
        const Macro& other = settings_.macros[i];
        if (other.kind == MacroKind::Voice && other.voiceHotkey.modifiers == hotkey.modifiers &&
            other.voiceHotkey.key == hotkey.key) {
            return true;
        }
    }
    return false;
}

void App::OnMicSelectionChanged() {
    if (loadingVoiceUi_) return;
    Macro* m = ActiveMacro();
    if (!m || m->kind != MacroKind::Voice || !micCombo_) return;
    const int sel = static_cast<int>(SendMessageW(micCombo_, CB_GETCURSEL, 0, 0));
    std::wstring device;
    if (sel > 0) {
        const int len = static_cast<int>(SendMessageW(micCombo_, CB_GETLBTEXTLEN,
                                                      static_cast<WPARAM>(sel), 0));
        if (len > 0) {
            std::wstring text(static_cast<size_t>(len) + 1, L'\0');
            SendMessageW(micCombo_, CB_GETLBTEXT, static_cast<WPARAM>(sel),
                         reinterpret_cast<LPARAM>(text.data()));
            text.resize(static_cast<size_t>(len));
            const std::vector<MicDeviceInfo> devices = ListMicDevices();
            bool found = false;
            for (const MicDeviceInfo& d : devices) {
                if (d.name == text) {
                    device = d.name;
                    found = true;
                    break;
                }
            }
            if (!found) {
                // 可能是“（当前不可用）”占位项，或已拔出的设备：保持名称不变。
                if (text.find(L"（当前不可用）") == std::wstring::npos) device = text;
            }
        }
    }
    if (m->micDevice == device) return;
    m->micDevice = device;
    MarkDirty();
    InvalidateRect(macroList_, nullptr, FALSE);
    SetNotice(NoticeKind::Success,
              device.empty() ? L"麦克风已设为：系统默认" : L"麦克风已设为：" + device, 2400);
}

void App::OnVoiceMaxSecondsChanged() {
    // 已取消“最长录音时间”设置：语音宏按住说话没有时长上限，连续监听一直到手动停止。
}

void App::OnDeleteMacro() {
    if (settings_.macros.size() <= 1) {
        SetNotice(NoticeKind::Warning, L"至少需要保留一个宏。", 2400);
        return;
    }
    Macro* active = ActiveMacro();
    if (!active) return;
    const std::wstring shownName = active->name.empty() ? L"未命名宏" : active->name;
    const std::wstring question = L"确定删除宏“" + shownName + L"”吗？\n\n删除后请点击“保存设置”写入磁盘。";
    if (MessageBoxW(hwnd_, question.c_str(), L"删除宏", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) !=
        IDYES) {
        return;
    }
    const int index = settings_.activeIndex;
    if (index >= 0 && static_cast<size_t>(index) < settings_.macros.size()) {
        std::wstring& text = settings_.macros[static_cast<size_t>(index)].text;
        std::fill(text.begin(), text.end(), L'\0');
        settings_.macros.erase(settings_.macros.begin() + index);
    }
    settings_.activeIndex = min(index, static_cast<int>(settings_.macros.size()) - 1);
    RefreshMacroList();
    LoadMacroIntoUi();
    MarkDirty();
    UpdateArmed();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void App::OnRhythm(int id) {
    int value = kPresetBalancedMs;
    if (id == IDC_RHYTHM_FAST) value = kPresetFastMs;
    if (id == IDC_RHYTHM_STABLE) value = kPresetStableMs;
    if (settings_.intervalMs == static_cast<unsigned>(value)) return;
    settings_.intervalMs = static_cast<unsigned>(value);
    for (HWND button : rhythmBtn_) {
        if (button) InvalidateRect(button, nullptr, TRUE);
    }
    MarkDirty();
}

void App::SetEnabled(bool enabled) {
    if (settings_.enabled == enabled) return;
    settings_.enabled = enabled;
    enabledAtomic_.store(enabled, std::memory_order_release);
    if (!enabled && typing_.load(std::memory_order_acquire)) {
        typingCancel_.store(true, std::memory_order_release);
    }
    if (!enabled) {
        if (voiceRecording_ || voiceStopping_ || voiceBusy_.load(std::memory_order_acquire)) {
            CancelVoiceRecording();
        }
    }
    MarkDirty();
    UpdateArmed();
    UpdateToggleButton();
    UpdateTrayTip();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void App::MarkDirty() {
    if (!dirty_) {
        dirty_ = true;
        UpdateTitle();
    }
    ClearNotice();
    InvalidateFooter();
}

// ---------------------------------------------------------------------------
// Typing
// ---------------------------------------------------------------------------

bool App::ActivateTargetWindow(HWND target) {
    if (target == nullptr || !IsWindow(target)) return false;
    if (GetForegroundWindow() == target) return true;
    if (IsIconic(target)) ShowWindow(target, SW_RESTORE);
    const HWND foreground = GetForegroundWindow();
    const HWND foregroundRoot = foreground ? GetAncestor(foreground, GA_ROOT) : nullptr;
    const DWORD foregroundThread =
        foregroundRoot ? GetWindowThreadProcessId(foregroundRoot, nullptr) : 0;
    const DWORD currentThread = GetCurrentThreadId();
    const bool attached = foregroundThread != 0 && foregroundThread != currentThread &&
                          AttachThreadInput(currentThread, foregroundThread, TRUE) != FALSE;
    BringWindowToTop(target);
    SetForegroundWindow(target);
    if (attached) AttachThreadInput(currentThread, foregroundThread, FALSE);
    for (int i = 0; i < 8 && GetForegroundWindow() != target; ++i) {
        Sleep(5);
        if (i == 2) SetForegroundWindow(target);
    }
    if (GetForegroundWindow() != target) return false;

    // SetForegroundWindow alone can leave keyboard focus on the target's top-level
    // window rather than the input control under the cursor. Attach to the target's
    // input queue and focus the child under the cursor, as a normal click would.
    POINT pt{};
    if (GetCursorPos(&pt)) {
        const HWND under = WindowFromPoint(pt);
        if (under != nullptr && (under == target || IsChild(target, under) != FALSE)) {
            const DWORD targetThread = GetWindowThreadProcessId(under, nullptr);
            const bool focusAttached = targetThread != 0 && targetThread != currentThread &&
                                       AttachThreadInput(currentThread, targetThread, TRUE) != FALSE;
            SetFocus(under);
            if (focusAttached) AttachThreadInput(currentThread, targetThread, FALSE);
        }
    }
    return true;
}

void App::OnHookTrigger(HWND hookTarget) {
    if (!settings_.enabled || typing_.load(std::memory_order_acquire)) return;
    if (voiceRecording_ || voiceStopping_ || voiceBusy_.load(std::memory_order_acquire)) return;
    const Macro* p = ActiveMacro();
    if (!p) return;
    if (p->kind != MacroKind::Text) return;  // 语音宏不响应文本触发键
    if (p->text.empty()) {
        SetNotice(NoticeKind::Warning, L"当前宏为空，未发送任何内容。", 2600);
        return;
    }
    HWND target = hookTarget;
    if (target == nullptr || !IsWindow(target)) target = GetForegroundWindow();
    if (target == nullptr || !IsWindow(target)) {
        SetNotice(NoticeKind::Warning, L"没有可用的目标窗口，未发送任何内容。", 3000);
        return;
    }
    if (GetForegroundWindow() != target) {
        if (settings_.trigger.type == TriggerType::Keyboard) {
            SetNotice(NoticeKind::Warning, L"未发送：前台窗口已切换。", 3600);
            return;
        }
        // A mouse trigger may be pressed over an inactive window (for example an
        // RDP client while MidKey still has focus). Activate the window under the
        // cursor, then let the worker verify the foreground again after settling.
        if (!ActivateTargetWindow(target)) {
            SetNotice(NoticeKind::Warning,
                      L"无法激活光标下的窗口，请先左键单击目标输入框后重试。", 4200);
            return;
        }
    }
    StartTyping(p->text, target);
}

void App::StartTyping(std::wstring text, HWND targetForeground) {
    if (typing_.load(std::memory_order_acquire)) return;
    if (typingThread_.joinable()) typingThread_.join();
    typingCancel_.store(false, std::memory_order_release);
    typing_.store(true, std::memory_order_release);
    UpdateArmed();
    ClearNotice();
    InvalidateFooter();

    const HWND hwnd = hwnd_;
    const unsigned interval = settings_.intervalMs;
    const std::uintptr_t expected =
        reinterpret_cast<std::uintptr_t>(targetForeground);
    typingThread_ = std::thread([this, hwnd, text = std::move(text), interval, expected]() {
        TypingResult result = SendTypingPlan(text, interval, kLeadDelayMs, typingCancel_, expected);
        {
            std::lock_guard<std::mutex> lock(resultMutex_);
            pendingResult_ = result;
        }
        if (hwnd != nullptr) PostMessageW(hwnd, kMsgTypingDone, 0, 0);
    });
}

void App::OnTypingDone() {
    if (typingThread_.joinable()) typingThread_.join();
    TypingResult result;
    {
        std::lock_guard<std::mutex> lock(resultMutex_);
        result = pendingResult_;
    }
    typing_.store(false, std::memory_order_release);
    typingCancel_.store(false, std::memory_order_release);
    UpdateArmed();

    switch (result.stop) {
        case TypingStop::Completed:
            SetNotice(NoticeKind::Success,
                      L"已发送 " + std::to_wstring(result.sentTokens) + L" 个按键。", 2600);
            break;
        case TypingStop::Cancelled:
            SetNotice(NoticeKind::Info, L"已取消输入。", 2400);
            break;
        case TypingStop::OwnWindowFocused:
            SetNotice(NoticeKind::Warning, L"未发送：当前焦点在本程序窗口。", 3600);
            break;
        case TypingStop::ForegroundChanged:
            SetNotice(NoticeKind::Warning, L"未发送：等待期间前台窗口已切换。", 3600);
            break;
        case TypingStop::InputRejected:
            SetNotice(NoticeKind::Error,
                      L"系统拒绝发送按键（错误 " + std::to_wstring(result.error) +
                          L"）。请尝试以管理员身份运行本程序。",
                      8000);
            break;
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

// ---------------------------------------------------------------------------
// 语音宏：按住语音宏自己的热键说话，录音的同时通过命名管道实时喂给豆包输入法
// 自带的 SAMI 流式识别引擎（ImeService.exe --test-sami），引擎边识别边返回实时
// 中间结果（并在停顿/结束时做二次矫正）；松开热键后等待最终矫正结果，
// 再用 SendInput 键入目标窗口。录音/识别期间右上角显示实时字幕小窗。
// ---------------------------------------------------------------------------

std::wstring App::VoiceHotkeyText(const VoiceHotkey& hotkey) const {
    return VoiceHotkeyDisplay(hotkey, KeyDisplayName(hotkey.key));
}

std::wstring App::MacroListMeta(const Macro& m) const {
    if (m.kind == MacroKind::Voice) {
        std::wstring meta = L"语音 · 按住 " + VoiceHotkeyText(m.voiceHotkey);
        if (!m.micDevice.empty()) meta += L" · " + m.micDevice;
        return meta;
    }
    if (m.text.empty()) return L"文本 · 未设置";
    return L"文本 · 已设置 " + std::to_wstring(CountChars(m.text)) + L" 个字符";
}

// 工作线程（录音回调 / 引擎 stdout 读取线程）只把结果写进 voiceMutex_ 并投递消息。
void App::VoicePcmCallback(void* user, const unsigned char* pcm, size_t bytes) {
    auto* app = static_cast<App*>(user);
    if (app == nullptr || app->voiceStream_ == nullptr) return;
    app->voiceStream_->Feed(pcm, bytes);
}

void App::VoiceInterimCallback(void* user, const std::wstring& text) {
    auto* app = static_cast<App*>(user);
    if (app == nullptr) return;
    {
        std::lock_guard<std::mutex> lock(app->voiceMutex_);
        app->voiceInterimText_ = text;
    }
    app->voiceInterimDirty_ = true;
    // 已有未处理的刷新消息时不再重复投递：UI 线程处理时会读取最新文本，
    // 避免引擎高频输出时消息队列堆积（长句时曾导致 UI 线程被刷屏拖死）。
    if (!app->voiceInterimPosted_.exchange(true, std::memory_order_acq_rel) &&
        app->hwnd_ != nullptr) {
        PostMessageW(app->hwnd_, kMsgVoiceInterim, 0, 0);
    }
}

void App::VoiceSnapshotCallback(void* user, const StreamSnapshot& snapshot) {
    auto* app = static_cast<App*>(user);
    if (app == nullptr) return;
    {
        std::lock_guard<std::mutex> lock(app->voiceMutex_);
        app->voiceInterimText_ = snapshot.fullText;
        app->voiceStableText_ = snapshot.stableText;
    }
    app->voiceInterimDirty_ = true;
    if (!app->voiceInterimPosted_.exchange(true, std::memory_order_acq_rel) &&
        app->hwnd_ != nullptr) {
        PostMessageW(app->hwnd_, kMsgVoiceInterim, 0, 0);
    }
}

void App::OnVoiceInterim() {
    voiceInterimDirty_ = false;
    voiceInterimPosted_.store(false, std::memory_order_release);
    std::wstring full;
    std::wstring stable;
    {
        std::lock_guard<std::mutex> lock(voiceMutex_);
        full = voiceInterimText_;
        stable = voiceStableText_;
    }
    // 本轮的「可显示文本」= 已定稿前缀（跨帧累计，不再被引擎改写） + 当前仍在变的尾部。
    // 注意不能直接用 full：某些帧（如 vad_finished 整段最终帧）的 results[0] 只包含最近一段，
    // 直接拼接会把本轮前面已经说过的内容顶掉；stable 是跨帧累计的完整前缀。
    const std::wstring roundText = (stable.size() > full.size()) ? stable : full;
    if (roundText.size() > fullRoundSeen_.size() &&
        (fullRoundSeen_.empty() || roundText.compare(0, fullRoundSeen_.size(), fullRoundSeen_) == 0)) {
        fullRoundSeen_ = roundText;
    }
    const std::wstring combined = voiceSessionPrefix_ + roundText;
    hudText_ = combined;  // HUD 显示跨轮完整累计文本
    UpdateVoiceHud();
    UpdateTranscriptWindow(combined);
    SaveRecordSnapshot(combined, false);
    if (settings_.voice.h5Enabled) {
        h5State_.original = combined;
        h5State_.listening = voiceRecording_ && !voiceStopping_;
        h5State_.translating = translateEnabled_ && translateRunning_;
        ++h5State_.seq;
        PushH5State();
        if (settings_.voice.h5Translate) RequestTranslation(combined, false);
    }
}

// 引擎会话意外结束（未出错且用户仍在监听）时接着开一个新会话继续听。
// 真实引擎在用户点“停止监听”前不会自己退出，正常路径走不到这里。
void App::ContinueListenAfterRound() {
    const Macro* m = ActiveMacro();
    if (m == nullptr || m->kind != MacroKind::Voice) {
        voiceListening_ = false;
        if (startListenBtn_) {
            SetWindowTextW(startListenBtn_, L"开始监听");
            InvalidateRect(startListenBtn_, nullptr, TRUE);
        }
        return;
    }
    voiceMacroIndex_ = settings_.activeIndex;
    StartVoiceRecording();
}

// 连续监听（“开始监听”按钮 / 按住热键）与按住说话共用这一套启动流程。
void App::StartVoiceRecording() {
    if (voiceRecording_ || voiceStopping_ || voiceBusy_.load(std::memory_order_acquire)) return;
    if (!settings_.voice.enabled) {
        SetNotice(NoticeKind::Info, L"语音宏已停用（托盘菜单“启用语音宏”可打开）。", 2600);
        return;
    }
    if (!settings_.enabled) {
        SetNotice(NoticeKind::Info, L"已暂停，语音热键不生效。", 2400);
        return;
    }
    if (typing_.load(std::memory_order_acquire)) {
        SetNotice(NoticeKind::Info, L"正在输入宏，请稍候再试。", 2200);
        return;
    }
    const Macro* m = (voiceMacroIndex_ >= 0 &&
                      static_cast<size_t>(voiceMacroIndex_) < settings_.macros.size())
                         ? &settings_.macros[static_cast<size_t>(voiceMacroIndex_)]
                         : nullptr;
    if (m == nullptr || m->kind != MacroKind::Voice) {
        m = ActiveMacro();
        if (m == nullptr || m->kind != MacroKind::Voice) return;
        voiceMacroIndex_ = settings_.activeIndex;
    }
    const int voiceIndex = voiceMacroIndex_;
    const std::wstring engine = settings_.voice.engineExe.empty()
                                    ? DefaultDoubaoEnginePath()
                                    : settings_.voice.engineExe;
    DoubaoAsr probe;
    probe.SetEngineExe(engine);
    std::wstring error;
    if (!probe.IsAvailable(&error)) {
        SetNotice(NoticeKind::Error, error, 6000);
        return;
    }
    // 连续监听可以由本程序窗口里的“开始监听”按钮启动，此时前台就是本程序：
    // 目标窗口取最近一次外部前台窗口或本程序之外的顶层窗口，之后由 kTimerTrackForeground 跟踪。
    HWND fg = GetForegroundWindow();
    const bool ownFg = fg != nullptr && IsOwnWindow(fg);
    if (!ownFg) {
        voiceTarget_ = fg;
    } else if (voiceListening_) {
        // 连续监听由本程序里的“开始监听”按钮触发：保留之前跟踪到的外部目标窗口；
        // 尚无目标时取最近一次外部前台窗口。
        if (voiceTarget_ == nullptr || !IsWindow(voiceTarget_)) {
            voiceTarget_ = FindExternalTargetWindow();
            if (voiceTarget_ != nullptr) lastExternalTitle_ = WindowTitleOf(voiceTarget_);
        }
    } else {
        SetNotice(NoticeKind::Warning, L"请先把焦点放到目标输入窗口再按语音热键。", 3600);
        return;
    }
    if (!ownFg) lastExternalTitle_ = WindowTitleOf(voiceTarget_);
    if (voiceTarget_ == nullptr || !IsWindow(voiceTarget_)) {
        // 连续监听允许没有外部目标窗口（只显示字幕，不自动键入）。
        if (!voiceListening_) {
            SetNotice(NoticeKind::Warning, L"没有可用的目标窗口，无法录音。", 3000);
            return;
        }
    }
    voiceResultText_.clear();
    voiceResultError_.clear();
    voiceAutoRestart_ = false;
    {
        std::lock_guard<std::mutex> lock(voiceMutex_);
        voiceInterimText_.clear();
        voiceStableText_.clear();
        voiceInterimDirty_ = false;
    }
    voiceInterimPosted_.store(false, std::memory_order_release);
    voiceSessionPrefix_ = transcriptBase_;
    hudText_ = voiceSessionPrefix_;
    fullRoundSeen_.clear();
    {
        const unsigned deviceIndex = ResolveMicDeviceIndex(m->micDevice);
        const std::wstring hotkeyText = VoiceHotkeyText(m->voiceHotkey);
        error.clear();
        if (!voiceRecorder_.Start(deviceIndex, nullptr, nullptr, &error)) {
            voiceListening_ = false;
            if (startListenBtn_) {
                SetWindowTextW(startListenBtn_, L"开始监听");
                InvalidateRect(startListenBtn_, nullptr, TRUE);
            }
            SetNotice(NoticeKind::Error, error, 4000);
            return;
        }
        voiceRecording_ = true;
        voiceStopping_ = false;
        voiceStartTick_ = GetTickCount64();
        if (transcriptStartTick_ == 0) transcriptStartTick_ = voiceStartTick_;
        if (voiceStream_) voiceStream_.reset();
        voiceStream_ = std::make_unique<DoubaoStream>();
        if (!voiceStream_->Start(engine, nullptr, nullptr, &error)) {
            voiceRecorder_.Cancel();
            voiceRecording_ = false;
            voiceStream_.reset();
            voiceListening_ = false;
            if (startListenBtn_) {
                SetWindowTextW(startListenBtn_, L"开始监听");
                InvalidateRect(startListenBtn_, nullptr, TRUE);
            }
            SetNotice(NoticeKind::Error, L"语音引擎启动失败：" + error, 4000);
            return;
        }
        // 实时回显：录音线程回调里直接把 PCM 喂给引擎（不阻塞录音），
        // 引擎 stdout 的中间结果由 DoubaoStream 的后台线程解析后 Post 给 UI 刷新字幕。
        voiceRecorder_.SetDataCallback(&App::VoicePcmCallback, this);
        // 快照回调同时给出累计文本与已定稿前缀（实时转录窗口 / H5 字幕只替换未定稿尾部）。
        voiceStream_->SetSnapshotCallback(&App::VoiceSnapshotCallback, this);
        voiceStream_->SetInterimCallback(&App::VoiceInterimCallback, this);
        (void)voiceIndex;
        // 不再设置最长录音时间定时器：按住说话没有时长上限，松开即结束；
        // 连续监听则一直识别到再次点击“停止监听”。
        // 后台每 50ms 跟踪一次前台窗口，连续监听期间切换窗口会自动重新指定输入目标。
        if (hwnd_) SetTimer(hwnd_, kTimerTrackForeground, 50, nullptr);
        h5State_.original = voiceSessionPrefix_;
        h5State_.translation.clear();
        ++h5State_.seq;
        h5State_.listening = true;
        PushH5State();
        if (settings_.voice.h5Translate) {
            ResetTranslationState();
        }
        if (voiceListening_) {
            SetNotice(NoticeKind::Info, L"正在监听… 再点「停止监听」或按 Esc 结束", 0);
        } else {
            SetNotice(NoticeKind::Info, L"正在录音… 松开「" + hotkeyText + L"」结束（Esc 取消）", 0);
        }
        PositionVoiceHud();
        UpdateVoiceHud();  // 显示 hudText_（= 本轮开始时的累积前缀）
        // 「显示右上角监听窗口」关掉时不显示小窗。
        if (settings_.voice.showHud) {
            ShowWindow(voiceHud_, SW_SHOWNOACTIVATE);
        } else if (voiceHud_ != nullptr) {
            ShowWindow(voiceHud_, SW_HIDE);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        InvalidateRect(startListenBtn_, nullptr, TRUE);
    }
}

void App::StopVoiceRecording(bool recognize) {
    if (!voiceRecording_) return;
    voiceRecording_ = false;
    voiceStopping_ = true;  // 正在等引擎最终结果；HUD 显示“正在识别…”
    if (hwnd_) KillTimer(hwnd_, kTimerTrackForeground);
    const bool wasListen = voiceListening_;
    // 累计说话时长（标题栏的速度 = 字数 / 累计说话时长）。
    if (transcriptStartTick_ != 0) {
        transcriptSpokenMs_ += GetTickCount64() - transcriptStartTick_;
        transcriptStartTick_ = 0;
    }
    const std::vector<unsigned char> pcm = voiceRecorder_.Stop();
    const ULONGLONG elapsedMs = GetTickCount64() - voiceStartTick_;
    auto endActiveListen = [&]() {
        // 本轮无效（太短/静音）或取消：连续监听到此结束，复位按钮。
        voiceStopping_ = false;
        voiceListening_ = false;
        voiceListenStopPending_ = false;
        voiceAutoRestart_ = false;
        voiceListenStopOnKeyUp_ = false;
        h5State_.listening = false;
        ++h5State_.seq;
        PushH5State();
        DestroyVoiceHud();
        if (startListenBtn_) {
            SetWindowTextW(startListenBtn_, L"开始监听");
            InvalidateRect(startListenBtn_, nullptr, TRUE);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
    };
    if (!recognize) {
        CancelVoiceRecording();
        return;
    }
    if (pcm.size() < kMinVoicePcmBytes) {
        if (voiceStream_) voiceStream_->Cancel();
        voiceStream_.reset();
        endActiveListen();
        SetNotice(NoticeKind::Warning,
                  L"录音太短（" + std::to_wstring(elapsedMs) + L" ms），已取消。", 2800);
        return;
    }
    if (PcmRmsDbfs(pcm) < kSilentPcmDbfs) {
        if (voiceStream_) voiceStream_->Cancel();
        voiceStream_.reset();
        endActiveListen();
        SetNotice(NoticeKind::Warning, L"没有检测到麦克风声音，请检查输入设备。", 4200);
        return;
    }
    if (voiceThread_.joinable()) voiceThread_.join();

    const unsigned audioMs = static_cast<unsigned>(pcm.size() / 32);  // 32 字节/ms
    // 自动重启会话时不等整段录音时长：引擎可能已经不再回应，最多等 8 秒就收尾开新会话，
    // 避免监听空窗太久。用户自己停止时仍按整段时长等最终矫正结果。
    const bool autoRestart = voiceAutoRestart_;
    const unsigned timeoutMs = autoRestart ? min(audioMs + 25000u, 8000u) : audioMs + 25000u;

    voiceBusy_.store(true, std::memory_order_release);
    voiceCancel_.store(false, std::memory_order_release);
    // 只有用户停止才置 stopPending；自动重启必须让 OnVoiceRecognized 继续下一轮。
    voiceListenStopPending_ = wasListen && !autoRestart;
    voiceListenStopOnKeyUp_ = false;
    SetNotice(NoticeKind::Info, L"正在识别语音…", 0);
    UpdateVoiceHud();

    const HWND hwnd = hwnd_;
    std::unique_ptr<DoubaoStream> stream = std::move(voiceStream_);
    voiceThread_ = std::thread([this, hwnd, stream = std::move(stream), timeoutMs]() mutable {
        std::wstring err;
        bool canceled = false;
        std::wstring text = stream->Finish(timeoutMs, &err, &voiceCancel_, &canceled);
        {
            std::lock_guard<std::mutex> lock(voiceMutex_);
            voiceResultText_ = std::move(text);
            voiceResultError_ = canceled ? std::wstring() : std::move(err);
        }
        if (hwnd != nullptr) PostMessageW(hwnd, kMsgVoiceRecognized, 0, 0);
    });
}

void App::CancelVoiceRecording() {
    voiceAutoRestart_ = false;
    if (voiceRecording_) {
        voiceRecording_ = false;
        voiceRecorder_.Cancel();
    }
    if (voiceStream_) {
        voiceStream_->Cancel();
        voiceStream_.reset();
    }
    if (voiceThread_.joinable()) voiceThread_.join();
    voiceListening_ = false;
    voiceListenStopPending_ = false;
    voiceListenStopOnKeyUp_ = false;
    voiceStopping_ = false;
    voiceBusy_.store(false, std::memory_order_release);
    voiceCancel_.store(false, std::memory_order_release);
    if (hwnd_) KillTimer(hwnd_, kTimerTrackForeground);
    if (startListenBtn_) {
        SetWindowTextW(startListenBtn_, L"开始监听");
        InvalidateRect(startListenBtn_, nullptr, TRUE);
    }
    h5State_.listening = false;
    h5State_.translating = false;
    ++h5State_.seq;
    PushH5State();
    DestroyVoiceHud();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void App::OnVoiceCancel() {
    if (voiceRecording_ || voiceStopping_) {
        CancelVoiceRecording();
        SetNotice(NoticeKind::Info, L"已取消语音识别。", 2400);
    }
}

void App::OnVoiceRecognized() {
    if (voiceThread_.joinable()) voiceThread_.join();
    std::wstring text;
    std::wstring error;
    {
        std::lock_guard<std::mutex> lock(voiceMutex_);
        text = voiceResultText_;
        error = voiceResultError_;
    }
    voiceResultText_.clear();
    voiceResultError_.clear();
    const bool stoppedFromListen = voiceListenStopPending_;
    voiceListenStopPending_ = false;
    const bool autoRestart = voiceAutoRestart_;
    voiceAutoRestart_ = false;
    voiceStopping_ = false;
    voiceBusy_.store(false, std::memory_order_release);
    const bool canceled = voiceCancel_.load(std::memory_order_acquire);
    voiceCancel_.store(false, std::memory_order_release);
    const bool wasListening = voiceListening_;
    // 连续监听中：本轮是引擎因停顿分段自动结束、或到点自动重启（用户没有点“停止监听”），
    // 要继续下一轮。自动重启时即使收尾超时/出错也续听——本轮文本已并入累计，新会话照常开始。
    const bool restart =
        wasListening && (autoRestart || !stoppedFromListen) && !canceled && (error.empty() || autoRestart);
    if (startListenBtn_) {
        // 续听时保持“停止监听”；真正停止时在下面复位。
        SetWindowTextW(startListenBtn_, restart ? L"停止监听" : L"开始监听");
        InvalidateRect(startListenBtn_, nullptr, TRUE);
    }
    h5State_.listening = restart;
    h5State_.translating = false;
    ++h5State_.seq;
    PushH5State();
    if (!restart) DestroyVoiceHud();
    InvalidateRect(hwnd_, nullptr, FALSE);

    if (canceled) {
        // 取消：连续监听直接结束（不再自动续听）。
        voiceListening_ = false;
        if (startListenBtn_) {
            SetWindowTextW(startListenBtn_, L"开始监听");
            InvalidateRect(startListenBtn_, nullptr, TRUE);
        }
        SetNotice(NoticeKind::Info, L"已取消语音识别。", 2400);
        return;
    }
    if (!error.empty() && !restart) {
        voiceListening_ = false;
        if (startListenBtn_) {
            SetWindowTextW(startListenBtn_, L"开始监听");
            InvalidateRect(startListenBtn_, nullptr, TRUE);
        }
        SetNotice(NoticeKind::Warning, L"语音识别失败：" + error, 6000);
        ShowBalloon(L"语音识别失败", error.c_str());
        return;
    }
    text = Trim(text);
    if (stoppedFromListen || wasListening) {
        // 连续监听/按住说话结束：引擎在管道 EOF 后给出最终矫正文本。
        // 真实引擎一个会话会一直累积输出（中间只在 VAD 停顿处做二次矫正），所以本轮文本
        // 直接并入累计前缀，方便再次开始监听/重启引擎会话时接着往后拼。
        // 引擎的 [finished: 1] 是本轮权威文本，但实测在某些切分点（VAD 在句子中间切段）
        // 它只包含后半句；本轮实时帧里已经出现过的累计文本（含已定稿前缀）才是完整的。
        // 规则：最终文本是累计文本的某个「词尾后缀」时用累计文本（它包含完整本轮内容），
        // 否则以最终文本为准（二次矫正会改写同音字，不能用旧的实时文本覆盖）。
        std::wstring roundSeen;   // 本轮已出现过的最大累计文本（不含会话前缀）
        {
            std::lock_guard<std::mutex> lock(voiceMutex_);
            roundSeen = voiceStableText_;
            if (roundSeen.size() > fullRoundSeen_.size()) fullRoundSeen_ = roundSeen;
        }
        (void)roundSeen;
        std::wstring seen = fullRoundSeen_;
        if (seen.empty()) seen = text;
        if (text.empty()) {
            text = seen;
        } else if (seen.size() > text.size() && IsWholeWordSuffix(seen, text)) {
            // 最终文本只是累计文本的句尾部分（中途切段导致）：保留完整本轮文本。
            text = seen;
        } else if (seen.size() > text.size() && text.find(L' ') == std::wstring::npos &&
                   seen.find(text) != std::wstring::npos) {
            text = seen;
        }
        fullRoundSeen_.clear();
        const std::wstring combined = voiceSessionPrefix_ + text;
        if (!text.empty()) {
            voiceSessionPrefix_ = combined;
            {
                std::lock_guard<std::mutex> lock(voiceMutex_);
                voiceInterimText_ = text;
                voiceStableText_ = text;
            }
            hudText_ = combined;
            // 本轮终点文本是权威最终结果：转录窗口已打开 -> 合并进用户当前文本；
            // 未打开 -> 直接把累积基准设为它（覆盖本轮过程中记住的未定稿尾部）。
            UpdateTranscriptWindow(combined);
            transcriptBase_ = combined;
            SaveRecordSnapshot(combined, true);
            if (settings_.voice.h5Enabled) {
                h5State_.original = combined;
                h5State_.translation.clear();
                ++h5State_.seq;
                PushH5State();
                if (settings_.voice.h5Translate) RequestTranslation(combined, true);
            }
        }
        // 本轮结束（有最终结果）时把还在等的候选原文立即送去翻译，不等稳定时间。
        FlushPendingTranslation(true);
        if (restart) {
            voiceListening_ = true;
            // 立刻开始下一轮（HUD 保持显示“正在听…”）；voiceTarget_ 沿用跟踪到的外部窗口。
            ContinueListenAfterRound();
            return;
        }
        voiceListening_ = false;
        if (startListenBtn_) {
            SetWindowTextW(startListenBtn_, L"开始监听");
            InvalidateRect(startListenBtn_, nullptr, TRUE);
        }
        if (text.empty()) {
            SetNotice(NoticeKind::Info, L"已停止监听。", 2000);
        } else {
            SetNotice(NoticeKind::Success, L"监听已停止，识别文本已更新到字幕。", 2800);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    // 按住说话模式：把最终文本键入目标窗口。
    if (text.empty()) {
        SetNotice(NoticeKind::Warning, L"没有识别出文字。", 3200);
        return;
    }
    HWND target = voiceTarget_;
    if (target == nullptr || !IsWindow(target)) target = GetForegroundWindow();
    if (target == nullptr || !IsWindow(target)) {
        SetNotice(NoticeKind::Warning, L"没有可用的目标窗口，识别结果未发送。", 3200);
        return;
    }
    if (GetForegroundWindow() != target) {
        SetNotice(NoticeKind::Warning, L"未发送：识别期间前台窗口已切换。", 4200);
        return;
    }
    if (typing_.load(std::memory_order_acquire)) {
        SetNotice(NoticeKind::Warning, L"正在输入宏，识别结果未发送。", 3200);
        return;
    }
    StartTyping(text, target);
}

// ---------------------------------------------------------------------------
// 「开始监听」连续监听 + 实时转录窗口 + H5/Ollama
// ---------------------------------------------------------------------------

// “开始监听”按钮：启动/停止连续监听（不依赖按住语音热键；Esc 也能停止）。
void App::OnStartListenClicked() {
    if (voiceRecording_) {
        StopVoiceRecording(true);
        return;
    }
    if (voiceStopping_ || voiceBusy_.load(std::memory_order_acquire)) {
        SetNotice(NoticeKind::Info, L"正在等待上一次识别的结果…", 2000);
        return;
    }
    const Macro* m = ActiveMacro();
    if (m == nullptr || m->kind != MacroKind::Voice) return;
    voiceMacroIndex_ = settings_.activeIndex;
    StartListenMode();
}

void App::StartListenMode() {
    // 连续监听：先记住当前前台（若不是本程序）作为目标窗口；若本程序就在前台，
    // 则从最近的外部窗口里挑一个（找不到也可以继续，只是不自动键入）。
    HWND fg = GetForegroundWindow();
    if (fg != nullptr && IsWindow(fg) && !IsOwnWindow(fg)) {
        voiceTarget_ = fg;
        lastExternalTitle_ = WindowTitleOf(fg);
    } else if (voiceTarget_ == nullptr || !IsWindow(voiceTarget_)) {
        voiceTarget_ = FindExternalTargetWindow();
        if (voiceTarget_ != nullptr) lastExternalTitle_ = WindowTitleOf(voiceTarget_);
    }
    voiceListening_ = true;
    voiceListenStopOnKeyUp_ = false;
    voiceStartedByHotkeyHold_ = false;
    if (startListenBtn_) {
        SetWindowTextW(startListenBtn_, L"停止监听");
        InvalidateRect(startListenBtn_, nullptr, TRUE);
    }
    StartVoiceRecording();
}

void App::OnTranscriptButton() {
    if (transcriptWnd_ != nullptr && IsWindow(transcriptWnd_)) {
        CloseTranscriptWindow();
    } else {
        OpenTranscriptWindow();
    }
}

void App::OpenTranscriptWindow() {
    if (transcriptWnd_ != nullptr && IsWindow(transcriptWnd_)) {
        if (IsIconic(transcriptWnd_)) ShowWindow(transcriptWnd_, SW_RESTORE);
        ShowWindow(transcriptWnd_, SW_SHOW);
        SetForegroundWindow(transcriptWnd_);
        return;
    }
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int w = min(S(640), static_cast<int>(work.right - work.left) - S(40));
    const int h = min(S(460), static_cast<int>(work.bottom - work.top) - S(40));
    int x = static_cast<int>(work.right) - w - S(24);
    int y = static_cast<int>(work.top) + S(24);
    if (voiceHud_ != nullptr && IsWindow(voiceHud_)) {
        RECT hr{};
        GetWindowRect(voiceHud_, &hr);
        if (hr.right > x && hr.left < x + w && hr.bottom > y && hr.top < y + h) {
            y = hr.bottom + S(12);
        }
    }
    transcriptWnd_ = CreateWindowExW(WS_EX_APPWINDOW, kTranscriptClass, (std::wstring(L"实时转录 · ") + kAppName).c_str(),
                                     WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, w, h, nullptr,
                                     nullptr, instance_, this);
    if (transcriptWnd_ == nullptr) {
        SetNotice(NoticeKind::Error, L"无法打开实时转录窗口。", 2600);
        return;
    }
    transcriptEdit_ = CreateWindowExW(
        0, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL |
            ES_WANTRETURN | ES_LEFT | ES_NOHIDESEL,
        S(12), S(12), w - S(32), h - S(70), transcriptWnd_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TRANSCRIPT_EDIT)), instance_, nullptr);
    if (transcriptEdit_ != nullptr) {
        SendMessageW(transcriptEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(fontContent_), TRUE);
        SendMessageW(transcriptEdit_, EM_SETLIMITTEXT, 0, 0);
        // 打开时恢复当前累积的识别文本；此刻正在监听的话，后续由 UpdateTranscriptWindow 增量更新。
        // 文本框不锁定光标：识别文本自动追加到末尾，用户随时可点进前面的错漏处手动修正。
        transcriptOurs_ = transcriptBase_;
        if (!transcriptBase_.empty()) {
            SetWindowTextW(transcriptEdit_, transcriptBase_.c_str());
            SendMessageW(transcriptEdit_, EM_SETSEL, static_cast<WPARAM>(-1), static_cast<LPARAM>(-1));
        }
    }
    ShowWindow(transcriptWnd_, SW_SHOWNOACTIVATE);
    UpdateWindow(transcriptWnd_);
    transcriptTitleTick_ = 0;  // 强制刷新一次标题
    UpdateTranscriptTitle();
    InvalidateRect(transcriptBtn_, nullptr, TRUE);
    SetNotice(NoticeKind::Info, L"实时转录窗口已打开：识别文本实时追加，前面的内容可手动修改。", 3200);
}

void App::CloseTranscriptWindow() {
    if (transcriptWnd_ != nullptr && IsWindow(transcriptWnd_)) {
        DestroyWindow(transcriptWnd_);
    }
    transcriptWnd_ = nullptr;
    transcriptEdit_ = nullptr;
    transcriptTitleTick_ = 0;
    transcriptTitleChars_ = 0;
    // 保留 transcriptBase_：再次打开时恢复这段识别文本，作为后续追加的基础。
    if (transcriptBtn_) InvalidateRect(transcriptBtn_, nullptr, TRUE);
}

void App::DestroyTranscriptWindow() {
    if (transcriptWnd_ != nullptr && IsWindow(transcriptWnd_)) {
        DestroyWindow(transcriptWnd_);
    }
    transcriptWnd_ = nullptr;
    transcriptEdit_ = nullptr;
}

// 实时转录窗口的窗口过程：只负责布局和销毁，编辑框是普通多行 EDIT。
LRESULT CALLBACK App::TranscriptProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    App* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        app = static_cast<App*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        return TRUE;
    }
    if (app == nullptr) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
        case WM_SIZE:
            if (app->transcriptEdit_ != nullptr) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                MoveWindow(app->transcriptEdit_, app->S(10), app->S(10),
                           max(20, static_cast<int>(rc.right) - app->S(20)),
                           max(20, static_cast<int>(rc.bottom) - app->S(20)), TRUE);
            }
            return 0;
        case WM_SETFOCUS:
            if (app->transcriptEdit_ != nullptr) SetFocus(app->transcriptEdit_);
            return 0;
        case WM_ERASEBKGND: {
            HDC dc = reinterpret_cast<HDC>(wp);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            HBRUSH brush = CreateSolidBrush(RGB(246, 244, 239));
            FillRect(dc, &rc, brush);
            DeleteObject(brush);
            return 1;
        }
        case WM_CLOSE:
            // 关闭窗口只销毁窗口本身，不影响正在进行的监听。
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (app->transcriptWnd_ == hwnd) {
                app->transcriptWnd_ = nullptr;
                app->transcriptEdit_ = nullptr;
                if (app->transcriptBtn_) InvalidateRect(app->transcriptBtn_, nullptr, TRUE);
            }
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

// 把引擎最新累计文本合并进转录窗口：用户在前面的手动修改优先，只有未改动的尾部跟随引擎。
// 不锁定光标：光标在末尾时自动跟随到新的末尾（“自动在最后面新增”）；用户正在前面修改时
// 光标/选区保持相对位置不动，绝不把焦点或光标抢回末尾。
void App::UpdateTranscriptWindow(const std::wstring& fullText) {
    if (transcriptWnd_ == nullptr || !IsWindow(transcriptWnd_) || transcriptEdit_ == nullptr ||
        !IsWindow(transcriptEdit_)) {
        transcriptBase_ = fullText;  // 窗口没开也记住，打开时直接显示
        return;
    }
    const std::wstring ours = GetControlText(transcriptEdit_);
    const std::wstring merged = MergeTranscript(transcriptBase_, ours, fullText);
    transcriptBase_ = fullText;
    if (merged == ours) {
        transcriptOurs_ = merged;
        UpdateTranscriptTitle();
        return;
    }
    transcriptOurs_ = merged;

    DWORD selStart = 0, selEnd = 0;
    SendMessageW(transcriptEdit_, EM_GETSEL, static_cast<WPARAM>(reinterpret_cast<ULONG_PTR>(&selStart)),
                 static_cast<LPARAM>(reinterpret_cast<ULONG_PTR>(&selEnd)));
    const size_t oldLen = ours.size();
    const size_t newLen = merged.size();
    // 只改动公共前缀之后的部分，前面的文字（含用户手工修正）在编辑框里原样保留。
    size_t prefix = 0;
    const size_t lim = min(oldLen, newLen);
    while (prefix < lim && ours[prefix] == merged[prefix]) ++prefix;
    const bool atEnd = selStart >= oldLen && selEnd >= oldLen;
    auto mapPos = [&](DWORD pos) -> DWORD {
        if (pos <= prefix) return pos;
        const size_t tail = oldLen - pos;  // 距旧文本末尾的字符数（位置在变更点之后时平移）
        if (tail <= newLen - prefix) return static_cast<DWORD>(newLen - tail);
        return static_cast<DWORD>(newLen);
    };
    const DWORD mappedStart = atEnd ? static_cast<DWORD>(newLen) : mapPos(selStart);
    const DWORD mappedEnd = atEnd ? static_cast<DWORD>(newLen) : mapPos(selEnd);

    const std::wstring insert = merged.substr(prefix);
    SendMessageW(transcriptEdit_, WM_SETREDRAW, FALSE, 0);
    SendMessageW(transcriptEdit_, EM_SETSEL, static_cast<WPARAM>(prefix),
                 static_cast<LPARAM>(oldLen));
    SendMessageW(transcriptEdit_, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(insert.c_str()));
    SendMessageW(transcriptEdit_, EM_SETSEL, mappedStart, mappedEnd);
    SendMessageW(transcriptEdit_, WM_SETREDRAW, TRUE, 0);
    if (atEnd) SendMessageW(transcriptEdit_, EM_SCROLLCARET, 0, 0);
    InvalidateRect(transcriptEdit_, nullptr, FALSE);
    UpdateTranscriptTitle();
}

// 实时转录窗口标题：「实时转录  字数：N 个  速度：X.X 个/秒」。
// 字数按字符计（代理对算一个）；速度 = 字数 / 本次累积说话时长。
// 录音进行中每 400ms 刷新一次（速度随时间变化），文本变化时立即刷新。
void App::UpdateTranscriptTitle() {
    if (transcriptWnd_ == nullptr || !IsWindow(transcriptWnd_)) return;
    const std::wstring text = transcriptWnd_ != nullptr && transcriptEdit_ != nullptr &&
                                      IsWindow(transcriptEdit_)
                                  ? GetControlText(transcriptEdit_)
                                  : transcriptBase_;
    const size_t chars = CountChars(text);
    ULONGLONG spokenMs = transcriptSpokenMs_;
    if (transcriptStartTick_ != 0) spokenMs += GetTickCount64() - transcriptStartTick_;
    const double rate = spokenMs > 0 ? static_cast<double>(chars) * 1000.0 /
                                           static_cast<double>(spokenMs)
                                     : 0.0;
    const ULONGLONG now = GetTickCount64();
    const bool recording = transcriptStartTick_ != 0;
    const bool textChanged = chars != transcriptTitleChars_;
    if (!textChanged && recording && now - transcriptTitleTick_ < 400) return;
    if (!textChanged && !recording && transcriptTitleTick_ != 0) return;
    transcriptTitleTick_ = now;
    transcriptTitleChars_ = chars;
    transcriptTitleRate_ = rate;
    wchar_t buf[160];
    std::swprintf(buf, 160, L"实时转录  字数：%zu 个  速度：%.1f 个/秒", chars, rate);
    SetWindowTextW(transcriptWnd_, buf);
}

// 启动/停止本地 H5 字幕服务与翻译开关，反映 settings_.voice.h5Enabled/h5Port/h5Translate。
void App::ApplyH5Server(bool showErrors) {
    const bool want = settings_.voice.h5Enabled;
    if (want) {
        if (!h5Server_.Running() || h5Server_.Port() != settings_.voice.h5Port) {
            std::wstring error;
            if (!h5Server_.Start(settings_.voice.h5Port, &error)) {
                if (showErrors) SetNotice(NoticeKind::Error, L"H5 服务启动失败：" + error, 6000);
            } else {
                ++h5State_.seq;
                PushH5State();
                if (showErrors) {
                    SetNotice(NoticeKind::Success,
                              L"本地 H5 字幕已开启：http://127.0.0.1:" +
                                  std::to_wstring(settings_.voice.h5Port) + L"/",
                              3600);
                }
            }
        }
    } else if (h5Server_.Running()) {
        h5Server_.Stop();
        if (showErrors) SetNotice(NoticeKind::Info, L"已关闭本地 H5 字幕服务。", 2200);
    }
    // 翻译开关：关闭 H5 或取消翻译时停掉翻译状态并清空译文。
    const bool translate = want && settings_.voice.h5Translate;
    if (!translate) {
        translateCancel_.store(true, std::memory_order_release);
        translateEnabled_ = false;
        translateRunning_ = false;
        h5State_.translation.clear();
        h5State_.translating = false;
        ResetTranslationState();
        ++h5State_.seq;
        PushH5State();
    } else if (!translateEnabled_) {
        translateEnabled_ = true;
        ResetTranslationState();
        h5State_.translating = false;
        if (!h5State_.original.empty()) RequestTranslation(h5State_.original, true);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void App::PushH5State() {
    if (h5Server_.Running()) h5Server_.Update(h5State_);
}

// 原文去掉标点与空白后的样子：只有标点/空白不同不算文本变化，不重新翻译。
std::wstring NormalizeForTranslate(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (const wchar_t ch : text) {
        const bool punctuation =
            (ch <= 0x2F) || (ch >= 0x3A && ch <= 0x40) || (ch >= 0x5B && ch <= 0x60) ||
            (ch >= 0x7B && ch <= 0x7E) || (ch >= 0x2000 && ch <= 0x206F) ||
            (ch >= 0x3000 && ch <= 0x303F) || (ch >= 0xFE30 && ch <= 0xFE4F) ||
            (ch >= 0xFF00 && ch <= 0xFF0F) || (ch >= 0xFF1A && ch <= 0xFF20) ||
            (ch >= 0xFF3B && ch <= 0xFF40) || (ch >= 0xFF5B && ch <= 0xFF65);
        if (!punctuation) out.push_back(ch);
    }
    return out;
}

void App::ResetTranslationState() {
    translateLastStable_.clear();
    translateLastSource_.clear();
    translateLastNorm_.clear();
    translatePendingSource_.clear();
    translatePendingTick_ = 0;
}

// 请求翻译当前文本（节流 + 代次防过期结果覆盖旧译文）。
// force=true：立即翻译（停止监听后的最终结果、打开翻译开关）。
// force=false：只记下候选，等这段原文稳定 kTranslateSettleMs 后再发（由 FlushPendingTranslation
// 在 50ms 定时器里检查），避免引擎逐字改一次就重翻一次、译文在页面上跳来跳去。
void App::RequestTranslation(const std::wstring& stableText, bool force) {
    if (!settings_.voice.h5Enabled || !settings_.voice.h5Translate) return;
    // 只翻译字幕页上显示的那一段（最多 20 字），而不是整段累计全文：
    // 全文可能有几百字，翻译又慢又容易超时，还会让网页上的译文滞后于原文。
    const std::wstring source = SubtitleTail(stableText);
    if (source.size() < 2) return;
    if (force) {
        translatePendingSource_.clear();
        SendTranslation(source);
        return;
    }
    if (source == translateLastSource_ || source == translateLastStable_) {
        translatePendingSource_.clear();  // 回到了已经翻译过的文本
        return;
    }
    if (!translateLastSource_.empty() && NormalizeForTranslate(source) == translateLastNorm_) {
        return;  // 只是标点/空白不同，译文不用重翻
    }
    if (source == translatePendingSource_) return;  // 候选没变，继续等它稳定
    translatePendingSource_ = source;
    translatePendingTick_ = GetTickCount64();
}

// 候选原文已稳定够久（或被强制）就发出去。
void App::FlushPendingTranslation(bool force) {
    if (translatePendingSource_.empty()) return;
    if (!settings_.voice.h5Enabled || !settings_.voice.h5Translate) {
        translatePendingSource_.clear();
        return;
    }
    if (!force && GetTickCount64() - translatePendingTick_ < kTranslateSettleMs) return;
    const std::wstring source = translatePendingSource_;
    translatePendingSource_.clear();
    SendTranslation(source);
}

// 立即把 source 送去翻译。同一时间只保留一个翻译线程：上一个请求还没回来时只记下最新文本，
// 等它完成后由 OnTranslateDone 立即续跑，绝不并发堆积。
void App::SendTranslation(const std::wstring& source) {
    translateLastStable_ = source;
    translateEnabled_ = true;
    h5State_.translating = true;
    if (translateRunning_) return;
    translateLastSource_ = source;
    translateLastNorm_ = NormalizeForTranslate(source);
    translateRequestText_ = source;
    translateRunning_ = true;
    const int generation = ++translateGeneration_;
    const std::wstring baseUrl = settings_.voice.ollamaBaseUrl;
    const std::wstring model = settings_.voice.ollamaModel;
    const std::wstring apiKey = settings_.voice.ollamaApiKey;
    ++h5State_.seq;
    PushH5State();
    translateCancel_.store(false, std::memory_order_release);
    translateThread_ = std::thread([this, baseUrl, model, apiKey, source, generation]() {
        std::wstring translated, err;
        const bool ok = OllamaTranslate(baseUrl, model, source, &translated, &err, apiKey);
        {
            std::lock_guard<std::mutex> lock(voiceMutex_);
            pendingTranslateResult_ = translated;
            pendingTranslateSource_ = source;
            pendingTranslateError_ = err;
            pendingTranslateOk_ = ok;
            translateTick_ = generation;
        }
        if (hwnd_ != nullptr) PostMessageW(hwnd_, kMsgTranslateDone, 0, 0);
    });
}

void App::OnTranslateDone() {
    if (translateThread_.joinable()) translateThread_.join();
    std::wstring result, source, error;
    bool ok = false;
    int generation = 0;
    {
        std::lock_guard<std::mutex> lock(voiceMutex_);
        result = pendingTranslateResult_;
        source = pendingTranslateSource_;
        error = pendingTranslateError_;
        ok = pendingTranslateOk_;
        generation = translateTick_;
    }
    (void)source;
    translateRunning_ = false;
    h5State_.translating = false;
    const bool active = settings_.voice.h5Enabled && settings_.voice.h5Translate;
    if (active && generation == translateGeneration_) {
        if (ok && !result.empty()) {
            h5State_.translation = result;
            translateResult_ = result;
        } else if (!error.empty()) {
            translateError_ = error;  // 翻译失败不打断字幕：保留已有译文，下次文本变化再试
        }
    }
    // 期间又出现了更新的文本：立刻续跑（不并发）。
    if (active && translateLastStable_ != translateLastSource_) {
        SendTranslation(translateLastStable_);
    }
    ++h5State_.seq;
    PushH5State();
}

// ---------------------------------------------------------------------------
// 识别记录（SQLite，每分钟一条；北京时间显示；可导出 TXT / JSON）
// ---------------------------------------------------------------------------

namespace {

// 当前 Unix 秒（UTC）。
long long NowUnixSeconds() {
    return static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(
                                      std::chrono::system_clock::now().time_since_epoch())
                                      .count());
}

// 写 UTF-8 文本文件；失败返回 false 并写 error。
bool WriteUtf8File(const std::wstring& path, std::string_view content, std::wstring* error) {
    std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    if (!out) {
        if (error) *error = L"无法写入文件：" + path;
        return false;
    }
    // 带 BOM：记事本等程序打开中文不会乱码。
    out.write("\xEF\xBB\xBF", 3);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out) {
        if (error) *error = L"写入文件失败：" + path;
        return false;
    }
    return true;
}

}  // namespace

// 把识别文本记入当前这一分钟。实时快照每 kRecordSaveIntervalMs 最多写一次（同一分钟持续
// 更新同一行）；force=true 时立即写（本轮结束拿到最终结果）。
void App::SaveRecordSnapshot(const std::wstring& fullText, bool force) {
    if (!recordStore_.IsOpen()) return;
    // 引擎给的是累计全文；只把这一分钟内新增的部分写入这一分钟的那一行，
    // 否则相邻两条会大段重复。
    const long long unixSeconds = NowUnixSeconds();
    const std::wstring text = Trim(recordSplitter_.Update(unixSeconds, Trim(fullText)));
    if (text.empty()) return;
    const ULONGLONG now = GetTickCount64();
    if (!force) {
        if (text == recordLastSaved_) return;
        if (now - recordLastSaveTick_ < kRecordSaveIntervalMs) return;
    }
    std::wstring error;
    if (!recordStore_.SaveMinute(unixSeconds, text, &error)) {
        // 写库失败不打断识别，只在记录窗口里提示。
        if (recordsWnd_ != nullptr && IsWindow(recordsWnd_)) SetRecordsStatus(L"记录写入失败：" + error);
        return;
    }
    recordLastSaveTick_ = now;
    recordLastSaved_ = text;
    if (recordsWnd_ != nullptr && IsWindow(recordsWnd_) && IsWindowVisible(recordsWnd_)) {
        RefreshRecordsList();
    }
}

void App::OnRecordsButton() {
    if (recordsWnd_ != nullptr && IsWindow(recordsWnd_)) {
        CloseRecordsWindow();
    } else {
        OpenRecordsWindow();
    }
}

void App::OpenRecordsWindow() {
    if (recordsWnd_ != nullptr && IsWindow(recordsWnd_)) {
        if (IsIconic(recordsWnd_)) ShowWindow(recordsWnd_, SW_RESTORE);
        ShowWindow(recordsWnd_, SW_SHOW);
        SetForegroundWindow(recordsWnd_);
        RefreshRecordsList();
        return;
    }
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int w = min(S(760), static_cast<int>(work.right - work.left) - S(40));
    const int h = min(S(520), static_cast<int>(work.bottom - work.top) - S(40));
    const int x = static_cast<int>(work.left) + ((work.right - work.left) - w) / 2;
    const int y = static_cast<int>(work.top) + ((work.bottom - work.top) - h) / 2;
    recordsWnd_ = CreateWindowExW(
        WS_EX_APPWINDOW, kRecordsClass, L"识别记录  共 0 条",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, w, h, nullptr, nullptr, instance_, this);
    if (recordsWnd_ == nullptr) {
        SetNotice(NoticeKind::Error, L"无法打开识别记录窗口。", 2600);
        return;
    }
    HFONT font = fontName_ ? fontName_ : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    auto makeChild = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id) {
        HWND child = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10,
                                     recordsWnd_,
                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_,
                                     nullptr);
        if (child) SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        return child;
    };
    // 列表：自绘，多选。每条记录显示北京时间 + 文本（保留换行，最多两行，超出以 .... 结尾）。
    recordsList_ = makeChild(L"LISTBOX", L"",
                             WS_TABSTOP | WS_VSCROLL | LBS_MULTIPLESEL | LBS_OWNERDRAWFIXED |
                                 LBS_HASSTRINGS,
                             IDC_RECORDS_LIST);
    if (recordsList_) {
        const int lineH = S(20);
        SendMessageW(recordsList_, LB_SETITEMHEIGHT, 0, lineH * 2 + S(12));
    }
    recordsWithTimeCheck_ = makeChild(L"BUTTON", L"导出时包含时间", WS_TABSTOP | BS_AUTOCHECKBOX,
                                      IDC_RECORDS_WITH_TIME);
    if (recordsWithTimeCheck_) SendMessageW(recordsWithTimeCheck_, BM_SETCHECK, BST_CHECKED, 0);
    makeChild(L"BUTTON", L"导出 TXT", WS_TABSTOP | BS_PUSHBUTTON, IDC_RECORDS_EXPORT_TXT);
    makeChild(L"BUTTON", L"导出 JSON", WS_TABSTOP | BS_PUSHBUTTON, IDC_RECORDS_EXPORT_JSON);
    makeChild(L"BUTTON", L"删除所选", WS_TABSTOP | BS_PUSHBUTTON, IDC_RECORDS_DELETE);
    makeChild(L"BUTTON", L"清空全部", WS_TABSTOP | BS_PUSHBUTTON, IDC_RECORDS_CLEAR);
    makeChild(L"BUTTON", L"刷新", WS_TABSTOP | BS_PUSHBUTTON, IDC_RECORDS_REFRESH);
    recordsStatus_ = makeChild(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, IDC_RECORDS_STATUS);

    // 初始布局（WM_SIZE 会再排一次）。
    RECT rc{};
    GetClientRect(recordsWnd_, &rc);
    SendMessageW(recordsWnd_, WM_SIZE, 0, MAKELPARAM(rc.right, rc.bottom));
    ShowWindow(recordsWnd_, SW_SHOW);
    UpdateWindow(recordsWnd_);
    if (recordsBtn_) InvalidateRect(recordsBtn_, nullptr, TRUE);
    if (!recordStore_.IsOpen()) {
        SetRecordsStatus(L"记录数据库未打开（本次运行不保存识别记录）。");
    }
    RefreshRecordsList();
}

void App::CloseRecordsWindow() {
    if (recordsWnd_ != nullptr && IsWindow(recordsWnd_)) {
        DestroyWindow(recordsWnd_);
    }
    recordsWnd_ = nullptr;
    recordsList_ = nullptr;
    recordsWithTimeCheck_ = nullptr;
    recordsStatus_ = nullptr;
    recordsRows_.clear();
    if (recordsBtn_) InvalidateRect(recordsBtn_, nullptr, TRUE);
}

void App::SetRecordsStatus(const std::wstring& text) {
    if (recordsStatus_ != nullptr && IsWindow(recordsStatus_)) {
        SetWindowTextW(recordsStatus_, text.c_str());
    }
}

// 从数据库读出全部记录填进列表：每行「北京时间<TAB>文本」，按时间倒序（新的在前）。
void App::RefreshRecordsList() {
    if (recordsList_ == nullptr || !IsWindow(recordsList_)) return;
    std::vector<RecordRow> rows;
    std::wstring error;
    if (!recordStore_.List(&rows, &error)) {
        SetRecordsStatus(L"读取记录失败：" + error);
        return;
    }
    recordsRows_ = std::move(rows);
    SendMessageW(recordsList_, LB_RESETCONTENT, 0, 0);
    for (const RecordRow& row : recordsRows_) {
        // 列表项本身只存时间；文本按行号从 recordsRows_ 取（保留换行，导出时用原文）。
        const std::wstring time = RecordStore::FormatBeijingTime(row.unixSeconds);
        SendMessageW(recordsList_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(time.c_str()));
    }
    SetRecordsStatus(std::to_wstring(recordsRows_.size()) + L" 条记录（每分钟一条，北京时间）· " +
                     (recordDbPath_.empty() ? std::wstring(L"未打开数据库")
                                            : std::wstring(L"数据库：") + recordDbPath_));
    // 标题与实时转录窗口一样带实时信息：识别记录  共 N 条。
    if (recordsWnd_ != nullptr && IsWindow(recordsWnd_)) {
        SetWindowTextW(recordsWnd_,
                       (L"识别记录  共 " + std::to_wstring(recordsRows_.size()) + L" 条").c_str());
    }
}

// 选中的记录；未选任何行时返回空（导出按“全部”处理由调用方决定）。
std::vector<RecordRow> App::SelectedRecords() const {
    std::vector<RecordRow> out;
    if (recordsList_ == nullptr || !IsWindow(recordsList_)) return out;
    const int count = static_cast<int>(SendMessageW(recordsList_, LB_GETCOUNT, 0, 0));
    for (int i = 0; i < count; ++i) {
        if (SendMessageW(recordsList_, LB_GETSEL, static_cast<WPARAM>(i), 0) != 0 &&
            static_cast<size_t>(i) < recordsRows_.size()) {
            out.push_back(recordsRows_[static_cast<size_t>(i)]);
        }
    }
    return out;
}

// 导出为 TXT 或 JSON。勾选「导出时包含时间」时带北京时间，否则只有文本。
// 没有选中任何行时导出全部；按时间正序（旧的在前）写出。
void App::ExportRecords(bool asJson) {
    if (!recordStore_.IsOpen()) {
        SetRecordsStatus(L"记录数据库未打开，无法导出。");
        return;
    }
    std::vector<RecordRow> rows = SelectedRecords();
    if (rows.empty()) rows = recordsRows_;
    if (rows.empty()) {
        SetRecordsStatus(L"没有可导出的记录。");
        return;
    }
    std::reverse(rows.begin(), rows.end());
    const bool withTime =
        recordsWithTimeCheck_ != nullptr &&
        SendMessageW(recordsWithTimeCheck_, BM_GETCHECK, 0, 0) == BST_CHECKED;

    wchar_t fileBuf[MAX_PATH] = {};
    wcsncpy_s(fileBuf, asJson ? L"识别记录.json" : L"识别记录.txt", _TRUNCATE);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = recordsWnd_;
    ofn.lpstrFilter = asJson ? L"JSON 文件 (*.json)\0*.json\0所有文件 (*.*)\0*.*\0\0"
                             : L"文本文件 (*.txt)\0*.txt\0所有文件 (*.*)\0*.*\0\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = asJson ? L"json" : L"txt";
    ofn.lpstrTitle = asJson ? L"导出识别记录（JSON）" : L"导出识别记录（TXT）";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&ofn)) return;  // 用户取消

    std::wstring error;
    bool ok = false;
    if (asJson) {
        ok = WriteUtf8File(fileBuf, RecordStore::ExportJson(rows, withTime), &error);
    } else {
        ok = WriteUtf8File(fileBuf, Utf8Encode(RecordStore::ExportTxt(rows, withTime)), &error);
    }
    if (!ok) {
        SetRecordsStatus(error);
        return;
    }
    SetRecordsStatus(std::to_wstring(rows.size()) + L" 条记录已导出到 " + fileBuf +
                     (withTime ? L"（含时间）" : L"（不含时间）"));
}

void App::DeleteSelectedRecords() {
    if (!recordStore_.IsOpen() || recordsList_ == nullptr || !IsWindow(recordsList_)) return;
    const std::vector<RecordRow> selected = SelectedRecords();
    if (selected.empty()) {
        SetRecordsStatus(L"请先在列表里选中要删除的记录。");
        return;
    }
    std::vector<long long> ids;
    ids.reserve(selected.size());
    for (const RecordRow& row : selected) ids.push_back(row.id);
    std::wstring error;
    if (!recordStore_.Delete(ids, &error)) {
        SetRecordsStatus(L"删除失败：" + error);
        return;
    }
    RefreshRecordsList();
    SetRecordsStatus(L"已删除 " + std::to_wstring(ids.size()) + L" 条记录。");
}

void App::ClearAllRecords() {
    if (!recordStore_.IsOpen()) return;
    if (recordsRows_.empty()) {
        SetRecordsStatus(L"没有可清空的记录。");
        return;
    }
    if (MessageBoxW(recordsWnd_, L"确定清空全部识别记录？此操作不可撤销。", L"清空识别记录",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
        return;
    }
    std::wstring error;
    if (!recordStore_.Clear(&error)) {
        SetRecordsStatus(L"清空失败：" + error);
        return;
    }
    RefreshRecordsList();
    SetRecordsStatus(L"已清空全部记录。");
}

// 识别记录窗口：布局、按钮命令与销毁。
LRESULT CALLBACK App::RecordsProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    App* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        app = static_cast<App*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        return TRUE;
    }
    if (app == nullptr) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
        case WM_SIZE: {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            const int W = rc.right;
            const int H = rc.bottom;
            const int pad = app->S(12);
            const int barH = app->S(32);
            const int statusH = app->S(22);
            const int barY = H - pad - statusH - app->S(6) - barH;
            const int listH = max(40, barY - pad - app->S(8));
            if (app->recordsList_) {
                MoveWindow(app->recordsList_, pad, pad, max(40, W - pad * 2), listH, TRUE);
            }
            // 按钮行：导出 TXT / 导出 JSON / 包含时间 / 删除所选 / 清空全部 / 刷新
            int x = pad;
            const int gap = app->S(8);
            const int btnH = barH;
            struct Item {
                HWND h;
                int w;
            };
            const Item items[] = {
                {GetDlgItem(hwnd, IDC_RECORDS_EXPORT_TXT), app->S(92)},
                {GetDlgItem(hwnd, IDC_RECORDS_EXPORT_JSON), app->S(100)},
                {app->recordsWithTimeCheck_, app->S(132)},
                {GetDlgItem(hwnd, IDC_RECORDS_DELETE), app->S(88)},
                {GetDlgItem(hwnd, IDC_RECORDS_CLEAR), app->S(88)},
                {GetDlgItem(hwnd, IDC_RECORDS_REFRESH), app->S(64)},
            };
            for (const Item& it : items) {
                if (it.h) MoveWindow(it.h, x, barY, it.w, btnH, TRUE);
                x += it.w + gap;
            }
            if (app->recordsStatus_) {
                MoveWindow(app->recordsStatus_, pad, H - pad - statusH, max(40, W - pad * 2), statusH,
                           TRUE);
            }
            return 0;
        }
        case WM_DRAWITEM:
            if (reinterpret_cast<const DRAWITEMSTRUCT*>(lp)->CtlID == IDC_RECORDS_LIST) {
                gp::Graphics g(reinterpret_cast<const DRAWITEMSTRUCT*>(lp)->hDC);
                g.SetSmoothingMode(gp::SmoothingModeAntiAlias);
                g.SetTextRenderingHint(gp::TextRenderingHintClearTypeGridFit);
                app->DrawRecordItem(g, *reinterpret_cast<const DRAWITEMSTRUCT*>(lp),
                                    reinterpret_cast<const DRAWITEMSTRUCT*>(lp)->rcItem);
                return TRUE;
            }
            return FALSE;
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (HIWORD(wp) != BN_CLICKED) return 0;
            switch (id) {
                case IDC_RECORDS_EXPORT_TXT: app->ExportRecords(false); return 0;
                case IDC_RECORDS_EXPORT_JSON: app->ExportRecords(true); return 0;
                case IDC_RECORDS_DELETE: app->DeleteSelectedRecords(); return 0;
                case IDC_RECORDS_CLEAR: app->ClearAllRecords(); return 0;
                case IDC_RECORDS_REFRESH: app->RefreshRecordsList(); return 0;
                default: return 0;
            }
        }
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (app->recordsWnd_ == hwnd) {
                app->recordsWnd_ = nullptr;
                app->recordsList_ = nullptr;
                app->recordsWithTimeCheck_ = nullptr;
                app->recordsStatus_ = nullptr;
                app->recordsRows_.clear();
                if (app->recordsBtn_) InvalidateRect(app->recordsBtn_, nullptr, TRUE);
            }
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

// 记录列表的一行：左侧北京时间（加粗），右侧文本。文本保留原文换行，最多两行；
// 一行放不下时按词折行，两行仍放不下的部分以 "...." 结尾。
void App::DrawRecordItem(gp::Graphics& g, const DRAWITEMSTRUCT& item, const RECT& r) {
    const int index = static_cast<int>(item.itemID);
    if (index < 0 || static_cast<size_t>(index) >= recordsRows_.size() || !fonts_) return;
    const RecordRow& row = recordsRows_[static_cast<size_t>(index)];
    const bool selected = (item.itemState & ODS_SELECTED) != 0;
    const bool focused = (item.itemState & ODS_FOCUS) != 0;
    const gp::Color fill = selected ? Col::AccentSoft : Col::Surface;
    FillRectColor(g, fill, r);
    if (focused) {
        DrawRounded(g, Col::Accent, ToRectF(r), 0.0f, 1.0f);
    }
    const int padX = S(10);
    const int timeW = S(128);
    const int lineH = S(20);
    const int top = r.top + S(6);
    // 时间列：垂直居中。
    DrawLabel(g, RecordStore::FormatBeijingTime(row.unixSeconds), *fonts_->bodyBold,
              selected ? Col::AccentInk : Col::Muted,
              gp::RectF(static_cast<float>(r.left + padX), static_cast<float>(r.top),
                        static_cast<float>(timeW), static_cast<float>(r.bottom - r.top)),
              gp::StringAlignmentNear, gp::StringAlignmentCenter, false);

    // 文本列：按可用宽度折成最多两行。
    const int textLeft = r.left + padX + timeW + S(8);
    const float maxW = static_cast<float>(max(20, static_cast<int>(r.right) - textLeft - padX));
    const gp::Font& font = *fonts_->body;
    const gp::StringFormat measureFormat(gp::StringFormat::GenericTypographic());
    auto widthOf = [&](std::wstring_view text) {
        if (text.empty()) return 0.0f;
        gp::RectF bounds;
        g.MeasureString(text.data(), static_cast<INT>(text.size()), &font,
                        gp::PointF(0.0f, 0.0f), &measureFormat, &bounds);
        return bounds.Width;
    };
    // 原文按换行拆段；每段再按宽度折行（英文优先在空格处断开，中文逐字）。
    std::vector<std::wstring> lines;
    bool truncated = false;
    const std::wstring text = row.text;
    size_t pos = 0;
    auto pushWrapped = [&](std::wstring_view seg) {
        size_t i = 0;
        while (i < seg.size()) {
            if (lines.size() >= 2) {
                truncated = true;
                return;
            }
            // 找能放进一行的最长前缀。
            size_t lo = i + 1;
            size_t hi = seg.size();
            size_t best = i + 1;
            // 先试整段，常见情况不用二分。
            if (widthOf(seg.substr(i)) <= maxW) {
                best = seg.size();
            } else {
                while (lo <= hi) {
                    const size_t mid = lo + (hi - lo) / 2;
                    if (widthOf(seg.substr(i, mid - i)) <= maxW) {
                        best = mid;
                        lo = mid + 1;
                    } else {
                        if (mid == 0) break;
                        hi = mid - 1;
                    }
                }
                // 英文：退到最近的空格处断开，避免把单词劈开。
                size_t breakAt = best;
                if (breakAt < seg.size() && seg[breakAt] != L' ') {
                    size_t sp = breakAt;
                    while (sp > i + 1 && seg[sp - 1] != L' ') --sp;
                    if (sp > i + 1) breakAt = sp;
                }
                best = breakAt;
            }
            lines.emplace_back(seg.substr(i, best - i));
            i = best;
            while (i < seg.size() && seg[i] == L' ') ++i;  // 折行处的空格不带到下一行
        }
    };
    while (pos <= text.size() && !truncated) {
        size_t nl = pos;
        while (nl < text.size() && text[nl] != L'\r' && text[nl] != L'\n') ++nl;
        pushWrapped(std::wstring_view(text).substr(pos, nl - pos));
        if (nl >= text.size()) break;
        pos = nl + 1;
        if (pos < text.size() && text[pos - 1] == L'\r' && text[pos] == L'\n') ++pos;
    }
    if (truncated && !lines.empty()) {
        std::wstring& last = lines.back();
        const std::wstring dots = L"....";
        // 留出 "...." 的宽度。
        const float dotsW = widthOf(dots);
        while (!last.empty() && widthOf(last) + dotsW > maxW) last.pop_back();
        last += dots;
    }
    for (size_t i = 0; i < lines.size(); ++i) {
        DrawLabel(g, lines[i], font, Col::Ink,
                  gp::RectF(static_cast<float>(textLeft), static_cast<float>(top + static_cast<int>(i) * lineH),
                            maxW, static_cast<float>(lineH)),
                  gp::StringAlignmentNear, gp::StringAlignmentCenter, false);
    }
}

// ---------------------------------------------------------------------------
// Ollama 翻译设置（地址 / 模型名 / Key）
// ---------------------------------------------------------------------------

// 弹窗里三个输入框的内容，父窗口在 WM_COMMAND 里读取。
struct OllamaDialogData {
    std::wstring url;
    std::wstring model;
    std::wstring key;
    bool accepted = false;
};

// 模态对话框：三个标签 + 三个输入框 + 确定/取消。Key 用密码框显示。
LRESULT CALLBACK App::OllamaDialogProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    App* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    if (app == nullptr) return DefWindowProcW(hwnd, msg, wp, lp);
    auto* data = reinterpret_cast<OllamaDialogData*>(GetPropW(hwnd, L"MidKeyOllamaData"));
    switch (msg) {
        case WM_CREATE: {
            HFONT font = app->fontName_ ? app->fontName_
                                        : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
            auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id, int x,
                            int y, int w, int h) {
                HWND child = CreateWindowExW(
                    (style & ES_PASSWORD) ? WS_EX_CLIENTEDGE : 0, cls, text,
                    WS_CHILD | WS_VISIBLE | style, app->S(x), app->S(y), app->S(w), app->S(h), hwnd,
                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), app->instance_, nullptr);
                if (child) SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
                return child;
            };
            // 客户区 520 x 226（dip）：三行输入 + 说明 + 底部确定/取消。
            make(L"STATIC", L"Ollama 地址：", SS_LEFT, -1, 16, 22, 96, 22);
            HWND urlEdit = make(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, IDC_OLLAMA_URL, 116, 18, 388, 28);
            make(L"STATIC", L"模型名：", SS_LEFT, -1, 16, 64, 96, 22);
            HWND modelEdit = make(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, IDC_OLLAMA_MODEL, 116, 60, 388, 28);
            make(L"STATIC", L"Key（可选）：", SS_LEFT, -1, 16, 106, 96, 22);
            HWND keyEdit = make(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD, IDC_OLLAMA_KEY,
                                116, 102, 388, 28);
            make(L"STATIC", L"本机 Ollama 不需要 Key；留空即不发送。", SS_LEFT, -1, 116, 138, 388, 20);
            make(L"BUTTON", L"确定", WS_TABSTOP | BS_PUSHBUTTON | BS_DEFPUSHBUTTON, IDC_OLLAMA_OK, 304, 176,
                 96, 34);
            make(L"BUTTON", L"取消", WS_TABSTOP | BS_PUSHBUTTON, IDC_OLLAMA_CANCEL, 408, 176, 96, 34);
            SendMessageW(urlEdit, EM_SETLIMITTEXT, static_cast<WPARAM>(kMaxOllamaUrlChars), 0);
            SendMessageW(modelEdit, EM_SETLIMITTEXT, static_cast<WPARAM>(kMaxOllamaModelChars), 0);
            SendMessageW(keyEdit, EM_SETLIMITTEXT, static_cast<WPARAM>(kMaxOllamaKeyChars), 0);
            SetFocus(urlEdit);
            return 0;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == IDC_OLLAMA_OK || id == IDC_OLLAMA_CANCEL) {
                if (id == IDC_OLLAMA_OK && data != nullptr) {
                    data->url = Trim(GetControlText(GetDlgItem(hwnd, IDC_OLLAMA_URL)));
                    data->model = Trim(GetControlText(GetDlgItem(hwnd, IDC_OLLAMA_MODEL)));
                    data->key = Trim(GetControlText(GetDlgItem(hwnd, IDC_OLLAMA_KEY)));
                    data->accepted = true;
                }
                DestroyWindow(hwnd);
                return 0;
            }
            return 0;
        }
        case WM_USER: {
            // 父窗口在对话框显示后把初始值填进来（避免 WM_CREATE 里拿不到 data）。
            if (data != nullptr) {
                SetWindowTextW(GetDlgItem(hwnd, IDC_OLLAMA_URL), data->url.c_str());
                SetWindowTextW(GetDlgItem(hwnd, IDC_OLLAMA_MODEL), data->model.c_str());
                SetWindowTextW(GetDlgItem(hwnd, IDC_OLLAMA_KEY), data->key.c_str());
                SendMessageW(GetDlgItem(hwnd, IDC_OLLAMA_URL), EM_SETSEL, 0, -1);
                SetFocus(GetDlgItem(hwnd, IDC_OLLAMA_URL));
            }
            return 0;
        }
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            RemovePropW(hwnd, L"MidKeyOllamaData");
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

// 「设置」按钮：弹出对话框修改 Ollama 地址 / 模型名 / Key，确定后校验并立即保存。
void App::OnOllamaSettingsButton() {
    OllamaDialogData data;
    data.url = settings_.voice.ollamaBaseUrl;
    data.model = settings_.voice.ollamaModel;
    data.key = settings_.voice.ollamaApiKey;

    // 模态：自己跑一个小消息循环，主窗口在此期间不可操作；钩子消息照常分发（不丢按键）。
    const bool wasEnabled = IsWindowEnabled(hwnd_);
    EnableWindow(hwnd_, FALSE);
    RECT owner{};
    GetWindowRect(hwnd_, &owner);
    // CreateWindowExW 的宽高含标题栏和边框：按客户区 520 x 226 换算成窗口尺寸，
    // 否则内容区比预期矮，底部的确定/取消按钮会被裁掉。
    const DWORD dlgStyle = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    const DWORD dlgExStyle = WS_EX_DLGMODALFRAME | WS_EX_TOPMOST;
    RECT wr = RectXYWH(0, 0, S(520), S(226));
    AdjustWindowForDpi(&wr, dlgStyle, FALSE, dlgExStyle, dpi_);
    const int w = wr.right - wr.left;
    const int h = wr.bottom - wr.top;
    const int x = owner.left + ((owner.right - owner.left) - w) / 2;
    const int y = owner.top + ((owner.bottom - owner.top) - h) / 2;
    HWND dlg = CreateWindowExW(dlgExStyle, kOllamaDialogClass, L"翻译设置", dlgStyle, x, y, w, h, hwnd_,
                               nullptr, instance_, this);
    if (dlg == nullptr) {
        EnableWindow(hwnd_, wasEnabled);
        SetNotice(NoticeKind::Error, L"无法打开 Ollama 设置窗口。", 2600);
        return;
    }
    SetPropW(dlg, L"MidKeyOllamaData", reinterpret_cast<HANDLE>(&data));
    SetWindowTextW(dlg, L"翻译设置");
    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);
    SendMessageW(dlg, WM_USER, 0, 0);
    MSG msg{};
    while (IsWindow(dlg) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(dlg, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    EnableWindow(hwnd_, TRUE);
    SetForegroundWindow(hwnd_);
    if (!data.accepted) return;

    // 用现有校验规则检查（地址/模型不能为空、不能含控制字符、长度上限）。
    Settings candidate = settings_;
    candidate.voice.ollamaBaseUrl = data.url;
    candidate.voice.ollamaModel = data.model;
    candidate.voice.ollamaApiKey = data.key;
    std::wstring error;
    if (!ValidateSettings(candidate, nullptr, &error)) {
        MessageBoxW(hwnd_, error.c_str(), L"Ollama 设置未保存", MB_OK | MB_ICONWARNING);
        return;
    }
    settings_ = candidate;
    MarkDirty();
    // 翻译设置变了：下次翻译用新值。
    ResetTranslationState();
    if (SaveInternal(false)) {
        SetNotice(NoticeKind::Success, L"Ollama 设置已保存：" + settings_.voice.ollamaBaseUrl + L" · " +
                                           settings_.voice.ollamaModel, 3200);
    }
}

bool App::IsOwnWindow(HWND w) const {
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}

std::wstring App::WindowTitleOf(HWND w) const {
    if (w == nullptr || !IsWindow(w)) return {};
    wchar_t title[128] = {};
    const int n = GetWindowTextW(w, title, 128);
    return n > 0 ? std::wstring(title, static_cast<size_t>(n)) : std::wstring();
}

// 找到本程序之外最近使用过的顶层窗口，用于“开始监听”时本程序在前台的情况下确定默认目标。
HWND App::FindExternalTargetWindow() const {
    for (HWND h = GetTopWindow(nullptr); h != nullptr; h = GetWindow(h, GW_HWNDNEXT)) {
        if (h == hwnd_ || h == voiceHud_ || h == transcriptWnd_ || h == recordsWnd_) continue;
        if (!IsWindowVisible(h)) continue;
        const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if ((ex & WS_EX_TOOLWINDOW) != 0) continue;
        if (GetWindow(h, GW_OWNER) != nullptr) continue;
        if (IsOwnWindow(h)) continue;
        wchar_t cls[64] = {};
        GetClassNameW(h, cls, 64);
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
            wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
            continue;
        }
        if (GetWindowTextLengthW(h) == 0 && wcscmp(cls, L"ApplicationFrameWindow") != 0 &&
            wcscmp(cls, L"CabinetWClass") != 0) {
            continue;  // 无标题的后台面板，不作为输入目标
        }
        return h;
    }
    return nullptr;
}

void App::OnTrackTimer() {
    FlushPendingTranslation(false);
    // 连续监听期间跟踪前台窗口（不切到本程序）：切换后把后续识别结果键入新窗口。
    if (!voiceRecording_ || voiceStopping_) return;
    // 连续监听中，云端会话可能被对端结束（或引擎 stdout 意外 EOF）：此时录音还在继续，
    // 但引擎不会再给任何结果。这里主动收尾并自动开下一个会话续听，避免“识别到一定
    // 时间就停了，需要重新点开始监听才恢复”。
    if (voiceListening_ && voiceStream_ &&
        (voiceStream_->SessionFinished() || voiceStream_->EngineExited())) {
        // 云端会话已结束（或引擎 stdout 已 EOF）：收尾并等待引擎最终结果；
        // 标记为自动重启，OnVoiceRecognized 会开下一个会话续听。
        voiceAutoRestart_ = true;
        StopVoiceRecording(true);
        return;
    }
    if (voiceListening_ && GetTickCount64() - voiceStartTick_ >= kListenSessionMaxMs) {
        // 单个会话已到 5 分钟上限：主动收尾（已识别文本会并入累计），随后自动开新会话。
        // 用户没有点“停止监听”，所以走的是自动续听路径，监听不会中断。
        voiceAutoRestart_ = true;
        StopVoiceRecording(true);
        return;
    }
    HWND fg = GetForegroundWindow();
    if (fg == nullptr || !IsWindow(fg)) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) return;
    if (fg != voiceTarget_) {
        voiceTarget_ = fg;
        lastExternalTitle_ = WindowTitleOf(fg);
    }
    // 按住语音热键启动的连续监听：热键松开即停止并给出最终结果。
    if (voiceListenStopOnKeyUp_ &&
        (GetAsyncKeyState(static_cast<int>(voiceKeyVk_)) & 0x8000) == 0 &&
        (NumpadAliasOf(voiceKeyVk_) == 0 ||
         (GetAsyncKeyState(static_cast<int>(NumpadAliasOf(voiceKeyVk_))) & 0x8000) == 0)) {
        voiceListenStopOnKeyUp_ = false;
        StopVoiceRecording(true);
    }
}

// 实时字幕小窗：屏幕右上角（工作区内）显示“正在听…”/实时识别文本/矫正后的文本。
void App::PositionVoiceHud() {
    // 「显示右上角监听窗口」关掉时不创建小窗。
    if (!settings_.voice.showHud) return;
    if (!voiceHud_) {
        voiceHud_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
                                        WS_EX_LAYERED,
                                    kVoiceHudClass, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr,
                                    instance_, this);
        if (voiceHud_) {
            SetLayeredWindowAttributes(voiceHud_, 0, 242, LWA_ALPHA);
        }
    }
    if (!voiceHud_) return;
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int workW = static_cast<int>(work.right - work.left);
    const int workTop = static_cast<int>(work.top);
    const int workRight = static_cast<int>(work.right);
    const int w = min(S(460), workW - S(16));
    const int h = S(96);
    const int x = workRight - w - S(18);
    const int y = workTop + S(18);
    SetWindowPos(voiceHud_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    voiceHudShown_ = true;
}

void App::UpdateVoiceHud() {
    if (!voiceHud_) return;
    std::wstring text;
    {
        std::lock_guard<std::mutex> lock(voiceMutex_);
        text = voiceInterimText_;
    }
    voiceHudText_ = text;
    if (IsWindow(voiceHud_)) {
        // 只标脏让消息循环合并重绘；不要 UpdateWindow 同步强绘——UI 线程被绘制占满时
        // 全局低级鼠标钩子（WH_MOUSE_LL）的消息分发会被拖住，整个系统的鼠标都会卡顿。
        InvalidateRect(voiceHud_, nullptr, FALSE);
    }
}

void App::DestroyVoiceHud() {
    if (voiceHud_) {
        DestroyWindow(voiceHud_);
        voiceHud_ = nullptr;
    }
    voiceHudShown_ = false;
    voiceHudText_.clear();
}

LRESULT CALLBACK App::VoiceHudProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    App* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        app = static_cast<App*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        return TRUE;
    }
    if (app == nullptr) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            app->OnVoiceHudPaint();
            return 0;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void App::OnVoiceHudPaint() {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(voiceHud_, &ps);
    RECT rc{};
    GetClientRect(voiceHud_, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0 || !fonts_) {
        EndPaint(voiceHud_, &ps);
        return;
    }
    const HDC memory = CreateCompatibleDC(dc);
    const HBITMAP bitmap = CreateCompatibleBitmap(dc, w, h);
    const HGDIOBJ old = SelectObject(memory, bitmap);
    {
        gp::Graphics g(memory);
        g.SetSmoothingMode(gp::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(gp::TextRenderingHintClearTypeGridFit);
        g.SetPixelOffsetMode(gp::PixelOffsetModeHighQuality);
        const gp::RectF box(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h));
        FillRounded(g, Col::Surface, box, static_cast<float>(S(14)));
        DrawRounded(g, Col::BorderStrong, box, static_cast<float>(S(14)), 1.0f);
        // 左侧指示圆点：录音中为朱红，识别收尾中为警告色。
        const gp::Color dot = (voiceRecording_ && !voiceStopping_) ? Col::Accent : Col::Warning;
        FillCircle(g, dot, static_cast<float>(S(22)), static_cast<float>(S(22)),
                   static_cast<float>(S(5)));
        const std::wstring title =
            voiceListening_ && voiceRecording_ && !voiceStopping_
                ? std::wstring(L"正在监听…（点「停止监听」或 Esc 结束）")
                : (voiceRecording_ && !voiceStopping_ ? std::wstring(L"正在听…（松开热键结束）")
                                                      : std::wstring(L"正在识别…"));
        DrawLabel(g, title, *fonts_->bodyBold, Col::Ink,
                  gp::RectF(static_cast<float>(S(36)), static_cast<float>(S(10)),
                            static_cast<float>(w - S(50)), static_cast<float>(S(26))),
                  gp::StringAlignmentNear, gp::StringAlignmentCenter, true);
        // 正文：自动换行 + 多行显示；文本太长时只保留最新的末尾部分（旧文本随重绘消失，
        // 不会像以前那样被省略号截断或残留）。
        std::wstring body = voiceHudText_;
        const bool emptyText = body.empty();
        if (emptyText) {
            body = voiceRecording_ && !voiceStopping_ ? L"请开始说话…" : L"等待识别结果…";
        }
        // 性能：HUD 只显示末尾几行，绝不对整篇长文本排版（GDI+ MeasureString 对长串很慢，
        // 原实现逐字符试探截断是 O(N^2)，长句时会把 UI 线程和全局鼠标钩子一起卡死）。
        // 先只保留末尾至多 400 个字符（足够填满 4 行），再做二分截断。
        constexpr size_t kHudTailChars = 400;
        bool cutHead = false;
        if (body.size() > kHudTailChars) {
            size_t start = body.size() - kHudTailChars;
            if (body[start] >= 0xDC00 && body[start] <= 0xDFFF) ++start;  // 不切开代理对
            body.erase(0, start);
            cutHead = true;
        }
        const gp::RectF bodyRect(static_cast<float>(S(18)), static_cast<float>(S(38)),
                                 static_cast<float>(w - S(36)), static_cast<float>(h - S(44)));
        const float fontSize = static_cast<float>(S(15));
        const float lineH = fontSize * 1.38f;
        const int maxLines = max(1, static_cast<int>(bodyRect.Height / lineH));
        gp::StringFormat measure(gp::StringFormat::GenericTypographic());
        measure.SetFormatFlags(measure.GetFormatFlags() & ~gp::StringFormatFlagsNoWrap);
        measure.SetAlignment(gp::StringAlignmentNear);
        measure.SetLineAlignment(gp::StringAlignmentNear);
        measure.SetTrimming(gp::StringTrimmingNone);
        gp::RectF layout(0.0f, 0.0f, bodyRect.Width, 100000.0f);
        gp::RectF needed;
        g.MeasureString(body.c_str(), static_cast<INT>(body.size()), fonts_->body.get(), layout,
                        &measure, &needed);
        const int lines = max(1, static_cast<int>(std::ceil(needed.Height / lineH)));
        if (lines > maxLines) {
            // 保留能展示完整行的末尾文字：二分查找最小丢弃字符数（测量次数 O(log N)）。
            auto lineCount = [&](size_t from) -> int {
                const std::wstring_view candidate(body.data() + from, body.size() - from);
                g.MeasureString(candidate.data(), static_cast<INT>(candidate.size()),
                                fonts_->body.get(), layout, &measure, &needed);
                return max(1, static_cast<int>(std::ceil(needed.Height / lineH)));
            };
            size_t lo = 1, hi = body.size() - 1;
            if (hi < 1) hi = 1;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2;
                if (mid < body.size() && body[mid] >= 0xDC00 && body[mid] <= 0xDFFF) ++mid;
                if (lineCount(mid) <= maxLines) {
                    hi = mid;
                } else {
                    lo = mid + 1;
                }
                if (lo > body.size() - 1) lo = body.size() - 1;
            }
            body = L"…" + body.substr(lo);
            cutHead = false;  // 已用省略号表示前面内容被截掉
        }
        (void)cutHead;
        gp::SolidBrush brush(emptyText ? Col::Muted : Col::Ink);
        g.DrawString(body.c_str(), static_cast<INT>(body.size()), fonts_->body.get(), bodyRect,
                     &measure, &brush);
    }
    BitBlt(dc, 0, 0, w, h, memory, 0, 0, SRCCOPY);
    SelectObject(memory, old);
    DeleteObject(bitmap);
    DeleteDC(memory);
    EndPaint(voiceHud_, &ps);
}

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------

bool App::SaveInternal(bool showErrors) {
    Settings candidate = settings_;
    size_t bad = 0;
    std::wstring error;
    if (!ValidateSettings(candidate, &bad, &error)) {
        if (showErrors) {
            MessageBoxW(hwnd_, error.c_str(), L"无法保存设置", MB_OK | MB_ICONWARNING);
            if (bad < candidate.macros.size()) {
                if (settings_.activeIndex != static_cast<int>(bad)) {
                    settings_.activeIndex = static_cast<int>(bad);
                    RefreshMacroList();
                    LoadMacroIntoUi();
                    MarkDirty();
                    UpdateArmed();
                }
                SetFocus(nameEdit_);
                SendMessageW(nameEdit_, EM_SETSEL, 0, -1);
            }
        } else {
            SetNotice(NoticeKind::Warning, L"设置尚未保存：" + error, 4500);
        }
        return false;
    }

    const int active = settings_.activeIndex;
    bool namesChanged = false;
    for (size_t i = 0; i < candidate.macros.size(); ++i) {
        if (candidate.macros[i].name != settings_.macros[i].name) namesChanged = true;
    }
    settings_ = candidate;
    if (namesChanged) {
        loadingUi_ = true;
        if (ActiveMacro()) SetWindowTextW(nameEdit_, ActiveMacro()->name.c_str());
        loadingUi_ = false;
        RefreshMacroList();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    settings_.activeIndex = active;

    std::wstring saveError;
    if (!SaveSettings(settingsPath_, settings_, &saveError)) {
        if (showErrors) {
            MessageBoxW(hwnd_, saveError.c_str(), L"保存失败", MB_OK | MB_ICONERROR);
        } else {
            SetNotice(NoticeKind::Error, L"保存失败：" + saveError, 5000);
        }
        return false;
    }
    dirty_ = false;
    UpdateTitle();
    SetNotice(NoticeKind::Success, L"设置已保存。", 2500);
    InvalidateRect(hwnd_, nullptr, FALSE);
    return true;
}

bool App::TrySaveIfDirty(bool showErrors) {
    if (!dirty_) return true;
    return SaveInternal(showErrors);
}

// ---------------------------------------------------------------------------
// Owner-drawn painting
// ---------------------------------------------------------------------------

void App::OnPaint() {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd_, &ps);
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const int width = rc.right - rc.left;
    const int height = rc.bottom - rc.top;
    if (width > 0 && height > 0 && fonts_) {
        const HDC memory = CreateCompatibleDC(dc);
        const HBITMAP bitmap = CreateCompatibleBitmap(dc, width, height);
        const HGDIOBJ old = SelectObject(memory, bitmap);
        {
            gp::Graphics g(memory);
            g.SetSmoothingMode(gp::SmoothingModeAntiAlias);
            g.SetPixelOffsetMode(gp::PixelOffsetModeHighQuality);
            g.SetTextRenderingHint(gp::TextRenderingHintClearTypeGridFit);
            PaintScene(g, width, height);
        }
        BitBlt(dc, 0, 0, width, height, memory, 0, 0, SRCCOPY);
        SelectObject(memory, old);
        DeleteObject(bitmap);
        DeleteDC(memory);
    }
    EndPaint(hwnd_, &ps);
}

void App::DrawLogo(gp::Graphics& g, const gp::RectF& r) {
    FillRounded(g, Col::Accent, r, r.Width * 0.27f);
    const float x = r.X;
    const float y = r.Y;
    const float w = r.Width;
    const float h = r.Height;
    FillRounded(g, Col::WhiteWarm, gp::RectF(x + 0.30f * w, y + 0.18f * h, 0.40f * w, 0.67f * h),
                0.20f * w);
    FillRounded(g, Col::Accent, gp::RectF(x + 0.478f * w, y + 0.18f * h, 0.044f * w, 0.17f * h),
                0.022f * w);
    FillRounded(g, Col::Accent, gp::RectF(x + 0.424f * w, y + 0.30f * h, 0.152f * w, 0.23f * h),
                0.076f * w);
}

StatusView App::ComputeStatus() const {
    if (recordingTrigger_) {
        return StatusView{L"请按下新触发键：键盘键、组合键或鼠标键（Esc 取消）", Col::Accent};
    }
    if (voiceHotkeyCapturing_) {
        return StatusView{L"请按下新的语音热键：修饰键 + 主键（Esc 取消）", Col::Accent};
    }
    if (voiceRecording_) {
        std::wstring hotkey = L"语音热键";
        if (voiceMacroIndex_ >= 0 &&
            static_cast<size_t>(voiceMacroIndex_) < settings_.macros.size()) {
            const Macro& vm = settings_.macros[static_cast<size_t>(voiceMacroIndex_)];
            if (vm.kind == MacroKind::Voice) hotkey = VoiceHotkeyText(vm.voiceHotkey);
        }
        if (voiceListening_) {
            return StatusView{L"正在连续监听… 点「停止监听」或按 Esc 结束并识别（也可按住「" + hotkey +
                                  L"」说话）",
                              Col::Accent};
        }
        return StatusView{L"正在录音… 松开「" + hotkey + L"」结束，Esc 取消", Col::Accent};
    }
    if (voiceBusy_.load(std::memory_order_acquire)) {
        return StatusView{L"正在识别语音…", Col::Accent};
    }
    if (!notice_.empty()) {
        gp::Color dot = Col::Accent;
        switch (noticeKind_) {
            case NoticeKind::Success: dot = Col::Success; break;
            case NoticeKind::Warning: dot = Col::Warning; break;
            case NoticeKind::Error: dot = Col::Danger; break;
            case NoticeKind::Info:
            case NoticeKind::None:
            default: dot = Col::Accent; break;
        }
        return StatusView{notice_, dot};
    }
    if (hookFailed_) {
        return StatusView{L"触发键监听未生效（错误 " + std::to_wstring(hookError_) + L"）", Col::Danger};
    }
    if (!settings_.enabled) {
        return StatusView{L"已暂停 · 触发键保持系统默认行为", Col::Warning};
    }
    const Macro* p = ActiveMacro();
    const std::wstring name = (p && !p->name.empty()) ? p->name : L"未命名宏";
    if (typing_.load(std::memory_order_acquire)) {
        return StatusView{L"正在输入「" + name + L"」…", Col::Accent};
    }
    if (p != nullptr && p->kind == MacroKind::Voice) {
        if (!settings_.voice.enabled) {
            return StatusView{L"语音宏已停用 · 可在托盘菜单重新启用", Col::Warning};
        }
        return StatusView{L"语音宏就绪 · 按住「" + VoiceHotkeyText(p->voiceHotkey) +
                              L"」说话，或点「开始监听」连续识别",
                          Col::Success};
    }
    if (!p || p->text.empty()) {
        return StatusView{L"当前宏为空，触发键保持系统默认行为", Col::Warning};
    }
    if (settings_.trigger.type == TriggerType::MouseMiddle && settings_.trigger.modifiers == 0) {
        return StatusView{L"正在监听鼠标中键 · 当前宏「" + name + L"」", Col::Success};
    }
    return StatusView{L"正在监听「" + TriggerText() + L"」· 当前宏「" + name + L"」", Col::Success};
}

void App::PaintScene(gp::Graphics& g, int width, int height) {
    g.Clear(Col::Bg);

    // Header.
    DrawLogo(g, ToRectF(rcLogo_));
    const float titleX = static_cast<float>(rcLogo_.right + S(14));
    const float headerW = max(0.0f, static_cast<float>(rcToggle_.left - S(16)) - titleX);
    DrawLabel(g, kAppName, *fonts_->title, Col::Ink,
              gp::RectF(titleX, static_cast<float>(S(17)), headerW, static_cast<float>(S(34))),
              gp::StringAlignmentNear, gp::StringAlignmentCenter, false);
    DrawLabel(g, L"按一下触发键自动输入文本；按住语音热键说话，松开即输入", *fonts_->subtitle, Col::Muted,
              gp::RectF(titleX, static_cast<float>(S(55)), headerW, static_cast<float>(S(22))),
              gp::StringAlignmentNear, gp::StringAlignmentCenter, true);

    // Cards.
    const gp::RectF leftCard = ToRectF(rcLeftCard_);
    const gp::RectF rightCard = ToRectF(rcRightCard_);
    FillRounded(g, Col::Surface, leftCard, static_cast<float>(S(14)));
    DrawRounded(g, Col::Border, leftCard, static_cast<float>(S(14)), 1.0f);
    FillRounded(g, Col::Surface, rightCard, static_cast<float>(S(14)));
    DrawRounded(g, Col::Border, rightCard, static_cast<float>(S(14)), 1.0f);

    // Left column headings.
    DrawLabel(g, L"宏", *fonts_->section, Col::Ink,
              gp::RectF(static_cast<float>(rcLeftCard_.left + S(20)),
                        static_cast<float>(rcLeftCard_.top + S(15)), static_cast<float>(S(120)),
                        static_cast<float>(S(28))),
              gp::StringAlignmentNear, gp::StringAlignmentCenter, false);
    const std::wstring countLabel = std::to_wstring(settings_.macros.size()) + L" 个宏";
    DrawLabel(g, countLabel, *fonts_->smallText, Col::Muted,
              gp::RectF(static_cast<float>(rcLeftCard_.right - S(140)),
                        static_cast<float>(rcLeftCard_.top + S(19)), static_cast<float>(S(120)),
                        static_cast<float>(S(22))),
              gp::StringAlignmentFar, gp::StringAlignmentCenter, false);

    // Right column headings.
    DrawLabel(g, L"宏详情", *fonts_->section, Col::Ink,
              gp::RectF(static_cast<float>(rcRightCard_.left + S(24)),
                        static_cast<float>(rcRightCard_.top + S(15)), static_cast<float>(S(120)),
                        static_cast<float>(S(28))),
              gp::StringAlignmentNear, gp::StringAlignmentCenter, false);
    const float rightHintX = static_cast<float>(rcRightCard_.left + S(140));
    const float rightHintW = static_cast<float>(rcRightCard_.right - S(24)) - rightHintX;
    DrawLabel(g, L"更改即时生效 · 保存后长期保留", *fonts_->smallText, Col::Muted,
              gp::RectF(rightHintX, static_cast<float>(rcRightCard_.top + S(19)), rightHintW,
                        static_cast<float>(S(22))),
              gp::StringAlignmentFar, gp::StringAlignmentCenter, true);

    // Name field.
    DrawLabel(g, L"宏名称", *fonts_->smallText, Col::Muted,
              gp::RectF(static_cast<float>(rcNameBox_.left),
                        static_cast<float>(rcNameBox_.top - S(24)),
                        static_cast<float>(rcNameBox_.right - rcNameBox_.left),
                        static_cast<float>(S(20))),
              gp::StringAlignmentNear, gp::StringAlignmentCenter, false);
    const bool nameFocused = GetFocus() == nameEdit_;
    FillRounded(g, Col::Field, ToRectF(rcNameBox_), static_cast<float>(S(9)));
    DrawRounded(g, nameFocused ? Col::Accent : Col::Border, ToRectF(rcNameBox_),
                static_cast<float>(S(9)), nameFocused ? 1.5f : 1.0f);

    // Content label, counter and editor frame.
    const Macro* p = ActiveMacro();
    const bool isVoice = p != nullptr && p->kind == MacroKind::Voice;
    DrawLabel(g, isVoice ? L"语音识别" : L"输入内容", *fonts_->bodyBold, Col::Ink, ToRectF(rcContentLabel_),
              gp::StringAlignmentNear, gp::StringAlignmentCenter, false);
    if (isVoice) {
        DrawLabel(g, L"豆包 SAMI 实时流式识别", *fonts_->smallText, Col::Muted, ToRectF(rcCount_),
                  gp::StringAlignmentFar, gp::StringAlignmentCenter, false);
    } else {
        const size_t charCount = p ? CountChars(p->text) : 0;
        const std::wstring countText = std::to_wstring(charCount) + L" / 4096";
        DrawLabel(g, countText, *fonts_->smallText, Col::Muted, ToRectF(rcCount_),
                  gp::StringAlignmentFar, gp::StringAlignmentCenter, false);
    }

    if (isVoice) {
        // 语音宏专属面板：语音热键 / 麦克风（右侧「开始监听」「实时转录」）/ H5 输出与翻译 / 说明。
        // 已取消“最长录音秒数”输入框：按住说话松开即止，连续监听一直识别到手动停止。
        DrawLabel(g, L"语音热键（按住说话，松开识别）", *fonts_->bodyBold, Col::Ink,
                  ToRectF(rcVoiceHotkeyLabel_), gp::StringAlignmentNear, gp::StringAlignmentCenter,
                  false);
        const bool hotkeyFocused = GetFocus() == voiceHotkeyBtn_;
        const gp::Color hotkeyFill =
            voiceHotkeyCapturing_
                ? ((hoverButtons_.count(IDC_VOICE_HOTKEY_BTN) > 0) ? Col::AccentSoftHover : Col::AccentSoft)
                : Col::Field;
        const gp::Color hotkeyText = voiceHotkeyCapturing_ ? Col::AccentInk : Col::Ink;
        FillRounded(g, hotkeyFill, ToRectF(rcVoiceHotkey_), static_cast<float>(S(9)));
        DrawRounded(g,
                    (voiceHotkeyCapturing_ || hotkeyFocused) ? Col::Accent : Col::Border,
                    ToRectF(rcVoiceHotkey_), static_cast<float>(S(9)),
                    (voiceHotkeyCapturing_ || hotkeyFocused) ? 1.5f : 1.0f);
        const std::wstring hotkeyLabel =
            voiceHotkeyCapturing_ ? L"请按下新热键…"
                                  : (p != nullptr ? VoiceHotkeyText(p->voiceHotkey) : L"");
        DrawLabel(g, hotkeyLabel, *fonts_->bodyBold, hotkeyText,
                  gp::RectF(static_cast<float>(rcVoiceHotkey_.left + S(12)),
                            static_cast<float>(rcVoiceHotkey_.top),
                            static_cast<float>(rcVoiceHotkey_.right - rcVoiceHotkey_.left - S(24)),
                            static_cast<float>(rcVoiceHotkey_.bottom - rcVoiceHotkey_.top)),
                  gp::StringAlignmentNear, gp::StringAlignmentCenter, true);

        DrawLabel(g, L"麦克风（右侧：开始监听 · 实时转录）", *fonts_->bodyBold, Col::Ink,
                  ToRectF(rcMicLabel_), gp::StringAlignmentNear, gp::StringAlignmentCenter, true);

        // H5 复选框/端口输入框/翻译复选框由系统绘制（WM_CTLCOLORSTATIC/EDIT 给底色）；这里画提示。
        // 端口旁边加单位说明（输入框右侧留白处）。
        FillRounded(g, Col::Field, ToRectF(rcH5Port_), static_cast<float>(S(7)));
        DrawRounded(g, GetFocus() == h5PortEdit_ ? Col::Accent : Col::Border, ToRectF(rcH5Port_),
                    static_cast<float>(S(7)), GetFocus() == h5PortEdit_ ? 1.4f : 1.0f);
        const std::wstring h5Hint =
            settings_.voice.h5Enabled
                ? (h5Server_.Running()
                       ? L"H5 字幕已开启：http://127.0.0.1:" +
                             std::to_wstring(h5Server_.Port()) + L"/" +
                             (settings_.voice.h5Translate ? L" · 勾选翻译后用 Ollama 输出双语字幕" : L"")
                       : std::wstring(L"H5 字幕服务未运行：请检查端口是否被占用"))
                : std::wstring(L"勾选后开启本地 H5 字幕页；端口 8765；翻译用本地 Ollama 实时双语");
        DrawLabel(g, h5Hint, *fonts_->smallText,
                  settings_.voice.h5Enabled && !h5Server_.Running() ? Col::Danger : Col::Muted,
                  ToRectF(rcH5Hint_), gp::StringAlignmentNear, gp::StringAlignmentCenter, true);

        const std::wstring voiceHint =
            (voiceRecording_ && !voiceStopping_)
                ? (voiceListening_ ? std::wstring(L"正在连续监听：边识别边输出；再点「停止监听」或按 Esc 结束")
                                   : std::wstring(L"正在录音：松开语音热键结束（Esc 取消）；可同时看实时转录窗口"))
                : std::wstring(L"按住语音热键说话，松开识别并键入目标窗口；或点「开始监听」连续识别到手动停止");
        DrawLabel(g, voiceHint, *fonts_->smallText, Col::Muted, ToRectF(rcVoiceHint_),
                  gp::StringAlignmentNear, gp::StringAlignmentCenter, true);
    } else {
        const bool contentFocused = GetFocus() == contentEdit_;
        FillRounded(g, Col::Field, ToRectF(rcContentBox_), static_cast<float>(S(12)));
        DrawRounded(g, contentFocused ? Col::Accent : Col::Border, ToRectF(rcContentBox_),
                    static_cast<float>(S(12)), contentFocused ? 1.5f : 1.0f);
    }

    // Trigger row label and optional hint.
    DrawLabel(g, L"触发按键", *fonts_->body, Col::Ink,
              gp::RectF(static_cast<float>(rcOptions_.left), static_cast<float>(rcTrigger_.top),
                        static_cast<float>(S(64)), static_cast<float>(rcTrigger_.bottom - rcTrigger_.top)),
              gp::StringAlignmentNear, gp::StringAlignmentCenter, false);
    if (triggerHintVisible_) {
        const Macro* am = ActiveMacro();
        const bool voiceRow = am != nullptr && am->kind == MacroKind::Voice;
        DrawLabel(g, voiceRow ? L"语音宏：这里录的就是语音热键（按住说话）" : L"点击后按新按键",
                  *fonts_->smallText, voiceRow ? Col::Accent : Col::Muted, ToRectF(rcTriggerHint_),
                  gp::StringAlignmentFar, gp::StringAlignmentCenter, true);
    }

    // Rhythm row label and optional hint.
    DrawLabel(g, L"输入节奏", *fonts_->body, Col::Ink,
              gp::RectF(static_cast<float>(rcOptions_.left), static_cast<float>(rcOptions_.top),
                        static_cast<float>(S(64)), static_cast<float>(rcOptions_.bottom - rcOptions_.top)),
              gp::StringAlignmentNear, gp::StringAlignmentCenter, false);
    if (hintVisible_) {
        DrawLabel(g, L"远程桌面建议“稳定”", *fonts_->smallText, Col::Muted, ToRectF(rcHint_),
                  gp::StringAlignmentFar, gp::StringAlignmentCenter, true);
    }

    // Footer status.
    const StatusView status = ComputeStatus();
    const float dotCx = static_cast<float>(S(28) + S(4));
    const float dotCy = static_cast<float>(rcSave_.top + S(20));
    FillCircle(g, status.dot, dotCx, dotCy, static_cast<float>(S(4)));
    const float statusX = static_cast<float>(S(28) + S(18));
    const float statusW = max(0.0f, static_cast<float>(rcHide_.left - S(16)) - statusX);
    DrawLabel(g, status.text, *fonts_->body, Col::Ink,
              gp::RectF(statusX, static_cast<float>(rcSave_.top), statusW,
                        static_cast<float>(rcSave_.bottom - rcSave_.top)),
              gp::StringAlignmentNear, gp::StringAlignmentCenter, true);
    (void)width;
    (void)height;
}

void App::OnDrawItem(const DRAWITEMSTRUCT* item) {
    if (!item || item->hDC == nullptr) return;
    gp::Graphics g(item->hDC);
    g.SetSmoothingMode(gp::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(gp::TextRenderingHintClearTypeGridFit);
    g.SetPixelOffsetMode(gp::PixelOffsetModeHighQuality);
    const RECT r = item->rcItem;
    if (item->CtlID == IDC_MACRO_LIST) {
        DrawMacroItem(g, *item, r);
        return;
    }

    const bool pressed = (item->itemState & ODS_SELECTED) != 0;
    const bool disabled = (item->itemState & ODS_DISABLED) != 0;
    const bool focused = (item->itemState & ODS_FOCUS) != 0;
    const bool hover = hoverButtons_.count(static_cast<UINT_PTR>(item->CtlID)) > 0;
    const float w = static_cast<float>(r.right - r.left);
    const float h = static_cast<float>(r.bottom - r.top);

    auto pill = [&](const wchar_t* label, bool primary, bool enabled, const gp::Font& font) {
        if (primary) {
            const gp::Color fill = pressed ? Col::AccentPressed : (hover ? Col::AccentHover : Col::Accent);
            FillRounded(g, fill, ToRectF(r), static_cast<float>(S(9)));
            DrawLabel(g, label, font, Col::White, ToRectF(r), gp::StringAlignmentCenter,
                      gp::StringAlignmentCenter, false);
            if (focused) {
                const float inset = static_cast<float>(S(3));
                DrawRounded(g, gp::Color(210, 255, 255, 255),
                            gp::RectF(static_cast<float>(r.left) + inset, static_cast<float>(r.top) + inset,
                                      w - 2.0f * inset, h - 2.0f * inset),
                            static_cast<float>(S(6)), 1.4f);
            }
        } else {
            const gp::Color fill = !enabled ? Col::Field
                                            : pressed ? Col::FieldPressed
                                                      : (hover ? Col::FieldHover : Col::Surface);
            const gp::Color border = (!enabled) ? Col::Border : (focused ? Col::Accent : Col::Border);
            const gp::Color text = (!enabled) ? Col::Subtle : Col::Ink;
            FillRounded(g, fill, ToRectF(r), static_cast<float>(S(9)));
            DrawRounded(g, border, ToRectF(r), static_cast<float>(S(9)), focused ? 1.4f : 1.0f);
            DrawLabel(g, label, font, text, ToRectF(r), gp::StringAlignmentCenter,
                      gp::StringAlignmentCenter, false);
        }
    };

    switch (item->CtlID) {
        case IDC_ENABLE_TOGGLE:
            {
                FillRectColor(g, Col::Bg, r);
                const bool on = settings_.enabled;
                const float sw = static_cast<float>(S(46));
                const float sh = static_cast<float>(S(26));
                const float sx = static_cast<float>(r.right) - sw;
                const float sy = static_cast<float>(r.top) + (h - sh) / 2.0f;
                DrawLabel(g, on ? L"已启用" : L"已暂停", on ? *fonts_->bodyBold : *fonts_->body,
                          on ? Col::Ink : Col::Muted,
                          gp::RectF(static_cast<float>(r.left), static_cast<float>(r.top),
                                    w - sw - static_cast<float>(S(8)), h),
                          gp::StringAlignmentFar, gp::StringAlignmentCenter, false);
                const gp::Color track =
                    on ? (pressed ? Col::AccentPressed : (hover ? Col::AccentHover : Col::Accent))
                       : (pressed ? Col::BorderStrong : (hover ? Col::TrackOffHover : Col::TrackOff));
                FillRounded(g, track, gp::RectF(sx, sy, sw, sh), sh / 2.0f);
                const float knob = static_cast<float>(S(20));
                const float kx = on ? sx + sw - static_cast<float>(S(3)) - knob : sx + static_cast<float>(S(3));
                const float ky = sy + (sh - knob) / 2.0f;
                FillCircle(g, Col::White, kx + knob / 2.0f, ky + knob / 2.0f, knob / 2.0f);
                if (focused) {
                    const float inset = static_cast<float>(S(1));
                    DrawRounded(g, Col::Accent,
                                gp::RectF(static_cast<float>(r.left) + inset,
                                          static_cast<float>(r.top) + inset, w - 2.0f * inset,
                                          h - 2.0f * inset),
                                static_cast<float>(S(9)), 1.4f);
                }
            }
            break;
        case IDC_TRIGGER_BTN:
            {
                FillRectColor(g, Col::Surface, r);
                gp::Color fill;
                gp::Color text;
                if (recordingTrigger_) {
                    fill = (hover || pressed) ? Col::AccentSoftHover : Col::AccentSoft;
                    text = Col::AccentInk;
                } else {
                    fill = pressed ? Col::FieldPressed : (hover ? Col::FieldHover : Col::Field);
                    text = Col::Ink;
                }
                FillRounded(g, fill, ToRectF(r), static_cast<float>(S(9)));
                const gp::Color border =
                    (recordingTrigger_ || focused || hover) ? Col::Accent : Col::Border;
                DrawRounded(g, border, ToRectF(r), static_cast<float>(S(9)),
                            (recordingTrigger_ || focused) ? 1.5f : 1.0f);
                const std::wstring label =
                    recordingTrigger_ ? L"请按下新按键或组合键…" : TriggerText();
                DrawLabel(g, label, *fonts_->bodyBold, text,
                          gp::RectF(static_cast<float>(r.left + S(12)), static_cast<float>(r.top),
                                    static_cast<float>(r.right - r.left - S(24)), h),
                          gp::StringAlignmentNear, gp::StringAlignmentCenter, true);
            }
            break;
        case IDC_RHYTHM_FAST:
        case IDC_RHYTHM_BALANCED:
        case IDC_RHYTHM_STABLE:
            {
                const wchar_t* label = item->CtlID == IDC_RHYTHM_FAST
                                           ? L"快速 3 ms"
                                           : (item->CtlID == IDC_RHYTHM_BALANCED ? L"均衡 10 ms" : L"稳定 25 ms");
                const unsigned value = static_cast<unsigned>(
                    item->CtlID == IDC_RHYTHM_FAST
                        ? kPresetFastMs
                        : (item->CtlID == IDC_RHYTHM_BALANCED ? kPresetBalancedMs : kPresetStableMs));
                const bool selected = settings_.intervalMs == value;
                FillRectColor(g, Col::Surface, r);
                gp::Color fill;
                gp::Color text;
                const gp::Font* font;
                if (selected) {
                    fill = (hover || pressed) ? Col::AccentSoftHover : Col::AccentSoft;
                    text = Col::AccentInk;
                    font = fonts_->rhythmBold.get();
                } else {
                    fill = pressed ? Col::FieldPressed : (hover ? Col::FieldHover : Col::Field);
                    text = Col::Ink;
                    font = fonts_->rhythm.get();
                }
                FillRounded(g, fill, ToRectF(r), static_cast<float>(S(8)));
                const gp::Color border = (selected || focused) ? Col::Accent : Col::Border;
                const float borderWidth = focused ? (selected ? 2.0f : 1.5f) : (selected ? 1.2f : 1.0f);
                DrawRounded(g, border, ToRectF(r), static_cast<float>(S(8)), borderWidth);
                DrawLabel(g, label, *font, text, ToRectF(r), gp::StringAlignmentCenter,
                          gp::StringAlignmentCenter, false);
            }
            break;
        case IDC_OLLAMA_BTN:
            pill(L"设置", false, settings_.voice.h5Enabled, *fonts_->button);
            break;
        case IDC_RECORDS_BTN:
            {
                const bool open = recordsWnd_ != nullptr && IsWindow(recordsWnd_) &&
                                  IsWindowVisible(recordsWnd_);
                FillRounded(g, open ? (pressed ? Col::AccentSoftHover : Col::AccentSoft)
                                    : (pressed ? Col::FieldPressed : (hover ? Col::FieldHover : Col::Field)),
                            ToRectF(r), static_cast<float>(S(8)));
                DrawRounded(g, (open || focused) ? Col::Accent : Col::Border, ToRectF(r),
                            static_cast<float>(S(8)), focused ? 1.4f : 1.0f);
                DrawLabel(g, open ? L"关闭记录" : L"识别记录", *fonts_->button,
                          open ? Col::AccentInk : Col::Ink, ToRectF(r), gp::StringAlignmentCenter,
                          gp::StringAlignmentCenter, false);
            }
            break;
        case IDC_ADD_MACRO:
            pill(L"新增文本宏", false, true, *fonts_->button);
            break;
        case IDC_ADD_VOICE_MACRO:
            pill(L"新增语音宏", false, true, *fonts_->button);
            break;
        case IDC_DELETE_MACRO:
            pill(L"删除", false, !disabled, *fonts_->button);
            break;
        case IDC_TRIGGER_RESET:
            pill(L"恢复默认", false, true, *fonts_->button);
            break;
        case IDC_START_LISTEN:
            {
                const wchar_t* label = (voiceRecording_ && !voiceStopping_) ? L"停止监听" : L"开始监听";
                if (voiceRecording_ && !voiceStopping_) {
                    const gp::Color fill = pressed ? Col::AccentPressed : (hover ? Col::AccentHover : Col::Accent);
                    FillRounded(g, fill, ToRectF(r), static_cast<float>(S(9)));
                    DrawLabel(g, label, *fonts_->button, Col::White, ToRectF(r),
                              gp::StringAlignmentCenter, gp::StringAlignmentCenter, false);
                } else {
                    FillRounded(g, pressed ? Col::FieldPressed : (hover ? Col::FieldHover : Col::Field),
                                ToRectF(r), static_cast<float>(S(9)));
                    DrawRounded(g, focused ? Col::Accent : Col::Border, ToRectF(r), static_cast<float>(S(9)),
                                focused ? 1.4f : 1.0f);
                    DrawLabel(g, label, *fonts_->button, Col::Ink, ToRectF(r),
                              gp::StringAlignmentCenter, gp::StringAlignmentCenter, false);
                }
            }
            break;
        case IDC_TRANSCRIPT_BTN:
            {
                const bool open = transcriptWnd_ != nullptr && IsWindow(transcriptWnd_) &&
                                  IsWindowVisible(transcriptWnd_);
                FillRounded(g, open ? (pressed ? Col::AccentSoftHover : Col::AccentSoft)
                                    : (pressed ? Col::FieldPressed : (hover ? Col::FieldHover : Col::Field)),
                            ToRectF(r), static_cast<float>(S(9)));
                DrawRounded(g, open ? Col::Accent : (focused ? Col::Accent : Col::Border), ToRectF(r),
                            static_cast<float>(S(9)), (open || focused) ? 1.4f : 1.0f);
                DrawLabel(g, open ? L"关闭转录" : L"实时转录", *fonts_->button, open ? Col::AccentInk : Col::Ink,
                          ToRectF(r), gp::StringAlignmentCenter, gp::StringAlignmentCenter, false);
            }
            break;
        case IDC_SAVE_BTN:
            pill(L"保存设置", true, true, *fonts_->button);
            break;
        case IDC_HIDE_BTN:
            pill(L"隐藏到托盘", false, true, *fonts_->button);
            break;
        default:
            FillRectColor(g, Col::Surface, r);
            break;
    }
}

void App::DrawMacroItem(gp::Graphics& g, const DRAWITEMSTRUCT& item, const RECT& r) {
    FillRectColor(g, Col::Surface, r);
    const int index = static_cast<int>(item.itemID);
    if (index < 0 || static_cast<size_t>(index) >= settings_.macros.size()) return;
    const Macro& p = settings_.macros[static_cast<size_t>(index)];
    const bool selected = index == settings_.activeIndex;
    const gp::RectF row(static_cast<float>(r.left + S(4)), static_cast<float>(r.top + S(2)),
                        static_cast<float>(r.right - r.left - S(8)),
                        static_cast<float>(r.bottom - r.top - S(4)));
    if (selected) {
        FillRounded(g, Col::AccentSoft, row, static_cast<float>(S(10)));
        if ((item.itemState & ODS_FOCUS) != 0) {
            DrawRounded(g, Col::Accent, row, static_cast<float>(S(10)), 1.2f);
        }
        FillRounded(g, Col::Accent,
                    gp::RectF(row.X + static_cast<float>(S(7)), row.Y + static_cast<float>(S(15)),
                              static_cast<float>(S(3)), row.Height - static_cast<float>(S(30))),
                    static_cast<float>(S(2)));
    } else if ((item.itemState & ODS_FOCUS) != 0) {
        DrawRounded(g, Col::BorderStrong, row, static_cast<float>(S(10)), 1.0f);
    }
    const float textX = row.X + static_cast<float>(selected ? S(20) : S(14));
    const float textW = row.X + row.Width - static_cast<float>(S(12)) - textX;
    const std::wstring name = p.name.empty() ? L"未命名宏" : p.name;
    DrawLabel(g, name, *fonts_->listName, Col::Ink,
              gp::RectF(textX, row.Y + static_cast<float>(S(6)), textW, static_cast<float>(S(25))),
              gp::StringAlignmentNear, gp::StringAlignmentCenter, true);
    DrawLabel(g, MacroListMeta(p), *fonts_->listMeta, selected ? Col::AccentInk : Col::Muted,
              gp::RectF(textX, row.Y + static_cast<float>(S(29)), textW, static_cast<float>(S(20))),
              gp::StringAlignmentNear, gp::StringAlignmentCenter, true);
}

void App::PaintContentHint(HWND edit) {
    if (!edit || !fontHint_ || !IsWindowVisible(edit)) return;
    if (GetWindowTextLengthW(edit) != 0) return;
    const wchar_t* hint = L"输入要让触发键发送的文本或命令";
    HDC dc = GetDC(edit);
    if (!dc) return;
    RECT rc{};
    GetClientRect(edit, &rc);
    const HGDIOBJ oldFont = SelectObject(dc, fontHint_);
    const int oldMode = SetBkMode(dc, TRANSPARENT);
    const COLORREF oldColor = SetTextColor(dc, RGB(107, 102, 94));
    DrawTextW(dc, hint, -1, &rc, DT_LEFT | DT_TOP | DT_NOPREFIX | DT_SINGLELINE);
    SetTextColor(dc, oldColor);
    SetBkMode(dc, oldMode);
    SelectObject(dc, oldFont);
    ReleaseDC(edit, dc);
}

LRESULT CALLBACK App::HoverSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id,
                                        DWORD_PTR ref) {
    App* app = reinterpret_cast<App*>(ref);
    if (app != nullptr) {
        if (msg == WM_MOUSEMOVE) {
            if (app->hoverButtons_.insert(id).second) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                TrackMouseEvent(&tme);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        } else if (msg == WM_MOUSELEAVE) {
            if (app->hoverButtons_.erase(id) > 0) InvalidateRect(hwnd, nullptr, FALSE);
        } else if (msg == WM_NCDESTROY) {
            app->hoverButtons_.erase(id);
            RemoveWindowSubclass(hwnd, &App::HoverSubclassProc, id);
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

LRESULT CALLBACK App::ContentEditSubclass(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id,
                                          DWORD_PTR ref) {
    App* app = reinterpret_cast<App*>(ref);
    if (msg == WM_PAINT) {
        const LRESULT result = DefSubclassProc(hwnd, msg, wp, lp);
        if (app != nullptr) app->PaintContentHint(hwnd);
        return result;
    }
    if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS) {
        const LRESULT result = DefSubclassProc(hwnd, msg, wp, lp);
        InvalidateRect(hwnd, nullptr, TRUE);
        return result;
    }
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, &App::ContentEditSubclass, id);
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int nCmdShow) {
    std::wstring dataDirOverride;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv != nullptr) {
        for (int i = 1; i < argc; ++i) {
            if (wcscmp(argv[i], L"--data-dir") == 0 && i + 1 < argc) {
                dataDirOverride = argv[++i];
            } else if (wcsncmp(argv[i], L"--data-dir=", 11) == 0) {
                dataDirOverride = argv[i] + 11;
            }
        }
        LocalFree(argv);
    }
    if (!dataDirOverride.empty() && !std::filesystem::path(dataDirOverride).is_absolute()) {
        wchar_t full[MAX_PATH * 4] = {};
        const DWORD capacity = static_cast<DWORD>(sizeof(full) / sizeof(full[0]));
        const DWORD n = GetFullPathNameW(dataDirOverride.c_str(), capacity, full, nullptr);
        if (n > 0 && n < capacity) dataDirOverride.assign(full, n);
    }

    HANDLE single = CreateMutexW(nullptr, TRUE, kSingleMutex);
    if (single != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND existing = FindWindowW(kWindowClass, nullptr)) {
            PostMessageW(existing, kMsgShowMe, 0, 0);
        }
        if (single) CloseHandle(single);
        return 0;
    }

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES;
    InitCommonControlsEx(&icc);

    gp::GdiplusStartupInput gdiInput;
    ULONG_PTR gdiToken = 0;
    if (gp::GdiplusStartup(&gdiToken, &gdiInput, nullptr) != gp::Ok) {
        if (single) CloseHandle(single);
        return 2;
    }

    int exitCode = 0;
    {
        App app(instance, std::move(dataDirOverride));
        if (!app.Create()) {
            MessageBoxW(nullptr, L"启动失败。", kAppName, MB_OK | MB_ICONERROR);
            exitCode = 1;
        } else {
            exitCode = app.Run(nCmdShow);
        }
    }

    gp::GdiplusShutdown(gdiToken);
    if (single) {
        ReleaseMutex(single);
        CloseHandle(single);
    }
    return exitCode;
}
