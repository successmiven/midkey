#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace midkey {

// 输出到 H5 的实时字幕状态（由 App 在 UI 线程更新，H5Server 在其线程读取）。
struct H5State {
    unsigned long long seq = 0;
    bool listening = false;      // 正在录音/监听
    bool translating = false;    // 译文正在更新
    std::wstring original;       // 原文（累计文本）
    std::wstring translation;    // 译文（空 = 暂无）
};

// 本地 HTTP 字幕服务：只监听 127.0.0.1:<port>。
//   GET /            -> 字幕条 H5 页面
//   GET /api/state   -> {"seq":..,"listening":..,"translating":..,"original":"..","translation":".."}
//   GET /healthz     -> "ok"
class H5Server {
public:
    H5Server();
    ~H5Server();
    H5Server(const H5Server&) = delete;
    H5Server& operator=(const H5Server&) = delete;

    // 启动（port 已在 1–65535 范围内）；已在运行时先停止。失败返回 false 并写 error。
    bool Start(unsigned port, std::wstring* error = nullptr);
    void Stop();
    bool Running() const { return running_.load(std::memory_order_acquire); }
    unsigned Port() const { return port_; }

    // 线程安全：记录最新状态（seq 单调递增）。
    void Update(const H5State& state);

    // 供测试与内部使用。
    static std::string StateJson(const H5State& state);
    static std::string PageHtml();

private:
    void AcceptLoop();
    void ServeClient(unsigned long long sock);

    std::atomic<bool> running_{false};
    unsigned port_ = 0;
    unsigned long long listenSock_ = ~0ull;  // SOCKET，避免在头文件引入 winsock2.h
    std::thread thread_;
    mutable std::mutex mutex_;
    H5State state_;
};

// ---------------------------------------------------------------------------
// 本地 Ollama 翻译（/api/chat，参考 D:\code\c++\AITranslateServer 的 CallOllamaAPI）。
// 原文含中文时译为英文，否则译为简体中文；只输出译文。
// ---------------------------------------------------------------------------
std::wstring DetectTranslationTarget(const std::wstring& text);  // L"English" / L"Simplified Chinese"

// 字幕页显示的那一段：与页面里的 tailSubtitles() 规则完全一致（按 UTF-16 单元计数）。
// 最多 20 个字：按句末标点切句取最后一句，最后一句 ≤8 字且前面还有句子时带上前一句成两句，
// 总长截到 20 字。翻译请求只送这一段，而不是整段累计全文。
std::wstring SubtitleTail(std::wstring_view text);
// apiKey 非空时附加 Authorization: Bearer <apiKey>（本机 Ollama 不需要，留空即可）。
bool OllamaTranslate(const std::wstring& baseUrl, const std::wstring& model,
                     const std::wstring& text, std::wstring* output,
                     std::wstring* error = nullptr,
                     const std::wstring& apiKey = std::wstring());

}  // namespace midkey
