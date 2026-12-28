# 开发指南（给 AI 代理和新接手的开发者）

ESP32-P4 语音助手固件，工程名 `xiaozhi`，版本 2.2.4，是 [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 的裁剪分支，直连云端模型：离线唤醒词 → 流式 ASR → 大模型 → TTS，另带屏幕、触摸和摄像头。只支持 **ESP32-P4-WIFI6-Touch-LCD（3.97 寸）** 一块板。

## 规则

- **不要提交密钥。** Key 只写在 `sdkconfig.secrets` 里，它和 `sdkconfig` 都已被 git 忽略。也不要把 Key 打印到日志、提交信息或对话里。
- **烧录、擦除 Flash 前先问用户。** 编译和看日志不用问。`erase-flash` 会清掉设备里保存的 Wi-Fi 和配置。
- **不要手改 `managed_components/`**，它由组件管理器下载，不会提交。要改第三方组件，见“依赖”一节。
- **不要用 `scripts/release.py` 打包。** 它按 `config.json` 追加配置，和当前验证过的固件不一致（例如会打开设备端 AEC）。
- 长期配置改 `sdkconfig.defaults.esp32p4`，不要只改本地的 `sdkconfig`，否则别人拿不到。

## 上手

### 1. 安装 ESP-IDF v5.5.3

要求 5.5.2 或以上，验证过的是 5.5.3（Ubuntu 24.04，Python 3.12）。

```bash
mkdir -p ~/esp && cd ~/esp
git clone -b v5.5.3 --depth 1 --recursive --shallow-submodules https://github.com/espressif/esp-idf.git esp-idf-v5.5.3
cd esp-idf-v5.5.3 && ./install.sh esp32p4
. ./export.sh        # 每个新终端都要执行一次
```

组件管理器要 2.5.3 或以上。新装的 IDF 一般已经满足；以前装的 IDF 和 Docker 镜像里的偏旧，编译会停下并提示，在 IDF 环境里执行一次即可：

```bash
python -m pip install "idf-component-manager==2.5.3"
```

国内网络可以在 `install.sh` 之前设置镜像：

```bash
export IDF_GITHUB_ASSETS="dl.espressif.cn/github_assets"
export IDF_PIP_WHEELS_URL="https://dl.espressif.cn/pypi"
export IDF_COMPONENT_STORAGE_URL="https://components-file.espressif.cn"   # 编译时也要
```

用 conda 的先 `conda deactivate`，过新的 Python 会干扰 IDF。不想装环境，也可以用 Docker 镜像 `espressif/idf:v5.5.3`，进容器后先执行上面的 `pip install`（CI 就是这样做的，见 `.github/workflows/build.yml`）。

### 2. 填 Key

```bash
cp sdkconfig.secrets.example sdkconfig.secrets   # 然后编辑，填入自己的 Key
```

LLM、ASR、TTS 三项都要填，同一个阿里云百炼（DashScope）Key 可以三处共用。没填或仍是占位符时，编译会报 `static_assert` 错误。只想检查代码能不能编译，填任意非占位的字符串即可。

`sdkconfig.secrets` 改了直接重新编译就生效，不用删 `sdkconfig`。没建这个文件时，第一次编译会自动生成一份待填的。

### 3. 编译

```bash
idf.py build
```

第一次会下载几百 MB 组件。芯片型号和板级配置都在 `sdkconfig.defaults*` 里，**不需要** `set-target` 或 `menuconfig`。成功标志是 `Project build complete`。

### 4. 烧录

板上有两个 USB 口，用途不同：

| USB 口 | Linux 设备名（`/dev/serial/by-id/` 下） | 用途 |
|---|---|---|
| ESP32-P4 原生 USB-JTAG | `usb-Espressif_USB_JTAG_serial_debug_unit_*` | 烧录、JTAG 调试 |
| CH343 串口 | `usb-1a86_USB_Single_Serial_*` | 日志和设备控制台，115200 |

```bash
ESPPORT=<USB-JTAG 口> idf.py flash
```

走 USB-JTAG 口会自动进入下载模式并在烧完后复位，不用按键。CH343 口没接 BOOT，用它烧录要人按住 BOOT 键。

### 5. 看日志

```bash
python scripts/p4log.py 25 --reset      # 复位并抓 25 秒启动日志
python scripts/p4log.py 30              # 不复位，旁听 30 秒
python scripts/p4log.py 4 --cmd free    # 发一条控制台命令：free restart sdstat ls cat
```

需要 `pyserial`（IDF 环境自带），目前只支持 Linux。人在终端里可以用 `ESPPORT=<CH343 口> idf.py monitor`，它需要 TTY，AI 不要直接调用。

正常启动会依次看到触摸初始化、`Detected Camera sensor PID=0x5647`、`Slave chip Id[12]`（Wi-Fi 芯片），最后是 `State: starting -> wifi_configuring`（没配过网）或 `State: activating -> idle`（待机）。要确认跑的是刚编译的固件，对比日志里 `ELF file SHA256` 的前 9 位和 `sha256sum build/xiaozhi.elf`；`Compile time` 在增量编译时不会更新。

### 6. 配网和对话

- 屏幕右下角“设置” → 选 Wi-Fi → 输密码。**只支持 2.4G**，不支持 802.1X。也可以用手机连热点 `ESP_XXXXXX`，打开 `http://192.168.4.1`。
- 说“无问芯穹”或按 BOOT 键开始对话；它说话时按 BOOT 打断，听你说话时按 BOOT 结束。它说话时**喊唤醒词没用**，自定义唤醒词方案在播放时不监听。

## 配置

| 配置项 | 默认值 |
|---|---|
| `CONFIG_HTTP_LLM_BASE_URL` | 阿里云 OpenAI 兼容接口 |
| `CONFIG_HTTP_LLM_MODEL` | `qwen-plus` |
| `CONFIG_HTTP_LLM_SYSTEM_PROMPT` | “小智”人设 |
| `CONFIG_CUSTOM_WAKE_WORD` / `_DISPLAY` | `wu wen xin qiong` / 无问芯穹 |
| ASR / TTS 模型 | `paraformer-realtime-v2` / `cosyvoice-v3-flash` |

- **设备里保存的配置优先于编译时的配置。** 用户在屏幕或网页上填过的 Key、模型存在 NVS 的 `llm`、`asr`、`tts`、`vision` 命名空间。改了配置却不生效，先查这里（`main/protocols/infini_ai_config_loader.cc`）。
- ASR 和 TTS 不会借用 LLM 的 Key。拍照识图默认借用，模型写在代码里（`kimi-k2.5`）。

## 代码地图

| 想改什么 | 看哪里 |
|---|---|
| 启动流程、主状态机 | `main/application.cc`、`main/device_state_machine.cc` |
| 对话流程（ASR → LLM → TTS、打断、记忆） | `components/infini-ai_sdk/src/session/voice_chat_session_impl.cc` |
| 大模型、视觉请求 | `components/infini-ai_sdk/src/providers/infiniai/` |
| 语音识别、语音合成 | `components/infini-ai_sdk/src/providers/aliyun/` |
| 固件与 SDK 的对接 | `main/protocols/http_protocol.cc` |
| 板级初始化、引脚 | `main/boards/esp32-p4-wifi6-touch-lcd/` |
| 音频编解码、唤醒词 | `main/audio/`，唤醒词是 `wake_words/custom_wake_word.cc` |
| 界面 | `main/display/lcd_display.cc` |
| 给大模型用的设备工具（音量、亮度、拍照等） | `main/mcp_server.cc` |
| 配网、联网 | `main/boards/common/wifi_board.cc`、`components/78__esp-wifi-connect/` |
| 配置项定义 | `main/Kconfig.projbuild` |

SDK 接口说明见 `components/infini-ai_sdk/include/infini_ai/README.md`。`docs/` 是上游小智服务器模式的文档，本固件默认不走那条路。

## 会话和网络的线程规则

这部分出过内存安全和连接泄漏问题，改之前先读：

- ASR、TTS 的回调运行在 WebSocket 的接收任务里；LLM 和 TTS 各有一个会话工作任务。
- 回调不能持有 WebSocket 的所有权，否则循环引用，连接永远不释放（`CONFIG_LWIP_MAX_SOCKETS=10`，几次对话就用完）。
- 销毁 WebSocket 会等它的接收任务退出，所以不能在它自己的回调里、也不能在持锁时销毁。
- 一轮对话的事件统一走 `BeginSpeaking` / `FinishTurn`，这样被打断的旧回复不会再冒出来。
- 加锁顺序：`turn_mutex_` → `mutex_` / 事件门 → `Application::mutex_`；音频侧 `audio_queue_mutex_` → `decoder_mutex_`。

## 依赖

- `components/` 里除 `infini-ai_sdk` 外都是**第三方组件的本地副本**，通过 `main/idf_component.yml` 的 `override_path` 生效。升级时要把下面的改动带过去：

| 组件 | 本地改动 |
|---|---|
| `78__esp-ml307` | HTTP、WebSocket、TLS 的关闭时序和线程安全，改动处标有 `Local fix` |
| `78__esp-wifi-connect` | 扫描选网、联网时立即扫描 |
| `78__xiaozhi-fonts` | 图标和配网页字体 |
| `espressif__esp_hosted` | `sdio_drv.c`（收包失败时重复释放缓冲区）、`sdio_wrapper.c` |
| `espressif__esp_lcd_st7701` | 屏幕初始化 |
| `espressif__esp_lcd_touch_gt911` | 配置宏的字段顺序，否则 C++ 编译失败，标有 `Local fix` |
| `espressif__usb_host_msc` | U 盘就绪等待 5 秒改为 10 秒，标有 `Local fix` |
| `espressif__esp_cam_sensor` | 目前与官方版本相同 |

- `managed_components/` 不提交，改在里面的内容别人拿不到。要改就复制到 `components/` 并加 `override_path`。
- 版本锁在 `dependencies.lock.in`。组件管理器要求绝对路径，所以 `cmake/local_setup.cmake` 会在每个工程目录生成自己的 `dependencies.lock`（不提交）。
- 锁文件里的 `manifest_hash` 随组件管理器版本而变，2.5.2 及更早的版本会误判锁文件过期，所以 `local_setup.cmake` 要求 2.5.3 或以上。
- 改了 `main/idf_component.yml` 后，组件管理器会重新求解，**可能顺带升级无关组件**。编译一次、检查差异，再写回模板：

```bash
sed "s#$(pwd -P)#@PROJECT_ROOT@#" dependencies.lock > dependencies.lock.in
git diff dependencies.lock.in
```

## 硬件

| 部件 | 实测信息 |
|---|---|
| 主控 | ESP32-P4 **v1.3**，360MHz，32MB PSRAM。芯片版本低于 v3，需要 `CONFIG_ESP32P4_SELECTS_REV_LESS_V3` |
| Flash | 32MB，驱动只能映射前 16MB |
| Wi-Fi | ESP32-C6，SDIO 连接，跑 ESP-Hosted 从机固件 |
| 屏幕 / 触摸 | ST7701 MIPI-DSI 480×800 / GT911，I2C 地址 0x5D 或 0x14，每次复位后可能变 |
| 摄像头 / 音频 | OV5647 MIPI-CSI / ES8311 + NS4150 功放，单麦克风，没有回声参考通道 |

| 功能 | GPIO |
|---|---|
| I2C（音频、触摸、摄像头共用） | SDA 7，SCL 8 |
| I2S | MCLK 13，BCLK 12，WS 10，DIN 11，DOUT 9，功放使能 53 |
| 屏幕背光 / 复位；触摸复位 | 50（反相）/ 21；23 |
| SD 卡 | CLK 43，CMD 44，D0–D3 39–42，供电 45，检测 49 |
| ESP32-C6 SDIO | CLK 18，CMD 19，D0–D3 14–17，复位 54 |
| BOOT 键 / 日志串口 | 35 / TX 37，RX 38 |

分区表是 `partitions/v2/32m_single16m.csv`：应用 0x200000 起 6MB，资源 0x800000 起 8MB，**没有 OTA**，更新靠 USB 烧录。

GT911 必须**先复位、再探测地址**，驱动不能再次复位，否则地址变化会导致启动崩溃。

## 已知问题

- 每 5 轮做一次记忆总结，做完才开始说话，那一轮会多等几秒；结束对话时也会因此卡几秒。
- 播放开场白时状态仍是“连接中”，按 BOOT 无反应。
- 设备思考时用户说的半句话，可能被拼进下一句。
- 没有回声消除，不能靠说话打断。
- `Connection closed prematurely`、`SSL receive failed: -76` 在主动断开连接时会误报，可以忽略。`Detected flash size > 16 MB`、`LCD ID: FF FF FF` 也不影响运行。
- 阿里云的 TTS HTTP 备用地址返回 404，只有 WebSocket 通路可用。

## 验证状态（2026-12-28）

- 已在真机验证：编译、USB 烧录、触摸、屏幕配网、阿里云 LLM / ASR / TTS 的多轮语音对话。
- 未验证：GDB 断点调试、ESP32-C6 从机固件的编译和烧录、Windows 和 macOS 上编译。
