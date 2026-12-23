# allconv AI Voice Framework

[项目进度与验收记录](PROJECT-PROGRESS.md)

allconv 是面向语音 AI 应用的框架。当前提供 C++20 原生核心、Node-API 语音绑定和 TypeScript 模型与对话接口。Graph、Workflow 和用于构建 Agent 的应用 SDK 属于目标架构。Linux 上的原生核心已覆盖本地音视频处理、WebRTC 媒体和 DataChannel、SIP 通话、WebSocket 及 ALSA 采集与播放。

[L2 Transport](layers/l2-transport/AGENTS.md) 和 [L3 Media Engine](layers/l3-media-engine/AGENTS.md) 分别维护协议端点和媒体处理。可独立启用所需后端，也可在本机跑通从 PCM、I420 到网络对端再解码的链路。

## 框架架构

每个层级链接到该目录的协作约定，可从那里找到本层规格、代码和测试。表中列出目标架构，下一节列出已实现的模块。

| 层级 | 模块 | 能力 | 职责 |
|---|---|---|---|
| [L7](layers/l7-application-sdk/AGENTS.md) | Application SDK | Agent · Session · Tools · Hooks | 提供创建 Agent、管理应用会话、注册工具和挂接回调的 TypeScript 接口 |
| [L6](layers/l6-graph-orchestration/AGENTS.md) | Graph Orchestration | Graph · Pipeline · Node · Workflow | 描述节点的连接、数据流向和工作流执行顺序 |
| [L5](layers/l5-conversation-engine/AGENTS.md) | Conversation Engine | VAD · EOT · Interruption · Speech Control | 判断语音活动和话轮结束，协调打断、停止或继续发声 |
| [L4](layers/l4-model-interface/AGENTS.md) | Model Interface | ASR · LLM · TTS · Realtime · Vision | 为识别、推理、合成和实时多模态模型提供调用接口 |
| 语言绑定 | Language Binding | C ABI · Deno FFI · Node-API · Python Binding | 以 C ABI 暴露原生能力，供 Deno FFI、Node.js 的 Node-API 绑定和 Python 绑定使用 |
| [L3](layers/l3-media-engine/AGENTS.md) | Media Engine | AudioFrame · VideoFrame · Buffer · Resampler · DSP · Codec | 表达和缓冲媒体帧，执行重采样、信号处理和编解码 |
| [L2](layers/l2-transport/AGENTS.md) | Transport | WebRTC · WebSocket · Local Audio · SIP · DataChannel | 对接网络传输、信令、数据通道和本地音频设备 |
| [L1](layers/l1-core-runtime/AGENTS.md) | Core Runtime | Event Loop · Queue · Thread · IPC · Lifecycle · Memory | 提供事件调度、队列、线程、进程间通信、生命周期及内存管理 |
| 平台 | Operating System | Linux · Windows · macOS | C++20 原生核心的目标操作系统 |

**L7–L4** 构成 Application & Agent Runtime，以 TypeScript 为主。**L3–L1** 构成 C++20 Native Core。语言绑定位于两者之间。**横切基础设施**贯穿所有层，包括 Logging、Metrics、Tracing、Configuration、Error Handling 和 Testing。

## 当前仓库已实现什么

本地数据路径是 `输入端口 → 有界缓冲 → 音频或视频处理节点 → 输出端口`。它覆盖 L3 的帧、缓冲和基础 DSP。L1 提供可单独使用的任务循环、托管线程、进程间控制消息与有界字节池。当前验收平台为 Linux x86_64。

