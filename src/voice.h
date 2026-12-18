#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>

namespace midkey {

// 列表里可选的录音输入设备。
struct MicDeviceInfo {
    unsigned index = 0;  // waveIn 设备号，作为设备标识存盘（设备名相同则按名匹配）
    std::wstring name;
};

// 枚举系统里的录音设备（不含 "Microsoft Sound Mapper"）。
std::vector<MicDeviceInfo> ListMicDevices();

// 按设备名找 waveIn 设备号；空名或找不到时返回 WAVE_MAPPER（系统默认设备）。
unsigned ResolveMicDeviceIndex(const std::wstring& deviceName);

// ---------------------------------------------------------------------------
// 流式录音器：waveIn 采集 16 kHz / 单声道 / 16 bit PCM（豆包 SAMI 引擎的输入格式）。
// 采集到的 PCM 通过回调交给上层实时送给识别引擎，不需要等录完才识别。
// ---------------------------------------------------------------------------
class PcmRecorder {
public:
    using DataCallback = void (*)(void* user, const unsigned char* pcm, size_t bytes);

    PcmRecorder();
    ~PcmRecorder();
    PcmRecorder(const PcmRecorder&) = delete;
    PcmRecorder& operator=(const PcmRecorder&) = delete;

    // deviceIndex：WAVE_MAPPER(-1) 表示系统默认设备。回调在录音线程里被调用。
    bool Start(unsigned deviceIndex, DataCallback onData, void* user, std::wstring* error = nullptr);
    // 录音期间补设数据回调（在 Start 之前或之后设置都可以）。
    void SetDataCallback(DataCallback onData, void* user);

    // 停止录音，返回从开始到停止采集到的全部 PCM。
    std::vector<unsigned char> Stop();

    void Cancel();
    bool IsRecording() const { return hwi_ != nullptr; }
    size_t BytesRecorded() const;
    double RmsDbfs() const;  // 当前整段录音的 RMS 电平

private:
    struct Buffer {
        WAVEHDR hdr{};
        std::vector<unsigned char> storage;
        bool prepared = false;
        bool consumed = false;
    };

    static void CALLBACK WaveInProc(HWAVEIN hwi, UINT msg, DWORD_PTR instance,
                                    DWORD_PTR param1, DWORD_PTR param2);
    void OnBufferDone(WAVEHDR* hdr);
    void CloseDevice(bool keepData);

    static constexpr size_t kBufferCount = 4;
    static constexpr size_t kBufferBytes = 3200;  // 100 ms @ 16 kHz mono 16 bit

    HWAVEIN hwi_ = nullptr;
    Buffer buffers_[kBufferCount];
    mutable CRITICAL_SECTION lock_{};
    bool lockInit_ = false;
    bool stopping_ = false;
    unsigned long long sampleSquaresAcc_ = 0;
    size_t sampleCount_ = 0;
    DataCallback onData_ = nullptr;
    void* onDataUser_ = nullptr;
    std::vector<unsigned char> pcm_;
};

// ---------------------------------------------------------------------------
// 路径 / WAV 工具
// ---------------------------------------------------------------------------

// 默认引擎位置：<MidKey.exe 所在目录>\doubao-asr\ImeService.exe
std::wstring DefaultDoubaoEnginePath();
std::wstring MakeTempWavPath();

// 把 16 kHz / 单声道 / 16 bit PCM 写成标准 44 字节头的 RIFF WAV 文件。
bool WritePcmWav(const std::wstring& path, const std::vector<unsigned char>& pcm,
                 std::wstring* error = nullptr);

double PcmRmsDbfs(const std::vector<unsigned char>& pcm);

// ---------------------------------------------------------------------------
// 豆包 ASR 客户端：调用补丁版 ImeService.exe 的 --test-sami 入口，
// 即豆包输入法自己的 SAMI Core 云端实时流式识别 + 二次矫正。
// 引擎按「WAV 头 + 16k PCM」读取，--wav 可以给命名管道，于是边录边送、边出中间结果。
// ---------------------------------------------------------------------------
class DoubaoAsr {
public:
    void SetEngineExe(std::wstring path) { engineExe_ = std::move(path); }
    const std::wstring& EngineExe() const { return engineExe_; }

    bool IsAvailable(std::wstring* error = nullptr) const;

    // 识别已成文件的 WAV（整段一次送入）。cancel 非空时每 50ms 检查一次，置位则终止子进程。
    std::wstring RecognizeFile(const std::wstring& wavPath, unsigned timeoutMs,
                               std::wstring* error = nullptr,
                               const std::atomic<bool>* cancel = nullptr) const;

    // 从 ImeService.exe --test-sami 的 stdout 日志（UTF-8）里提取最终识别文本。
    // 优先取最后一次 [finished: 1][result: ...]；否则取 online result 中的最终文本。
    static std::wstring ParseResultText(const std::string& outputUtf8);

