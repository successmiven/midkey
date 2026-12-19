#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace midkey {

inline constexpr wchar_t kAppName[] = L"语音识别与自动键盘输入";
inline constexpr wchar_t kAppVersion[] = L"1.0.0";

inline constexpr size_t kMaxMacros = 50;
inline constexpr size_t kMaxNameChars = 32;
inline constexpr size_t kMaxTextUnits = 4096;
inline constexpr unsigned kMinIntervalMs = 3;
inline constexpr unsigned kMaxIntervalMs = 500;
inline constexpr unsigned kDefaultIntervalMs = 10;

inline constexpr int kPresetFastMs = 3;
inline constexpr int kPresetBalancedMs = 10;
inline constexpr int kPresetStableMs = 25;

// Trigger modifier bits. Only Ctrl / Alt / Shift are used in trigger combinations.
inline constexpr uint32_t kTriggerModCtrl = 1u << 0;
inline constexpr uint32_t kTriggerModAlt = 1u << 1;
inline constexpr uint32_t kTriggerModShift = 1u << 2;
inline constexpr uint32_t kTriggerModAllowed = kTriggerModCtrl | kTriggerModAlt | kTriggerModShift;

enum class TriggerType : uint8_t {
    MouseMiddle = 0,
    MouseX1 = 1,
    MouseX2 = 2,
    Keyboard = 3,
};

struct TriggerBinding {
    TriggerType type = TriggerType::MouseMiddle;
    uint32_t modifiers = 0;
    uint32_t key = 0;  // Windows virtual-key code when type == Keyboard
};

inline bool operator==(const TriggerBinding& a, const TriggerBinding& b) {
    return a.type == b.type && a.modifiers == b.modifiers && a.key == b.key;
}
inline bool operator!=(const TriggerBinding& a, const TriggerBinding& b) { return !(a == b); }

// 语音热键：修饰键 + 主键。默认 Ctrl + Alt + 空格（避开 Ctrl+Shift 输入法切换、
// 避开豆包输入法自己的“右 Alt + 空格”语音键；想要豆包同款可设 modifiers=2, rightAlt=true）。
// rightAlt 仅影响 Alt：true 表示只认右 Alt，false 表示左/右 Alt 都算。
struct VoiceHotkey {
    uint32_t modifiers = kTriggerModCtrl | kTriggerModAlt;  // Ctrl=1, Alt=2, Shift=4
    uint32_t key = 0x20;                                     // VK_SPACE
    bool rightAlt = false;
};

inline bool operator==(const VoiceHotkey& a, const VoiceHotkey& b) {
    return a.modifiers == b.modifiers && a.key == b.key && a.rightAlt == b.rightAlt;
}
inline bool operator!=(const VoiceHotkey& a, const VoiceHotkey& b) { return !(a == b); }

inline constexpr unsigned kMinVoiceRecordSeconds = 1;
inline constexpr unsigned kMaxVoiceRecordSeconds = 120;
inline constexpr unsigned kDefaultVoiceRecordSeconds = 20;
inline constexpr size_t kMaxMicDeviceChars = 256;

// 输出到 H5（本地 HTTP 字幕页）与 Ollama 翻译的配置范围/默认值。
inline constexpr unsigned kMinH5Port = 1;
inline constexpr unsigned kMaxH5Port = 65535;
inline constexpr unsigned kDefaultH5Port = 8765;
inline constexpr size_t kMaxOllamaUrlChars = 512;
inline constexpr size_t kMaxOllamaModelChars = 128;
inline constexpr size_t kMaxOllamaKeyChars = 512;

enum class MacroKind : uint8_t {
    Text = 0,   // 普通文本宏：按触发键把 text 键入
    Voice = 1,  // 语音宏：按住自己的语音热键录音，松开后用豆包 ASR 识别并键入
};

