#include "core.h"
#include "typing.h"
#include "voice.h"
#include "h5.h"
#include "records.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using namespace midkey;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(expr)                                                                  \
    do {                                                                             \
        ++g_checks;                                                                  \
        if (!(expr)) {                                                               \
            ++g_failures;                                                            \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #expr "\n";   \
        }                                                                            \
    } while (0)

Settings MinimalSettings() {
    Settings s;
    s.macros.push_back(Macro{L"默认", L"abc"});
    s.activeIndex = 0;
    return s;
}

void TestTextHelpers() {
    const std::wstring sample = L"文本 中文\t😀";
    const std::string utf8 = Utf8Encode(sample);
    CHECK(!utf8.empty());
    CHECK(Utf8Decode(utf8) == sample);
    CHECK(Utf8Encode(L"") == "");
    CHECK(Utf8Decode("") == L"");
    CHECK(Trim(L"  \t名字\u3000 ") == L"名字");
    CHECK(Trim(L"abc") == L"abc");
    CHECK(Trim(L"   ") == L"");
    CHECK(CountChars(L"") == 0);
    CHECK(CountChars(L"abc") == 3);
    CHECK(CountChars(L"中文") == 2);
    CHECK(CountChars(L"😀") == 1);
    CHECK(CountChars(L"A😀B") == 3);
    CHECK(EqualsNoCase(L"Office", L"office"));
    CHECK(!EqualsNoCase(L"Office", L"Office2"));
}

void TestTypingPlan() {
    std::vector<KeyToken> plan = BuildTypingPlan(L"abc");
    CHECK(plan.size() == 3);
    for (size_t i = 0; i < plan.size(); ++i) {
        CHECK(plan[i].kind == KeyKind::Unicode);
        CHECK(plan[i].ch == L'a' + static_cast<wchar_t>(i));
    }
    plan = BuildTypingPlan(L"a\r\nb\rc\nd\te");
    const std::vector<KeyKind> expected = {KeyKind::Unicode, KeyKind::Enter, KeyKind::Unicode,
                                           KeyKind::Enter,   KeyKind::Unicode, KeyKind::Enter,
                                           KeyKind::Unicode, KeyKind::Tab,   KeyKind::Unicode};
    CHECK(plan.size() == expected.size());
    if (plan.size() == expected.size()) {
        for (size_t i = 0; i < expected.size(); ++i) CHECK(plan[i].kind == expected[i]);
    }
    CHECK(plan[1].ch == 0);
    CHECK(plan[7].ch == 0);
    plan = BuildTypingPlan(std::wstring_view(L"A\0B😀", 5));
    CHECK(plan.size() == 4);
    if (plan.size() == 4) {
        CHECK(plan[0].ch == L'A');
        CHECK(plan[1].ch == L'B');
        CHECK(plan[2].kind == KeyKind::Unicode);
        CHECK(plan[2].ch >= 0xD800 && plan[2].ch <= 0xDBFF);
        CHECK(plan[3].ch >= 0xDC00 && plan[3].ch <= 0xDFFF);
    }
    CHECK(BuildTypingPlan(L"").empty());
    CHECK(BuildTypingPlan(L"\r\n").size() == 1);
    CHECK(BuildTypingPlan(L"\n\r").size() == 2);
}

void TestDefaultsAndValidation() {
    Settings s = MakeDefaultSettings();
    CHECK(s.macros.size() == 2);
    CHECK(s.enabled);
    CHECK(s.trigger == TriggerBinding{});
    CHECK(ValidateSettings(s));

    s = MinimalSettings();
    s.trigger.type = TriggerType::Keyboard;
    s.trigger.modifiers = kTriggerModCtrl | kTriggerModShift;
    s.trigger.key = 0x70;  // F1
    CHECK(ValidateSettings(s));

    s = MinimalSettings();
    s.trigger.type = TriggerType::MouseX1;
    s.trigger.modifiers = kTriggerModCtrl;
    CHECK(ValidateSettings(s));

    s = MinimalSettings();
    s.trigger.type = TriggerType::Keyboard;
    s.trigger.key = 0x11;  // VK_CONTROL is not a valid main key
    CHECK(!ValidateSettings(s));
    s = MinimalSettings();
    s.trigger.type = TriggerType::Keyboard;
    s.trigger.key = 0;
    CHECK(!ValidateSettings(s));
    s = MinimalSettings();
    s.trigger.type = TriggerType::Keyboard;
    s.trigger.key = 0x70;
    s.trigger.modifiers = 0x8;  // Win modifier is intentionally unsupported
    CHECK(!ValidateSettings(s));
    s = MinimalSettings();
    s.trigger.type = TriggerType::MouseMiddle;
    s.trigger.key = 0x70;
    CHECK(!ValidateSettings(s));
    s = MinimalSettings();
    s.trigger.type = static_cast<TriggerType>(99);
    CHECK(!ValidateSettings(s));

    s = MinimalSettings();
    s.macros[0].name = L"  名称  ";
    s.macros.push_back(Macro{L"second", L"x"});
    CHECK(ValidateSettings(s));
    CHECK(s.macros[0].name == L"名称");

    s = MinimalSettings();
    s.macros[0].name = L"   ";
    size_t bad = 999;
    std::wstring err;
    CHECK(!ValidateSettings(s, &bad, &err));
    CHECK(bad == 0 && !err.empty());

    s = MinimalSettings();
    s.macros[0].name = L"带\n换行";
    CHECK(!ValidateSettings(s));
    s = MinimalSettings();
    s.macros[0].name = L"带\t制表";
    CHECK(!ValidateSettings(s));

    s = MinimalSettings();
    s.macros.push_back(Macro{L"默认", L"x"});
    CHECK(!ValidateSettings(s, &bad, &err));

    s = MinimalSettings();
    s.macros[0].name.assign(kMaxNameChars + 1, L'a');
    CHECK(!ValidateSettings(s));
    s = MinimalSettings();
    s.macros[0].name.assign(kMaxNameChars, L'名');
    CHECK(ValidateSettings(s));

    s = MinimalSettings();
    s.macros[0].text.assign(kMaxTextUnits + 1, L'x');
    CHECK(!ValidateSettings(s));
    s = MinimalSettings();
    s.macros[0].text.assign(kMaxTextUnits, L'x');
    CHECK(ValidateSettings(s));

    s = MinimalSettings();
    s.intervalMs = kMinIntervalMs - 1;
    CHECK(!ValidateSettings(s));
    s.intervalMs = kMaxIntervalMs + 1;
    CHECK(!ValidateSettings(s));
    s.intervalMs = kPresetBalancedMs;
    CHECK(ValidateSettings(s));

    s = MinimalSettings();
    s.activeIndex = 1;
    CHECK(!ValidateSettings(s));
    s.activeIndex = 0;
    s.macros.clear();
    CHECK(!ValidateSettings(s));
    s = MinimalSettings();
    for (size_t i = 0; i < kMaxMacros + 1; ++i) s.macros.push_back(Macro{L"m" + std::to_wstring(i), L""});
    CHECK(!ValidateSettings(s));
}

