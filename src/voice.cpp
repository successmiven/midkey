#include "voice.h"
#include "core.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "winmm.lib")

namespace midkey {
namespace {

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

void PutLe16(std::string& out, uint16_t v) {
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
}
void PutLe32(std::string& out, uint32_t v) {
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
}

size_t LineEnd(std::string_view s, size_t pos) {
    while (pos < s.size() && s[pos] != '\n' && s[pos] != '\r') ++pos;
    return pos;
}

size_t RTrimPos(std::string_view s, size_t begin, size_t end) {
    while (end > begin && (s[end - 1] == ' ' || s[end - 1] == '\t')) --end;
    return end;
}

std::string ReadWholeFile(const std::wstring& path, size_t maxBytes) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER size{};
    std::string data;
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 &&
        static_cast<uint64_t>(size.QuadPart) <= maxBytes) {
        data.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(file, data.data(), static_cast<DWORD>(data.size()), &read, nullptr)) {
            data.clear();
        } else {
            data.resize(read);
        }
    }
    CloseHandle(file);
    return data;
}

// 解析 JSON 字符串转义（\uXXXX 按 UTF-8 字节写入，代理对合并为 4 字节 UTF-8）。
std::string UnescapeJsonString(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    auto appendUtf8 = [&out](uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    };
    auto hex4 = [](std::string_view s, size_t at, uint32_t& value) -> bool {
        if (at + 4 > s.size()) return false;
        uint32_t v = 0;
        for (size_t i = 0; i < 4; ++i) {
            const char c = s[at + i];
            v <<= 4;
            if (c >= '0' && c <= '9') {
                v |= static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                v |= static_cast<uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                v |= static_cast<uint32_t>(c - 'A' + 10);
            } else {
                return false;
            }
        }
        value = v;
        return true;
    };
    for (size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c != '\\' || i + 1 >= raw.size()) {
            out.push_back(c);
            continue;
        }
        const char e = raw[++i];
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
                uint32_t cp = 0;
                if (!hex4(raw, i + 1, cp)) {
                    out.push_back('u');
                    break;
                }
                i += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 < raw.size() && raw[i + 1] == '\\' &&
                    raw[i + 2] == 'u') {
                    uint32_t low = 0;
                    if (hex4(raw, i + 3, low) && low >= 0xDC00 && low <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                        i += 6;
                    }
                }
                appendUtf8(cp);
                break;
            }
            default:
                out.push_back(e);
                break;
        }
    }
    return out;
}

// 从 `[result: 文本]` 的起止位置提取文本：文本本身可以含 ']'，所以取到行尾最后一个 ']'。
std::wstring ExtractResultField(std::string_view line) {
    static constexpr std::string_view kTag = "[result: ";
    const size_t r = line.find(kTag);
    if (r == std::string_view::npos) return {};
    const size_t begin = r + kTag.size();
    size_t end = RTrimPos(line, begin, line.size());
    if (end > begin && line[end - 1] == ']') --end;
    if (end <= begin) return {};
    return Utf8Decode(line.substr(begin, end - begin));
}

bool IsFinishedLine(std::string_view line) {
    return line.find("[finished: 1]") != std::string_view::npos;
}

// 找 `"results":[` 后各个对象的起止范围（按花括号深度匹配）。
std::vector<std::string_view> ExtractResultObjects(std::string_view line) {
    std::vector<std::string_view> objects;
    static constexpr std::string_view kRes = "\"results\":[";
    const size_t rk = line.find(kRes);
    if (rk == std::string_view::npos) return objects;
    const size_t arrBegin = rk + kRes.size();
    const size_t arrEnd = line.find(']', arrBegin);
    if (arrEnd == std::string_view::npos) return objects;
    const std::string_view arr = line.substr(arrBegin, arrEnd - arrBegin);
    size_t pos = 0;
    while (pos < arr.size()) {
        const size_t objBegin = arr.find('{', pos);
        if (objBegin == std::string_view::npos) break;
        int depth = 0;
        size_t objEnd = std::string_view::npos;
        for (size_t i = objBegin; i < arr.size(); ++i) {
            if (arr[i] == '{') {
                ++depth;
            } else if (arr[i] == '}') {
                --depth;
                if (depth == 0) {
                    objEnd = i;
                    break;
                }
            }
        }
        if (objEnd == std::string_view::npos) break;
        objects.push_back(arr.substr(objBegin, objEnd - objBegin + 1));
        pos = objEnd + 1;
    }
    return objects;
}

std::wstring ObjectText(std::string_view obj) {
    const size_t textPos = obj.find("\"text\":\"");
    if (textPos == std::string_view::npos) return {};
    size_t p = textPos + 8;
    std::string raw;
    while (p < obj.size() && obj[p] != '"') {
        if (obj[p] == '\\' && p + 1 < obj.size()) {
            raw.push_back(obj[p]);
            raw.push_back(obj[p + 1]);
            p += 2;
            continue;
        }
        raw.push_back(obj[p]);
        ++p;
    }
    if (p >= obj.size()) return {};
    return Utf8Decode(UnescapeJsonString(raw));
}

bool ObjectIsFinal(std::string_view obj) {
    return obj.find("\"is_interim\":false") != std::string_view::npos ||
           obj.find("\"is_interim\": false") != std::string_view::npos;
}

// 结果对象里的可选字段（缺省为 false / 0）。
bool ObjectHasTrue(std::string_view obj, std::string_view key) {
    std::string needle("\"");
    needle.append(key);
    needle.append("\":true");
    if (obj.find(needle) != std::string_view::npos) return true;
    needle = "\"";
    needle.append(key);
    needle.append("\": true");
    return obj.find(needle) != std::string_view::npos;
}

