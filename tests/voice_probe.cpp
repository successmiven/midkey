// Developer-only probe: run the configured Doubao ASR engine on a WAV file through
// the same DoubaoAsr path MidKey uses, and print the result as UTF-8.
//
// Usage: MidKeyVoiceProbe.exe <ImeService.exe> <wav> [timeoutMs]
//        MidKeyVoiceProbe.exe --stream <ImeService.exe> <wav> [realtime|fast] [cancelAfterMs]

#include "core.h"
#include "voice.h"

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace midkey;

namespace {

void WriteUtf8Line(const char* prefix, const std::wstring& text) {
    const std::string utf8 = Utf8Encode(text);
    std::fwrite(prefix, 1, std::char_traits<char>::length(prefix), stdout);
    std::fwrite(utf8.data(), 1, utf8.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

bool ReadWavPcm(const std::wstring& path, std::vector<unsigned char>& pcm) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    std::string bytes(static_cast<size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    const BOOL ok = ReadFile(f, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr);
    CloseHandle(f);
    if (!ok || read < 44) return false;
    bytes.resize(read);
    size_t pos = 12;
    while (pos + 8 <= bytes.size()) {
        const uint32_t chunkSize = static_cast<unsigned char>(bytes[pos + 4]) |
                                   (static_cast<unsigned char>(bytes[pos + 5]) << 8) |
                                   (static_cast<unsigned char>(bytes[pos + 6]) << 16) |
                                   (static_cast<unsigned char>(bytes[pos + 7]) << 24);
        if (bytes.compare(pos, 4, "data") == 0) {
            const size_t end = std::min(bytes.size(), pos + 8 + static_cast<size_t>(chunkSize));
            pcm.assign(bytes.begin() + static_cast<ptrdiff_t>(pos + 8),
                       bytes.begin() + static_cast<ptrdiff_t>(end));
            return true;
        }
        pos += 8 + chunkSize + (chunkSize & 1u);
    }
    return false;
}

struct StreamCtx {
    int interimCount = 0;
    std::wstring last;
    unsigned long long firstTick = 0;
    unsigned long long startTick = 0;
};

void OnInterim(void* user, const std::wstring& text) {
    auto* ctx = static_cast<StreamCtx*>(user);
    if (ctx->firstTick == 0) ctx->firstTick = GetTickCount64();
    ++ctx->interimCount;
    ctx->last = text;
    wchar_t head[96] = {};
    swprintf_s(head, L"INTERIM @%llums: ", GetTickCount64() - ctx->startTick);
    WriteUtf8Line("", std::wstring(head) + text);
}

int RunStream(const std::wstring& engine, const std::wstring& wav, bool realtime,
              unsigned cancelAfterMs) {
    std::vector<unsigned char> pcm;
    if (!ReadWavPcm(wav, pcm)) {
        std::fputs("ERROR: cannot read wav\n", stderr);
        return 2;
    }
    StreamCtx ctx;
    ctx.startTick = GetTickCount64();
    DoubaoStream stream;
    std::wstring error;
    if (!stream.Start(engine, &OnInterim, &ctx, &error)) {
        WriteUtf8Line("ERROR: ", error);
        return 1;
    }
    const size_t chunk = 1280;  // 40 ms @ 16k mono 16 bit
    const DWORD intervalMs = realtime ? 40 : 1;
    std::atomic<bool> cancel{false};
    std::thread canceller;
    if (cancelAfterMs > 0) {
        canceller = std::thread([&]() {
            Sleep(cancelAfterMs);
            cancel.store(true, std::memory_order_release);
        });
    }
    for (size_t off = 0; off < pcm.size(); off += chunk) {
        const size_t n = std::min(chunk, pcm.size() - off);
        stream.Feed(pcm.data() + off, n);
        if (realtime) Sleep(intervalMs);
    }
    const unsigned long long fedDone = GetTickCount64();
    std::wstring err;
    bool canceled = false;
    const std::wstring text = stream.Finish(60000, &err, &cancel, &canceled);
    if (canceller.joinable()) canceller.join();
    wchar_t tail[160] = {};
    swprintf_s(tail, L"finish @%llums (feed done @%llums) interim=%d canceled=%d",
               GetTickCount64() - ctx.startTick, fedDone - ctx.startTick, ctx.interimCount,
               canceled ? 1 : 0);
    WriteUtf8Line("INFO: ", tail);
    if (canceled) {
        std::fputs("CANCELED\n", stdout);
        return 0;
    }
    if (!err.empty()) WriteUtf8Line("ERROR: ", err);
    WriteUtf8Line("TEXT: ", text);
    return text.empty() ? 1 : 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc >= 4 && wcscmp(argv[1], L"--stream") == 0) {
        const bool realtime = argc < 5 || wcscmp(argv[4], L"fast") != 0;
        unsigned cancelAfterMs = 0;
        if (argc >= 6) cancelAfterMs = static_cast<unsigned>(_wtoi(argv[5]));
        return RunStream(argv[2], argv[3], realtime, cancelAfterMs);
    }
    if (argc < 3) {
        std::fputs(
            "usage: MidKeyVoiceProbe <engine exe> <wav> [timeoutMs]\n"
            "       MidKeyVoiceProbe --stream <engine exe> <wav> [realtime|fast] [cancelAfterMs]\n",
            stderr);
        return 2;
    }
    DoubaoAsr asr;
    asr.SetEngineExe(argv[1]);
    unsigned timeoutMs = 60000;
    if (argc >= 4) timeoutMs = static_cast<unsigned>(_wtoi(argv[3]));
    std::wstring error;
    const std::wstring text = asr.RecognizeFile(argv[2], timeoutMs, &error);
    if (!error.empty()) {
        WriteUtf8Line("ERROR: ", error);
        return 1;
    }
    WriteUtf8Line("TEXT: ", text);
    return text.empty() ? 1 : 0;
}