void WriteRaw(const std::wstring& path, const std::string& data) {
    std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
}

std::string ReadRaw(const std::wstring& path) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void TestSaveLoadRoundTrip() {
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path(ec) / L"midkey_tests_roundtrip";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    CHECK(EnsureDirectory(root.wstring()));
    const std::wstring path = SettingsPath(root.wstring());
    const std::wstring suffix = L"settings.json";
    CHECK(path.size() >= suffix.size() &&
          path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0);

    Settings s;
    s.enabled = false;
    s.intervalMs = kPresetStableMs;
    s.activeIndex = 1;
    s.trigger.type = TriggerType::Keyboard;
    s.trigger.modifiers = kTriggerModCtrl | kTriggerModShift;
    s.trigger.key = 0x70;  // F1
    s.macros.push_back(Macro{L"  多行 \"引号\" \\ 反斜杠  ",
                             L"你好，世界！\r\n第二行：😀 & <tag>\t结束"});
    s.macros.push_back(Macro{L"命令", L"echo 你好 & whoami"});
    std::wstring err;
    CHECK(SaveSettings(path, s, &err));
    CHECK(err.empty());
    CHECK(!std::filesystem::exists(path + L".tmp"));

    // The input object is not modified by SaveSettings; trimmed names appear in the loaded copy.
    CHECK(s.macros[0].name == L"  多行 \"引号\" \\ 反斜杠  ");

    const std::string raw = ReadRaw(path);
    CHECK(raw.find("\"version\": 1") != std::string::npos);
    CHECK(raw.find("\n") != std::string::npos);
    CHECK(raw.find("\"enabled\": false") != std::string::npos);
    CHECK(raw.find("\"intervalMs\": 25") != std::string::npos);
    CHECK(raw.find("\"trigger\": {\"type\": \"keyboard\", \"modifiers\": 5, \"key\": 112}") !=
          std::string::npos);
    // Plain text is stored directly as readable UTF-8, not base64 or an encrypted blob.
    CHECK(raw.find(Utf8Encode(L"你好，世界！")) != std::string::npos);
    CHECK(raw.find(Utf8Encode(L"echo 你好 & whoami")) != std::string::npos);
    CHECK(raw.find("\\\"引号\\\"") != std::string::npos);
    CHECK(raw.find("\\\\ 反斜杠") != std::string::npos);
    CHECK(raw.find("\\r\\n") != std::string::npos);
    CHECK(raw.find("\\t") != std::string::npos);

    const LoadOutcome loaded = LoadSettings(path);
    CHECK(loaded.loaded);
    CHECK(loaded.error.empty());
    CHECK(!loaded.settings.enabled);
    CHECK(loaded.settings.intervalMs == kPresetStableMs);
    CHECK(loaded.settings.activeIndex == 1);
    CHECK(loaded.settings.trigger.type == TriggerType::Keyboard);
    CHECK(loaded.settings.trigger.modifiers == (kTriggerModCtrl | kTriggerModShift));
    CHECK(loaded.settings.trigger.key == 0x70);
    CHECK(loaded.settings.macros.size() == 2);
    if (loaded.settings.macros.size() == 2) {
        CHECK(loaded.settings.macros[0].name == L"多行 \"引号\" \\ 反斜杠");
        CHECK(loaded.settings.macros[0].text == L"你好，世界！\r\n第二行：😀 & <tag>\t结束");
        CHECK(loaded.settings.macros[1].name == L"命令");
        CHECK(loaded.settings.macros[1].text == L"echo 你好 & whoami");
    }

    // A UTF-8 BOM (as some editors add) is tolerated.
    WriteRaw(path, std::string("\xEF\xBB\xBF") + raw);
    const LoadOutcome withBom = LoadSettings(path);
    CHECK(withBom.loaded);
    CHECK(withBom.settings.macros == loaded.settings.macros);

    // Existing target file is replaced atomically.
    s.enabled = true;
    s.macros[0].text = L"changed";
    CHECK(SaveSettings(path, s, &err));
    const LoadOutcome loaded2 = LoadSettings(path);
    CHECK(loaded2.loaded && loaded2.settings.enabled);
    CHECK(loaded2.settings.macros[0].text == L"changed");
    CHECK(!std::filesystem::exists(path + L".tmp"));
    std::filesystem::remove_all(root, ec);
}

void TestMissingCorruptAndManualJson() {
    std::error_code ec;
    const std::filesystem::path root = std::filesystem::temp_directory_path(ec) / L"midkey_tests_corrupt";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    const std::wstring path = SettingsPath(root.wstring());

    LoadOutcome missing = LoadSettings(path);
    CHECK(!missing.loaded);
    CHECK(missing.error.empty());
    CHECK(missing.settings.macros.size() == 2);

    WriteRaw(path, "garbage");
    LoadOutcome corrupt = LoadSettings(path);
    CHECK(!corrupt.loaded);
    CHECK(!corrupt.error.empty());
    CHECK(corrupt.settings.macros.size() == 2);

    WriteRaw(path, "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,\"macros\":[");
    CHECK(!LoadSettings(path).loaded);
    CHECK(!LoadSettings(path).error.empty());

    WriteRaw(path, "{\"version\":99,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path, "{\"version\":1,\"enabled\":\"yes\",\"intervalMs\":10,\"activeIndex\":0,\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path, "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,\"macros\":[]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path, "{\"version\":1,\"enabled\":true,\"intervalMs\":1,\"activeIndex\":0,\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path, "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":1,\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path, "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]} trailing");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path, "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,\"macros\":[{\"name\":\"a\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path, "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,\"trigger\":{\"type\":\"joystick\",\"modifiers\":0,\"key\":1},\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path, "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,\"trigger\":\"keyboard\",\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path, "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,\"trigger\":{\"type\":\"keyboard\",\"modifiers\":0,\"key\":17},\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path, "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,\"trigger\":{\"type\":\"keyboard\",\"modifiers\":0,\"key\":0},\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path, "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,\"trigger\":{\"type\":\"keyboard\",\"modifiers\":8,\"key\":112},\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path, "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,\"trigger\":{\"type\":\"keyboard\",\"modifiers\":-1,\"key\":112},\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path, "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,\"trigger\":{\"type\":\"mouse-middle\",\"key\":112},\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path, "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,\"macros\":[{\"name\":\"   \",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);

    // Manual JSON escapes, legacy config without "trigger", and unknown fields.
    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,\"comment\":\"ignored\","
             "\"macros\":[{\"name\":\"\\u6d4b\\u8bd5\",\"text\":\"\\u4f60\\u597d \\ud83d\\ude00\\n\"}]}");
    LoadOutcome escaped = LoadSettings(path);
    CHECK(escaped.loaded);
    CHECK(escaped.error.empty());
    if (escaped.loaded) {
        CHECK(escaped.settings.macros.size() == 1);
        CHECK(escaped.settings.macros[0].name == L"测试");
        CHECK(escaped.settings.macros[0].text == L"你好 😀\n");
        // Configs written before trigger bindings existed migrate to the default.
        CHECK(escaped.settings.trigger == TriggerBinding{});
    }

    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"trigger\":{\"type\":\"mouse-x2\",\"modifiers\":1,\"key\":0},"
             "\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    LoadOutcome x2 = LoadSettings(path);
    CHECK(x2.loaded);
    CHECK(x2.settings.trigger.type == TriggerType::MouseX2);
    CHECK(x2.settings.trigger.modifiers == kTriggerModCtrl);
    CHECK(x2.settings.trigger.key == 0);

    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"trigger\":{\"type\":\"keyboard\",\"modifiers\":2,\"key\":65},"
             "\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    LoadOutcome altA = LoadSettings(path);
    CHECK(altA.loaded);
    CHECK(altA.settings.trigger.type == TriggerType::Keyboard);
    CHECK(altA.settings.trigger.modifiers == kTriggerModAlt);
    CHECK(altA.settings.trigger.key == 65);

    std::filesystem::remove_all(root, ec);
}