// 语音宏专属设置：热键（按住说话）、麦克风设备名（空 = 系统默认设备）、最长录音秒数。
struct Macro {
    std::wstring name;
    std::wstring text;  // 文本宏的内容；语音宏不使用
    MacroKind kind = MacroKind::Text;
    VoiceHotkey voiceHotkey;
    std::wstring micDevice;
    unsigned maxRecordSeconds = kDefaultVoiceRecordSeconds;
};

inline bool operator==(const Macro& a, const Macro& b) {
    return a.name == b.name && a.text == b.text && a.kind == b.kind &&
           a.voiceHotkey == b.voiceHotkey && a.micDevice == b.micDevice &&
           a.maxRecordSeconds == b.maxRecordSeconds;
}
inline bool operator!=(const Macro& a, const Macro& b) { return !(a == b); }

// 实时转录窗口的三路合并：base 是程序上次写入文本框的文本，ours 是用户当前文本
// （可能被用户手动修正了前面），theirs 是引擎最新文本。
// 规则：已定稿前缀里的用户修改一律保留；只有「用户没动过的尾部」才跟随引擎更新；
// 若用户修改与引擎的校正区间重叠，则用户修改优先，仅把引擎新增的末尾追加进来。
// 返回合并后应写回文本框的文本；应用后应尽量保持光标位置不变。
std::wstring MergeTranscript(std::wstring_view base, std::wstring_view ours,
                             std::wstring_view theirs);

// 语音宏最长录音秒数 maxRecordSeconds 仅为了兼容旧配置保留（1–120），界面与录音都不再
// 使用它：按住热键说话没有时长上限，松开即结束；「开始监听」也一直识别到手动停止。
struct VoiceSettings {
    bool enabled = true;  // 语音宏总开关（单个语音宏还有自己的热键）
    // 为空时使用 <MidKey.exe 所在目录>\doubao-asr\ImeService.exe
    std::wstring engineExe;
    // 本地 H5 字幕页：勾选后监听 127.0.0.1:h5Port 提供字幕页面（/、/api/state、/healthz）。
    bool h5Enabled = false;
    unsigned h5Port = kDefaultH5Port;
    bool h5Translate = false;
    // 录音/监听期间是否显示屏幕右上角的实时字幕小窗。
    bool showHud = true;
    // Ollama 翻译服务（默认 http://127.0.0.1:11434，模型 hy-mt3:1.8b-q8_0）。
    std::wstring ollamaBaseUrl = L"http://127.0.0.1:11434";
    std::wstring ollamaModel = L"hy-mt3:1.8b-q8_0";
    // 可选的 API Key（留空 = 不发送 Authorization 头；本机 Ollama 不需要）。
    std::wstring ollamaApiKey;
};

struct Settings {
    bool enabled = true;
    unsigned intervalMs = kDefaultIntervalMs;
    int activeIndex = 0;
    TriggerBinding trigger;
    VoiceSettings voice;
    std::vector<Macro> macros;
};

Settings MakeDefaultSettings();

struct LoadOutcome {
    bool loaded = false;
    std::wstring error;
    Settings settings;
};

// %APPDATA%\MidKey unless an explicit data directory is supplied on the command line.
std::wstring DefaultDataDir();
std::wstring SettingsPath(const std::wstring& dataDir);
bool EnsureDirectory(const std::wstring& path, std::wstring* error = nullptr);

std::string Utf8Encode(std::wstring_view text);
std::wstring Utf8Decode(std::string_view bytes);
std::wstring Trim(std::wstring_view text);
size_t CountChars(std::wstring_view text);
bool EqualsNoCase(std::wstring_view a, std::wstring_view b);

// Trims names in-place and validates the whole settings object.
bool ValidateSettings(Settings& settings, size_t* badMacro = nullptr,
                      std::wstring* error = nullptr);

// The configuration is a plain, readable UTF-8 JSON file. Nothing is encrypted.
bool SaveSettings(const std::wstring& path, const Settings& settings,
                  std::wstring* error = nullptr);
LoadOutcome LoadSettings(const std::wstring& path);

}  // namespace midkey
