#include "core.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string_view>
#include <system_error>
#include <utility>

namespace midkey {
namespace {

constexpr size_t kMaxFileBytes = 1024 * 1024;
constexpr int kMaxJsonDepth = 16;

std::wstring FormatWinError(DWORD code, std::wstring_view prefix) {
    wchar_t* buffer = nullptr;
    const DWORD n = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), reinterpret_cast<LPWSTR>(&buffer), 0,
        nullptr);
    std::wstring message(prefix);
    if (n != 0 && buffer != nullptr) {
        while (n > 0 && (buffer[n - 1] == L'\r' || buffer[n - 1] == L'\n' || buffer[n - 1] == L' ')) {
            buffer[n - 1] = L'\0';
        }
        if (buffer[0] != L'\0') {
            message += L"：";
            message += buffer;
        }
    } else {
        message += L"（错误码 ";
        message += std::to_wstring(code);
        message += L"）";
    }
    if (buffer != nullptr) LocalFree(buffer);
    return message;
}

bool DecodeUtf8Strict(std::string_view bytes, std::wstring& out) {
    out.clear();
    if (bytes.empty()) return true;
    if (bytes.size() > static_cast<size_t>(std::numeric_limits<int>::max())) return false;
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
                                      static_cast<int>(bytes.size()), nullptr, 0);
    if (n <= 0) return false;
    out.resize(static_cast<size_t>(n));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
                               static_cast<int>(bytes.size()), out.data(), n) == n;
}

// ---------------------------------------------------------------------------
// Minimal JSON reader (enough for our readable configuration format).
// ---------------------------------------------------------------------------

struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool boolean = false;
    double number = 0.0;
    std::wstring string;
    std::vector<JsonValue> array;
    std::vector<std::pair<std::wstring, JsonValue>> object;

    const JsonValue* Find(std::wstring_view key) const {
        if (type != Type::Object) return nullptr;
        for (const auto& kv : object) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }
};

class JsonParser {
public:
    explicit JsonParser(std::string_view input) : input_(input) {}

    bool Parse(JsonValue& out, std::wstring& error) {
        SkipWhitespace();
        if (!ParseValue(out, 0)) {
            error = error_;
            return false;
        }
        SkipWhitespace();
        if (pos_ != input_.size()) {
            error = MakeError(L"根对象之后存在多余内容");
            return false;
        }
        return true;
    }

private:
    std::wstring MakeError(const wchar_t* message) const {
        return L"位置 " + std::to_wstring(pos_) + L"：" + message;
    }

    bool Fail(const wchar_t* message) {
        if (error_.empty()) error_ = MakeError(message);
        return false;
    }