void TestSaveValidationDoesNotWrite() {
    std::error_code ec;
    const std::filesystem::path root = std::filesystem::temp_directory_path(ec) / L"midkey_tests_validation";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    const std::wstring path = SettingsPath(root.wstring());
    Settings bad = MinimalSettings();
    bad.macros[0].name = L" ";
    std::wstring err;
    CHECK(!SaveSettings(path, bad, &err));
    CHECK(!err.empty());
    CHECK(!std::filesystem::exists(path));
    Settings good = MinimalSettings();
    good.macros[0].name = L"  ok  ";
    CHECK(SaveSettings(path, good, &err));
    CHECK(good.macros[0].name == L"  ok  ");
    const LoadOutcome loaded = LoadSettings(path);
    CHECK(loaded.loaded && loaded.settings.macros[0].name == L"ok");
    std::filesystem::remove_all(root, ec);
}

void TestVoiceSettings() {
    Settings d = MakeDefaultSettings();
    CHECK(d.voice.enabled);
    CHECK(d.voice.engineExe.empty());
    CHECK(d.macros[0].kind == MacroKind::Text);
    CHECK(d.macros[0].maxRecordSeconds == kDefaultVoiceRecordSeconds);
    CHECK(d.macros[0].voiceHotkey.key == 0x20);
    CHECK(d.macros[0].voiceHotkey.modifiers == (kTriggerModCtrl | kTriggerModAlt));
    CHECK(!d.macros[0].voiceHotkey.rightAlt);

    Settings s = MinimalSettings();
    Macro v;
    v.name = L"语音";
    v.kind = MacroKind::Voice;
    v.voiceHotkey.modifiers = kTriggerModAlt;
    v.voiceHotkey.key = 0x20;
    v.voiceHotkey.rightAlt = true;
    v.maxRecordSeconds = 30;
    v.micDevice = L"麦克风 (Logitech BRIO)";
    s.macros.push_back(v);
    s.voice.engineExe = L"D:\\Tools\\doubao-asr\\ImeService.exe";
    CHECK(ValidateSettings(s));

    // 无效语音热键 / 最长录音时间 / 麦克风设备。
    auto withVoice = [](Macro& m) {
        Settings t = MinimalSettings();
        t.macros.push_back(m);
        return ValidateSettings(t);
    };
    Macro bad = v;
    bad.voiceHotkey.key = 0x11;  // VK_CONTROL is not a main key
    CHECK(!withVoice(bad));
    bad = v;
    bad.voiceHotkey.key = 0;
    CHECK(!withVoice(bad));
    bad = v;
    bad.voiceHotkey.modifiers = 0x8;  // Win key unsupported
    CHECK(!withVoice(bad));
    bad = v;
    bad.voiceHotkey.rightAlt = true;
    bad.voiceHotkey.modifiers = kTriggerModCtrl;  // rightAlt without Alt
    CHECK(!withVoice(bad));
    bad = v;
    bad.maxRecordSeconds = kMinVoiceRecordSeconds - 1;
    CHECK(!withVoice(bad));
    bad = v;
    bad.maxRecordSeconds = kMaxVoiceRecordSeconds + 1;
    CHECK(!withVoice(bad));
    bad = v;
    bad.micDevice.assign(kMaxMicDeviceChars + 1, L'x');
    CHECK(!withVoice(bad));
    bad = v;
    bad.micDevice.assign(L"bad\0name", 7);  // embedded NUL
    CHECK(!withVoice(bad));
    // Ctrl+Alt+Space 与键盘触发键冲突。
    {
        Settings t = MinimalSettings();
        t.trigger.type = TriggerType::Keyboard;
        t.trigger.modifiers = kTriggerModCtrl | kTriggerModAlt;
        t.trigger.key = 0x20;
        Macro conflict = v;
        conflict.voiceHotkey = VoiceHotkey{kTriggerModCtrl | kTriggerModAlt, 0x20, false};
        t.macros.push_back(conflict);
        CHECK(!ValidateSettings(t));
    }
    // 两个语音宏重复热键。
    {
        Settings t = MinimalSettings();
        Macro a = v;
        Macro b = v;
        b.name = L"语音2";
        t.macros.push_back(a);
        t.macros.push_back(b);
        CHECK(!ValidateSettings(t));
        b.voiceHotkey.key = VK_F9;
        t.macros[2] = b;
        CHECK(ValidateSettings(t));
    }

    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path(ec) / L"midkey_tests_voice";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    const std::wstring path = SettingsPath(root.wstring());
    Settings saved = MinimalSettings();
    saved.voice.enabled = false;
    saved.voice.engineExe = L"D:\\语音\\doubao-asr\\ImeService.exe";
    saved.macros.push_back(v);
    std::wstring err;
    CHECK(SaveSettings(path, saved, &err));
    const std::string raw = ReadRaw(path);
    CHECK(raw.find("\"voice\": {\"enabled\": false") != std::string::npos);
    CHECK(raw.find("\"kind\": \"voice\"") != std::string::npos);
    CHECK(raw.find("\"kind\": \"text\"") != std::string::npos);
    CHECK(raw.find("\"voiceHotkey\": {\"modifiers\": 2, \"key\": 32, \"rightAlt\": true}") !=
          std::string::npos);
    CHECK(raw.find("\"maxRecordSeconds\": 30") != std::string::npos);
    CHECK(raw.find("ImeService.exe") != std::string::npos);
    const LoadOutcome loaded = LoadSettings(path);
    CHECK(loaded.loaded);
    CHECK(!loaded.settings.voice.enabled);
    CHECK(loaded.settings.voice.engineExe == L"D:\\语音\\doubao-asr\\ImeService.exe");
    CHECK(loaded.settings.macros.size() == 2);
    if (loaded.settings.macros.size() == 2) {
        CHECK(loaded.settings.macros[0].kind == MacroKind::Text);
        const Macro& lv = loaded.settings.macros[1];
        CHECK(lv.kind == MacroKind::Voice);
        CHECK(lv.voiceHotkey.modifiers == kTriggerModAlt);
        CHECK(lv.voiceHotkey.key == 0x20);
        CHECK(lv.voiceHotkey.rightAlt);
        CHECK(lv.maxRecordSeconds == 30);
        CHECK(lv.micDevice == L"麦克风 (Logitech BRIO)");
        CHECK(lv.name == L"语音");
    }

    // 旧配置没有 kind / voice / 语音字段时迁移为文本宏 + 默认语音设置。
    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    const LoadOutcome legacy = LoadSettings(path);
    CHECK(legacy.loaded);
    CHECK(legacy.settings.voice.enabled);
    CHECK(legacy.settings.voice.engineExe.empty());
    CHECK(legacy.settings.macros[0].kind == MacroKind::Text);
    CHECK(legacy.settings.macros[0].voiceHotkey == d.macros[0].voiceHotkey);

    // 旧版“全局语音设置”里的 hotkey/maxRecordSeconds 字段现在忽略，只读 enabled/engineExe。
    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"voice\":{\"enabled\":false,\"modifiers\":2,\"key\":32,\"rightAlt\":true,"
             "\"maxRecordSeconds\":45},\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    const LoadOutcome oldGlobal = LoadSettings(path);
    CHECK(oldGlobal.loaded);
    CHECK(!oldGlobal.settings.voice.enabled);
    CHECK(oldGlobal.settings.macros[0].kind == MacroKind::Text);

    // 非法字段。
    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"voice\":\"on\",\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"voice\":{\"enabled\":true,\"engineExe\":5},\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"macros\":[{\"name\":\"a\",\"text\":\"b\",\"kind\":\"video\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"macros\":[{\"name\":\"a\",\"text\":\"b\",\"kind\":\"voice\","
             "\"voiceHotkey\":{\"modifiers\":8,\"key\":32},\"maxRecordSeconds\":20}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"macros\":[{\"name\":\"a\",\"text\":\"b\",\"kind\":\"voice\","
             "\"voiceHotkey\":{\"modifiers\":2,\"key\":32},\"maxRecordSeconds\":0}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"macros\":[{\"name\":\"a\",\"text\":\"b\",\"kind\":\"voice\",\"micDevice\":5}]}");
    CHECK(!LoadSettings(path).loaded);
    std::filesystem::remove_all(root, ec);
}

