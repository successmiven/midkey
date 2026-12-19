#include "h5.h"
#include "core.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <cstring>
#include <string>
#include <string_view>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winhttp.lib")

namespace midkey {
namespace {

// ---------------------------------------------------------------- WinSock 初始化

struct WinsockInit {
    bool ok = false;
    WinsockInit() {
        WSADATA data{};
        ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~WinsockInit() {
        if (ok) WSACleanup();
    }
};

void EnsureWinsock() {
    static WinsockInit init;
    (void)init;
}

std::string JsonEscapeUtf8(const std::wstring& text) {
    const std::string utf8 = Utf8Encode(text);
    std::string out;
    out.reserve(utf8.size() + 16);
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
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

// 从 JSON 文本里提取一个字符串字段（支持 \" \\ \n \t \r \uXXXX 转义），返回 UTF-8 原文。
bool ExtractJsonString(const std::string& json, const char* key, std::string& out) {
    out.clear();
    const std::string needle = std::string("\"") + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\n' ||
                                 json[pos] == '\r')) {
        ++pos;
    }
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    while (pos < json.size()) {
        const char c = json[pos++];
        if (c == '"') return true;
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (pos >= json.size()) return false;
        const char e = json[pos++];
        switch (e) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                if (pos + 4 > json.size()) return false;
                unsigned cp = 0;
                for (int i = 0; i < 4; ++i) {
                    const char h = json[pos++];
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= static_cast<unsigned>(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned>(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned>(h - 'A' + 10);
                    else return false;
                }
                wchar_t w = static_cast<wchar_t>(cp);
                out += Utf8Encode(std::wstring_view(&w, 1));
                break;
            }
            default: out.push_back(e); break;
        }
    }
    return false;
}

std::string HttpStatusLine(int code, const char* reason) {
    return "HTTP/1.1 " + std::to_string(code) + " " + reason + "\r\n";
}

bool SendAll(SOCKET s, const char* data, size_t size) {
    while (size > 0) {
        const int n = send(s, data, static_cast<int>(std::min<size_t>(size, 1 << 16)), 0);
        if (n <= 0) return false;
        data += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

bool SendResponse(SOCKET s, int code, const char* reason, const char* contentType,
                  const std::string& body) {
    std::string head = HttpStatusLine(code, reason);
    head += "Content-Type: ";
    head += contentType;
    head += "\r\nContent-Length: ";
    head += std::to_string(body.size());
    head += "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
    return SendAll(s, head.data(), head.size()) && SendAll(s, body.data(), body.size());
}

}  // namespace

// ----------------------------------------------------------------------------- H5Server

H5Server::H5Server() = default;

H5Server::~H5Server() { Stop(); }

std::string H5Server::StateJson(const H5State& state) {
    std::string json = "{\"seq\":";
    json += std::to_string(state.seq);
    json += ",\"listening\":";
    json += state.listening ? "true" : "false";
    json += ",\"translating\":";
    json += state.translating ? "true" : "false";
    json += ",\"original\":\"";
    json += JsonEscapeUtf8(state.original);
    json += "\",\"translation\":\"";
    json += JsonEscapeUtf8(state.translation);
    json += "\"}";
    return json;
}

bool H5Server::Start(unsigned port, std::wstring* error) {
    Stop();
    if (port < 1 || port > 65535) {
        if (error) *error = L"端口超出允许范围（1–65535）。";
        return false;
    }
    EnsureWinsock();
    const SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        if (error) *error = L"无法创建 H5 服务的监听套接字。";
        return false;
    }
    const BOOL exclusive = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
               sizeof(exclusive));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<u_short>(port));
    if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        const int code = WSAGetLastError();
        closesocket(s);
        if (error) *error = L"端口 " + std::to_wstring(port) + L" 无法监听（可能已被占用，错误 " +
                            std::to_wstring(code) + L"）。";
        return false;
    }
    if (listen(s, SOMAXCONN) == SOCKET_ERROR) {
        closesocket(s);
        if (error) *error = L"H5 服务监听失败。";
        return false;
    }
    port_ = port;
    listenSock_ = static_cast<unsigned long long>(s);
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this]() { AcceptLoop(); });
    return true;
}