double ObjectEndTime(std::string_view obj) {
    const size_t p = obj.find("\"end_time\":");
    if (p == std::string_view::npos) return -1.0;
    size_t q = p + 11;
    while (q < obj.size() && (obj[q] == ' ' || obj[q] == '\t')) ++q;
    std::string num;
    while (q < obj.size() && ((obj[q] >= '0' && obj[q] <= '9') || obj[q] == '.' || obj[q] == '-')) {
        num.push_back(obj[q++]);
    }
    return num.empty() ? -1.0 : std::atof(num.c_str());
}

bool ObjectIsVadFinished(std::string_view obj) { return ObjectHasTrue(obj, "is_vad_finished"); }
bool ObjectIsStreamFinish(std::string_view obj) { return ObjectHasTrue(obj, "stream_asr_finish"); }
bool ObjectIsNonstream(std::string_view obj) { return ObjectHasTrue(obj, "nonstream_result"); }

// 把一行 online result 日志转成当前应展示的文本：
// 优先 is_interim:false（二次矫正后的最终结果），否则 results[0]（带标点的实时结果），
// 再否则最后一个非空 text。
std::wstring ParseOnlineLineText(std::string_view line) {
    const std::vector<std::string_view> objects = ExtractResultObjects(line);
    if (objects.empty()) return {};
    std::wstring firstNonEmpty;
    std::wstring lastText;
    for (const std::string_view obj : objects) {
        const std::wstring text = ObjectText(obj);
        if (text.empty()) continue;
        if (ObjectIsFinal(obj)) return text;
        if (firstNonEmpty.empty()) firstNonEmpty = text;
        lastText = text;
    }
    return !firstNonEmpty.empty() ? firstNonEmpty : lastText;
}

// 从一行 online result 日志构建实时快照：区分「已定稿前缀」（不再被引擎改写）与
// 「仍在变化的尾部」。API 见 voice.h 的 StreamSnapshot 注释。
bool BuildOnlineSnapshot(std::string_view line, std::wstring& stablePrefix,
                         std::wstring* fullOut, std::wstring* stableOut,
                         std::wstring* liveOut) {
    const std::vector<std::string_view> objects = ExtractResultObjects(line);
    if (objects.empty()) return false;

    // results[0] 是引擎给出的累计显示文本（带标点）；空的跳过。
    std::wstring full;
    for (const std::string_view obj : objects) {
        const std::wstring text = ObjectText(obj);
        if (!text.empty()) {
            full = text;
            break;
        }
    }
    if (full.empty()) {
        if (fullOut) fullOut->clear();
        if (stableOut) stableOut->clear();
        if (liveOut) liveOut->clear();
        return true;
    }

    // 找本帧里「已定稿」的内容：
    //  - results[0] 为 is_interim:false 或 is_vad_finished:true 的整段最终文本；
    //  - results[1..] 里 stream_asr_finish:true + nonstream_result:true 的二次矫正段，
    //    或 is_vad_finished / is_interim:false 的段（按出现顺序拼接）；
    // 拼接结果必须仍是当前累计文本的前缀才累计，否则保留已有前缀。
    bool wholeFinal = false;
    std::wstring candidate;
    for (size_t i = 0; i < objects.size(); ++i) {
        const std::string_view obj = objects[i];
        const bool vadFinished = ObjectIsVadFinished(obj);
        const bool finalObj = ObjectIsFinal(obj);
        const bool nonstream = ObjectIsNonstream(obj);
        const bool streamFinish = ObjectIsStreamFinish(obj);
        if (i == 0) {
            if (finalObj || vadFinished) wholeFinal = true;
            continue;
        }
        const bool finalized = vadFinished || finalObj || (streamFinish && nonstream);
        if (!finalized) continue;
        const std::wstring text = ObjectText(obj);
        if (text.empty()) continue;
        candidate.append(text);
    }

    if (wholeFinal) {
        stablePrefix = full;
    } else if (!candidate.empty()) {
        if (candidate.size() <= full.size() && full.compare(0, candidate.size(), candidate) == 0) {
            if (candidate.size() >= stablePrefix.size()) stablePrefix = candidate;
        }
    }

    // stablePrefix 必须是 full 的前缀，否则截到公共前缀。
    size_t common = 0;
    const size_t limit = (std::min)(stablePrefix.size(), full.size());
    while (common < limit && stablePrefix[common] == full[common]) ++common;
    stablePrefix.resize(common);

    if (fullOut) *fullOut = full;
    if (stableOut) *stableOut = stablePrefix;
    if (liveOut) *liveOut = full.substr(stablePrefix.size());
    return true;
}

WAVEFORMATEX MakeFormat() {
    WAVEFORMATEX fmt{};
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = 1;
    fmt.nSamplesPerSec = 16000;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = static_cast<WORD>(fmt.nChannels * fmt.wBitsPerSample / 8);
    fmt.nAvgBytesPerSec = fmt.nSamplesPerSec * fmt.nBlockAlign;
    fmt.cbSize = 0;
    return fmt;
}

std::string BuildStreamingWavHeader() {
    // 大小字段写 0xFFFFFFFF：引擎按流读，直到管道关闭（EOF）才认为输入结束。
    std::string header;
    header.reserve(44);
    header += "RIFF";
    PutLe32(header, 0xFFFFFFFFu);
    header += "WAVE";
    header += "fmt ";
    PutLe32(header, 16);
    PutLe16(header, 1);  // PCM
    PutLe16(header, 1);  // mono
    PutLe32(header, 16000);
    PutLe32(header, 32000);
    PutLe16(header, 2);
    PutLe16(header, 16);
    header += "data";
    PutLe32(header, 0xFFFFFFFFu);
    return header;
}

}  // namespace

// ============================================================================
// 录音设备枚举
// ============================================================================