void TestMergeTranscript() {
    // 用户没动过：完全跟随引擎（含末尾矫正）。
    CHECK(MergeTranscript(L"今天天气", L"今天天气", L"今天天气不错") == L"今天天气不错");
    CHECK(MergeTranscript(L"今天天气", L"今天天气", L"今天天气不错。") == L"今天天气不错。");
    // 引擎仅在末尾追加：用户改过的前面保留，新字符追加到末尾。
    CHECK(MergeTranscript(L"今天天气", L"今天天汽不错", L"今天天气不错") == L"今天天汽不错");
    CHECK(MergeTranscript(L"今天天气", L"今天天汽不错", L"今天天气不错啊") == L"今天天汽不错啊");
    // 引擎改写尾部（重识别替换）：用户没动尾部 -> 就地替换，保留用户对前缀的修改。
    CHECK(MergeTranscript(L"今天天气不错", L"今天天汽不错", L"今天天气很好") == L"今天天汽很好");
    // 引擎改写尾部，用户在相邻位置改了另一个字：两处改动各自保留。
    CHECK(MergeTranscript(L"abc def", L"abc Xef", L"abc dXf") == L"abc XXf");
    // 引擎改写尾部，但用户也改了尾部（区间重叠）：保留用户版本，只追加引擎多出来的末尾。
    CHECK(MergeTranscript(L"abc def", L"abc Xef", L"abc def ghi") == L"abc Xef ghi");
    CHECK(MergeTranscript(L"abc def", L"abc Xyz", L"abc dXf") == L"abc Xyz");
    // 用户改了 base 的最后一个字，引擎把 base 末尾改写成另一个字：用户改动区间与引擎重叠，
    // 保留用户版本并追加引擎多出的末尾（“吗”）。
    CHECK(MergeTranscript(L"你好", L"你好[注]", L"你好吗") == L"你好[注]吗");
    // 引擎缩回（清空/撤销）：用户已改过 -> 保留用户文本。
    CHECK(MergeTranscript(L"你好", L"你好呀", L"") == L"你好呀");
    // 空 base / 空 ours。
    CHECK(MergeTranscript(L"", L"", L"你好") == L"你好");
    CHECK(MergeTranscript(L"", L"", L"你好") == L"你好");
    CHECK(MergeTranscript(L"", L"我改的", L"你好") == L"我改的");
    // 重复字符的历史问题：引擎追加的新尾部若已在 ours 末尾不重复追加。
    CHECK(MergeTranscript(L"a", L"aa", L"aa") == L"aa");
}