    void SkipWhitespace() {
        while (pos_ < input_.size()) {
            const char c = input_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool ParseValue(JsonValue& out, int depth) {
        if (depth > kMaxJsonDepth) return Fail(L"嵌套层级过深");
        SkipWhitespace();
        if (pos_ >= input_.size()) return Fail(L"意外的文件结尾");
        const char c = input_[pos_];
        if (c == '{') return ParseObject(out, depth);
        if (c == '[') return ParseArray(out, depth);
        if (c == '"') {
            out.type = JsonValue::Type::String;
            return ParseString(out.string);
        }
        if (c == 't') return ParseLiteral("true", JsonValue::Type::Bool, true, out);
        if (c == 'f') return ParseLiteral("false", JsonValue::Type::Bool, false, out);
        if (c == 'n') return ParseLiteral("null", JsonValue::Type::Null, false, out);
        if (c == '-' || (c >= '0' && c <= '9')) return ParseNumber(out);
        return Fail(L"无法识别的值");
    }

    bool ParseLiteral(std::string_view literal, JsonValue::Type type, bool boolValue, JsonValue& out) {
        if (input_.substr(pos_, literal.size()) != literal) return Fail(L"无效的字面量");
        pos_ += literal.size();
        out.type = type;
        out.boolean = boolValue;
        return true;
    }

    bool ParseNumber(JsonValue& out) {
        const size_t start = pos_;
        if (pos_ < input_.size() && input_[pos_] == '-') ++pos_;
        if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') return Fail(L"无效的数字");
        if (input_[pos_] == '0') {
            ++pos_;
        } else {
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
        }
        if (pos_ < input_.size() && input_[pos_] == '.') {
            ++pos_;
            if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
                return Fail(L"无效的小数");
            }
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
        }
        if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) ++pos_;
            if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
                return Fail(L"无效的指数");
            }
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
        }
        const std::string token(input_.substr(start, pos_ - start));
        char* end = nullptr;
        const double value = std::strtod(token.c_str(), &end);
        if (end == token.c_str() || *end != '\0' || !std::isfinite(value)) {
            return Fail(L"数字超出范围");
        }
        out.type = JsonValue::Type::Number;
        out.number = value;
        return true;
    }

    static int HexValue(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    bool ParseHex4(uint32_t& value) {
        if (pos_ + 4 > input_.size()) return Fail(L"\\u 转义不完整");
        value = 0;
        for (int i = 0; i < 4; ++i) {
            const int digit = HexValue(input_[pos_ + static_cast<size_t>(i)]);
            if (digit < 0) return Fail(L"\\u 转义包含非十六进制字符");
            value = (value << 4) | static_cast<uint32_t>(digit);
        }
        pos_ += 4;
        return true;
    }

    bool ParseString(std::wstring& out) {
        out.clear();
        if (pos_ >= input_.size() || input_[pos_] != '"') return Fail(L"缺少字符串起始引号");
        ++pos_;
        while (pos_ < input_.size()) {
            const char c = input_[pos_];
            if (c == '"') {
                ++pos_;
                return true;
            }
            if (c == '\\') {
                ++pos_;
                if (pos_ >= input_.size()) return Fail(L"转义序列不完整");
                const char esc = input_[pos_++];
                switch (esc) {
                    case '"': out.push_back(L'"'); break;
                    case '\\': out.push_back(L'\\'); break;
                    case '/': out.push_back(L'/'); break;
                    case 'b': out.push_back(L'\b'); break;
                    case 'f': out.push_back(L'\f'); break;
                    case 'n': out.push_back(L'\n'); break;
                    case 'r': out.push_back(L'\r'); break;
                    case 't': out.push_back(L'\t'); break;
                    case 'u': {
                        uint32_t value = 0;
                        if (!ParseHex4(value)) return false;
                        out.push_back(static_cast<wchar_t>(value));
                        // A high surrogate followed by \\uXXXX low surrogate is kept as two UTF-16 units.
                        if (value >= 0xD800 && value <= 0xDBFF) {
                            if (pos_ + 6 <= input_.size() && input_[pos_] == '\\' &&
                                input_[pos_ + 1] == 'u') {
                                const size_t save = pos_;
                                pos_ += 2;
                                uint32_t low = 0;
                                if (!ParseHex4(low)) return false;
                                if (low >= 0xDC00 && low <= 0xDFFF) {
                                    out.push_back(static_cast<wchar_t>(low));
                                } else {
                                    pos_ = save;
                                }
                            }
                        }
                        break;
                    }
                    default:
                        return Fail(L"不支持的转义序列");
                }
            } else if (static_cast<unsigned char>(c) < 0x20) {
                return Fail(L"字符串中存在未转义的控制字符");
            } else {
                const size_t start = pos_;
                while (pos_ < input_.size()) {
                    const unsigned char b = static_cast<unsigned char>(input_[pos_]);
                    if (b == '"' || b == '\\' || b < 0x20) break;
                    ++pos_;
                }
                std::wstring decoded;
                if (!DecodeUtf8Strict(input_.substr(start, pos_ - start), decoded)) {
                    return Fail(L"字符串不是有效的 UTF-8");
                }
                out.append(decoded);
            }
        }
        return Fail(L"字符串缺少结束引号");
    }

    bool ParseArray(JsonValue& out, int depth) {
        out.type = JsonValue::Type::Array;
        out.array.clear();
        ++pos_;  // '['
        SkipWhitespace();
        if (pos_ < input_.size() && input_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (true) {
            JsonValue element;
            if (!ParseValue(element, depth + 1)) return false;
            out.array.push_back(std::move(element));
            SkipWhitespace();
            if (pos_ >= input_.size()) return Fail(L"数组缺少结束括号");
            if (input_[pos_] == ']') {
                ++pos_;
                return true;
            }
            if (input_[pos_] != ',') return Fail(L"数组元素之间缺少逗号");
            ++pos_;
        }
    }

    bool ParseObject(JsonValue& out, int depth) {
        out.type = JsonValue::Type::Object;
        out.object.clear();
        ++pos_;  // '{'
        SkipWhitespace();
        if (pos_ < input_.size() && input_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (true) {
            SkipWhitespace();
            if (pos_ >= input_.size() || input_[pos_] != '"') return Fail(L"对象的键必须是字符串");
            std::wstring key;
            if (!ParseString(key)) return false;
            SkipWhitespace();
            if (pos_ >= input_.size() || input_[pos_] != ':') return Fail(L"对象的键后缺少冒号");
            ++pos_;
            JsonValue value;
            if (!ParseValue(value, depth + 1)) return false;
            out.object.emplace_back(std::move(key), std::move(value));
            SkipWhitespace();
            if (pos_ >= input_.size()) return Fail(L"对象缺少结束括号");
            if (input_[pos_] == '}') {
                ++pos_;
                return true;
            }
            if (input_[pos_] != ',') return Fail(L"对象成员之间缺少逗号");
            ++pos_;
        }
    }

    std::string_view input_;
    size_t pos_ = 0;
    std::wstring error_;
};

bool EncodeJsonString(std::string& out, std::wstring_view text) {
    const std::string utf8 = Utf8Encode(text);
    if (!text.empty() && utf8.empty()) return false;
    out.push_back('"');
    static constexpr char kHex[] = "0123456789abcdef";
    for (const unsigned char c : utf8) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out.push_back(kHex[(c >> 4) & 0x0F]);
                    out.push_back(kHex[c & 0x0F]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
    return true;
}

bool GetInteger(const JsonValue& object, const wchar_t* key, int64_t& value, std::wstring& error) {
    const JsonValue* member = object.Find(key);
    if (!member) {
        error = L"配置缺少字段“" + std::wstring(key) + L"”。";
        return false;
    }
    if (member->type != JsonValue::Type::Number) {
        error = L"字段“" + std::wstring(key) + L"”必须是整数。";
        return false;
    }
    const double n = member->number;
    if (!std::isfinite(n) || std::floor(n) != n || n < -2147483648.0 || n > 2147483647.0) {
        error = L"字段“" + std::wstring(key) + L"”不是有效整数。";
        return false;
    }
    value = static_cast<int64_t>(n);
    return true;
}

bool GetOptionalUnsigned(const JsonValue& object, const wchar_t* key, uint32_t& value,
                         std::wstring& error) {
    const JsonValue* member = object.Find(key);
    if (!member) return true;
    if (member->type != JsonValue::Type::Number || !std::isfinite(member->number) ||
        std::floor(member->number) != member->number || member->number < 0.0 ||
        member->number > 4294967295.0) {
        error = L"字段“" + std::wstring(key) + L"”必须是非负整数。";
        return false;
    }
    value = static_cast<uint32_t>(member->number);
    return true;
}

const char* TriggerTypeToString(TriggerType type) {
    switch (type) {
        case TriggerType::MouseMiddle: return "mouse-middle";
        case TriggerType::MouseX1: return "mouse-x1";
        case TriggerType::MouseX2: return "mouse-x2";
        case TriggerType::Keyboard: return "keyboard";
    }
    return "mouse-middle";
}

bool ParseTriggerType(std::wstring_view text, TriggerType& type) {
    if (text == L"mouse-middle") {
        type = TriggerType::MouseMiddle;
        return true;
    }
    if (text == L"mouse-x1") {
        type = TriggerType::MouseX1;
        return true;
    }
    if (text == L"mouse-x2") {
        type = TriggerType::MouseX2;
        return true;
    }
    if (text == L"keyboard") {
        type = TriggerType::Keyboard;
        return true;
    }
    return false;
}

bool IsModifierVirtualKey(uint32_t key) {
    // VK_SHIFT/CONTROL/MENU, left/right variants, and Windows keys.
    return (key >= 0x10 && key <= 0x12) || key == 0x5B || key == 0x5C ||
           (key >= 0xA0 && key <= 0xA5);
}

bool ValidateTrigger(const TriggerBinding& trigger, std::wstring& error) {
    switch (trigger.type) {
        case TriggerType::MouseMiddle:
        case TriggerType::MouseX1:
        case TriggerType::MouseX2:
            if (trigger.key != 0) {
                error = L"鼠标触发键不能附带键盘键值。";
                return false;
            }
            break;
        case TriggerType::Keyboard:
            if (trigger.key < 0x08 || trigger.key > 0xFE || IsModifierVirtualKey(trigger.key)) {
                error = L"触发键不是有效的非修饰键。";
                return false;
            }
            break;
        default:
            error = L"触发键类型无效。";
            return false;
    }
    if ((trigger.modifiers & ~kTriggerModAllowed) != 0) {
        error = L"触发键包含不支持的修饰键（仅支持 Ctrl、Alt、Shift）。";
        return false;
    }
    return true;
}

bool ValidateVoiceSettings(const VoiceSettings& voice, std::wstring& error) {
    for (const wchar_t ch : voice.engineExe) {
        if (ch < 0x20 || ch == L'\0') {
            error = L"语音引擎路径包含不允许的字符。";
            return false;
        }
    }
    if (voice.engineExe.size() > 1024) {
        error = L"语音引擎路径过长。";
        return false;
    }
    if (voice.h5Port < kMinH5Port || voice.h5Port > kMaxH5Port) {
        error = L"输出到 H5 的端口超出允许范围（1–65535）。";
        return false;
    }
    if (voice.ollamaBaseUrl.empty()) {
        error = L"Ollama 地址不能为空。";
        return false;
    }
    for (const wchar_t ch : voice.ollamaBaseUrl) {
        if (ch < 0x20 || ch == L'\0') {
            error = L"Ollama 地址包含不允许的字符。";
            return false;
        }
    }
    if (voice.ollamaBaseUrl.size() > kMaxOllamaUrlChars) {
        error = L"Ollama 地址过长。";
        return false;
    }
    if (voice.ollamaModel.empty()) {
        error = L"Ollama 模型名不能为空。";
        return false;
    }
    for (const wchar_t ch : voice.ollamaModel) {
        if (ch < 0x20 || ch == L'\0') {
            error = L"Ollama 模型名包含不允许的字符。";
            return false;
        }
    }
    if (voice.ollamaModel.size() > kMaxOllamaModelChars) {
        error = L"Ollama 模型名过长。";
        return false;
    }
    if (voice.ollamaApiKey.size() > kMaxOllamaKeyChars) {
        error = L"Ollama Key 过长。";
        return false;
    }
    for (const wchar_t ch : voice.ollamaApiKey) {
        if (ch < 0x20 || ch == L'\u007F') {
            error = L"Ollama Key 包含不允许的字符。";
            return false;
        }
    }
    return true;
}

// 校验语音宏自己的热键、麦克风与最长录音时间。
bool ValidateVoiceMacro(const Macro& m, std::wstring& error) {

    if (m.voiceHotkey.key < 0x08 || m.voiceHotkey.key > 0xFE ||
        IsModifierVirtualKey(m.voiceHotkey.key)) {
        error = L"宏“" + m.name + L"”的语音热键不是有效的非修饰键。";
        return false;
    }
    if ((m.voiceHotkey.modifiers & ~kTriggerModAllowed) != 0) {
        error = L"宏“" + m.name + L"”的语音热键包含不支持的修饰键（仅支持 Ctrl、Alt、Shift）。";
        return false;
    }
    if (m.voiceHotkey.rightAlt && (m.voiceHotkey.modifiers & kTriggerModAlt) == 0) {
        error = L"宏“" + m.name + L"”的语音热键设置了“仅右 Alt”，但没有勾选 Alt 修饰键。";
        return false;
    }
    if (m.maxRecordSeconds < kMinVoiceRecordSeconds ||
        m.maxRecordSeconds > kMaxVoiceRecordSeconds) {
        error = L"宏“" + m.name + L"”的最长录音秒数超出允许范围（" +
                std::to_wstring(kMinVoiceRecordSeconds) + L"–" +
                std::to_wstring(kMaxVoiceRecordSeconds) + L"）。";
        return false;
    }
    if (m.micDevice.size() > kMaxMicDeviceChars) {
        error = L"宏“" + m.name + L"”的麦克风设备名过长。";
        return false;
    }
    for (const wchar_t ch : m.micDevice) {
        if (ch < 0x20 || ch == L'\0') {
            error = L"宏“" + m.name + L"”的麦克风设备名包含不允许的字符。";
            return false;
        }
    }
    return true;
}

bool GetOptionalBool(const JsonValue& object, const wchar_t* key, bool& value,
                     std::wstring& error) {
    const JsonValue* member = object.Find(key);
    if (!member) return true;
    if (member->type != JsonValue::Type::Bool) {
        error = L"字段“" + std::wstring(key) + L"”必须是布尔值。";
        return false;
    }
    value = member->boolean;
    return true;
}

}  // namespace

Settings MakeDefaultSettings() {
    Settings s;
    s.enabled = true;
    s.intervalMs = kDefaultIntervalMs;
    s.activeIndex = 0;
    s.voice.h5Enabled = false;
    s.voice.h5Port = kDefaultH5Port;
    s.voice.h5Translate = false;
    s.voice.ollamaBaseUrl = L"http://127.0.0.1:11434";
    s.voice.ollamaModel = L"hy-mt3:1.8b-q8_0";
    s.macros.push_back(Macro{L"宏 1", L""});
    s.macros.push_back(Macro{L"宏 2", L""});
    return s;
}

std::wstring DefaultDataDir() {
    PWSTR known = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, KF_FLAG_CREATE, nullptr, &known)) &&
        known != nullptr) {
        std::wstring path(known);
        CoTaskMemFree(known);
        if (!path.empty()) {
            path += L"\\MidKey";
            return path;
        }
    }
    std::array<wchar_t, 32768> buffer{};
    const DWORD n = GetEnvironmentVariableW(L"APPDATA", buffer.data(),
                                            static_cast<DWORD>(buffer.size()));
    if (n > 0 && n < buffer.size()) {
        std::wstring path(buffer.data(), n);
        path += L"\\MidKey";
        return path;
    }
    return L"MidKeyData";
}