| 现有 C++ 模块 | 已验证的能力 |
|---|---|
| `core_runtime` | 提供 L1 Event Loop，支持跨线程投递任务、指定线程串行执行和停止排空。LoopThread 管理工作线程及回收，BufferPool 提供可跨线程归还的有界块，Linux IpcChannel 在本机进程间传递控制消息 |
| `media_contract` | 定义和校验 48 kHz 单声道 PCM 与 I420 帧，约定所有权、时间戳和端口读写结果 |
| `media_buffer` | 按帧数、字节和音频时长限制积压，支持背压、淘汰、封口和故障唤醒 |
| `media_session` | 在各自的工作线程上推进音视频处理链，管理排空、停止与回收。这里的 `media::Session` 管理原生媒体；L7 的 Session 管理应用会话 |
| `local_ports` | 供同一进程中的生产者送帧、消费者读回 |
| `meili_rtc`（可选） | 以 SDP 协商 WebRTC，在 ICE/DTLS 连接上交换 SRTP 音视频和可靠有序的 SCTP 数据通道消息 |
| `meili_sip`、`meili_sip_rtp`（可选） | 直拨 UDP SIP 呼叫，接听、拒接、取消、挂断，按 SDP 中的 IPv4 端口双向收发 RTP/AVP PCMU |
| `meili_resampler`（可选） | 按实际采样率连续转换单声道 S16 PCM，排空滤波尾部 |
| `meili_audio_codec`、`meili_video_codec`（可选） | 在 48 kHz PCM 与 Opus、8 kHz PCM 与 PCMU、I420 与 VP8 之间编解码 |
| `meili_websocket`（可选） | 提供明文 WebSocket 客户端和监听端，支持有消息边界的双向文本、二进制通信与关闭握手 |
| `alsa_capture`（可选） | L2 Local Audio 的 Linux 采集端，从具名 ALSA PCM 读取 48 kHz 单声道 S16 样本，向调用方返回实际读取数量 |
| `alsa_playback`（可选） | L2 Local Audio 的 Linux 播放端，向具名 ALSA PCM 写入 48 kHz 单声道 S16 音频并排空 |

Node-API 已打通 L3 与 TypeScript L4。ASR 可以消费 16 kHz 音频并返回流式文字，TTS 可以从调用方提供的合成器拉取音频并转换成 48 kHz 播放帧。L4 的文本 LLM 接口可向 Chat Completions 兼容端点发送多轮历史，应用可以边生成边读取，并在打断时取消当前请求。图编排和应用 SDK 属于 L6 和 L7。[流式文本生成与示例](layers/l4-model-interface/spec/SPEC-streaming-llm.md) · [能力图](spec/CAPABILITY-MAP.md)