void TestH5AndTranslation() {
    // 默认配置。
    Settings d = MakeDefaultSettings();
    CHECK(!d.voice.h5Enabled);
    CHECK(d.voice.h5Port == kDefaultH5Port);
    CHECK(!d.voice.h5Translate);
    CHECK(d.voice.ollamaBaseUrl == L"http://127.0.0.1:11434");
    CHECK(d.voice.ollamaModel == L"hy-mt3:1.8b-q8_0");

    // 端口 / Ollama 字段校验。
    Settings s = MinimalSettings();
    s.voice.h5Enabled = true;
    s.voice.h5Port = kMinH5Port;
    CHECK(ValidateSettings(s));
    s.voice.h5Port = kMaxH5Port;
    CHECK(ValidateSettings(s));
    s.voice.h5Port = 0;
    CHECK(!ValidateSettings(s));
    s.voice.h5Port = kMaxH5Port + 1;
    CHECK(!ValidateSettings(s));
    s.voice.h5Port = 8765;
    s.voice.ollamaBaseUrl = L"";
    CHECK(!ValidateSettings(s));
    s.voice.ollamaBaseUrl.assign(kMaxOllamaUrlChars + 1, L'x');
    CHECK(!ValidateSettings(s));
    s.voice.ollamaBaseUrl = L"http://127.0.0.1:11434";
    s.voice.ollamaModel = L"";
    CHECK(!ValidateSettings(s));
    s.voice.ollamaModel.assign(kMaxOllamaModelChars + 1, L'x');
    CHECK(!ValidateSettings(s));
    s.voice.ollamaModel.assign(L"bad\0model", 9);
    CHECK(!ValidateSettings(s));

    // 保存 / 读取往返。
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path(ec) / L"midkey_tests_h5";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    const std::wstring path = SettingsPath(root.wstring());
    Settings saved = MinimalSettings();
    saved.voice.h5Enabled = true;
    saved.voice.h5Port = 9001;
    saved.voice.h5Translate = true;
    saved.voice.ollamaBaseUrl = L"http://127.0.0.1:11434";
    saved.voice.ollamaModel = L"hy-mt2:7b";
    std::wstring err;
    CHECK(SaveSettings(path, saved, &err));
    const std::string raw = ReadRaw(path);
    CHECK(raw.find("\"h5\": {\"enabled\": true, \"port\": 9001, \"translate\": true") !=
          std::string::npos);
    CHECK(raw.find("hy-mt2:7b") != std::string::npos);
    LoadOutcome lo = LoadSettings(path);
    CHECK(lo.loaded);
    CHECK(lo.settings.voice.h5Enabled);
    CHECK(lo.settings.voice.h5Port == 9001);
    CHECK(lo.settings.voice.h5Translate);
    CHECK(lo.settings.voice.ollamaBaseUrl == L"http://127.0.0.1:11434");
    CHECK(lo.settings.voice.ollamaModel == L"hy-mt2:7b");

    // 旧配置没有 h5 字段：沿用默认值。
    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    lo = LoadSettings(path);
    CHECK(lo.loaded);
    CHECK(!lo.settings.voice.h5Enabled);
    CHECK(lo.settings.voice.h5Port == kDefaultH5Port);
    CHECK(lo.settings.voice.ollamaModel == L"hy-mt3:1.8b-q8_0");
    // 非法 h5 字段。
    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"h5\":5,\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"h5\":{\"port\":\"abc\"},\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"h5\":{\"enabled\":\"yes\"},\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    WriteRaw(path,
             "{\"version\":1,\"enabled\":true,\"intervalMs\":10,\"activeIndex\":0,"
             "\"h5\":{\"port\":70000},\"macros\":[{\"name\":\"a\",\"text\":\"b\"}]}");
    CHECK(!LoadSettings(path).loaded);
    std::filesystem::remove_all(root, ec);

    // 翻译目标语言检测：中文 -> English，其他语言 -> Simplified Chinese。
    CHECK(DetectTranslationTarget(L"今天天气不错") == L"English");
    CHECK(DetectTranslationTarget(L"你好，world") == L"English");
    CHECK(DetectTranslationTarget(L"Please turn left at the next light.") == L"Simplified Chinese");
    CHECK(DetectTranslationTarget(L"こんにちは世界") == L"Simplified Chinese");
    CHECK(DetectTranslationTarget(L"안녕하세요") == L"Simplified Chinese");
    CHECK(DetectTranslationTarget(L"") == L"Simplified Chinese");

    // H5 状态 JSON 序列化（含转义、顺序）与页面内容。
    H5State st;
    st.seq = 42;
    st.listening = true;
    st.translating = true;
    st.original = L"你好\"世界\"\nA\\B";
    st.translation = L"Hello \"world\"";
    const std::string json = H5Server::StateJson(st);
    CHECK(json.find("\"seq\":42") != std::string::npos);
    CHECK(json.find("\"listening\":true") != std::string::npos);
    CHECK(json.find("\"translating\":true") != std::string::npos);
    CHECK(json.find("\\\"世界\\\"") != std::string::npos);
    CHECK(json.find("\\n") != std::string::npos);
    CHECK(json.find("\\\\B") != std::string::npos);
    CHECK(json.find("Hello \\\"world\\\"") != std::string::npos);
    H5State idle;
    const std::string idleJson = H5Server::StateJson(idle);
    CHECK(idleJson.find("\"seq\":0") != std::string::npos);
    CHECK(idleJson.find("\"listening\":false") != std::string::npos);
    const std::string html = H5Server::PageHtml();
    CHECK(html.find("<!DOCTYPE html>") != std::string::npos);
    CHECK(html.find("/api/state") != std::string::npos);
    CHECK(html.find("setTimeout(poll, 200)") != std::string::npos);
    CHECK(html.find("id=\"zh\"") != std::string::npos);
    CHECK(html.find("id=\"orig\"") != std::string::npos);
    CHECK(html.find("fetch(") != std::string::npos);
    // 透明字幕页：无卡片/边框/底色，字幕最多 20 字（短句带前一句成两句）。
    CHECK(html.find("background: transparent") != std::string::npos);
    CHECK(html.find("font-size: clamp(26px, 3.4vw, 44px)") != std::string::npos);
    CHECK(html.find("font-size: clamp(16px, 1.9vw, 24px)") != std::string::npos);
    CHECK(html.find("var MAX_CHARS = 20") != std::string::npos);
    CHECK(html.find("var SHORT_SENTENCE = 8") != std::string::npos);
    CHECK(html.find("function tailSubtitles") != std::string::npos);
    CHECK(html.find("function tailTranslation") != std::string::npos);
    CHECK(html.find("tailTranslation(s.translation)") != std::string::npos);

    // SubtitleTail：与页面 tailSubtitles 同一套规则，翻译请求只送这一段。
    CHECK(SubtitleTail(L"") == L"");
    CHECK(SubtitleTail(L"今天天气很好。我们出去走走吧！") == L"今天天气很好。我们出去走走吧！");
    CHECK(SubtitleTail(L"第二句话稍微长一点点。第三句！") == L"第二句话稍微长一点点。第三句！");
    CHECK(SubtitleTail(L"他说：“你好吗？”然后走了。") == L"他说：“你好吗？”然后走了。");
    CHECK(SubtitleTail(L"这是一句没有任何标点而且非常非常长的话要超过二十个字了") ==
          L"何标点而且非常非常长的话要超过二十个字了");
    // 空白折叠、数字里的句号不切句。
    CHECK(SubtitleTail(L"圆周率约等于 3.14 很好记。") == L"圆周率约等于 3.14 很好记。");
    CHECK(SubtitleTail(L"Hello world.   How are you?") == L"How are you?");
    // 整段累计全文只取最后一段（翻译只送这一段，不送全文）。
    CHECK(SubtitleTail(L"第一段内容比较长一些。第二段也写了很多很多字。第三段") ==
          L"第二段也写了很多很多字。第三段");

    // 识别记录：北京时间整分钟起点、导出格式、SQLite 读写（同一分钟覆盖同一行）。
    CHECK(RecordStore::MinuteStart(1700000000) == 1699999980);  // 06:13:20 -> 06:13:00
    CHECK(RecordStore::MinuteStart(1700000060) == 1700000040);  // 06:14:20 -> 06:14:00
    CHECK(RecordStore::FormatBeijingTime(0) == L"1970-01-01 08:00");
    CHECK(RecordStore::FormatBeijingTime(1699999980) == L"2023-11-15 06:13");
    {
        std::vector<RecordRow> rows;
        RecordRow a;
        a.unixSeconds = 1699999980;
        a.text = L"第一分钟";
        RecordRow b;
        b.unixSeconds = 1700000060;
        b.text = L"第二分钟\n带引号\"";
        rows.push_back(a);
        rows.push_back(b);
        CHECK(RecordStore::ExportTxt(rows, true) ==
              L"2023-11-15 06:13\t第一分钟\r\n2023-11-15 06:14\t第二分钟\n带引号\"\r\n");
        CHECK(RecordStore::ExportTxt(rows, false) == L"第一分钟\r\n第二分钟\n带引号\"\r\n");
        const std::string recJson = RecordStore::ExportJson(rows, true);
        CHECK(recJson.find("\"time\": \"2023-11-15 06:13\"") != std::string::npos);
        CHECK(recJson.find("\"text\": \"第二分钟\\n带引号\\\"\"") != std::string::npos);
        CHECK(RecordStore::ExportJson(rows, false).find("\"time\"") == std::string::npos);
        CHECK(RecordStore::ExportJson(rows, false).find("\"text\": \"第一分钟\"") != std::string::npos);
    }
    {
        std::error_code recEc;
        const std::filesystem::path recRoot =
            std::filesystem::temp_directory_path(recEc) / L"midkey_tests_records";
        std::filesystem::remove_all(recRoot, recEc);
        std::filesystem::create_directories(recRoot, recEc);
        RecordStore store;
        std::wstring rerr;
        CHECK(store.Open((recRoot / L"records.db").wstring(), &rerr));
        CHECK(store.IsOpen());
        CHECK(store.SaveMinute(1700000000, L"第一分钟", &rerr));       // 06:13:20
        CHECK(store.SaveMinute(1700000010, L"同一分钟更新", &rerr));   // 06:13:30：同一分钟，覆盖同一行
        CHECK(store.SaveMinute(1700000040, L"第二分钟", &rerr));       // 06:14:00：下一分钟，新行
        std::vector<RecordRow> rows;
        CHECK(store.List(&rows, &rerr));
        CHECK(rows.size() == 2);
        if (rows.size() == 2) {
            CHECK(rows[0].text == L"第二分钟");  // 新的在前
            CHECK(rows[0].unixSeconds == 1700000040);
            CHECK(rows[1].text == L"同一分钟更新");
            CHECK(rows[1].unixSeconds == 1699999980);
            CHECK(store.Delete({rows[0].id}, &rerr));
            rows.clear();
            CHECK(store.List(&rows, &rerr));
            CHECK(rows.size() == 1);
            if (rows.size() == 1) CHECK(rows[0].text == L"同一分钟更新");
        }
        CHECK(store.Clear(&rerr));
        rows.clear();
        CHECK(store.List(&rows, &rerr));
        CHECK(rows.empty());
        store.Close();
        CHECK(!store.IsOpen());
        std::filesystem::remove_all(recRoot, recEc);
    }

    // 真实本地端口测试：启动 -> /api/state 返回刚更新的状态 -> 停止。
    H5Server server;
    CHECK(!server.Running());
    std::wstring serr;
    bool started = false;
    for (unsigned port = 18900; port < 18940 && !started; ++port) {
        started = server.Start(port, &serr);
    }
    CHECK(started);
    if (started) {
        CHECK(server.Running());
        H5State live;
        live.seq = 7;
        live.listening = true;
        live.original = L"测试字幕";
        server.Update(live);
        // 通过本机回环地址发一个最简单的 HTTP 请求验证服务可用。
        const unsigned port = server.Port();
        const std::string apiPath = "/api/state";
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        SOCKET c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        CHECK(c != INVALID_SOCKET);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<u_short>(port));
        CHECK(connect(c, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
        const std::string req = "GET " + apiPath + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        CHECK(send(c, req.data(), static_cast<int>(req.size()), 0) == static_cast<int>(req.size()));
        std::string resp;
        char buf[1024];
        for (;;) {
            const int n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) break;
            resp.append(buf, static_cast<size_t>(n));
            if (resp.size() > 65536) break;
        }
        closesocket(c);
        WSACleanup();
        CHECK(resp.find("HTTP/1.1 200 OK") != std::string::npos);
        CHECK(resp.find("application/json") != std::string::npos);
        CHECK(resp.compare(resp.size() >= 17 ? resp.size() - 17 : 0, 17, "\"translating\":false") !=
              std::string::npos ||
              resp.find("\"seq\":7") != std::string::npos);
        CHECK(resp.find("\"seq\":7") != std::string::npos);
        server.Update(idle);
        server.Stop();
        CHECK(!server.Running());
        CHECK(!server.Start(0, &serr));
    }
}