void H5Server::Stop() {
    running_.store(false, std::memory_order_release);
    const unsigned long long raw = listenSock_;
    if (raw != ~0ull) {
        closesocket(static_cast<SOCKET>(raw));
        listenSock_ = ~0ull;
    }
    if (thread_.joinable()) thread_.join();
    port_ = 0;
}

void H5Server::Update(const H5State& state) {
    std::lock_guard<std::mutex> lock(mutex_);
    state_ = state;
}

void H5Server::AcceptLoop() {
    while (running_.load(std::memory_order_acquire)) {
        const SOCKET listenSock = static_cast<SOCKET>(listenSock_);
        if (listenSock == INVALID_SOCKET) break;
        sockaddr_in peer{};
        int peerLen = sizeof(peer);
        const SOCKET client = accept(listenSock, reinterpret_cast<sockaddr*>(&peer), &peerLen);
        if (client == INVALID_SOCKET) {
            if (!running_.load(std::memory_order_acquire)) break;
            Sleep(10);
            continue;
        }
        ServeClient(static_cast<unsigned long long>(client));
        closesocket(client);
    }
}

void H5Server::ServeClient(unsigned long long rawSock) {
    const SOCKET client = static_cast<SOCKET>(rawSock);
    DWORD timeout = 3000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout),
               sizeof(timeout));
    char buffer[4096];
    const int n = recv(client, buffer, sizeof(buffer) - 1, 0);
    if (n <= 0) return;
    buffer[n] = '\0';
    const std::string request(buffer, static_cast<size_t>(n));
    const size_t lineEnd = request.find("\r\n");
    const std::string firstLine = request.substr(0, lineEnd);
    // "GET /path HTTP/1.1"
    std::string path = "/";
    const size_t sp1 = firstLine.find(' ');
    if (sp1 != std::string::npos) {
        const size_t sp2 = firstLine.find(' ', sp1 + 1);
        path = firstLine.substr(sp1 + 1, sp2 == std::string::npos ? std::string::npos : sp2 - sp1 - 1);
    }
    const size_t q = path.find('?');
    if (q != std::string::npos) path.resize(q);

    if (path == "/" || path == "/index.html") {
        SendResponse(client, 200, "OK", "text/html; charset=utf-8", PageHtml());
    } else if (path == "/api/state" || path == "/state") {
        H5State snapshot;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot = state_;
        }
        SendResponse(client, 200, "OK", "application/json; charset=utf-8", StateJson(snapshot));
    } else if (path == "/healthz") {
        SendResponse(client, 200, "OK", "text/plain; charset=utf-8", "ok");
    } else {
        SendResponse(client, 404, "Not Found", "text/plain; charset=utf-8", "not found");
    }
}

// ----------------------------------------------------------------------------- H5 页面

std::string H5Server::PageHtml() {
    // 透明字幕条：无卡片/边框/底色/动画（不闪烁），只显示译文（或原文）与原文，
    // 每段最多 20 字（按标点取最后一句，短句时带前一句成两句）；
    // 每 200ms 轮询 /api/state，文本没变不碰 DOM。
    return R"HTML(<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>语音识别与自动键盘输入 · 实时字幕</title>
<style>
  html, body {
    height: 100%;
    margin: 0;
    background: transparent;
    overflow: hidden;
  }
  body {
    box-sizing: border-box;
    display: flex;
    flex-direction: column;
    align-items: center;
    justify-content: flex-end;
    padding: 24px 36px 48px;
    font-family: "Microsoft YaHei UI", "PingFang SC", "Noto Sans CJK SC", system-ui, sans-serif;
    -webkit-font-smoothing: antialiased;
  }
  #box {
    width: min(92vw, 1100px);
    text-align: center;
    pointer-events: none;
    user-select: none;
  }
  #zh {
    font-size: clamp(26px, 3.4vw, 44px);
    font-weight: 700;
    line-height: 1.36;
    letter-spacing: .01em;
    color: #fff;
    white-space: pre-wrap;
    word-break: break-word;
    text-shadow: 0 2px 5px rgba(0,0,0,.9), 0 0 3px rgba(0,0,0,.95), 0 0 14px rgba(0,0,0,.55);
  }
  #zh:empty::before { content: ""; }
  #orig {
    margin-top: 6px;
    font-size: clamp(16px, 1.9vw, 24px);
    font-weight: 500;
    line-height: 1.45;
    color: rgba(255,255,255,.9);
    white-space: pre-wrap;
    word-break: break-word;
    text-shadow: 0 1px 4px rgba(0,0,0,.9), 0 0 3px rgba(0,0,0,.95);
  }
  #orig:empty { display: none; }