std::vector<MicDeviceInfo> ListMicDevices() {
    std::vector<MicDeviceInfo> devices;
    const UINT count = waveInGetNumDevs();
    for (UINT i = 0; i < count; ++i) {
        WAVEINCAPSW caps{};
        if (waveInGetDevCapsW(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
        if (caps.szPname[0] == L'\0') continue;
        devices.push_back(MicDeviceInfo{i, caps.szPname});
    }
    return devices;
}

unsigned ResolveMicDeviceIndex(const std::wstring& deviceName) {
    if (deviceName.empty()) return static_cast<unsigned>(WAVE_MAPPER);
    const std::vector<MicDeviceInfo> devices = ListMicDevices();
    for (const MicDeviceInfo& d : devices) {
        if (EqualsNoCase(d.name, deviceName)) return d.index;
    }
    return static_cast<unsigned>(WAVE_MAPPER);
}

// ============================================================================
// PcmRecorder
// ============================================================================

PcmRecorder::PcmRecorder() {
    InitializeCriticalSection(&lock_);
    lockInit_ = true;
}

PcmRecorder::~PcmRecorder() {
    Cancel();
    if (lockInit_) {
        DeleteCriticalSection(&lock_);
        lockInit_ = false;
    }
}

void PcmRecorder::CloseDevice(bool keepData) {
    EnterCriticalSection(&lock_);
    stopping_ = true;
    LeaveCriticalSection(&lock_);

    if (hwi_ != nullptr) {
        waveInStop(hwi_);
        waveInReset(hwi_);  // 所有在途缓冲被标记为完成
        HWAVEIN hwi = hwi_;
        hwi_ = nullptr;
        for (Buffer& b : buffers_) {
            if (b.prepared) {
                if (b.hdr.lpData != nullptr) waveInUnprepareHeader(hwi, &b.hdr, sizeof(WAVEHDR));
                b.prepared = false;
            }
            b.hdr = WAVEHDR{};
            b.consumed = false;
        }
        waveInClose(hwi);
    }
    EnterCriticalSection(&lock_);
    if (!keepData) {
        pcm_.clear();
        sampleSquaresAcc_ = 0;
        sampleCount_ = 0;
    }
    for (Buffer& b : buffers_) b.storage.clear();
    stopping_ = false;
    LeaveCriticalSection(&lock_);
}

bool PcmRecorder::Start(unsigned deviceIndex, DataCallback onData, void* user,
                        std::wstring* error) {
    if (hwi_ != nullptr) {
        if (error) *error = L"已经在录音中";
        return false;
    }
    {
        EnterCriticalSection(&lock_);
        pcm_.clear();
        sampleSquaresAcc_ = 0;
        sampleCount_ = 0;
        stopping_ = false;
        LeaveCriticalSection(&lock_);
    }
    onData_ = onData;
    onDataUser_ = user;

    const WAVEFORMATEX fmt = MakeFormat();
    HWAVEIN hwi = nullptr;
    const MMRESULT open = waveInOpen(&hwi, deviceIndex, &fmt,
                                     reinterpret_cast<DWORD_PTR>(&PcmRecorder::WaveInProc),
                                     reinterpret_cast<DWORD_PTR>(this), CALLBACK_FUNCTION);
    if (open != MMSYSERR_NOERROR) {
        if (error) *error = L"无法打开麦克风：" + FormatWinError(open, L"waveInOpen");
        onData_ = nullptr;
        onDataUser_ = nullptr;
        return false;
    }
    hwi_ = hwi;

    bool ok = true;
    for (size_t i = 0; i < kBufferCount; ++i) {
        Buffer& b = buffers_[i];
        b.storage.assign(kBufferBytes, 0);
        b.hdr = WAVEHDR{};
        b.hdr.lpData = reinterpret_cast<LPSTR>(b.storage.data());
        b.hdr.dwBufferLength = static_cast<DWORD>(b.storage.size());
        b.consumed = false;
        if (waveInPrepareHeader(hwi_, &b.hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            ok = false;
            break;
        }
        b.prepared = true;
        if (waveInAddBuffer(hwi_, &b.hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            ok = false;
            break;
        }
    }
    if (!ok || waveInStart(hwi_) != MMSYSERR_NOERROR) {
        if (error) *error = FormatWinError(GetLastError(), L"启动录音失败");
        CloseDevice(false);
        onData_ = nullptr;
        onDataUser_ = nullptr;
        return false;
    }
    return true;
}

void CALLBACK PcmRecorder::WaveInProc(HWAVEIN /*hwi*/, UINT msg, DWORD_PTR instance, DWORD_PTR param1,
                                      DWORD_PTR /*param2*/) {
    if (msg != WIM_DATA) return;
    auto* self = reinterpret_cast<PcmRecorder*>(instance);
    if (self == nullptr || !self->lockInit_) return;
    self->OnBufferDone(reinterpret_cast<WAVEHDR*>(param1));
}

void PcmRecorder::SetDataCallback(DataCallback onData, void* user) {
    EnterCriticalSection(&lock_);
    onData_ = onData;
    onDataUser_ = user;
    LeaveCriticalSection(&lock_);
}

void PcmRecorder::OnBufferDone(WAVEHDR* hdr) {
    std::vector<unsigned char> chunk;
    DataCallback callback = nullptr;
    void* callbackUser = nullptr;
    EnterCriticalSection(&lock_);
    for (Buffer& b : buffers_) {
        if (&b.hdr != hdr) continue;
        if (!b.consumed) {
            b.consumed = true;
            const size_t bytes = std::min<size_t>(b.hdr.dwBytesRecorded, b.storage.size());
            if (bytes > 0) {
                chunk.assign(b.storage.begin(), b.storage.begin() + bytes);
                pcm_.insert(pcm_.end(), chunk.begin(), chunk.end());
                const size_t samples = bytes / 2;
                for (size_t i = 0; i < samples; ++i) {
                    const int16_t s = static_cast<int16_t>(chunk[i * 2] | (chunk[i * 2 + 1] << 8));
                    sampleSquaresAcc_ += static_cast<unsigned long long>(
                        static_cast<long long>(s) * static_cast<long long>(s));
                }
                sampleCount_ += samples;
                callback = onData_;
                callbackUser = onDataUser_;
            }
        }
        if (!stopping_ && hwi_ != nullptr) {
            b.hdr.dwFlags &= ~WHDR_DONE;
            b.hdr.dwBytesRecorded = 0;
            if (waveInAddBuffer(hwi_, &b.hdr, sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
                b.consumed = false;  // 缓冲已重新入队，下一轮 WIM_DATA 继续收集
            }
        }
        break;
    }
    // 回调在锁内调用：Stop()/Cancel() 会在锁内清掉 onData_，从而保证 Stop 返回后
    // 不会再有回调碰上层已经释放的对象。回调只做入队，不会阻塞。
    if (callback != nullptr && !chunk.empty()) callback(callbackUser, chunk.data(), chunk.size());
    LeaveCriticalSection(&lock_);
}

std::vector<unsigned char> PcmRecorder::Stop() {
    std::vector<unsigned char> out;
    if (hwi_ == nullptr) return out;
    CloseDevice(true);
    EnterCriticalSection(&lock_);
    out.swap(pcm_);
    onData_ = nullptr;
    onDataUser_ = nullptr;
    LeaveCriticalSection(&lock_);
    if ((out.size() & 1u) != 0) out.pop_back();
    return out;
}

void PcmRecorder::Cancel() {
    if (hwi_ != nullptr) CloseDevice(false);
    EnterCriticalSection(&lock_);
    onData_ = nullptr;
    onDataUser_ = nullptr;
    LeaveCriticalSection(&lock_);
}

size_t PcmRecorder::BytesRecorded() const {
    EnterCriticalSection(&lock_);
    const size_t total = pcm_.size();
    LeaveCriticalSection(&lock_);
    return total;
}

double PcmRecorder::RmsDbfs() const {
    EnterCriticalSection(&lock_);
    const unsigned long long squares = sampleSquaresAcc_;
    const size_t samples = sampleCount_;
    LeaveCriticalSection(&lock_);
    if (samples == 0) return -200.0;
    const double meanSquare =
        static_cast<double>(squares) / (static_cast<double>(samples) * 32768.0 * 32768.0);
    if (meanSquare <= 1e-18) return -200.0;
    return 10.0 * std::log10(meanSquare);
}

// ============================================================================
// 路径与 WAV
// ============================================================================

std::wstring DefaultDoubaoEnginePath() {
    wchar_t exePath[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::filesystem::path base;
    if (n > 0 && n < MAX_PATH) {
        base = std::filesystem::path(exePath).parent_path();
    }
    if (base.empty()) base = L".";

    // 候选位置（按优先级）：
    //   1. <exe 目录>\doubao-asr\ImeService.exe          （dist\MidKey.exe 发布布局）
    //   2. <exe 目录>\dist\doubao-asr\ImeService.exe      （exe 放在工程根目录时）
    //   3. 逐级向上（最多 5 层）的 doubao-asr / dist\doubao-asr（build\Release\MidKey.exe 等开发布局）
    const std::filesystem::path preferred = base / L"doubao-asr" / L"ImeService.exe";
    std::vector<std::filesystem::path> candidates;
    candidates.push_back(preferred);
    candidates.push_back(base / L"dist" / L"doubao-asr" / L"ImeService.exe");
    std::filesystem::path up = base;
    for (int i = 0; i < 5; ++i) {
        if (!up.has_parent_path() || up.parent_path() == up) break;
        up = up.parent_path();
        candidates.push_back(up / L"doubao-asr" / L"ImeService.exe");
        candidates.push_back(up / L"dist" / L"doubao-asr" / L"ImeService.exe");
    }
    for (const auto& candidate : candidates) {
        const DWORD attr = GetFileAttributesW(candidate.wstring().c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            return candidate.wstring();
        }
    }
    return preferred.wstring();
}

std::wstring MakeTempWavPath() {
    wchar_t dir[MAX_PATH] = {};
    const DWORD n = GetTempPathW(MAX_PATH, dir);
    std::wstring base = (n > 0 && n < MAX_PATH) ? std::wstring(dir) : (std::wstring(L".") + L"\\");
    static unsigned counter = 0;
    wchar_t name[96] = {};
    swprintf_s(name, L"midkey_voice_%lu_%lu_%u.wav", GetCurrentProcessId(), GetTickCount(),
               ++counter);
    return base + name;
}

bool WritePcmWav(const std::wstring& path, const std::vector<unsigned char>& pcm,
                 std::wstring* error) {
    const uint32_t dataSize = static_cast<uint32_t>(pcm.size());
    std::string header;
    header.reserve(44);
    header += "RIFF";
    PutLe32(header, 36 + dataSize);
    header += "WAVE";
    header += "fmt ";
    PutLe32(header, 16);
    PutLe16(header, 1);
    PutLe16(header, 1);
    PutLe32(header, 16000);
    PutLe32(header, 32000);
    PutLe16(header, 2);
    PutLe16(header, 16);
    header += "data";
    PutLe32(header, dataSize);

    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error) *error = FormatWinError(GetLastError(), L"无法创建临时音频文件");
        return false;
    }
    bool ok = true;
    DWORD written = 0;
    if (!WriteFile(file, header.data(), static_cast<DWORD>(header.size()), &written, nullptr) ||
        written != header.size()) {
        ok = false;
    }
    if (ok && !pcm.empty()) {
        DWORD left = dataSize;
        const unsigned char* p = pcm.data();
        while (left > 0) {
            DWORD chunk = 0;
            if (!WriteFile(file, p, left, &chunk, nullptr) || chunk == 0) {
                ok = false;
                break;
            }
            p += chunk;
            left -= chunk;
        }
    }
    const DWORD writeError = ok ? 0 : GetLastError();
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(path.c_str());
        if (error) *error = FormatWinError(writeError, L"写入临时音频文件失败");
        return false;
    }
    return true;
}

double PcmRmsDbfs(const std::vector<unsigned char>& pcm) {
    const size_t samples = pcm.size() / 2;
    if (samples == 0) return -200.0;
    double sum = 0.0;
    for (size_t i = 0; i < samples; ++i) {
        const int16_t s = static_cast<int16_t>(pcm[i * 2] | (pcm[i * 2 + 1] << 8));
        const double v = static_cast<double>(s) / 32768.0;
        sum += v * v;
    }
    const double rms = std::sqrt(sum / static_cast<double>(samples));
    if (rms <= 1e-9) return -200.0;
    return 20.0 * std::log10(rms);
}

// ============================================================================
// DoubaoAsr（文件识别 + 日志解析）
// ============================================================================

bool DoubaoAsr::IsAvailable(std::wstring* error) const {
    if (engineExe_.empty()) {
        if (error) *error = L"未配置豆包识别引擎路径";
        return false;
    }
    const DWORD attr = GetFileAttributesW(engineExe_.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        if (error) *error = L"找不到豆包识别引擎：" + engineExe_;
        return false;
    }
    return true;
}

std::wstring DoubaoAsr::ParseResultText(const std::string& outputUtf8) {
    // 1) 带 [result: ...] 的行：优先 finished: 1 的最终结果（可能有多条），
    //    没有 finished: 1 时退而取最后一条。
    std::wstring finished;
    std::wstring any;
    size_t pos = 0;
    const std::string_view out(outputUtf8);
    while (pos < out.size()) {
        const size_t end = LineEnd(out, pos);
        const std::string_view line = out.substr(pos, end - pos);
        pos = end + 1;
        if (line.find("real asr response") == std::string_view::npos) continue;
        std::wstring text = ExtractResultField(line);
        if (text.empty()) continue;
        any = text;
        if (IsFinishedLine(line)) finished = std::move(text);
    }
    if (!finished.empty()) return finished;
    if (!any.empty()) return any;

    // 2) 退路：`online result: ...` 里 is_interim:false 的最终结果。
    pos = 0;
    std::wstring onlineFinal;
    while (pos < out.size()) {
        const size_t end = LineEnd(out, pos);
        const std::string_view line = out.substr(pos, end - pos);
        pos = end + 1;
        if (line.find("online result:") == std::string_view::npos) continue;
        const std::vector<std::string_view> objects = ExtractResultObjects(line);
        for (const std::string_view obj : objects) {
            if (!ObjectIsFinal(obj)) continue;
            const std::wstring text = ObjectText(obj);
            if (!text.empty()) onlineFinal = text;
        }
    }
    return onlineFinal;
}

std::wstring DoubaoAsr::ParseInterimText(const std::string& lineUtf8) {
    return ParseOnlineLineText(std::string_view(lineUtf8));
}

std::wstring DoubaoAsr::RecognizeFile(const std::wstring& wavPath, unsigned timeoutMs,
                                      std::wstring* error,
                                      const std::atomic<bool>* cancel) const {
    if (error) error->clear();
    if (!IsAvailable(error)) return {};
    if (GetFileAttributesW(wavPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        if (error) *error = L"音频文件不存在：" + wavPath;
        return {};
    }

    const std::wstring engineDir = std::filesystem::path(engineExe_).parent_path().wstring();
    const std::wstring outPath = wavPath + L".log";

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hOut = CreateFileW(outPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hOut == INVALID_HANDLE_VALUE) {
        if (error) *error = FormatWinError(GetLastError(), L"无法创建识别日志文件");
        return {};
    }
    HANDLE hNul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hNul == INVALID_HANDLE_VALUE) hNul = hOut;

    std::wstring cmdLine = L"\"" + engineExe_ + L"\" --test-sami --wav \"" + wavPath + L"\"";
    std::vector<wchar_t> cmd(cmdLine.begin(), cmdLine.end());
    cmd.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = hNul;
    si.hStdOutput = hOut;
    si.hStdError = hOut;

    PROCESS_INFORMATION pi{};
    const std::wstring cmdDir = engineDir.empty() ? L"." : engineDir;
    const BOOL created = CreateProcessW(engineExe_.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, cmdDir.c_str(), &si, &pi);
    const DWORD createError = created ? 0 : GetLastError();
    CloseHandle(hOut);
    if (hNul != hOut && hNul != INVALID_HANDLE_VALUE) CloseHandle(hNul);
    if (!created) {
        DeleteFileW(outPath.c_str());
        if (error) *error = FormatWinError(createError, L"无法启动豆包识别引擎");
        return {};
    }
    CloseHandle(pi.hThread);

    const DWORD waitLimit = timeoutMs > 0 ? timeoutMs : INFINITE;
    const ULONGLONG startTick = GetTickCount64();
    bool timedOut = false;
    bool canceled = false;
    while (true) {
        const DWORD wait = WaitForSingleObject(pi.hProcess, 50);
        if (wait == WAIT_OBJECT_0) break;
        if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
            canceled = true;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 3000);
            break;
        }
        if (waitLimit != INFINITE && GetTickCount64() - startTick >= waitLimit) {
            timedOut = true;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 3000);
            break;
        }
    }
    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);

    const std::string log = ReadWholeFile(outPath, 8 * 1024 * 1024);
    DeleteFileW(outPath.c_str());

    if (canceled) {
        if (error) error->clear();
        return {};
    }
    if (timedOut) {
        if (error) *error = L"识别超时（" + std::to_wstring(timeoutMs / 1000) + L" 秒）";
        return {};
    }
    std::wstring text = ParseResultText(log);
    if (text.empty()) {
        if (error) {
            if (exitCode != 0) {
                *error = L"识别引擎异常退出（代码 " + std::to_wstring(exitCode) + L"）";
            } else {
                *error = L"没有识别出文字（网络不可用或没有检测到语音）";
            }
        }
        return {};
    }
    return text;
}

