# 小智 AI（ESP32-P4 直连大模型）

> 这是 [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 的一个**裁剪发布分支**：基于ESP32-P4开发板，修改为**直连大模型**的 HTTP 通路（基于 Infini-AI SDK），把语音对话直接接到 OpenAI 兼容 LLM + 阿里云 ASR/TTS，无需自建小智服务器。

## 这是什么

一个跑在 ESP32-P4 硬件上的 AI 语音对话助手固件：离线唤醒词 → 流式 ASR → 大模型 → TTS，带 LCD 显示、摄像头、以及基于 MCP 的设备控制。


## 已实现功能

- 离线语音唤醒「无问芯穹」（[ESP-SR](https://github.com/espressif/esp-sr) MultiNet）
- 基于流式 ASR + LLM + TTS 的语音交互，OPUS 音频编解码
- 连接方式：
  - **直连大模型**（默认）：OpenAI 兼容 LLM + 阿里云 ASR/TTS，由 [components/infini-ai_sdk](components/infini-ai_sdk) 实现

- LCD 显示屏，支持表情显示
- 摄像头拍照（可通过语音意图触发）
- 通过设备端 MCP 控制硬件（音量、屏幕亮度、主题、摄像头、GPIO 等）
- 多语言界面（中文、英文、日文）

## 内置 SDK：infini-ai_sdk

直连大模型的核心逻辑封装在 [components/infini-ai_sdk](components/infini-ai_sdk) 里，是一个**与传输层、存储层解耦**的语音对话引擎：宿主（开发板）注入网络与存储能力，SDK 负责 ASR → LLM → TTS 的对话流程。它独立于小智协议，可被第三方复用。

### 框架结构

```
宿主（开发板 / NVS / 协议适配层）
        │  注入 Platform + Config，安装类型化回调
        ▼
infini_ai::Client ──CreateVoiceSession──▶ VoiceChatSession（对话引擎）
        │                                        │ 驱动 worker 任务 + 队列
        │ CreateLlm/Asr/Tts/VisionService         ▼
        └──────────────────────────▶ LlmService / AsrService / TtsService
                                                 │
                                  providers/openai（LLM/Vision）、providers/aliyun（ASR/TTS）
```

设计要点：

- **显式注入、无全局状态**：`Platform`（HTTP/WebSocket 工厂 + KV 存储）和 `Config` 在 `Client::Create` 时传入，多个 client 可并存。
- **类型化事件，而非序列化消息**：`SessionCallbacks` 直接回调 `on_asr_text`、`on_assistant_sentence`、`on_audio_chunk`、`on_emotion`、`on_state_changed`、`on_error`，进程内不伪造 JSON。
- **统一取消机制**：`CancellationToken`，开启新一轮对话会取消上一轮。
- **宿主掌握策略**：工具（`RegisterTool`）和 system prompt 由宿主提供；长期记忆是**可选插件**（`ConversationMemory`，见 [memory.h](components/infini-ai_sdk/include/infini_ai/memory.h)），通过 `SetMemory` 挂载，不挂则无跨轮记忆。SDK 不内置任何硬编码的中文 prompt / 关键词。
- **Provider 细节收在子结构里**：新增 provider 不会撑大公共配置结构（详见 SDK README 的「Adding a provider」）。

### 简单用法

下面是简化后的接入流程，真实接入代码见本固件的 [main/protocols/http_protocol.cc](main/protocols/http_protocol.cc)：

```cpp
#include <infini_ai/infini_ai.h>

// 1. 宿主侧准备 Platform：把网络与 KV 存储以函数的形式注入给 SDK。
//    （本固件用开发板的 Network 和 Settings 实现，见 HttpProtocol::BuildPlatform）
infini_ai::Platform platform;
platform.create_http      = [](int id){ return /* 宿主的 HTTP 客户端 */; };
platform.create_websocket = [](int id){ return /* 宿主的 WebSocket */; };
platform.get_string       = [](const std::string& ns, const std::string& key, std::string& v){ /* 读 NVS */ };
platform.set_string       = [](const std::string& ns, const std::string& key, const std::string& v){ /* 写 NVS */ };
// （还有 get_int / get_bool，按需实现）

// 2. 准备 Config：base_url / api_key / model / 各 provider 子配置。
//    本固件由 LoadInfiniAiConfig() 从 Kconfig 默认值 + NVS 覆盖填充。
infini_ai::Config config;
std::string system_prompt, err;
LoadInfiniAiConfig(config, system_prompt, err);   // 宿主侧的配置加载

// 3. 创建 client
auto client = infini_ai::Client::Create(platform, config, &err);
if (!client) { /* 处理 err */ }

// 4. 安装回调，创建会话
infini_ai::SessionCallbacks cb;
cb.on_assistant_sentence = [](const std::string& t){ /* 显示文本 */ };
cb.on_audio_chunk        = [](auto chunk){ /* 送入播放队列 */ };
cb.on_error              = [](const infini_ai::Error& e){ /* e.ToString() */ };

auto session = client->CreateVoiceSession(std::move(cb));
session->SetSystemPrompt(system_prompt);
session->RegisterTool(my_camera_tool);   // 宿主自定义工具
session->SetMemory(/* 可选记忆插件 */);  // 不挂则无跨轮状态
session->Open("你好");

// 5. 每一轮对话
session->StartListening(infini_ai::ListeningMode::kManualStop);
session->PushAudio(opus_packet);   // 持续推送麦克风 Opus 包
session->StopListening();
```

> 上面带「宿主的…」「宿主侧」注释的部分（`create_http`、`LoadInfiniAiConfig`、工具、记忆插件等）都由**宿主自己实现**，SDK 只定义接口。本固件中 [main/protocols/http_protocol.cc](main/protocols/http_protocol.cc) 就是这样一个**薄适配层**，把开发板的音频/网络/NVS 对接到 `VoiceChatSession`。完整的接口契约、分层说明和扩展指南见 [SDK 自带 README](components/infini-ai_sdk/include/infini_ai/README.md)。

## 硬件

支持 **ESP32-P4-WIFI6-Touch-LCD** 一块开发板。引脚定义见 [main/boards/esp32-p4-wifi6-touch-lcd/config.h](main/boards/esp32-p4-wifi6-touch-lcd/config.h)，构建选项见同目录 `config.json`。

> 注意：该板搭载的 Boya flash 驱动只能映射前 16MB，因此分区表（[partitions/v2/32m_single16m.csv](partitions/v2/32m_single16m.csv)）把 app 与 assets 全部安排在前 16MB 内、单 app 无 OTA。

## 软件

> 完整的环境安装、烧录、看日志、代码结构和已知问题见 **[AGENTS.md](AGENTS.md)**，人和 AI 代理都适用。

需要 ESP-IDF **v5.5.3**。板级配置和芯片型号都已写好，不需要 `set-target` 或 `menuconfig`：

```bash
git clone <本仓库地址> && cd <仓库目录>
. ~/esp/esp-idf-v5.5.3/export.sh                  # 换成你的 ESP-IDF 路径

cp sdkconfig.secrets.example sdkconfig.secrets    # 编辑它，填入自己的 API Key
idf.py build
ESPPORT=<板子的 USB-JTAG 口> idf.py flash
```

> 改动分区表后需先 `idf.py erase-flash` 全擦，这会清掉设备里保存的 Wi-Fi 和配置。

### API Key

LLM、ASR、TTS 三项都要填，同一个阿里云百炼（DashScope）Key 可以共用。没填时编译会直接报错。`sdkconfig.secrets` 已被 git 忽略，**不要把 Key 写进其他文件**。

烧录后也可以在设备屏幕的“设置”里换 Key，保存在设备上，优先于编译时的配置。模型、地址、人设等其他选项用 `idf.py menuconfig` → **Xiaozhi Assistant** 修改。

## 许可证

沿用上游的 MIT 许可证，见 [LICENSE](LICENSE)。`components/` 下的第三方组件以及编译时下载的组件，按各自的许可证。