L4 的 `streamRealtime` 向适配器发送 16 kHz 音频，通过一个有序事件流交付文本和音频回复。内置的 `@meili/model-interface/openai-realtime` 适配器默认连接 `gpt-realtime-mini`，用 L3 将输入转为 24 kHz。一次发言的音频源结束后，适配器提交这一轮语音，应用即可逐块读取模型转写和回复音频。本地协议验收运行 `npm run test:native`；需要实测模型时，在 L4 目录显式运行 `npm run test:openai-realtime`。[配置、测试语音与验收标准](layers/l4-model-interface/spec/SPEC-realtime.md#openai-realtime-适配器)

连续对话使用同一适配器的 `openConversation(signal)`。每轮用 `appendAudio` 送入语音并用 `commit` 获取独立回复。播放中打断时，把本轮已播样本数传给 `reply.interrupt`，等服务端确认后即可继续下一轮。多轮云端用例运行 `npm run test:openai-realtime-turns`。[话轮与打断契约](layers/l4-model-interface/spec/SPEC-realtime.md#同一连接上的多轮语音和打断)

L5 的 `runAlsaVoiceConversation` 将麦克风、WebRTC VAD 和播放设备接入同一个 L4 会话。用户在回复播放期间开口时，L5 停止播放，用设备报告的已播样本数修剪模型历史，再提交含词首的用户语音。在 L5 目录运行 `npm test` 和 `npm run test:devices` 可分别验收状态转换与完整设备链路。[设备用法与云端验收](layers/l5-conversation-engine/spec/SPEC-voice-interruption.md)

## 本地流式语音识别

应用通过 `AsrProvider` 接收临时文字和已定稿片段。48 kHz 单声道输入可以通过 `frameSpeechAudio` 送入 L3，转换为 16 kHz、每帧 320 样本的 PCM。最后一帧保留实际样本数。Vosk 适配器用于本地验证，可按需单独导入。运行框架和常规测试均可免装 Vosk 和模型。[识别接口与真实录音验收](layers/l4-model-interface/spec/SPEC-streaming-asr.md)

在 Linux 上，`captureMicrophone` 可以直接给 `provider.transcribe(audio, signal)` 提供音频。专用线程读取 ALSA 并完成重采样，Node 通过线程安全回调交付由 JS 独立持有的帧。打开和关闭请求使用 Google Protobuf。[采集 API 与背压约定](layers/l4-model-interface/spec/SPEC-streaming-asr.md#麦克风采集)

构建这项可选功能需要 Node.js 24+、Node-API 头文件、ALSA、libsoxr、Google Protobuf 开发库及配套的 `protoc`。从仓库根目录运行以下命令。虚拟 PCM 验收可在没有物理麦克风的机器上执行。

```sh
npm ci --omit=dev --prefix bindings/node
cmake -S . -B build-mic -DBUILD_TESTING=ON -DMEILI_ENABLE_NODE_BINDING=ON \
  -DMEILI_ENABLE_RESAMPLER=ON -DMEILI_ENABLE_ALSA=ON -DMEILI_ENABLE_NODE_CAPTURE=ON
cmake --build build-mic --target meili_speech_node --parallel
ctest --test-dir build-mic -R '^microphone_node_binding$' --output-on-failure --no-tests=error
```

## 本地流式语音输出

应用提供一个 `TtsProvider` 实例。`synthesizeSpeech` 按需拉取这段文本对应的音频，`framePlaybackAudio` 通过 Node-API 调用 L3，将其转换为 48 kHz 单声道 S16。一个完整播放帧有 960 个样本（20 ms）。输出带有连续样本偏移，可直接交给消费 PCM 的应用；取消由调用方的 `AbortSignal` 驱动。[合成接口与验收](layers/l4-model-interface/spec/SPEC-streaming-tts.md)

在 Linux 准备 libsoxr 开发包、Node.js 24+ 和对应的 Node-API 头文件。从仓库根目录分别验证原生绑定、跨层音频和独立的 TypeScript 契约。

```sh
cmake -S . -B build-speech -DBUILD_TESTING=ON -DMEILI_ENABLE_RESAMPLER=ON -DMEILI_ENABLE_NODE_BINDING=ON
cmake --build build-speech --target meili_speech_node speech_framer_tests --parallel
ctest --test-dir build-speech -R '^(SpeechFramer\.|speech_node_binding|l4\.native_)' --output-on-failure --no-tests=error

cd layers/l4-model-interface
npm ci
npm run typecheck
npm test
```

可选的 `npm run test:hf` 用 Hugging Face 上的 Piper 与 Vosk 小模型在 CPU 上进行双模型回读。下载固定文件并启动本地服务后即可运行。[模型版本、校验和与复现步骤](layers/l4-model-interface/spec/SPEC-streaming-tts.md#hugging-face-小模型回读)

原生模块的构建产物为 `build-speech/bindings/node/meili_speech.node`。如果 Node 安装到了自定义路径，可以在配置时用 `MEILI_NODE_INCLUDE_DIR` 指向含 `node_api.h` 的目录。

## 原生会话日志

`media_session` 使用 Folly XLOG v2026.12.07.00。默认构建从仓库中的源码包编译日志组件及所需依赖，CMake 校验各包的 SHA256。已有匹配版本的 Folly 安装时，可配置 `-DMEILI_USE_SYSTEM_FOLLY=ON`，必要时用 `CMAKE_PREFIX_PATH` 指定安装前缀。

默认运行 `local_loopback` 时，终端会收到 `session finished outcome=eos`。类别 `meili.media.session` 对正常结束记录一条 INFO，对失败记录一条 ERR 和稳定的错误码。完整的错误详情由调用方从 `SessionReport::first_error` 取得。

宿主可以在创建会话前调整这个类别。例如，只接收错误及更高级别的日志时，在宿主目标中链接 `meili_xlog`，然后调用 Folly 的类别设置接口。

```cpp
#include <folly/logging/LogLevel.h>
#include <folly/logging/LoggerDB.h>

void configure_session_logging() {
    folly::LoggerDB::get().setLevel("meili.media.session", folly::LogLevel::ERR, false);
}
```

## 跨线程投递任务

链接 CMake 目标 `core_runtime`。下面的例子从主线程投递任务，在工作线程执行，并在排空后读取结果。

```cpp
#include "core_runtime/event_loop.hpp"
#include <thread>

int main() {
    using namespace meili::runtime;
    EventLoop loop{8};
    bool executed = false;
    std::jthread worker([&] { (void)loop.run(); });
    const auto result = loop.post([&] { executed = true; });
    loop.request_stop();
    worker.join();
    return result == PostResult::accepted && executed ? 0 : 1;
}
```

`full` 表示队列的等待槽位已满，`stopped` 表示已关闭投递入口。只有 `accepted` 的任务会进入执行队列。[完整停止与异常约定](layers/l1-core-runtime/spec/SPEC-event-loop.md)

## 运行本地闭环

在 Linux 上准备 C++20 编译器、CMake/CTest 3.26+、Make 或 Ninja。项目自带 Rigtorp SPSCQueue v2.0.1 与 Boost.Pool 1.74 所需头文件和许可证，基础构建可离线完成。每路输入和输出各用一个有界队列，每个队列有一个业务读者。多个线程向同一路输入送帧时，缓冲在接纳处排序；消费者等待新帧时由条件变量唤醒。从项目根目录执行以下命令。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure --no-tests=error
./build/local_loopback
```

L1 的事件循环、工作线程、内存池和 IPC 用例使用 GoogleTest v1.18.0。测试构建从仓库中的上游源码包编译 GoogleTest，支持离线运行。单独验证这组用例可执行 `ctest --test-dir build -R '^event_loop\.' --output-on-failure --no-tests=error`。

示例送入一秒合成数据，对 50 个 PCM 块执行音量减半，对 30 帧 I420 的 Y 平面增亮，随后逐帧核对样本、像素、时间戳和流结束。完整调用顺序见[本地示例](layers/l3-media-engine/examples/local_loopback.cpp)。

要判断积压发生在哪一端，应用可以分别调用输入的 `feeder->stats()` 和输出的 `reader->stats()`。例如，输入的 `evicted` 增长表示旧帧被新帧淘汰；输出的 `queued_frames` 持续达到配置上限时，后续写入会等待应用读取。工厂创建的端点在会话关闭后仍可通过保留的句柄查询最终计数。[本地端口规格](layers/l3-media-engine/spec/SPEC-local-ports.md)

## 验证传输和媒体后端

所有后端开关默认关闭。下表为 Linux 本地完整验收所用依赖，基础构建无需安装这些包。

| CMake 开关 | 依赖 |
|---|---|
| `MEILI_ENABLE_ALSA`、`MEILI_ENABLE_WEBSOCKET` | 分别使用 ALSA 和 Boost.Beast（Boost ≥ 1.74） |
| `MEILI_ENABLE_WEBRTC` | libdatachannel，已验证 v0.24.2，构建时开启媒体与 SCTP；安装到自定义位置时将安装前缀加入 `CMAKE_PREFIX_PATH` |
| `MEILI_ENABLE_SIP` | Sofia-SIP 和 libre，Ubuntu 22.04 开发包为 `libsofia-sip-ua-dev`、`libre-dev` |
| `MEILI_ENABLE_RESAMPLER` | libsoxr，开发包为 `libsoxr-dev` |
| `MEILI_ENABLE_AUDIO_CODEC` | libopus 和 librem，开发包为 `libopus-dev`、`librem-dev` |
| `MEILI_ENABLE_VIDEO_CODEC` | libvpx，开发包为 `libvpx-dev` |

```sh
cmake -S . -B build-native -DBUILD_TESTING=ON \
  -DMEILI_ENABLE_ALSA=ON -DMEILI_ENABLE_WEBSOCKET=ON \
  -DMEILI_ENABLE_WEBRTC=ON -DMEILI_ENABLE_SIP=ON \
  -DMEILI_ENABLE_RESAMPLER=ON -DMEILI_ENABLE_AUDIO_CODEC=ON -DMEILI_ENABLE_VIDEO_CODEC=ON
cmake --build build-native --parallel
ctest --test-dir build-native --output-on-failure --no-tests=error
```

开发单层时，可分别构建 `l2_tests` 或 `l3_tests`，然后在 `build-native/layers/l2-transport` 或 `build-native/layers/l3-media-engine` 下运行 CTest。跨层用例按所选后端自动注册，覆盖重采样后的 Opus 经 WebRTC、SIP 协商后的 PCMU 以及 VP8 小帧经 WebRTC 后的解码。RTC 的接口收发完整 RTP 包，应用负责发送时钟和大帧分片。SIP 的本地验收采用直拨 UDP；WebRTC 采用主机 ICE 候选。公网 TURN 和运营商中继未包含在此次验收中。

链接 `alsa_capture` 后，`AlsaCapture::read()` 将样本写入调用方的缓冲，返回有效样本数。需要播放时链接 `alsa_playback`，把这个有效前缀交给 `AlsaPlayback::write()`，结束时调用 `finish()` 排空设备。两端均可用 ALSA 虚拟设备在本地验收。[L2 工作入口](layers/l2-transport/AGENTS.md)

[协作约定](AGENTS.md) · [模块规格入口](spec/CAPABILITY-MAP.md) · [实施计划](tasks/plan.md) · [验收清单](tasks/todo.md)

## 许可证

MeiLi 原创代码和文档采用 Elastic License 2.0，并附免费托管许可。企业可在内部使用。向第三方收费托管 MeiLi 并开放其相当一部分框架功能（包括通过 API 开放），须事先取得权利人的书面商业授权。完全免费的托管可按附加许可运行。第三方组件适用各自许可证。[许可全文](LICENSE) · [免费托管条款与商业授权](MEILI-LICENSING.md)