namespace {
std::atomic<unsigned> g_pipeCounter{0};
std::wstring MakePipeName() {
    wchar_t name[128] = {};
    swprintf_s(name, L"\\\\.\\pipe\\MidKeyAsr_%lu_%u", GetCurrentProcessId(),
               g_pipeCounter.fetch_add(1, std::memory_order_relaxed));
    return name;
}
}  // namespace

struct DoubaoStream::Impl {
    DoubaoStream* self = nullptr;
    std::wstring engineExe;
    std::wstring pipeName;
    HANDLE pipe = INVALID_HANDLE_VALUE;
    HANDLE stdoutRead = INVALID_HANDLE_VALUE;
    HANDLE process = nullptr;
    std::thread writerThread;
    std::thread readerThread;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::vector<unsigned char>> queue;
    bool inputClosed = false;
    bool aborted = false;
    std::wstring finalText;
    std::wstring lastInterim;
    std::wstring stablePrefix;
    std::wstring engineError;
    std::atomic<bool> engineExited{false};  // 引擎输出 EOF（会话结束）
    std::atomic<bool> sessionFinished{false};  // 引擎给出 [finished: 1]（本轮会话结束）

    void WriterLoop() {
        const HANDLE ph = pipe;
        if (ph == INVALID_HANDLE_VALUE || cancelEvent == nullptr) return;
        if (!ConnectPipe(ph)) return;

        auto writeAll = [&](const unsigned char* data, size_t size) -> bool {
            while (size > 0) {
                DWORD written = 0;
                const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size, 1u << 20));
                if (!WriteAllCancellable(ph, data, chunk, written) || written == 0) return false;
                data += written;
                size -= written;
            }
            return true;
        };

        const std::string header = BuildStreamingWavHeader();
        if (!writeAll(reinterpret_cast<const unsigned char*>(header.data()), header.size())) {
            return;
        }
        std::string chunk;
        while (true) {
            chunk.clear();
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait(lock, [this]() { return !queue.empty() || inputClosed || aborted; });
                if (aborted) return;
                if (!queue.empty()) {
                    size_t total = 0;
                    for (const auto& part : queue) total += part.size();
                    chunk.reserve(total);
                    for (const auto& part : queue) chunk.append(part.begin(), part.end());
                    queue.clear();
                } else if (inputClosed) {
                    break;
                }
            }
            if (!chunk.empty()) {
                if (!writeAll(reinterpret_cast<const unsigned char*>(chunk.data()), chunk.size())) {
                    return;
                }
            }
        }
        // 等所有数据都写完后关闭写端（DisconnectNamedPipe），引擎读端得到 EOF 才会收尾。
        DisconnectNamedPipe(ph);
    }

    // 以重叠 I/O 方式等待管道：取消（Cancel 置位 cancelEvent）时立刻醒来，
    // 不会因为引擎没连上管道而永久卡在 ConnectNamedPipe 里。
    bool ConnectPipe(HANDLE ph) {
        OVERLAPPED ov{};
        ov.hEvent = cancelEvent;
        BOOL ok = ConnectNamedPipe(ph, &ov);
        if (!ok) {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) return true;
            if (err != ERROR_IO_PENDING) return false;
            const HANDLE handles[2] = {cancelEvent, cancelEvent};
            (void)handles;
            // 引擎连接成功时 ov.hEvent 会收到信号；取消时 cancelEvent 也会收到信号。
            // 两个事件是同一个，所以醒来后用 GetOverlappedResult 的结果区分。
            const DWORD wait = WaitForSingleObject(cancelEvent, INFINITE);
            (void)wait;
            DWORD transferred = 0;
            const BOOL done = GetOverlappedResult(ph, &ov, &transferred, FALSE);
            if (!done) {
                CancelIoEx(ph, &ov);
                DWORD ignored = 0;
                GetOverlappedResult(ph, &ov, &ignored, TRUE);
                return false;
            }
            if (IsAborted()) return false;
            return true;
        }
        return true;
    }

    bool IsAborted() {
        std::lock_guard<std::mutex> lock(mutex);
        return aborted;
    }

    bool WriteAllCancellable(HANDLE ph, const unsigned char* data, DWORD size, DWORD& written) {
        written = 0;
        OVERLAPPED ov{};
        ov.hEvent = cancelEvent;
        BOOL ok = WriteFile(ph, data, size, &written, &ov);
        if (!ok) {
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                WaitForSingleObject(cancelEvent, INFINITE);
                if (IsAborted()) {
                    CancelIoEx(ph, &ov);
                    DWORD ignored = 0;
                    GetOverlappedResult(ph, &ov, &ignored, TRUE);
                    written = 0;
                    return false;
                }
                ok = GetOverlappedResult(ph, &ov, &written, FALSE);
            } else {
                ok = FALSE;
            }
        }
        return ok != FALSE;
    }

    // 手动重置事件：Cancel() 置位后所有等待立即返回；Start/Cancel 重置前必须没有在途 I/O。
    HANDLE cancelEvent = nullptr;
    bool asyncPipe = false;

    void ReaderLoop() {
        const HANDLE out = stdoutRead;
        if (out == INVALID_HANDLE_VALUE) return;
        std::string pending;
        char buffer[4096];
        while (true) {
            DWORD read = 0;
            const BOOL ok = ReadFile(out, buffer, sizeof(buffer), &read, nullptr);
            if (!ok || read == 0) break;
            pending.append(buffer, read);
            size_t pos = 0;
            while (true) {
                const size_t nl = pending.find('\n', pos);
                if (nl == std::string::npos) break;
                std::string line = pending.substr(pos, nl - pos);
                pos = nl + 1;
                if (!line.empty() && line.back() == '\r') line.pop_back();
                HandleEngineLine(line);
            }
            if (pos > 0) pending.erase(0, pos);
        }
        if (!pending.empty()) HandleEngineLine(pending);
        engineExited.store(true, std::memory_order_release);
    }

    void Emit(const std::wstring& text) {
        DoubaoStream* owner = self;
        if (owner == nullptr) return;
        DoubaoStream::InterimCallback cb = nullptr;
        void* user = nullptr;
        {
            std::lock_guard<std::mutex> lock(owner->callbackMutex_);
            cb = owner->onInterim_;
            user = owner->onInterimUser_;
        }
        if (cb != nullptr) cb(user, text);
    }

    void EmitSnapshot(const StreamSnapshot& snapshot) {
        DoubaoStream* owner = self;
        if (owner == nullptr) return;
        DoubaoStream::SnapshotCallback cb = nullptr;
        void* user = nullptr;
        {
            std::lock_guard<std::mutex> lock(owner->callbackMutex_);
            cb = owner->onSnapshot_;
            user = owner->onSnapshotUser_;
        }
        if (cb != nullptr) cb(user, snapshot);
    }

    void HandleEngineLine(const std::string& line) {
        if (line.find("online result:") != std::string::npos) {
            const std::string_view view(line);
            const size_t marker = view.find("online result:");
            const std::string_view json = view.substr(marker + 14);
            StreamSnapshot snapshot;
            std::wstring full, stable, live;
            bool changed = false;
            bool haveSnapshot = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (BuildOnlineSnapshot(json, stablePrefix, &full, &stable, &live)) {
                    haveSnapshot = true;
                    if (full != lastInterim) {
                        lastInterim = full;
                        changed = true;
                    }
                }
            }
            if (haveSnapshot) {
                snapshot.fullText = std::move(full);
                snapshot.stableText = std::move(stable);
                snapshot.liveText = std::move(live);
                if (changed) Emit(snapshot.fullText);
                EmitSnapshot(snapshot);
            }
            return;
        }
        if (line.find("real asr response") != std::string::npos && IsFinishedLine(line)) {
            const std::wstring text = ExtractResultField(line);
            if (text.empty()) return;
            sessionFinished.store(true, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(mutex);
                finalText = text;
            }
            Emit(text);
            StreamSnapshot snapshot;
            snapshot.fullText = text;
            snapshot.stableText = text;
            EmitSnapshot(snapshot);
        }
    }

    void ResetHandles() {
        pipe = INVALID_HANDLE_VALUE;
        stdoutRead = INVALID_HANDLE_VALUE;
        process = nullptr;
    }
};

