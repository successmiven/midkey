# 语音宏与豆包 SAMI 流式识别

「语音识别与自动键盘输入」（MidKey）的语音宏直接使用**豆包输入法自带的 SAMI Core 流式识别引擎**（`ImeService.exe --test-sami`），
不引入 Whisper 或任何自研 ASR。按住语音宏的热键说话，录音通过命名管道实时喂给引擎，
一边识别一边在屏幕右上角显示中间结果，松开后等待引擎的最终矫正文本并键入目标窗口。

除了按住说话，语音宏还支持 **连续监听**（「开始监听」按钮，不用按热键，单个会话最长 5 分钟后
自动重启引擎续听）、**实时转录窗口**（多行编辑框，识别实时追加、可在前部手动修正不被覆盖，
标题显示字数与速度）、**输出到 H5 字幕页**（本地 HTTP `127.0.0.1:<port>`，透明字幕页，每段最多
20 字，可选 **Ollama 双语翻译**）、**识别记录**（本地 SQLite，每分钟一条，可导出 TXT / JSON）。

## 1. 引擎来源与提取

- 豆包输入法安装目录里的 `ImeService.exe` 静态链接了 SAMI Core（构建号 `win_14.92.1-alpha.10-oinput`），
  正常模式下它作为输入法后台服务运行；命令行参数 `--test-sami --wav <文件|命名管道>` 会走同一套
  SAMI 在线识别 + 流式上传 + 二次矫正逻辑，把识别日志写到 stdout（UTF-8）。
- 提取出来放到 `dist\doubao-asr\`，运行时需要 10 个文件（约 60 MB）：
  `ImeService.exe`、`sscronet.dll`、`ui.dll`、`parfait.dll`、`rpc.dll`、`onnxruntime.dll`、
  `applogrs.dll`、`audioeffect-mt.dll`、`oime-config.dll`、`Dbghelp.dll`。整套放在 `MidKey.exe`
  同级的 `doubao-asr\` 下，MidKey 默认从这里启动引擎（`voice.engineExe` 可覆盖）。

### 对 ImeService.exe 的补丁

原始 `ImeService.exe` 的 `--test-sami` 模式不适合被外部程序直接驱动，做了 4 处二进制补丁：

| 补丁 | 作用 |
|---|---|
| `did` 真值 | 把写死的设备/实例标识换成可用值，引擎才能正常建连并返回结果 |
| `print_chinese` | 让识别结果按中文原文输出到日志，而不是只打印拼音/占位 |
| 喂送间隔 40 ms → 10 ms | 文件模式原来每块 PCM 之间固定 sleep 40 ms，识别速度被拖慢；改 10 ms 后整段识别明显提速 |
| 流式管道输入 | `--wav` 指向命名管道时，按「44 字节 RIFF 头 + 16k PCM」边写边读，直到写端关闭 |

> 补丁版随 Release 一起分发（`doubao-asr\ImeService.exe`，23 MB，已与原始文件核对过补丁位置）。

## 2. 流式协议（MidKey ↔ 引擎）

```
MidKey.exe                                     ImeService.exe --test-sami --wav \\.\pipe\MidKeyAsr_<pid>_<n>
   │  CreateNamedPipeW(PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED)        │
   │  CreateProcessW(..., stdout/stderr = 匿名管道)                         │
   │  写 44 字节 WAV 头（RIFF size / data size 均为 0xFFFFFFFF）            │
   │──────────── 16k/mono/16bit PCM（100 ms 一块，边录边写） ─────────────▶│
   │                                                                        │
   │◀────────── stdout 日志（逐行） ─────────────────────────────────────────│
   │   online result: {... "results":[{"is_interim":true,"text":"你好，这"}...]}
   │   online result: {... "results":[{"is_interim":false,"text":"..."}]...}   ← 矫正
   │   [Asr Processor] real asr response[...][type: online][finished: 1][result: 你好，这是一段语音识别测试。]
   │                                                                        │
   │  松开热键 → DisconnectNamedPipe（引擎读到 EOF）                         │
   │◀────────── [finished: 1] 最终矫正文本 ─────────────────────────────────–│
