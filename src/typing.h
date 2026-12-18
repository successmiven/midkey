#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace midkey {

// dwExtraInfo tag attached to every keyboard event injected by this program, so the
// trigger hook can tell macro typing apart from real / external input.
inline constexpr std::uintptr_t kInjectionSignature = 0x4D4B4559u;  // 'MKEY'

enum class KeyKind { Unicode, Enter, Tab };

struct KeyToken {
    KeyKind kind = KeyKind::Unicode;
    wchar_t ch = 0;
};

// CRLF and lone CR/LF become one Enter token; Tab becomes a Tab token; everything else
// is sent as a UTF-16 Unicode code unit (surrogate pairs are preserved).
std::vector<KeyToken> BuildTypingPlan(std::wstring_view text);

enum class TypingStop {
    Completed,
    Cancelled,
    OwnWindowFocused,
    ForegroundChanged,
    InputRejected,
};

struct TypingResult {
    TypingStop stop = TypingStop::Completed;
    size_t sentTokens = 0;
    unsigned long error = 0;
};

// Injects the plan into the foreground window. Must not be called on the UI thread.
// expectedForeground is the HWND captured when the middle button was pressed; if the
// foreground changes during the settle delay, nothing is sent. Pass 0 to skip that check.
TypingResult SendTypingPlan(const std::wstring& text, unsigned intervalMs, unsigned leadDelayMs,
                            const std::atomic<bool>& cancel,
                            std::uintptr_t expectedForeground = 0);

}  // namespace midkey