    // 从一行 online result JSON 里取当前展示文本：优先 is_interim:false（矫正后的最终结果），
    // 其次最后一条中间结果（实时流式字幕）。
    static std::wstring ParseInterimText(const std::string& lineUtf8);

private:
    std::wstring engineExe_;
};

// ---------------------------------------------------------------------------
// 流式识别：录音的同时把 PCM 通过命名管道实时喂给豆包 SAMI 引擎，
// 并实时读取引擎 stdout 里的中间结果/矫正结果（通过回调通知），
// 停止喂送后等待引擎给出 [finished: 1] 的最终矫正文本。
//
// 豆包引擎的校正机制（实测）：
//   - 引擎按 VAD 把连续语音切成若干段（每段有自己的 start_time/end_time）；
//   - 说话过程中每帧 `online result` 的 results[0] 是「到目前为止的累计文本」
//     （带标点，最新的一句仍会被后续帧改写）；
//   - 每一段停顿后，引擎对该段做一次「非流式二次矫正」，在 results[1..] 里给出
//     `stream_asr_finish:true` + `extra.nonstream_result:true` 的带标点文本；
//     更长的停顿/结束时会给出 `is_interim:false` + `is_vad_finished:true` 的最终文本；
//   - 校正只作用于「当前未定稿的段 / 最近前缀」，一旦某段出了稳定结果就不会再被
//     后面的帧改写（即便流结束时引擎给出的整段 finished:1 文本也只是把各段拼在一起）。
// 因此上层把文本拆成「stableText（已定稿前缀，不再变） + liveText（当前还在变的尾部）」，
// 实时转录窗口只替换 liveText 尾部，用户改过的前缀不会被自动校正覆盖。
// ---------------------------------------------------------------------------
struct StreamSnapshot {
    std::wstring fullText;    // 当前累计显示文本（results[0]，带标点）
    std::wstring stableText;  // 已定稿的完整前缀（跨帧累计，不再被引擎改写）
    std::wstring liveText;    // stableText 之后仍在实时变化的尾部
};

class DoubaoStream {
public:
    // 回调在工作线程里被调用：text 是当前应展示的实时文本（中途可能是中间结果，
    // 后面会被引擎的矫正结果覆盖）。回调返回前不应阻塞。
    using InterimCallback = void (*)(void* user, const std::wstring& text);
    // 结构化快照回调：区分已定稿前缀 stableText 与未定稿尾部 liveText，
    // 供实时转录窗口 / H5 字幕页只改尾部、不覆盖用户编辑。
    using SnapshotCallback = void (*)(void* user, const StreamSnapshot& snapshot);

    DoubaoStream();
    ~DoubaoStream();
    DoubaoStream(const DoubaoStream&) = delete;
    DoubaoStream& operator=(const DoubaoStream&) = delete;

    // 启动引擎进程（--test-sami --wav \\.\pipe\...）。
    bool Start(const std::wstring& engineExe, InterimCallback onInterim, void* user,
               std::wstring* error = nullptr);
    // 补设/更换实时结果回调（线程安全，随时可设）。
    void SetInterimCallback(InterimCallback onInterim, void* user);
    void SetSnapshotCallback(SnapshotCallback onSnapshot, void* user);

    // 解析一行 online result 日志（UTF-8）。stablePrefix 是跨帧累计的已定稿前缀，
    // 函数会根据本帧的最终标记更新它并填充 snapshot。解析失败返回 false。
    static bool ParseOnlineSnapshot(const std::string& lineUtf8, std::wstring& stablePrefix,
                                    StreamSnapshot* out);

    // 录音线程回调：把采集到的 PCM（16k/mono/16bit）放进发送队列，不阻塞。
    void Feed(const unsigned char* pcm, size_t bytes);

    // 结束输入并等待引擎给出最终矫正结果。cancel 置位时中止（此时 canceled=true，返回空）。
    // 超时返回空并设置 error。
    std::wstring Finish(unsigned timeoutMs, std::wstring* error = nullptr,
                        const std::atomic<bool>* cancel = nullptr, bool* canceled = nullptr);

    // 立即中止并清理（用于录音过程中取消）。
    void Cancel();

    // 引擎进程/输出是否已结束（stdout 读到 EOF）。连续监听期间用来发现云端会话被
    // 对端结束，及时收尾并自动开下一个会话续听。
    bool EngineExited() const;

    // 引擎是否给出了会话结束标记（real asr response 的 [finished: 1]）。
    // 连续监听中收到它说明本轮会话结束，应收尾并自动开下一个会话。
    bool SessionFinished() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::mutex callbackMutex_;
    InterimCallback onInterim_ = nullptr;
    void* onInterimUser_ = nullptr;
    SnapshotCallback onSnapshot_ = nullptr;
    void* onSnapshotUser_ = nullptr;
};

}  // namespace midkey