DoubaoStream::DoubaoStream() : impl_(std::make_unique<Impl>()) {}

DoubaoStream::~DoubaoStream() { Cancel(); }

void DoubaoStream::SetInterimCallback(InterimCallback onInterim, void* user) {
    std::lock_guard<std::mutex> lock(callbackMutex_);
    onInterim_ = onInterim;
    onInterimUser_ = user;
}

void DoubaoStream::SetSnapshotCallback(SnapshotCallback onSnapshot, void* user) {
    std::lock_guard<std::mutex> lock(callbackMutex_);
    onSnapshot_ = onSnapshot;
    onSnapshotUser_ = user;
}

bool DoubaoStream::ParseOnlineSnapshot(const std::string& lineUtf8, std::wstring& stablePrefix,
                                       StreamSnapshot* out) {
    const std::string_view view(lineUtf8);
    size_t jsonPos = view.find("online result:");
    if (jsonPos == std::string_view::npos) return false;
    jsonPos += 14;
    std::wstring full, stable, live;
    const bool ok = BuildOnlineSnapshot(view.substr(jsonPos), stablePrefix, &full, &stable, &live);
    if (ok && out != nullptr) {
        out->fullText = std::move(full);
        out->stableText = std::move(stable);
        out->liveText = std::move(live);
    }
    return ok;
}