</style>
</head>
<body>
<div id="box">
  <div id="zh"></div>
  <div id="orig"></div>
</div>
<script>
(function () {
  var zh = document.getElementById('zh');
  var orig = document.getElementById('orig');
  // 字幕最多 20 个字：按句末标点（中文/英文）切句，默认只显示最后一句；
  // 若最后一句很短（≤8 字）则带上前一句凑成两句，总长仍不超过 20 字。
  var MAX_CHARS = 20;
  var SHORT_SENTENCE = 8;
  function tailSubtitles(text) {
    if (!text) return '';
    var s = String(text).replace(/\s+/g, ' ').trim();
    if (!s) return '';
    var parts = [];
    var segStart = 0;
    for (var i = 0; i < s.length; ++i) {
      var c = s[i];
      if (c === '。' || c === '！' || c === '？' || c === '；' || c === '…' || c === '!' || c === '?') {
        // 连续标点（如 “？！”“……”）视为同一个句末
        var j = i + 1;
        while (j < s.length && /[。！？；…!?]/.test(s[j])) ++j;
        // 紧跟的右引号/右括号归入本句
        while (j < s.length && /["'”’）)】」』]/.test(s[j])) ++j;
        parts.push(s.slice(segStart, j).trim());
        segStart = j;
        i = j - 1;
      } else if (c === '.' || c === ';') {
        var k = i + 1;
        if (k >= s.length || /\s/.test(s[k]) || /["'”’）)】」』]/.test(s[k])) {
          while (k < s.length && /["'”’）)】」』]/.test(s[k])) ++k;
          parts.push(s.slice(segStart, k).trim());
          segStart = k;
          i = k - 1;
        }
      }
    }
    if (segStart < s.length) {
      var rest = s.slice(segStart).trim(); // 最后一句之后还没标点的半句，也算一句
      if (rest) parts.push(rest);
    }
    if (!parts.length) parts = [s];
    var out = parts[parts.length - 1];
    if (out.length <= SHORT_SENTENCE && parts.length >= 2) {
      var prev = parts[parts.length - 2];
      var room = MAX_CHARS - out.length;
      if (prev.length > room) prev = prev.slice(prev.length - room);
      out = prev + out;
    }
    if (out.length > MAX_CHARS) out = out.slice(out.length - MAX_CHARS);
    return out;
  }
  // 译文行：原文只有 ≤20 字，译文（尤其英文）天然更长，不再按 20 字截断，只做宽松上限。
  var MAX_TRANS_CHARS = 160;
  function tailTranslation(text) {
    if (!text) return '';
    var s = String(text).replace(/\s+/g, ' ').trim();
    if (!s) return '';
    return s.length > MAX_TRANS_CHARS ? s.slice(s.length - MAX_TRANS_CHARS) : s;
  }
  // 显示去抖：引擎的中间结果会逐字跳动、还会回改前面的词，翻译结果也会跟着换。
  // 新文本要连续稳定 SETTLE_MS 毫秒才写入页面（当前还没有内容时立即显示），
  // 这样既不会逐帧闪烁，也不会一改再改；文本没变完全不碰 DOM。
  var SETTLE_MS = 320;
  function makeSlot(el) { return { el: el, shown: '', pending: '', timer: 0 }; }
  function setText(slot, text) {
    if (text === slot.pending) return;      // 候选没变，继续等它稳定
    slot.pending = text;
    if (slot.timer) { clearTimeout(slot.timer); slot.timer = 0; }
    if (text === slot.shown) return;        // 与已显示的一致，取消这次更新
    if (slot.shown === '') {                // 还没有任何内容：立即显示，不等
      slot.el.textContent = text;
      slot.shown = text;
      return;
    }
    slot.timer = setTimeout(function () {
      slot.timer = 0;
      if (slot.pending !== slot.shown) {
        slot.el.textContent = slot.pending;
        slot.shown = slot.pending;
      }
    }, SETTLE_MS);
  }
  var zhSlot = makeSlot(zh);
  var origSlot = makeSlot(orig);
  var lastSeq = -1;
  function render(s) {
    var hasTranslation = !!s.translation;
    var mainText = hasTranslation ? tailTranslation(s.translation) : tailSubtitles(s.original || '');
    var origText = hasTranslation ? tailSubtitles(s.original || '') : '';
    setText(zhSlot, mainText);
    setText(origSlot, origText);
    if (lastSeq !== s.seq) lastSeq = s.seq;
  }
  function poll() {
    fetch('/api/state', { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(render)
      .catch(function () {})
      .finally(function () { setTimeout(poll, 200); });
  }
  poll();
})();
</script>
</body>
</html>
)HTML";
}

// ----------------------------------------------------------------------------- 字幕截取

namespace {

bool IsSubtitleSpace(wchar_t ch) {
    return ch == L'\u3000' || std::iswspace(static_cast<wint_t>(ch)) != 0;
}

bool IsHardStop(wchar_t ch) {
    return ch == L'。' || ch == L'！' || ch == L'？' || ch == L'；' || ch == L'…' || ch == L'!' ||
           ch == L'?';
}

bool IsClosingMark(wchar_t ch) {
    return ch == L'"' || ch == L'\'' || ch == L'”' || ch == L'’' || ch == L'）' || ch == L')' ||
           ch == L'】' || ch == L'」' || ch == L'』';
}

std::wstring TrimSubtitle(std::wstring_view text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && IsSubtitleSpace(text[begin])) ++begin;
    while (end > begin && IsSubtitleSpace(text[end - 1])) --end;
    return std::wstring(text.substr(begin, end - begin));
}

}  // namespace

std::wstring SubtitleTail(std::wstring_view text) {
    constexpr size_t kMaxChars = 20;
    constexpr size_t kShortSentence = 8;
    // 与页面的 replace(/\s+/g, ' ').trim() 一致：空白折叠成单个空格并去掉首尾空白。
    std::wstring s;
    bool pendingSpace = false;
    for (const wchar_t ch : text) {
        if (IsSubtitleSpace(ch)) {
            pendingSpace = true;
            continue;
        }
        if (pendingSpace && !s.empty()) s.push_back(L' ');
        pendingSpace = false;
        s.push_back(ch);
    }
    if (s.empty()) return {};

    std::vector<std::wstring> parts;
    size_t segStart = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const wchar_t c = s[i];
        if (IsHardStop(c)) {
            // 连续标点（如“？！”“……”）视为同一个句末，紧跟的右引号/右括号归入本句。
            size_t j = i + 1;
            while (j < s.size() && IsHardStop(s[j])) ++j;
            while (j < s.size() && IsClosingMark(s[j])) ++j;
            parts.push_back(TrimSubtitle(std::wstring_view(s).substr(segStart, j - segStart)));
            segStart = j;
            i = j - 1;
        } else if (c == L'.' || c == L';') {
            // 英文句号/分号只有跟空白或引号时才算句末，避免切在 “3.14” 这类数字中间。
            size_t k = i + 1;
            if (k >= s.size() || IsSubtitleSpace(s[k]) || IsClosingMark(s[k])) {
                while (k < s.size() && IsClosingMark(s[k])) ++k;
                parts.push_back(TrimSubtitle(std::wstring_view(s).substr(segStart, k - segStart)));
                segStart = k;
                i = k - 1;
            }
        }
    }
    if (segStart < s.size()) {
        // 最后一句之后还没标点的半句，也算一句。
        std::wstring rest = TrimSubtitle(std::wstring_view(s).substr(segStart));
        if (!rest.empty()) parts.push_back(std::move(rest));
    }
    if (parts.empty()) parts.push_back(s);

    std::wstring out = parts.back();
    if (out.size() <= kShortSentence && parts.size() >= 2) {
        std::wstring prev = parts[parts.size() - 2];
        const size_t room = kMaxChars - out.size();
        if (prev.size() > room) prev = prev.substr(prev.size() - room);
        out = prev + out;
    }
    if (out.size() > kMaxChars) out = out.substr(out.size() - kMaxChars);
    return out;
}

// ----------------------------------------------------------------------------- Ollama 翻译

std::wstring DetectTranslationTarget(const std::wstring& text) {
    bool hasHan = false;
    bool hasLatin = false;
    bool hasKanaOrHangul = false;
    for (const wchar_t ch : text) {
        if ((ch >= 0x4E00 && ch <= 0x9FFF) || (ch >= 0x3400 && ch <= 0x4DBF) ||
            (ch >= 0xF900 && ch <= 0xFAFF)) {
            hasHan = true;
        }
        if ((ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z')) hasLatin = true;
        // 日文假名 / 韩文谚文：原文是日/韩语，不是中文，译成简体中文。
        if ((ch >= 0x3040 && ch <= 0x30FF) || (ch >= 0xAC00 && ch <= 0xD7AF) ||
            (ch >= 0x1100 && ch <= 0x11FF)) {
            hasKanaOrHangul = true;
        }
    }
    // 含汉字且不是日/韩文 -> 译成英文（双语字幕：译文在上、原文在下）；
    // 其余（英/日/韩等外语）-> 译成简体中文。
    if (hasHan && !hasKanaOrHangul) return L"English";
    (void)hasLatin;
    return L"Simplified Chinese";
}

namespace {

bool WinHttpPostJson(const std::wstring& url, const std::string& body, std::string& response,
                     std::wstring* error, const std::wstring& apiKey) {
    // 解析 URL：scheme://host[:port]/path
    URL_COMPONENTSW parts{};
    parts.dwStructSize = sizeof(parts);
    wchar_t host[256] = {};
    wchar_t path[1024] = {};
    parts.lpszHostName = host;
    parts.dwHostNameLength = static_cast<DWORD>(std::size(host) - 1);
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = static_cast<DWORD>(std::size(path) - 1);
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &parts)) {
        if (error) *error = L"Ollama 地址格式无效：" + url;
        return false;
    }
    const bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
    (void)secure;
    HINTERNET session = WinHttpOpen(L"MidKey/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        if (error) *error = L"无法初始化 WinHTTP（Ollama 翻译）。";
        return false;
    }
    WinHttpSetTimeouts(session, 5000, 5000, 60000, 60000);
    bool ok = false;
    HINTERNET connect = WinHttpConnect(session, host, parts.nPort, 0);
    if (connect) {
        const wchar_t* accept[] = {L"application/json", nullptr};
        HINTERNET request =
            WinHttpOpenRequest(connect, L"POST", path[0] ? path : L"/", nullptr,
                               WINHTTP_NO_REFERER, accept, 0);
        if (request) {
            std::wstring headers = L"Content-Type: application/json\r\n";
            if (!apiKey.empty()) headers += L"Authorization: Bearer " + apiKey + L"\r\n";
            const BOOL sent =
                WinHttpSendRequest(request, headers.c_str(), static_cast<DWORD>(headers.size()),
                                   const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
                                   static_cast<DWORD>(body.size()), 0);
            if (sent && WinHttpReceiveResponse(request, nullptr)) {
                DWORD status = 0;
                DWORD statusSize = sizeof(status);
                WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                                    WINHTTP_NO_HEADER_INDEX);
                for (;;) {
                    DWORD available = 0;
                    if (!WinHttpQueryDataAvailable(request, &available) || available == 0) break;
                    std::string chunk(available, '\0');
                    DWORD read = 0;
                    if (!WinHttpReadData(request, chunk.data(), available, &read) || read == 0) break;
                    chunk.resize(read);
                    response += chunk;
                }
                if (status >= 200 && status < 300) {
                    ok = true;
                } else if (error) {
                    *error = L"Ollama 返回 HTTP " + std::to_wstring(status);
                }
            } else if (error) {
                *error = L"无法连接本地 Ollama（" + url + L"），请确认它正在运行。";
            }
            WinHttpCloseHandle(request);
        } else if (error) {
            *error = L"无法创建 Ollama 请求。";
        }
        WinHttpCloseHandle(connect);
    } else if (error) {
        *error = L"无法连接本地 Ollama：" + std::wstring(host);
    }
    WinHttpCloseHandle(session);
    return ok;
}

}  // namespace

bool OllamaTranslate(const std::wstring& baseUrl, const std::wstring& model,
                     const std::wstring& text, std::wstring* output, std::wstring* error,
                     const std::wstring& apiKey) {
    if (output) output->clear();
    if (error) error->clear();
    const std::wstring trimmed = Trim(text);
    if (trimmed.empty()) return false;
    if (baseUrl.empty() || model.empty()) {
        if (error) *error = L"未配置 Ollama 地址或模型。";
        return false;
    }
    std::wstring base = baseUrl;
    while (!base.empty() && base.back() == L'/') base.pop_back();
    const std::wstring url = base + L"/api/chat";

    const bool isHyMT2 = model.find(L"hy-mt2") != std::wstring::npos;
    const std::wstring target = DetectTranslationTarget(trimmed);
    const std::wstring source = target == L"English" ? L"Chinese" : L"Auto-detect";

    std::string body;
    body += "{\"model\":\"";
    body += JsonEscapeUtf8(model);
    body += "\",\"stream\":false,\"think\":false";
    if (isHyMT2) {
        body += ",\"options\":{\"temperature\":0.7,\"top_p\":0.6,\"top_k\":20,"
                "\"repeat_penalty\":1.05,\"num_predict\":4096}";
    } else {
        body += ",\"options\":{\"temperature\":0.3,\"num_predict\":2048}";
    }
    body += ",\"messages\":[{\"role\":\"system\",\"content\":\"";
    body += JsonEscapeUtf8(L"你是一个专业的视频字幕翻译。把用户给出的字幕文本准确、自然地翻译成目标语言；"
                           L"只输出译文本身，不要输出解释、注释、引号或多余内容。");
    body += "\"},{\"role\":\"user\",\"content\":\"";
    body += JsonEscapeUtf8(L"[Translation Task]\nSource Language: " + source +
                           L"\nTarget Language: " + target + L"\nText to translate:\n" + trimmed);
    body += "\"}]}";

    std::string response;
    if (!WinHttpPostJson(url, body, response, error, apiKey)) return false;

    std::string content;
    if (!ExtractJsonString(response, "content", content)) {
        std::string err;
        if (ExtractJsonString(response, "error", err) && !err.empty()) {
            if (error) *error = L"Ollama 错误：" + Utf8Decode(err);
        } else if (error) {
            *error = L"Ollama 返回内容无法解析。";
        }
        return false;
    }
    std::wstring translated = Trim(Utf8Decode(content));
    if (translated.empty()) {
        if (error) *error = L"Ollama 返回了空译文。";
        return false;
    }
    if (output) *output = std::move(translated);
    return true;
}

}  // namespace midkey