```

- **命名管道**：`\\.\pipe\MidKeyAsr_<pid>_<counter>`，`PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS`。
  用 `FILE_FLAG_OVERLAPPED` + 一个 `cancelEvent`，`ConnectNamedPipe` / `WriteFile` 可被取消立即唤醒，
  不会卡死在引擎没连上的管道路径上。
- **WAV 头**：`RIFF` + `size=0xFFFFFFFF`、`WAVEfmt `（PCM、1 声道、16000 Hz、16 bit）+ `data` + `size=0xFFFFFFFF`。
  引擎按流读 PCM，直到管道写端关闭才认为 EOF 并收尾。
- **录音**：`PcmRecorder`（`waveInOpen` + `CALLBACK_FUNCTION`，4 个 3200 字节缓冲 = 100 ms 环形）采集
  `16 kHz / 单声道 / 16 bit` PCM。`WIM_DATA` 回调里把数据入队给 `DoubaoStream::Feed`，同时保留整段 PCM
  用于停止时的长度/静音判断。
- **实时字幕**：引擎每返回一条 `online result`，`DoubaoStream` 解析出当前文本回调给 UI，右上角
  HUD 小窗刷新（`WS_POPUP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED`，屏幕工作区右上角，
  不抢焦点、鼠标穿透）。录音中是「正在听…」+ 实时中间结果；松开后是「正在识别…」+ 等待最终矫正。
- **二次矫正（实测机制）**：真实引擎是「一个会话一直累积输出」——每帧 `results[0].text` 是从
  会话开始到当前的完整累计文本；每段停顿后引擎会对**当前未定稿的段 / 最近前缀**做一次非流式
  二次矫正，在 `results[1..]` 里给出 `stream_asr_finish:true` + `extra.nonstream_result:true` 的
  带标点文本（可能改写同音字、补句号/规范空格）。`is_interim:false` / `is_vad_finished:true` 是
  整段最终结果。**没有固定的字数窗口**：矫正只作用于尚未定稿的尾部，一旦某段出了稳定结果
  （已定稿前缀）就不会再被后续帧改写；流结束时 `[finished: 1]` 只是各段的拼接（个别 VAD 在
  句子中间切段的场景下，最终行可能只带后半句，MidKey 用本轮实时累计文本做后缀校验兜底）。
  因此 MidKey 把文本拆成 `stableText`（已定稿前缀，不再变）+ `liveText`（还在变的尾部），
  实时转录窗口/H5 只替换尾部，用户在前面手动改过的内容不会被引擎自动校正覆盖。
- **最终结果**：停录关管道（EOF）后引擎输出 `[finished: 1]` 完整文本并退出；`doubao-asr`
  的最终结果是 `[finished: 1]` 优先，没有则回退到最后一条中间结果。

## 3. 日志解析规则（`src/voice.cpp`）

- `online result:` 行：在行内找 `"results":[`，取第一个对象；`is_interim:false` 的对象优先，
  否则取第一个 `text` 非空的对象。`text` 走标准 JSON 转义解码（含 `\uXXXX` 代理对）。
- `real asr response` 行且含 `[finished: 1]`：取 `[result: ` 之后到行尾最后一个 `]` 之间的文本，
  作为最终结果并保存；同时也会通过回调发一次（如果和当前实时文本不同）。
- 同一文本不重复回调（`lastInterim` 去重）。
- 取消/超时：`Finish` 每 50 ms 检查 `cancel` 标志和超时；取消时 `TerminateProcess` 并返回
  `canceled=true`；超时置 `error`。`Cancel()` 供录音中按 Esc 时立即中止并清理。

## 4. 语音宏数据模型

`settings.json` 里宏分为两类（`MacroKind::Text` / `MacroKind::Voice`）：

```json
{
  "name": "语音一",
  "kind": "voice",
  "text": "",
  "voiceHotkey": {"modifiers": 3, "key": 32, "rightAlt": false},
  "micDevice": "麦克风 (Logitech BRIO)",
  "maxRecordSeconds": 20
}
```

- `voiceHotkey.modifiers` 与文本触发键同一套位掩码：`1`=Ctrl、`2`=Alt、`4`=Shift；`key` 是虚拟键码
  （`32` = 空格，`120` = F9…）。`rightAlt` 为 `true` 时表示只用**右 Alt**（界面显示为「右 Alt」）。
- `micDevice`：录音设备名（与 `waveInGetDevCapsW` 的 `szPname` 匹配；空串 = 系统默认麦克风
  `WAVE_MAPPER`）。存档里的设备当前不存在时界面下拉会显示「名称（当前不可用）」，录制时回退系统默认。
- 没有录音时长限制（旧字段 `maxRecordSeconds` 仅为兼容旧配置保留，1–120 校验仍在，但界面不显示、
  录音也不会超时结束）。
- 旧配置没有 `kind` 字段的宏按 `text` 加载；旧版全局 `voice.hotkey/modelPath/...` 字段直接忽略。

全局配置：

```json
"voice": {"enabled": true, "engineExe": "", "showHud": true},
"h5": {"enabled": false, "port": 8765, "translate": false,
       "ollamaUrl": "http://127.0.0.1:11434", "ollamaModel": "hy-mt3:1.8b-q8_0", "ollamaKey": ""}
```

`engineExe` 为空时使用 `<MidKey.exe 目录>\doubao-asr\ImeService.exe`。`voice.showHud` 控制录音/
监听期间屏幕右上角的实时字幕小窗是否显示。`h5.enabled` 开启本地 H5 字幕页（只监听
`127.0.0.1:h5Port`）；`h5.translate` 开启 Ollama 翻译；`h5.ollamaKey` 可选，非空时请求带
`Authorization: Bearer <key>`（本机 Ollama 不需要）。

### 校验规则（`core.cpp`）

- 语音热键必须带修饰键（Ctrl/Alt/Shift 至少一个），主键不能是修饰键；`rightAlt` 仅在有 Alt 时允许。
- 语音热键不能与文本触发键（键盘类型、同 modifiers + key）冲突，也不能和别的语音宏重复；
  新增语音宏的默认热键从候选列表里取第一个未被占用的组合；界面录制冲突热键会被拒绝并恢复原值。
- `maxRecordSeconds` 1–120（兼容旧配置）；`micDevice` 最长 256 字符且不能含控制字符。
- `h5.port` 1–65535（默认 8765）；`h5.ollamaUrl` / `ollamaModel` 非空（分别 ≤512 / ≤128 字符、
  不含控制字符）；`h5.ollamaKey` 可选，≤512 字符且不含控制字符。
- 文本宏原有校验不变（文本 ≤ 4096 UTF-16 单元、名称 ≤ 32 字符且不重名、最多 50 个宏）。

## 5. 交互流程（`src/app.cpp`）

1. **新增语音宏**：「新增语音宏」按钮在左侧文本宏按钮旁；新宏名「语音宏 N」，默认热键从
   `Ctrl+Alt+空格 → Shift+Alt+空格 → Ctrl+Shift+Alt+空格 → Ctrl+Alt+F9…F12` 里取第一个未被占用的。
2. **语音面板**：选中语音宏后右侧显示「语音热键（按住说话，松开识别）」按钮、麦克风下拉
   （「系统默认麦克风」+ `ListMicDevices()`）、其右侧的「开始监听」和「实时转录」按钮、
   「输出到 H5 字幕页」复选框 + 端口输入框 + 「翻译（Ollama 双语）」复选框 + 「设置」按钮、
   「显示右上角监听窗口」复选框 + 「识别记录」按钮；文本内容框隐藏。
   最小窗口高度 680 dip 以容纳新增控件（语音面板与下方触发键区域不重叠）。
3. **录制语音热键**：点语音热键按钮（或语音宏下的「触发按键」按钮）→「请按下新热键…」，按下
   「修饰键 + 主键」即写入并立即保存；`Esc` 取消；录制期间键盘钩子吞掉所有按键避免误输入。
   小键盘数字键在 NumLock 开/关时会换成编辑键码（Num1 → End），`NumpadAliasOf` + `KeyMatchesHotkey`
   按物理键匹配，所以两种状态下都能用。
4. **按住说话**：键盘低级钩子匹配 `MacroKind::Voice` 的 `voiceHotkey`：修饰键用
   `VoiceModifiersFromSystem`（`GetAsyncKeyState` 查左/右与通用键码）为主、`VoiceModifiersFromHeldKeys`
   为兜底；主键用 `KeyMatchesHotkey`。按下时 `PostMessage(kMsgVoiceStart, 宏下标)`，松开时
   `PostMessage(kMsgVoiceStop)`；按住不放的自动重复被吞掉不重复触发；录音/识别中再按别的语音热键
   会取消当前并重新开始；`Esc`（无修饰）取消。
5. **开始录音**（UI 线程）：确认语音宏已启用、当前不在输入中、保存目标窗口 `voiceTarget_`
   （连续监听不要求前台是目标窗口，每 50ms 跟踪外部前台窗口）→ `ResolveMicDeviceIndex(m->micDevice)`
   → `PcmRecorder::Start` → 创建 `DoubaoStream` 并 `Start(engine)` → 设置 PCM/中间/快照回调 →
   创建并显示右上角 HUD。**没有最长录音定时器**。真实引擎一个会话会持续累积输出直到管道 EOF，
   所以「开始监听」期间停顿后自动续说，文字一直往后累积；再次点「停止监听」或按 `Esc`（或意外
   断流）才会 EOF 收尾。`OnTrackTimer` 在三种情况下置 `voiceAutoRestart_` 后主动
   `StopVoiceRecording(true)`：`DoubaoStream::SessionFinished()`（云端给了 `[finished: 1]`）、
   `EngineExited()`（引擎 stdout EOF）、或会话已满 `kListenSessionMaxMs`（5 分钟，本地兜底：
   云端停掉时既不给结束标记也不断开，只能按时长发现）。`OnVoiceRecognized` 看到
   `voiceAutoRestart_` 就走续听路径（即使本轮收尾超时/出错也续听），自动开下一个会话，
   不会出现“识别到一定时间就停了”。`StartVoiceRecording` 把上次的累积文本作为
   `voiceSessionPrefix_`，新一轮输出拼在其后（转录窗口里已有的内容不会被清空）。
   注意区分：用户点「停止监听」走 `voiceListenStopPending_`，不会续听。
6. **松开**：`PcmRecorder::Stop()` 取回整段 PCM；不足 0.4 秒（`kMinVoicePcmBytes`）或 RMS < -90 dBFS
   视为没说话，取消引擎并提示；否则工作线程调 `stream->Finish(audioMs + 25000, …)` 等最终结果，
   完成后 `PostMessage(kMsgVoiceRecognized)`。
7. **键入**：`OnVoiceRecognized` 检查未被取消、无错误、文本非空、目标窗口仍是前台、当前不在输入中，
   然后复用文本宏的 `StartTyping(text, target)` → `SendTypingPlan`（Unicode `KEYEVENTF_UNICODE` 注入，
   带本程序签名，输入前释放可能还按着的修饰键）。
8. **状态栏**：语音宏显示「正在监听语音宏「X」· 按住「热键」说话」/「语音宏已停用…」/
   「正在录音… 松开「…」结束，Esc 取消」/「正在识别语音…」；连续监听显示监听中/已停止提示。
9. **实时转录窗口**（`MidKey.Transcript.v1` + 多行 `EDIT`）：`UpdateTranscriptWindow(fullText)`
   用 `MergeTranscript(base, ours, theirs)` 三路合并——程序只替换未定稿尾部，用户在前部的手动
   修改优先保留，引擎新增内容追加到末尾；不抢焦点、光标在末尾时跟随末尾，光标在中间/有选区
   时保持相对位置（映射到新文本）。标题由 `UpdateTranscriptTitle()` 刷新为
   `实时转录  字数：N 个  速度：X.X 个/秒`：字数用 `CountChars`（代理对算一个）；速度 = 字数 ÷
   累计说话时长（`transcriptSpokenMs_` + 正在进行的这一轮），录音中每 400ms 刷新一次。
10. **H5 字幕页**（`src/h5.cpp`）：`H5Server` 用 Winsock 监听 `127.0.0.1:<port>`，提供 `/`（内嵌
   单页 HTML/CSS/JS，每 200ms 轮询 `/api/state`）、`/api/state`（`original`/`translation`/
   `listening`/`translating`/`seq`）、`/healthz`。字幕样式：页面全透明、无卡片/边框/底色/动画，
   底部居中只显示译文（clamp 26–44px）与原文（clamp 16–24px），文本没变不碰 DOM（不闪烁）。
   `tailSubtitles` 控制每段最多 20 字：按句末标点（。！？；… ! ? 以及后跟空白/引号的 . ;）切句，
   默认只显示最后一句；最后一句 ≤8 字且前面还有句子时带上前一句凑成两句，总长仍截到 20 字。
   译文行不按 20 字截断（`tailTranslation`，上限 160 字符），因为 20 字原文的英文译文天然更长。
   显示去抖：新文本要连续稳定 `SETTLE_MS`（320ms）才写入 DOM（当前为空时立即显示），避免引擎
   中间结果逐字跳动造成闪烁。取消勾选/退出时停止服务。
11. **Ollama 翻译**：`SendTranslation` 在后台线程调用 `<ollamaUrl>/api/chat`（`stream:false`，
   system 提示「专业的视频字幕翻译，只输出译文本身」，`hy-mt` 模型带 options），原文含汉字且无
   假名/谚文时译为英文，否则译为简体中文；译文写回 `h5State_.translation` 并推送。节流规则：
   - 只翻译字幕页显示的那一段（`SubtitleTail`，最多 20 字），不送整段累计全文。
   - `RequestTranslation(force=false)` 只记候选，原文稳定 `kTranslateSettleMs`（800ms）后由
     `FlushPendingTranslation` 发出；本轮结束拿到最终结果时 `force=true` 立即翻译。
   - 去掉标点/空白后与上次相同（`NormalizeForTranslate`）不重翻。
   - 同一时间只保留一个翻译线程，期间的新文本在 `OnTranslateDone` 里续跑，不并发。
   - 「设置」按钮弹出对话框改地址 / 模型名 / Key，经 `ValidateSettings` 校验后立即保存。
12. **识别记录**（`src/records.cpp`）：`RecordStore`（SQLite，`<数据目录>\records.db`，表
   `records(id, minute UNIQUE, text, updated_at)`）。`SaveRecordSnapshot` 在每次识别文本更新时
   调用（实时快照最多每秒写一次，本轮结束时立即写）。`MinuteSplitter` 把引擎给的累计全文切成
   「每分钟新增」：记住已归入之前各分钟的文本，跨分钟时以上一次看到的全文为界，只返回这一分钟
   新说出来的部分；引擎回改前面的词导致前缀对不上时，从分叉点往后算。管理窗口（`MidKey.Records.v1`）
   按北京时间显示（UTC+8，`FormatBeijingTime`），自绘列表保留换行、最多两行、超出以 `....` 结尾；
   支持删除所选、清空全部、导出 TXT / JSON（勾选是否包含时间；未选中行时导出全部，按时间正序）。
13. **托盘**：右键菜单「启用语音宏」切换 `voice.enabled`，并取消进行中的语音会话。
14. **退出/停用**：`SetEnabled(false)`、`OnDestroy`、`~App` 都会先停录音、取消引擎、join 工作线程、
    停止 H5 服务与翻译线程、关闭记录库、销毁转录窗口与 HUD。

## 6. 测试与实测

- 单元测试（`MidKeyTests.exe`，386 项）：语音配置校验/序列化/加载/旧配置兼容/非法字段；
  `ParseInterimText`、`ParseResultText`、`BuildOnlineSnapshot`（stablePrefix/live 拆分）、
  `MergeTranscript`（用户修改优先、追加尾部、重叠/重叠替换）、`ListMicDevices` /
  `ResolveMicDeviceIndex`、H5 页面规则、`SubtitleTail`（与页面 `tailSubtitles` 逐项一致）、
  识别记录（北京时间整分钟起点、TXT/JSON 导出格式、同一分钟覆盖同一行、删除/清空）等。
- 端到端（`MidKeyE2E.exe`）覆盖文本宏既有行为：鼠标中键/侧键/键盘触发、未激活目标窗口、暂停与
  空宏放行、触发键录制与重启恢复、隐藏到托盘，以及语音面板布局、H5 开关/端口/翻译控件联动、
  真实 HTTP 请求、转录窗口、快捷键唯一性等。它会创建置顶窗口并注入输入，需要在交互式桌面运行。

> 以下是开发过程中的实测记录（2026-12-18/19），不是当前版本每次发布前的验证项；最近几轮改动
> （自动重启会话、翻译节流、识别记录、窗口标题）只通过编译与单元测试，没有重跑端到端或真实引擎。
- 流式探针 `MidKeyVoiceProbe --stream <ImeService.exe> <wav> [realtime|fast] [cancelAfterMs]`：
  - 真实引擎 + `test_voice_16k.wav`（3.91 s，realtime 40 ms/块）：@735 ms 首字「你好」，
    @1688 ms「你好，这」，@4813 ms 最终 `[finished: 1]`，12 条中间结果，收尾约 0.3 s；
    `TEXT: 你好，这是一段语音识别测试。`
  - 取消测试（`cancelAfterMs=1200`）：约 4.6 s 结束，`canceled=1`，返回空。
- UI 端到端（fake 引擎 + 真实 `MidKey.exe`，`SendInput` 注入 Ctrl+Alt+空格）：
  语音面板三控件显隐正确；改 `maxRecordSeconds=15` 保存生效；按住说话→松开→目标窗口收到
  「模拟识别结果」；引擎以 `--test-sami --wav \\.\pipe\MidKeyAsr_<pid>_0` 启动。
- 麦克风/热键录制/新增语音宏等 UI 探针通过；录音器修复后真实回放链路（`replay_engine` 包装真实
  引擎输出）在目标窗口稳定得到「你好，这是一段语音识别测试。」，HUD 小窗在录音期间创建并显示实时文本。
- **真实引擎长会话实测**（`relay_long`：一个真实 `ImeService.exe --test-sami` 会话，按实时节奏连续喂
  `long_multi.wav` 两遍、中间插 1.5s 静音，每帧节流 120ms 转发）：约 47s 的「开始监听」过程中 H5
  `/api/state` 的 `original` 持续累积（中文→英文→中文→中文，无回退、无丢前缀），停止后最终文本为
  两遍完整拼接，证明真实引擎本身就是单会话持续累积输出，连续监听无需按停顿重启进程。
- **实时转录窗口实测**：监听中把编辑框开头手动改成「今X天气…」并把光标放在第 2 个字符处，后续
  识别文字继续追加到末尾、手动修改保留，光标位置保持在前面（不会被抢回末尾）。
- **Ollama 翻译实测**：勾选 H5 + 翻译，`/api/state` 的 `translation` 由本机 Ollama
  `hy-mt3:1.8b-q8_0` 返回完整英文译文，与原文对应。

## 7. 已知限制

- 引擎的云端识别需要网络；断网/未检测到语音时返回「没有识别出文字（网络不可用或没有检测到语音）」。
- 依赖随附的补丁版 `ImeService.exe` 行为；豆包输入法升级后需重新核对补丁与日志格式。
- 录音格式固定 16 kHz/单声道/16 bit（SAMI 流式输入要求）。
- 语音热键必须是「修饰键 + 主键」组合（与文本触发键同一套位掩码，不支持 Win 键）。
- 识别文本走与文本宏相同的 `SendInput` Unicode 注入；目标窗口需能接收 Unicode 注入且前台未切换。
- 不建议使用真实的 `ImeService.exe` 进行自动化测试——它会拉起残留后台进程；自动化用 fake/回放引擎。
- 识别记录只写在本机 `<数据目录>\records.db`，不上传；导出文件为 UTF-8（带 BOM）。