bool DoubaoStream::Start(const std::wstring& engineExe, InterimCallback onInterim, void* user,
                         std::wstring* error) {
    Cancel();
    Impl& s = *impl_;
    s.self = this;
    s.engineExe = engineExe;
    {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        onInterim_ = onInterim;
        onInterimUser_ = user;
    }

    {
        DoubaoAsr probe;
        probe.SetEngineExe(engineExe);
        std::wstring engineError;
        if (!probe.IsAvailable(&engineError)) {
            if (error) *error = engineError;
            return false;
        }
    }

    s.pipeName = MakePipeName();
    s.pipe = CreateNamedPipeW(s.pipeName.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED,
                              PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 0,
                              0, nullptr);
    if (s.pipe == INVALID_HANDLE_VALUE) {
        if (error) *error = FormatWinError(GetLastError(), L"无法创建识别数据管道");
        s.ResetHandles();
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE stdoutRead = nullptr;
    HANDLE stdoutWrite = nullptr;
    if (!CreatePipe(&stdoutRead, &stdoutWrite, &sa, 0)) {
        const DWORD code = GetLastError();
        CloseHandle(s.pipe);
        s.ResetHandles();
        if (error) *error = FormatWinError(code, L"无法创建识别输出管道");
        return false;
    }
    SetHandleInformation(stdoutRead, HANDLE_FLAG_INHERIT, 0);

    const std::wstring engineDir = std::filesystem::path(engineExe).parent_path().wstring();
    std::wstring cmdLine =
        L"\"" + engineExe + L"\" --test-sami --wav \"" + s.pipeName + L"\"";
    std::vector<wchar_t> cmd(cmdLine.begin(), cmdLine.end());
    cmd.push_back(L'\0');

    HANDLE hNul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = hNul != INVALID_HANDLE_VALUE ? hNul : stdoutWrite;
    si.hStdOutput = stdoutWrite;
    si.hStdError = stdoutWrite;

    PROCESS_INFORMATION pi{};
    const std::wstring cmdDir = engineDir.empty() ? L"." : engineDir;
    const BOOL created = CreateProcessW(engineExe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, cmdDir.c_str(), &si, &pi);
    const DWORD createError = created ? 0 : GetLastError();
    CloseHandle(stdoutWrite);
    if (hNul != INVALID_HANDLE_VALUE) CloseHandle(hNul);
    if (!created) {
        CloseHandle(stdoutRead);
        CloseHandle(s.pipe);
        s.ResetHandles();
        if (error) *error = FormatWinError(createError, L"无法启动豆包识别引擎");
        return false;
    }
    CloseHandle(pi.hThread);
    s.process = pi.hProcess;
    s.stdoutRead = stdoutRead;
    s.cancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (s.cancelEvent == nullptr) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 3000);
        CloseHandle(pi.hProcess);
        CloseHandle(stdoutRead);
        CloseHandle(s.pipe);
        s.ResetHandles();
        if (error) *error = L"无法创建管道事件";
        return false;
    }
    s.asyncPipe = true;

    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.queue.clear();
        s.inputClosed = false;
        s.aborted = false;
        s.finalText.clear();
        s.lastInterim.clear();
        s.stablePrefix.clear();
        s.engineError.clear();
        s.engineExited.store(false, std::memory_order_release);
        s.sessionFinished.store(false, std::memory_order_release);
    }
    Impl* impl = impl_.get();
    s.readerThread = std::thread([impl]() { impl->ReaderLoop(); });
    s.writerThread = std::thread([impl]() { impl->WriterLoop(); });
    return true;
}