std::wstring SettingsPath(const std::wstring& dataDir) {
    std::wstring path = dataDir;
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/') path += L"\\";
    path += L"settings.json";
    return path;
}

bool EnsureDirectory(const std::wstring& path, std::wstring* error) {
    if (path.empty()) {
        if (error) *error = L"数据目录为空。";
        return false;
    }
    std::error_code ec;
    const std::filesystem::path dir(path);
    if (std::filesystem::is_directory(dir, ec)) return true;
    ec.clear();
    std::filesystem::create_directories(dir, ec);
    if (ec || !std::filesystem::is_directory(dir, ec)) {
        if (error) {
            *error = L"无法创建目录“" + path + L"”" +
                     (ec ? L"：错误码 " + std::to_wstring(ec.value()) : L"。");
        }
        return false;
    }
    return true;
}

std::string Utf8Encode(std::wstring_view text) {
    if (text.empty()) return {};
    if (text.size() > static_cast<size_t>(std::numeric_limits<int>::max())) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr,
                                      0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n,
                        nullptr, nullptr);
    return out;
}

std::wstring Utf8Decode(std::string_view bytes) {
    std::wstring out;
    DecodeUtf8Strict(bytes, out);
    return out;
}

std::wstring Trim(std::wstring_view text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end) {
        const wchar_t ch = text[begin];
        if (ch == L'\u3000' || std::iswspace(static_cast<wint_t>(ch)) != 0) {
            ++begin;
        } else {
            break;
        }
    }
    while (end > begin) {
        const wchar_t ch = text[end - 1];
        if (ch == L'\u3000' || std::iswspace(static_cast<wint_t>(ch)) != 0) {
            --end;
        } else {
            break;
        }
    }
    return std::wstring(text.substr(begin, end - begin));
}