void TestInterimSnapshotParse() {
    // 模拟真实引擎帧：results[0] 是带标点的累计显示文本，results[1] 是当前段；
    // 停顿后出现 nonstream_result 二次矫正。
    std::wstring stable;
    StreamSnapshot snap;
    auto feed = [&](const char* line) {
        return DoubaoStream::ParseOnlineSnapshot(line, stable, &snap);
    };
    CHECK(feed("[x] online result: {\"results\":[{\"text\":\"\",\"is_interim\":true}],"
               "\"extra\":{\"vad_start\":true}}"));
    CHECK(snap.fullText.empty() && snap.stableText.empty());
    CHECK(feed("[x] online result: {\"extra\":{\"seq_id\":11},\"results\":["
               "{\"end_time\":0.44,\"is_interim\":true,\"start_time\":0,\"text\":\"\\u4eca\\u5929\"}]}"));
    CHECK(snap.fullText == L"今天");
    CHECK(snap.stableText.empty());
    CHECK(snap.liveText == L"今天");
    // 中间结果带标点，未定稿：stable 仍为空。
    CHECK(feed("[x] online result: {\"extra\":{\"seq_id\":57},\"results\":["
               "{\"text\":\"\\u4eca\\u5929\\u5929\\u6c14\\u4e0d\\u9519\\uff0c\\u6211\\u4eec\"},"
               "{\"stream_asr_finish\":false,\"text\":\"\\u4eca\\u5929\\u5929\\u6c14\\u4e0d\\u9519\\u6211\\u4eec\"}]}"));
    CHECK(snap.fullText == L"今天天气不错，我们");
    CHECK(snap.stableText.empty());
    // 停顿：stream_asr_finish:true + nonstream_result:true 二次矫正段定稿 -> stable 前缀。
    CHECK(feed("[x] online result: {\"results\":["
               "{\"text\":\"\\u4eca\\u5929\\u5929\\u6c14\\u4e0d\\u9519\\u3002\",\"is_interim\":true},"
               "{\"text\":\"\\u4eca\\u5929\\u5929\\u6c14\\u4e0d\\u9519\\u3002\",\"stream_asr_finish\":true,"
               "\"is_interim\":true,\"extra\":{\"nonstream_result\":true}}]}"));
    CHECK(snap.fullText == L"今天天气不错。");
    CHECK(snap.stableText == L"今天天气不错。");
    CHECK(snap.liveText.empty());
    // 下一段说话：results[0] 为累计全文（定稿前缀 + 新的一段），快照只把尾部当实时文本。
    CHECK(feed("[x] online result: {\"extra\":{\"seq_id\":188},\"results\":["
               "{\"text\":\"\\u4eca\\u5929\\u5929\\u6c14\\u4e0d\\u9519\\u3002 Please\",\"is_interim\":true},"
               "{\"text\":\"\\u4eca\\u5929\\u5929\\u6c14\\u4e0d\\u9519\\u3002\",\"stream_asr_finish\":true,"
               "\"is_interim\":true,\"extra\":{\"nonstream_result\":true}},"
               "{\"text\":\" Please\",\"stream_asr_finish\":false,\"is_interim\":true}]}"));
    CHECK(snap.fullText == L"今天天气不错。 Please");
    CHECK(snap.stableText == L"今天天气不错。");
    CHECK(snap.liveText == L" Please");
    // 整段结束（is_interim:false / is_vad_finished）：全文定稿。
    CHECK(feed("[x] online result: {\"results\":["
               "{\"text\":\"\\u4eca\\u5929\\u5929\\u6c14\\u4e0d\\u9519\\u3002 Please.\",\"is_interim\":false,"
               "\"is_vad_finished\":true}]}"));
    CHECK(snap.fullText == L"今天天气不错。 Please.");
    CHECK(snap.stableText == L"今天天气不错。 Please.");
    CHECK(snap.liveText.empty());
    // 非 online result 行返回 false。
    CHECK(!feed("[x] samicore other log line"));
}