void DoubaoStream::Feed(const unsigned char* pcm, size_t bytes) {
    if (pcm == nullptr || bytes == 0) return;
    Impl& s = *impl_;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.inputClosed || s.aborted) return;
        s.queue.emplace_back(pcm, pcm + bytes);
    }
    s.cv.notify_all();
}

std::wstring DoubaoStream::Finish(unsigned timeoutMs, std::wstring* error,
                                  const std::atomic<bool>* cancel, bool* canceled) {
    Impl& s = *impl_;
    if (canceled) *canceled = false;
    if (error) error->clear();
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.inputClosed = true;
    }
    s.cv.notify_all();
    const ULONGLONG startTick = GetTickCount64();
    bool timedOut = false;
    bool wasCanceled = false;
    if (s.writerThread.joinable()) s.writerThread.join();
    if (s.process != nullptr) {
        while (true) {
            const DWORD wait = WaitForSingleObject(s.process, 50);
            if (wait == WAIT_OBJECT_0) break;
            if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
                wasCanceled = true;
                if (s.cancelEvent != nullptr) SetEvent(s.cancelEvent);
                TerminateProcess(s.process, 1);
                WaitForSingleObject(s.process, 3000);
                break;
            }
            if (timeoutMs != 0 && GetTickCount64() - startTick >= timeoutMs) {
                timedOut = true;
                if (s.cancelEvent != nullptr) SetEvent(s.cancelEvent);
                TerminateProcess(s.process, 1);
                WaitForSingleObject(s.process, 3000);
                break;
            }
        }
        CloseHandle(s.process);
        s.process = nullptr;
    }
    if (s.readerThread.joinable()) s.readerThread.join();
    if (s.stdoutRead != INVALID_HANDLE_VALUE) {
        CloseHandle(s.stdoutRead);
        s.stdoutRead = INVALID_HANDLE_VALUE;
    }
    if (s.pipe != INVALID_HANDLE_VALUE) {
        CloseHandle(s.pipe);
        s.pipe = INVALID_HANDLE_VALUE;
    }
    if (s.cancelEvent != nullptr) {
        CloseHandle(s.cancelEvent);
        s.cancelEvent = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        onInterim_ = nullptr;
        onInterimUser_ = nullptr;
        onSnapshot_ = nullptr;
        onSnapshotUser_ = nullptr;
    }

    std::wstring result;
    std::wstring interim;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        result = s.finalText;
        interim = s.lastInterim;
    }
    if (wasCanceled) {
        if (canceled) *canceled = true;
        return {};
    }
    if (result.empty()) result = interim;
    if (result.empty()) {
        if (error) {
            if (timedOut) {
                *error = L"识别超时（" + std::to_wstring(timeoutMs / 1000) + L" 秒）";
            } else {
                *error = L"没有识别出文字（网络不可用或没有检测到语音）";
            }
        }
        return {};
    }
    return result;
}