size_t CountChars(std::wstring_view text) {
    size_t count = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t ch = text[i];
        if (ch >= 0xDC00 && ch <= 0xDFFF) continue;
        if (ch >= 0xD800 && ch <= 0xDBFF && i + 1 < text.size() && text[i + 1] >= 0xDC00 &&
            text[i + 1] <= 0xDFFF) {
            ++i;
        }
        ++count;
    }
    return count;
}

bool EqualsNoCase(std::wstring_view a, std::wstring_view b) {
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(),
                                static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// 实时转录文本的三路合并（见 core.h 注释）：程序只替用户改「用户没动过的尾部」，
// 用户已经手动修正过的内容一律保留；引擎新增的末尾字符仍然追加。
std::wstring MergeTranscript(std::wstring_view base, std::wstring_view ours,
                             std::wstring_view theirs) {
    if (ours == base) return std::wstring(theirs);     // 用户没动过：完全跟随引擎
    if (theirs == base) return std::wstring(ours);     // 引擎没更新：保留用户文本
    if (theirs.empty()) return std::wstring(ours);     // 引擎清空：不抹掉用户的修改
    if (base.empty()) return ours.empty() ? std::wstring(theirs) : std::wstring(ours);

    auto endsWith = [](std::wstring_view s, std::wstring_view suffix) {
        return suffix.size() <= s.size() &&
               s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    auto startsWith = [](std::wstring_view s, std::wstring_view prefix) {
        return prefix.size() <= s.size() && s.compare(0, prefix.size(), prefix) == 0;
    };
    // 公共前缀长度（不切开代理对）。
    auto commonPrefix = [](std::wstring_view a, std::wstring_view b) {
        size_t n = 0;
        const size_t lim = (std::min)(a.size(), b.size());
        while (n < lim && a[n] == b[n]) ++n;
        if (n > 0 && n < lim && a[n - 1] >= 0xD800 && a[n - 1] <= 0xDBFF) --n;
        return n;
    };
    // 把 add 追加到 ours 末尾，若 ours 末尾已包含 add 的前缀则只补剩余（用户手敲了一部分）。
    auto appendNew = [&](std::wstring_view add) {
        std::wstring out(ours);
        if (add.empty() || endsWith(ours, add)) return out;
        size_t overlap = 0;
        for (size_t k = (std::min)(ours.size(), add.size()); k > 0; --k) {
            if (endsWith(ours, add.substr(0, k))) { overlap = k; break; }
        }
        out.append(add.substr(overlap));
        return out;
    };

    // 引擎变化起点：base 与 theirs 的公共前缀 cp。
    const size_t cp = commonPrefix(base, theirs);

    // 引擎只是在 base 末尾追加（base 是 theirs 的前缀）。
    if (cp == base.size()) {
        return appendNew(theirs.substr(base.size()));
    }

    // 用户只在 base 末尾追加过内容（ours 以 base 开头）：引擎改写尾部时把用户追加保留在最后。
    if (startsWith(ours, base) && ours.size() > base.size()) {
        const std::wstring_view userAdd = ours.substr(base.size());
        return std::wstring(theirs) + std::wstring(userAdd);
    }

    // 用户对 base 的改动区间 [userStart, userEnd)：base 与 ours 的最长公共前缀/后缀夹出的部分。
    const size_t up = commonPrefix(base, ours);
    size_t us = 0;
    const size_t usLimit = (std::min)(base.size(), ours.size()) - up;
    while (us < usLimit && base[base.size() - 1 - us] == ours[ours.size() - 1 - us]) ++us;
    if (us > 0 && us < usLimit && base[base.size() - us] >= 0xDC00 &&
        base[base.size() - us] <= 0xDFFF) {
        --us;
    }
    const size_t userStart = up;
    const size_t userEnd = base.size() - us;

    // 用户改动区与引擎改写区 [cp, base.size()) 不重叠（用户只改了定稿前缀部分）：
    // 把 ours 里未改动的尾部（即 base 的尾段 base[cp..]）替换成引擎文本 theirs[cp..]。
    if (userEnd <= cp || userStart >= base.size()) {
        const std::wstring_view baseTail = base.substr(cp);
        if (endsWith(ours, baseTail)) {
            std::wstring out(ours.substr(0, ours.size() - baseTail.size()));
            out.append(theirs.substr(cp));
            return out;
        }
        // 理论上不会到这里；退化为保留用户 + 追加引擎真正新增的尾部。
        return appendNew(theirs.size() > base.size() ? theirs.substr(base.size())
                                                     : std::wstring_view());
    }

    if (userStart >= base.size()) {
        // 用户在 base 末尾之后新增：保留用户，追加引擎新增。
        return appendNew(theirs.size() > base.size() ? theirs.substr(base.size())
                                                     : std::wstring_view());
    }

    // 用户改动与引擎改写重叠：用户优先，不重写 ours；只把引擎在 base 之后新增的字符补到末尾。
    return appendNew(theirs.size() > base.size() ? theirs.substr(base.size())
                                                 : std::wstring_view());
}

bool ValidateSettings(Settings& settings, size_t* badMacro, std::wstring* error) {
    auto fail = [&](size_t bad, const std::wstring& message) {
        if (badMacro) *badMacro = bad;
        if (error) *error = message;
        return false;
    };
    if (settings.macros.empty()) return fail(0, L"至少需要保留一个宏。");
    if (settings.macros.size() > kMaxMacros) return fail(kMaxMacros, L"宏数量不能超过 50 个。");
    if (settings.intervalMs < kMinIntervalMs || settings.intervalMs > kMaxIntervalMs) {
        return fail(std::numeric_limits<size_t>::max(), L"输入节奏参数超出允许范围。");
    }
    std::wstring triggerError;
    if (!ValidateTrigger(settings.trigger, triggerError)) {
        return fail(std::numeric_limits<size_t>::max(), triggerError);
    }
    std::wstring voiceError;
    if (!ValidateVoiceSettings(settings.voice, voiceError)) {
        return fail(std::numeric_limits<size_t>::max(), voiceError);
    }
    for (size_t i = 0; i < settings.macros.size(); ++i) {
        Macro& m = settings.macros[i];
        m.name = Trim(m.name);
        if (m.name.empty()) return fail(i, L"宏名称不能为空。");
        if (CountChars(m.name) > kMaxNameChars) return fail(i, L"宏名称最多 32 个字符。");
        if (m.name.find_first_of(L"\r\n\t") != std::wstring::npos) {
            return fail(i, L"宏名称不能包含换行或制表符。");
        }
        if (m.kind == MacroKind::Voice) {
            std::wstring macroError;
            if (!ValidateVoiceMacro(m, macroError)) return fail(i, macroError);
            m.micDevice = Trim(m.micDevice);
            if (settings.trigger.type == TriggerType::Keyboard &&
                settings.trigger.modifiers == m.voiceHotkey.modifiers &&
                settings.trigger.key == m.voiceHotkey.key) {
                return fail(i, L"宏“" + m.name + L"”的语音热键与文本宏触发键冲突。");
            }
            for (size_t j = 0; j < i; ++j) {
                const Macro& other = settings.macros[j];
                if (other.kind != MacroKind::Voice) continue;
                if (other.voiceHotkey.modifiers == m.voiceHotkey.modifiers &&
                    other.voiceHotkey.key == m.voiceHotkey.key) {
                    return fail(i, L"宏“" + m.name + L"”的语音热键与宏“" + other.name +
                                       L"”重复。");
                }
            }
        } else {
            if (m.text.size() > kMaxTextUnits) {
                return fail(i, L"宏“" + m.name + L"”的内容超过 4096 个字符上限。");
            }
        }
        for (size_t j = 0; j < i; ++j) {
            if (EqualsNoCase(m.name, settings.macros[j].name)) {
                return fail(i, L"宏名称不能重复：“" + m.name + L"”已经存在。");
            }
        }
    }
    if (settings.activeIndex < 0 ||
        static_cast<size_t>(settings.activeIndex) >= settings.macros.size()) {
        return fail(0, L"当前宏索引无效。");
    }
    return true;
}

bool SaveSettings(const std::wstring& path, const Settings& settings, std::wstring* error) {
    Settings normalized = settings;
    if (!ValidateSettings(normalized, nullptr, error)) return false;
    const std::filesystem::path target(path);
    const std::wstring parent = target.parent_path().wstring();
    if (!EnsureDirectory(parent.empty() ? L"." : parent, error)) return false;

    std::string json;
    json.reserve(512);
    json += "{\n";
    json += "  \"version\": 1,\n";
    json += std::string("  \"enabled\": ") + (normalized.enabled ? "true" : "false") + ",\n";
    json += "  \"intervalMs\": " + std::to_string(normalized.intervalMs) + ",\n";
    json += "  \"activeIndex\": " + std::to_string(normalized.activeIndex) + ",\n";
    json += "  \"trigger\": {\"type\": \"";
    json += TriggerTypeToString(normalized.trigger.type);
    json += "\", \"modifiers\": " + std::to_string(normalized.trigger.modifiers);
    json += ", \"key\": " + std::to_string(normalized.trigger.key) + "},\n";
    json += "  \"voice\": {\"enabled\": ";
    json += normalized.voice.enabled ? "true" : "false";
    json += ", \"engineExe\": ";
    if (!EncodeJsonString(json, normalized.voice.engineExe)) {
        if (error) *error = L"语音引擎路径包含无法编码的字符。";
        return false;
    }
    json += ", \"showHud\": ";
    json += normalized.voice.showHud ? "true" : "false";
    json += "},\n";
    {
        VoiceSettings v = normalized.voice;
        json += "  \"h5\": {\"enabled\": ";
        json += v.h5Enabled ? "true" : "false";
        json += ", \"port\": " + std::to_string(v.h5Port);
        json += ", \"translate\": ";
        json += v.h5Translate ? "true" : "false";
        json += ", \"ollamaUrl\": ";
        if (!EncodeJsonString(json, v.ollamaBaseUrl)) {
            if (error) *error = L"Ollama 地址包含无法编码的字符。";
            return false;
        }
        json += ", \"ollamaModel\": ";
        if (!EncodeJsonString(json, v.ollamaModel)) {
            if (error) *error = L"Ollama 模型名包含无法编码的字符。";
            return false;
        }
        json += ", \"ollamaKey\": ";
        if (!EncodeJsonString(json, v.ollamaApiKey)) {
            if (error) *error = L"Ollama Key 包含无法编码的字符。";
            return false;
        }
        json += "},\n";
    }
    json += "  \"macros\": [\n";
    for (size_t i = 0; i < normalized.macros.size(); ++i) {
        const Macro& m = normalized.macros[i];
        json += "    {\n      \"name\": ";
        if (!EncodeJsonString(json, m.name)) {
            if (error) *error = L"宏名称包含无法编码的字符。";
            return false;
        }
        json += ",\n      \"kind\": \"";
        json += m.kind == MacroKind::Voice ? "voice" : "text";
        json += "\",\n      \"text\": ";
        if (!EncodeJsonString(json, m.text)) {
            if (error) *error = L"宏内容包含无法编码的字符。";
            return false;
        }
        if (m.kind == MacroKind::Voice) {
            json += ",\n      \"voiceHotkey\": {\"modifiers\": " +
                    std::to_string(m.voiceHotkey.modifiers) +
                    ", \"key\": " + std::to_string(m.voiceHotkey.key) + ", \"rightAlt\": " +
                    (m.voiceHotkey.rightAlt ? "true" : "false") + "}";
            json += ",\n      \"micDevice\": ";
            if (!EncodeJsonString(json, m.micDevice)) {
                if (error) *error = L"麦克风设备名包含无法编码的字符。";
                return false;
            }
            json += ",\n      \"maxRecordSeconds\": " + std::to_string(m.maxRecordSeconds);
        }
        json += "\n    }";
        if (i + 1 < normalized.macros.size()) json += ",";
        json += "\n";
    }
    json += "  ]\n}\n";

    const std::wstring temp = path + L".tmp";
    {
        std::ofstream out(std::filesystem::path(temp), std::ios::binary | std::ios::trunc);
        if (!out) {
            if (error) *error = L"无法创建配置文件“" + temp + L"”。";
            return false;
        }
        out.write(json.data(), static_cast<std::streamsize>(json.size()));
        out.flush();
        if (!out.good()) {
            if (error) *error = L"写入配置文件失败。";
            out.close();
            DeleteFileW(temp.c_str());
            return false;
        }
    }
    if (!MoveFileExW(temp.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        DeleteFileW(temp.c_str());
        if (error) *error = FormatWinError(code, L"无法替换配置文件");
        return false;
    }
    return true;
}

LoadOutcome LoadSettings(const std::wstring& path) {
    LoadOutcome outcome;
    outcome.settings = MakeDefaultSettings();
    std::error_code ec;
    const std::filesystem::path fsPath(path);
    if (!std::filesystem::exists(fsPath, ec)) return outcome;  // first run
    if (ec) {
        outcome.error = L"无法访问配置文件。";
        return outcome;
    }
    if (std::filesystem::is_directory(fsPath, ec)) {
        outcome.error = L"配置路径是一个目录，无法读取。";
        return outcome;
    }
    const uintmax_t fileSize = std::filesystem::file_size(fsPath, ec);
    if (ec || fileSize > kMaxFileBytes) {
        outcome.error = L"配置文件异常或过大。";
        return outcome;
    }
    std::string bytes(static_cast<size_t>(fileSize), '\0');
    {
        std::ifstream in(fsPath, std::ios::binary);
        if (!in) {
            outcome.error = L"无法打开配置文件。";
            return outcome;
        }
        if (!bytes.empty()) {
            in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            if (!in || in.gcount() != static_cast<std::streamsize>(bytes.size())) {
                outcome.error = L"读取配置文件失败。";
                return outcome;
            }
        }
    }
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF) {
        bytes.erase(0, 3);  // tolerate a UTF-8 BOM added by editors
    }
    JsonValue root;
    std::wstring parseError;
    JsonParser parser(bytes);
    if (!parser.Parse(root, parseError)) {
        outcome.error = L"配置文件不是有效的 JSON（" + parseError + L"）。";
        return outcome;
    }
    if (root.type != JsonValue::Type::Object) {
        outcome.error = L"配置文件顶层必须是 JSON 对象。";
        return outcome;
    }
    int64_t version = 0;
    if (!GetInteger(root, L"version", version, outcome.error)) return outcome;
    if (version != 1) {
        outcome.error = L"配置文件版本不受支持。";
        return outcome;
    }
    const JsonValue* enabledValue = root.Find(L"enabled");
    if (!enabledValue || enabledValue->type != JsonValue::Type::Bool) {
        outcome.error = L"配置字段“enabled”必须是布尔值。";
        return outcome;
    }
    int64_t interval = 0;
    int64_t active = 0;
    if (!GetInteger(root, L"intervalMs", interval, outcome.error)) return outcome;
    if (!GetInteger(root, L"activeIndex", active, outcome.error)) return outcome;
    const JsonValue* macrosValue = root.Find(L"macros");
    if (!macrosValue || macrosValue->type != JsonValue::Type::Array) {
        outcome.error = L"配置字段“macros”必须是数组。";
        return outcome;
    }
    if (macrosValue->array.empty() || macrosValue->array.size() > kMaxMacros) {
        outcome.error = L"配置文件中的宏数量无效。";
        return outcome;
    }

    Settings loaded;
    loaded.enabled = enabledValue->boolean;
    if (interval < 0 || interval > static_cast<int64_t>(kMaxIntervalMs)) {
        outcome.error = L"配置文件中的输入节奏无效。";
        return outcome;
    }
    loaded.intervalMs = static_cast<unsigned>(interval);
    if (active < 0 || active > static_cast<int64_t>(macrosValue->array.size()) - 1) {
        outcome.error = L"配置文件中的当前宏索引无效。";
        return outcome;
    }
    loaded.activeIndex = static_cast<int>(active);
    const JsonValue* triggerValue = root.Find(L"trigger");
    if (triggerValue) {
        if (triggerValue->type != JsonValue::Type::Object) {
            outcome.error = L"配置字段“trigger”必须是对象。";
            return outcome;
        }
        const JsonValue* typeValue = triggerValue->Find(L"type");
        if (!typeValue || typeValue->type != JsonValue::Type::String) {
            outcome.error = L"触发键缺少字符串类型的 type 字段。";
            return outcome;
        }
        if (!ParseTriggerType(typeValue->string, loaded.trigger.type)) {
            outcome.error = L"不支持的触发键类型。";
            return outcome;
        }
        if (!GetOptionalUnsigned(*triggerValue, L"modifiers", loaded.trigger.modifiers, outcome.error) ||
            !GetOptionalUnsigned(*triggerValue, L"key", loaded.trigger.key, outcome.error)) {
            return outcome;
        }
    }
    // 语音设置是可选字段：旧版 settings.json 没有它时沿用默认值。
    const JsonValue* voiceValue = root.Find(L"voice");
    if (voiceValue) {
        if (voiceValue->type != JsonValue::Type::Object) {
            outcome.error = L"配置字段“voice”必须是对象。";
            return outcome;
        }
        if (!GetOptionalBool(*voiceValue, L"enabled", loaded.voice.enabled, outcome.error) ||
            !GetOptionalBool(*voiceValue, L"showHud", loaded.voice.showHud, outcome.error)) {
            return outcome;
        }
        if (const JsonValue* engine = voiceValue->Find(L"engineExe")) {
            if (engine->type != JsonValue::Type::String) {
                outcome.error = L"字段“engineExe”必须是字符串。";
                return outcome;
            }
            if (engine->string.find(L'\0') != std::wstring::npos) {
                outcome.error = L"字段“engineExe”不能包含空字符。";
                return outcome;
            }
            loaded.voice.engineExe = engine->string;
        }
    }
    // H5 字幕输出与 Ollama 翻译设置也是可选字段：旧版 settings.json 没有它时沿用默认值。
    if (const JsonValue* h5Value = root.Find(L"h5")) {
        if (h5Value->type != JsonValue::Type::Object) {
            outcome.error = L"配置字段“h5”必须是对象。";
            return outcome;
        }
        if (!GetOptionalBool(*h5Value, L"enabled", loaded.voice.h5Enabled, outcome.error) ||
            !GetOptionalBool(*h5Value, L"translate", loaded.voice.h5Translate, outcome.error)) {
            return outcome;
        }
        uint32_t port = loaded.voice.h5Port;
        if (!GetOptionalUnsigned(*h5Value, L"port", port, outcome.error)) return outcome;
        loaded.voice.h5Port = port;
        if (const JsonValue* url = h5Value->Find(L"ollamaUrl")) {
            if (url->type != JsonValue::Type::String) {
                outcome.error = L"字段“ollamaUrl”必须是字符串。";
                return outcome;
            }
            if (url->string.find(L'\0') != std::wstring::npos) {
                outcome.error = L"字段“ollamaUrl”不能包含空字符。";
                return outcome;
            }
            loaded.voice.ollamaBaseUrl = url->string;
        }
        if (const JsonValue* model = h5Value->Find(L"ollamaModel")) {
            if (model->type != JsonValue::Type::String) {
                outcome.error = L"字段“ollamaModel”必须是字符串。";
                return outcome;
            }
            if (model->string.find(L'\0') != std::wstring::npos) {
                outcome.error = L"字段“ollamaModel”不能包含空字符。";
                return outcome;
            }
            loaded.voice.ollamaModel = model->string;
        }
        if (const JsonValue* key = h5Value->Find(L"ollamaKey")) {
            if (key->type != JsonValue::Type::String) {
                outcome.error = L"字段“ollamaKey”必须是字符串。";
                return outcome;
            }
            if (key->string.find(L'\0') != std::wstring::npos) {
                outcome.error = L"字段“ollamaKey”不能包含空字符。";
                return outcome;
            }
            loaded.voice.ollamaApiKey = key->string;
        }
    }
    loaded.macros.reserve(macrosValue->array.size());
    for (const JsonValue& item : macrosValue->array) {
        if (item.type != JsonValue::Type::Object) {
            outcome.error = L"宏列表中的每一项都必须是对象。";
            return outcome;
        }
        const JsonValue* name = item.Find(L"name");
        const JsonValue* text = item.Find(L"text");
        if (!name || name->type != JsonValue::Type::String || !text ||
            text->type != JsonValue::Type::String) {
            outcome.error = L"每个宏都需要字符串类型的 name 和 text 字段。";
            return outcome;
        }
        if (name->string.size() > kMaxNameChars * 8 || text->string.size() > kMaxTextUnits * 2) {
            outcome.error = L"配置文件中的宏内容超出长度限制。";
            return outcome;
        }
        Macro macro{name->string, text->string};
        if (name->string.find(L'\0') != std::wstring::npos ||
            text->string.find(L'\0') != std::wstring::npos) {
            outcome.error = L"配置文件中的宏包含不允许的空字符。";
            return outcome;
        }
        // 旧配置没有 kind 字段，默认按文本宏处理。
        if (const JsonValue* kind = item.Find(L"kind")) {
            if (kind->type != JsonValue::Type::String) {
                outcome.error = L"字段“kind”必须是字符串。";
                return outcome;
            }
            if (kind->string == L"text") {
                macro.kind = MacroKind::Text;
            } else if (kind->string == L"voice") {
                macro.kind = MacroKind::Voice;
            } else {
                outcome.error = L"不支持的宏类型“" + kind->string + L"”。";
                return outcome;
            }
        }
        if (macro.kind == MacroKind::Voice) {
            if (const JsonValue* vh = item.Find(L"voiceHotkey")) {
                if (vh->type != JsonValue::Type::Object) {
                    outcome.error = L"字段“voiceHotkey”必须是对象。";
                    return outcome;
                }
                if (!GetOptionalUnsigned(*vh, L"modifiers", macro.voiceHotkey.modifiers,
                                         outcome.error) ||
                    !GetOptionalUnsigned(*vh, L"key", macro.voiceHotkey.key, outcome.error) ||
                    !GetOptionalBool(*vh, L"rightAlt", macro.voiceHotkey.rightAlt, outcome.error)) {
                    return outcome;
                }
            }
            if (const JsonValue* mic = item.Find(L"micDevice")) {
                if (mic->type != JsonValue::Type::String) {
                    outcome.error = L"字段“micDevice”必须是字符串。";
                    return outcome;
                }
                if (mic->string.size() > kMaxMicDeviceChars * 4) {
                    outcome.error = L"字段“micDevice”过长。";
                    return outcome;
                }
                if (mic->string.find(L'\0') != std::wstring::npos) {
                    outcome.error = L"字段“micDevice”不能包含空字符。";
                    return outcome;
                }
                macro.micDevice = mic->string;
            }
            if (!GetOptionalUnsigned(item, L"maxRecordSeconds", macro.maxRecordSeconds,
                                     outcome.error)) {
                return outcome;
            }
        }
        loaded.macros.push_back(std::move(macro));
    }
    std::wstring validationError;
    if (!ValidateSettings(loaded, nullptr, &validationError)) {
        outcome.error = validationError;
        return outcome;
    }
    outcome.loaded = true;
    outcome.settings = std::move(loaded);
    return outcome;
}

}  // namespace midkey