void TestVoiceAudioAndParse() {
    // WAV header: 44 bytes, 16 kHz mono 16 bit, PCM.
    std::error_code ec;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path(ec) / L"midkey_tests_voice_wav";
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    const std::wstring path = (root / L"a.wav").wstring();
    std::vector<unsigned char> pcm(640, 0);
    pcm[0] = 1;
    pcm[1] = 2;
    std::wstring err;
    CHECK(WritePcmWav(path, pcm, &err));
    const std::string wav = ReadRaw(path);
    CHECK(wav.size() == 44 + pcm.size());
    CHECK(wav.compare(0, 4, "RIFF") == 0);
    CHECK(wav.compare(8, 4, "WAVE") == 0);
    CHECK(wav.compare(12, 4, "fmt ") == 0);
    CHECK(static_cast<unsigned char>(wav[20]) == 1);      // PCM
    CHECK(static_cast<unsigned char>(wav[22]) == 1);      // mono
    CHECK(static_cast<unsigned char>(wav[24]) == 0x80);   // 16000 = 0x3E80
    CHECK(static_cast<unsigned char>(wav[25]) == 0x3E);
    CHECK(static_cast<unsigned char>(wav[34]) == 16);     // bits
    CHECK(wav.compare(36, 4, "data") == 0);
    CHECK(static_cast<unsigned char>(wav[40]) == static_cast<unsigned char>(pcm.size() & 0xFF));
    std::filesystem::remove_all(root, ec);

    // Silence detection.
    CHECK(PcmRmsDbfs(std::vector<unsigned char>(3200, 0)) < -100.0);
    std::vector<unsigned char> loud(3200, 0);
    for (size_t i = 0; i < 1600; ++i) {
        const int16_t v = 16000;
        loud[i * 2] = static_cast<unsigned char>(v & 0xFF);
        loud[i * 2 + 1] = static_cast<unsigned char>((v >> 8) & 0xFF);
    }
    CHECK(PcmRmsDbfs(loud) > -10.0);

    // Sampling of real ImeService.exe --test-sami stdout lines.
    const std::string log =
        "[x] samicore [SAMICORE: OnEvent@asr_processor.cpp:293] [Asr Processor] real asr "
        "response[taskid: ime_win_1][words num: 2][type: online][finished: 0][result: \xE4\xBD\xA0\xE5\xA5\xBD]\r\n"
        "[x] samicore [SAMICORE: HandleOnlineResult@asr_processor.cpp:392] online result: "
        "{\"extra\":{\"seq_id\":17},\"results\":[{\"end_time\":0.68,\"is_interim\":true,\"start_time\":0,"
        "\"text\":\"\xE4\xBD\xA0\xE5\xA5\xBD\"},{\"end_time\":0.68,\"is_interim\":true,\"start_time\":0,"
        "\"text\":\"\xE4\xBD\xA0\xE5\xA5\xBD\"}]}\r\n"
        "[x] samicore [SAMICORE: OnEvent@asr_processor.cpp:293] [Asr Processor] real asr "
        "response[taskid: ime_win_1][words num: 14][type: online][finished: 0][result: "
        "\xE4\xBD\xA0\xE5\xA5\xBD\xEF\xBC\x8C\xE8\xBF\x99\xE6\x98\xAF\xE4\xB8\x80\xE6\xAE\xB5\xE8\xAF\xAD"
        "\xE9\x9F\xB3\xE8\xAF\x86\xE5\x88\xAB\xE6\xB5\x8B\xE8\xAF\x95\xE3\x80\x82]\r\n"
        "[x] samicore [SAMICORE: HandleOnlineResult@asr_processor.cpp:392] online result: "
        "{\"results\":[{\"end_time\":3.92,\"is_interim\":false,\"is_vad_finished\":true,\"start_time\":0,"
        "\"text\":\"\xE4\xBD\xA0\xE5\xA5\xBD\xEF\xBC\x8C\xE8\xBF\x99\xE6\x98\xAF\xE4\xB8\x80\xE6\xAE\xB5"
        "\xE8\xAF\xAD\xE9\x9F\xB3\xE8\xAF\x86\xE5\x88\xAB\xE6\xB5\x8B\xE8\xAF\x95\xE3\x80\x82\"}]}\r\n"
        "[x] samicore [SAMICORE: OnEvent@asr_processor.cpp:293] [Asr Processor] real asr "
        "response[taskid: ime_win_1][words num: 14][type: online][finished: 1][result: "
        "\xE4\xBD\xA0\xE5\xA5\xBD\xEF\xBC\x8C\xE8\xBF\x99\xE6\x98\xAF\xE4\xB8\x80\xE6\xAE\xB5\xE8\xAF\xAD"
        "\xE9\x9F\xB3\xE8\xAF\x86\xE5\x88\xAB\xE6\xB5\x8B\xE8\xAF\x95\xE3\x80\x82]\r\n";
    CHECK(DoubaoAsr::ParseResultText(log) == L"你好，这是一段语音识别测试。");

    // Result text containing ']' is preserved; last finished:1 wins.
    const std::string bracket =
        "[x] [Asr Processor] real asr response[taskid: t][words num: 3][type: online][finished: 1]"
        "[result: \xE6\x96\xB9\xE6\x8B\xAC\xE5\x8F\xB7[1]]\r\n";
    CHECK(DoubaoAsr::ParseResultText(bracket) == L"方括号[1]");

    // No finished:1 line -> fall back to last real result line.
    const std::string unfin =
        "[x] [Asr Processor] real asr response[taskid: t][words num: 2][type: online][finished: 0]"
        "[result: \xE4\xBD\xA0\xE5\xA5\xBD]\r\n";
    CHECK(DoubaoAsr::ParseResultText(unfin) == L"你好");

    // Only online result JSON -> use the is_interim:false text.
    const std::string onlineOnly =
        "[x] samicore [SAMICORE: HandleOnlineResult@asr_processor.cpp:392] online result: "
        "{\"extra\":{\"seq_id\":98},\"results\":[{\"end_time\":0.5,\"is_interim\":true,\"text\":\"interim\"},"
        "{\"end_time\":3.92,\"is_interim\":false,\"is_vad_finished\":true,\"start_time\":0,"
        "\"text\":\"\xE7\xBB\x93\xE6\x9E\x9C\"}]}\r\n";
    CHECK(DoubaoAsr::ParseResultText(onlineOnly) == L"结果");

    // Escaped JSON text.
    const std::string escapedOnline =
        "[x] online result: {\"results\":[{\"is_interim\":false,\"text\":\"a\\\"b\\u4e2d\"}]}\r\n";
    CHECK(DoubaoAsr::ParseResultText(escapedOnline) == L"a\"b中");

    // 实时中间结果解析（ParseInterimText）：is_interim:false 优先，否则取首个中间结果
    //（results[0] 是带标点的主结果，results[1] 是不带标点的原始流）。
    const std::string onlineInterim =
        "[x] online result: {\"extra\":{\"seq_id\":5},\"results\":[{\"end_time\":0.5,"
        "\"is_interim\":true,\"text\":\"\\u4f60\\u597d\\uff0c\\u8fd9\"},{\"end_time\":0.5,\"is_interim\":true,"
        "\"text\":\"\\u4f60\\u597d\\u8fd9\"}]}";
    CHECK(DoubaoAsr::ParseInterimText(onlineInterim) == L"你好，这");
    const std::string onlineCorrected =
        "[x] online result: {\"results\":[{\"is_interim\":true,\"text\":\"\\u4f60\\u597d\\u554a\"},"
        "{\"is_interim\":false,\"is_vad_finished\":true,\"text\":\"\\u4f60\\u597d\\u554a\\u3002\"}]}";
    CHECK(DoubaoAsr::ParseInterimText(onlineCorrected) == L"你好啊。");
    CHECK(DoubaoAsr::ParseInterimText("[x] unrelated log line").empty());
    CHECK(DoubaoAsr::ParseInterimText("[x] online result: {\"results\":[]}").empty());
    // 文本里的转义引号/反斜杠也能还原。
    const std::string onlineEscaped =
        "[x] online result: {\"results\":[{\"is_interim\":true,\"text\":\"a\\\"b\\\\c\"}]}";
    CHECK(DoubaoAsr::ParseInterimText(onlineEscaped) == L"a\"b\\c");

    // 麦克风设备枚举：名称匹配返回设备号，空名/未知返回 WAVE_MAPPER。
    const std::vector<MicDeviceInfo> mics = ListMicDevices();
    for (const MicDeviceInfo& d : mics) {
        CHECK(!d.name.empty());
        CHECK(ResolveMicDeviceIndex(d.name) == d.index);
    }
    CHECK(ResolveMicDeviceIndex(L"") == static_cast<unsigned>(WAVE_MAPPER));
    CHECK(ResolveMicDeviceIndex(L"不存在的麦克风设备") == static_cast<unsigned>(WAVE_MAPPER));

    // Garbage / empty / stderr-only -> empty.
    CHECK(DoubaoAsr::ParseResultText("").empty());
    CHECK(DoubaoAsr::ParseResultText("connected\nERROR something\n").empty());

    // Engine availability check.
    DoubaoAsr asr;
    CHECK(!asr.IsAvailable());
    asr.SetEngineExe(L"C:\\definitely\\not\\here\\ImeService.exe");
    CHECK(!asr.IsAvailable());
    wchar_t self[MAX_PATH] = {};
    CHECK(GetModuleFileNameW(nullptr, self, MAX_PATH) > 0);
    asr.SetEngineExe(self);
    CHECK(asr.IsAvailable());
    CHECK(DefaultDoubaoEnginePath().find(L"doubao-asr\\ImeService.exe") != std::wstring::npos);
    CHECK(MakeTempWavPath().find(L".wav") != std::wstring::npos);
}

}  // namespace

int main() {
    TestTextHelpers();
    TestTypingPlan();
    TestDefaultsAndValidation();
    TestSaveLoadRoundTrip();
    TestMissingCorruptAndManualJson();
    TestSaveValidationDoesNotWrite();
    TestVoiceSettings();
    TestVoiceAudioAndParse();
    TestMergeTranscript();
    TestH5AndTranslation();
    TestInterimSnapshotParse();
    std::cout << "checks=" << g_checks << " failures=" << g_failures << "\n";
    return g_failures == 0 ? 0 : 1;
}