bool DoubaoStream::EngineExited() const {
    return impl_->engineExited.load(std::memory_order_acquire);
}

bool DoubaoStream::SessionFinished() const {
    return impl_->sessionFinished.load(std::memory_order_acquire);
}

void DoubaoStream::Cancel() {
    Impl& s = *impl_;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.aborted = true;
        s.inputClosed = true;
    }
    if (s.cancelEvent != nullptr) SetEvent(s.cancelEvent);
    s.cv.notify_all();
    if (s.process != nullptr) {
        TerminateProcess(s.process, 1);
        WaitForSingleObject(s.process, 3000);
        CloseHandle(s.process);
        s.process = nullptr;
    }
    // 写线程的异步 I/O 事件就是 cancelEvent：先等写线程退出，再关事件。
    if (s.writerThread.joinable()) s.writerThread.join();
    if (s.cancelEvent != nullptr) {
        CloseHandle(s.cancelEvent);
        s.cancelEvent = nullptr;
    }
    if (s.readerThread.joinable()) {
        if (s.stdoutRead != INVALID_HANDLE_VALUE) {
            // 引擎已被终止，stdout 写端随之关闭，读线程的 ReadFile 会自然返回。
            // 用 CancelSynchronousIo 兜底，避免极端情况下 read 卡住。
            CancelSynchronousIo(s.readerThread.native_handle());
        }
        s.readerThread.join();
    }
    if (s.stdoutRead != INVALID_HANDLE_VALUE) {
        CloseHandle(s.stdoutRead);
        s.stdoutRead = INVALID_HANDLE_VALUE;
    }
    if (s.pipe != INVALID_HANDLE_VALUE) {
        DisconnectNamedPipe(s.pipe);
        CloseHandle(s.pipe);
        s.pipe = INVALID_HANDLE_VALUE;
    }
    {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        onInterim_ = nullptr;
        onInterimUser_ = nullptr;
        onSnapshot_ = nullptr;
        onSnapshotUser_ = nullptr;
    }
}

}  // namespace midkey
