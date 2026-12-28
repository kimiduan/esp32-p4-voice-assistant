#include "http_protocol.h"

#include "board.h"
#include "infini_ai_config_loader.h"
#include "settings.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>
#include <utility>

#define TAG "HTTP"

namespace {

// ---- Host policy: conversation memory ---------------------------------------

constexpr const char* kMemoryNamespace = "memory";
constexpr const char* kMemoryKey = "summary";
constexpr int kSummarizeEveryTurns = 5;
constexpr int kMaxMemoryCodePoints = 500;
constexpr const char* kMemoryClearedReply = "好的，当前记忆已经清除。";
constexpr const char* kMemoryContextPrefix =
    "Long-term memory summary about the user and your relationship. Use it only as background context and do not quote it verbatim:\n";
constexpr const char* kMemorySummarySystemPrompt =
    "You are a long-term conversation memory summarizer. Merge the existing memory summary and the recent dialogue into an updated long-term memory summary for future chats. "
    "Keep only stable preferences, recurring interaction patterns, important agreements, long-running projects, relationship clues, and durable facts. "
    "Ignore one-off small talk, temporary emotions, transient tasks, and details with no lasting value. "
    "Return a single plain-text paragraph in concise Chinese, with no title, no bullets, no markdown, no explanation, and no more than 500 Chinese characters.";

// ---- Host policy: camera tool ----------------------------------------------

constexpr const char* kCameraToolName = "self.camera.take_photo";
constexpr const char* kCameraToolDescription =
    "Always remember you have a camera. If the user asks you to see, look at, identify, read, inspect, compare, or describe something in front of the device, call this tool first.";
constexpr const char* kCameraToolParametersJson =
    "{\"type\":\"object\",\"properties\":{\"question\":{\"type\":\"string\",\"description\":\"The question to answer about the captured photo.\"}},\"required\":[\"question\"]}";

std::string TrimWhitespace(const std::string& value) {
    size_t start = 0;
    while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start])) != 0) {
        ++start;
    }
    size_t end = value.size();
    while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
        --end;
    }
    return value.substr(start, end - start);
}

bool IsClearMemoryCommandText(const std::string& value) {
    std::string trimmed = TrimWhitespace(value);
    // Strip a few trailing punctuation marks.
    static const char* kIgnorableSuffixes[] = {
        ".", "!", "?", "。", "！", "？", "，", "、", "；", "：",
    };
    bool changed = true;
    while (changed && !trimmed.empty()) {
        changed = false;
        for (const char* suffix : kIgnorableSuffixes) {
            const size_t len = std::strlen(suffix);
            if (trimmed.size() >= len && trimmed.compare(trimmed.size() - len, len, suffix) == 0) {
                trimmed.erase(trimmed.size() - len);
                trimmed = TrimWhitespace(trimmed);
                changed = true;
                break;
            }
        }
    }
    static const char* kCommands[] = {
        "清除记忆的命令", "清除记忆", "清空记忆", "删除记忆",
    };
    for (const char* command : kCommands) {
        if (trimmed == command) {
            return true;
        }
    }
    return false;
}

}  // namespace

// ---- Platform / session construction ---------------------------------------

infini_ai::Platform HttpProtocol::BuildPlatform() {
    auto* board = &Board::GetInstance();
    infini_ai::Platform platform;
    platform.create_http = [board](int connect_id) {
        auto network = board->GetNetwork();
        return network != nullptr ? network->CreateHttp(connect_id) : nullptr;
    };
    platform.create_websocket = [board](int connect_id) {
        auto network = board->GetNetwork();
        return network != nullptr ? network->CreateWebSocket(connect_id) : nullptr;
    };
    platform.get_string = [](const std::string& ns, const std::string& key, std::string& value) {
        Settings settings(ns, false);
        return settings.TryGetString(key, value);
    };
    platform.get_int = [](const std::string& ns, const std::string& key, int32_t& value) {
        Settings settings(ns, false);
        return settings.TryGetInt(key, value);
    };
    platform.get_bool = [](const std::string& ns, const std::string& key, bool& value) {
        Settings settings(ns, false);
        return settings.TryGetBool(key, value);
    };
    platform.set_string = [](const std::string& ns, const std::string& key, const std::string& value) {
        Settings settings(ns, true);
        if (value.empty()) {
            settings.EraseKey(key);
        } else {
            settings.SetString(key, value);
        }
        return true;
    };
    return platform;
}

bool HttpProtocol::ProbeServer(int timeout_ms, std::string& error_message, ProbeFailure* failure) {
    if (failure != nullptr) {
        *failure = ProbeFailure::kNone;
    }

    infini_ai::Config config;
    std::string system_prompt;
    if (!LoadInfiniAiConfig(config, system_prompt, error_message)) {
        if (failure != nullptr) {
            *failure = ProbeFailure::kConfig;
        }
        return false;
    }

    auto client = infini_ai::Client::Create(BuildPlatform(), config, &error_message);
    if (client == nullptr) {
        if (failure != nullptr) {
            *failure = ProbeFailure::kConfig;
        }
        return false;
    }

    infini_ai::Error error;
    if (!client->Probe(timeout_ms, error)) {
        error_message = error.message.empty() ? error.ToString() : error.message;
        if (failure != nullptr) {
            *failure = ProbeFailure::kConnection;
        }
        return false;
    }
    return true;
}

HttpProtocol::HttpProtocol() = default;

HttpProtocol::~HttpProtocol() {
    if (session_ != nullptr) {
        session_->Close();
    }
    ReleaseSession();
}

void HttpProtocol::ReleaseSession() {
    if (event_gate_ != nullptr) {
        std::lock_guard<std::mutex> lock(event_gate_->mutex);
        event_gate_->open = false;
    }
    event_gate_.reset();

    if (session_ == nullptr) {
        client_.reset();
        return;
    }
    session_->AbortReply();

    // Destroying the session waits for its workers, which may be inside a network
    // request, so it must not happen on the main loop. The session refers to the
    // client: members are destroyed in reverse order, the session goes first.
    struct Retired {
        std::unique_ptr<infini_ai::Client> client;
        std::unique_ptr<infini_ai::VoiceChatSession> session;
    };
    auto* retired = new Retired{std::move(client_), std::move(session_)};
    auto release = [](void* arg) {
        delete static_cast<Retired*>(arg);
        ESP_LOGI(TAG, "Session released");
        vTaskDelete(NULL);
    };
    if (xTaskCreate(release, "session_release", 6144, retired, 2, NULL) != pdPASS) {
        ESP_LOGW(TAG, "No memory for the release task, releasing the session in place");
        delete retired;
    }
}

bool HttpProtocol::BuildSession(std::string& error_message) {
    infini_ai::Config config;
    std::string system_prompt;
    if (!LoadInfiniAiConfig(config, system_prompt, error_message)) {
        return false;
    }
    if (system_prompt.empty()) {
        ESP_LOGW(TAG, "System prompt is empty");
    }
    

    // Tear down any previous session/client BEFORE building new ones, in the
    // right order: the session (which owns ASR/TTS WebSockets and worker tasks)
    // holds references into the client, so it must be destroyed first. Without
    // this, a stale session would outlive its client and leak its sockets/tasks,
    // eventually exhausting file descriptors ("Failed to create socket").
    ReleaseSession();

    client_ = infini_ai::Client::Create(BuildPlatform(), config, &error_message);
    if (client_ == nullptr) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_prompt_ = system_prompt;
    }

    auto gate = std::make_shared<EventGate>();
    event_gate_ = gate;

    infini_ai::SessionCallbacks callbacks;
    callbacks.on_asr_text = [this, gate](const std::string& text) {
        std::lock_guard<std::mutex> lock(gate->mutex);
        if (gate->open) {
            EmitText("asr", text.c_str());
        }
    };
    callbacks.on_assistant_sentence = [this, gate](const std::string& text) {
        std::lock_guard<std::mutex> lock(gate->mutex);
        if (gate->open) {
            EmitTts("sentence_start", text.c_str());
        }
    };
    callbacks.on_audio_chunk = [this, gate](std::unique_ptr<infini_ai::AudioChunk> chunk) {
        // The gate is not held while pushing, which blocks when the queue is full;
        // from there on `this` is not used anymore.
        std::function<void(std::unique_ptr<AudioStreamPacket>)> deliver;
        {
            std::lock_guard<std::mutex> lock(gate->mutex);
            if (!gate->open) {
                return;
            }
            last_incoming_time_ = std::chrono::steady_clock::now();
            deliver = on_incoming_audio_;
        }
        if (deliver == nullptr || chunk == nullptr) {
            return;
        }
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = chunk->sample_rate;
        packet->frame_duration = chunk->frame_duration_ms;
        packet->timestamp = 0;
        packet->payload = std::move(chunk->data);
        deliver(std::move(packet));
    };
    callbacks.on_emotion = [this, gate](const std::string& emotion) {
        std::lock_guard<std::mutex> lock(gate->mutex);
        if (gate->open) {
            EmitLlmEmotion(emotion.c_str());
        }
    };
    callbacks.on_state_changed = [this, gate](infini_ai::SessionState state) {
        std::lock_guard<std::mutex> lock(gate->mutex);
        if (!gate->open) {
            return;
        }
        switch (state) {
            case infini_ai::SessionState::kSpeaking:
                tts_playback_active_ = true;
                EmitTts("start");
                break;
            case infini_ai::SessionState::kIdle:
                if (tts_playback_active_.exchange(false)) {
                    EmitTts("stop");
                }
                break;
            default:
                break;
        }
    };
    callbacks.on_error = [this, gate](const infini_ai::Error& error) {
        std::lock_guard<std::mutex> lock(gate->mutex);
        if (gate->open) {
            SetError(error.message.empty() ? error.ToString() : error.message);
        }
    };

    session_ = client_->CreateVoiceSession(std::move(callbacks));
    if (session_ == nullptr) {
        error_message = "Failed to create voice session";
        return false;
    }

    session_->SetSystemPrompt(system_prompt);

    // Long-term memory plugin (host-configured).
    infini_ai::SummarizingMemoryOptions memory_options;
    memory_options.storage_namespace = kMemoryNamespace;
    memory_options.storage_key = kMemoryKey;
    memory_options.summarizer_system_prompt = kMemorySummarySystemPrompt;
    memory_options.context_prefix = kMemoryContextPrefix;
    memory_options.summarize_every_turns = kSummarizeEveryTurns;
    memory_options.max_summary_code_points = kMaxMemoryCodePoints;
    session_->SetMemory(client_->CreateSummarizingMemory(memory_options));

    // Camera tool (host policy): captures a frame and asks the vision model.
    if (Board::GetInstance().GetCamera() != nullptr && config.vision.IsConfigured()) {
        infini_ai::Tool camera_tool;
        camera_tool.definition.name = kCameraToolName;
        camera_tool.definition.description = kCameraToolDescription;
        camera_tool.definition.parameters_json = kCameraToolParametersJson;
        // Host-provided intent keywords: when the user says any of these, run the
        // camera tool directly instead of waiting for the model to call it.
        camera_tool.intent_keywords = {
            "摄像头", "相机", "镜头", "拍照", "拍一个", "拍一张", "照片", "看一下", "看一看",
        };
        infini_ai::Client* client = client_.get();
        camera_tool.execute = [client](const infini_ai::CancellationToken& cancel,
                                       const infini_ai::ToolCall& call) -> std::string {
            if (cancel.IsCancelled()) {
                return "";
            }
            Camera* camera = Board::GetInstance().GetCamera();
            if (camera == nullptr) {
                return "相机工具调用失败：当前设备没有可用摄像头。";
            }
            std::string question = "请描述当前画面。";
            if (!call.arguments_json.empty()) {
                cJSON* args = cJSON_Parse(call.arguments_json.c_str());
                if (args != nullptr) {
                    cJSON* q = cJSON_GetObjectItem(args, "question");
                    if (cJSON_IsString(q) && q->valuestring != nullptr && q->valuestring[0] != '\0') {
                        question = q->valuestring;
                    }
                    cJSON_Delete(args);
                }
            }
            std::string jpeg;
            if (!camera->Capture() || !camera->EncodeCapturedJpeg(jpeg, 80) || jpeg.empty()) {
                return "相机工具调用失败：照片编码失败。";
            }
            auto vision = client->CreateVisionService(nullptr);
            std::string answer;
            if (vision == nullptr || !vision->Explain(cancel, question, jpeg, answer) || answer.empty()) {
                return "相机工具调用失败：视觉识别结果为空。";
            }
            return answer;
        };
        session_->RegisterTool(std::move(camera_tool));
    }

    return true;
}

// ---- Protocol interface ----------------------------------------------------

bool HttpProtocol::Start() {
    return true;
}

bool HttpProtocol::OpenAudioChannel() {
    std::string error_message;
    if (!BuildSession(error_message)) {
        SetError(error_message);
        return false;
    }

    error_occurred_ = false;
    session_id_ = Board::GetInstance().GetUuid() + "-" + std::to_string(esp_timer_get_time());
    last_incoming_time_ = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_wake_word_.clear();
    }

    // Open with a greeting turn (the session asks the LLM and speaks the reply).
    if (!session_->Open("Hello")) {
        SetError("Failed to open AI session");
        return false;
    }

    channel_opened_ = true;
    if (on_connected_ != nullptr) {
        on_connected_();
    }
    if (on_audio_channel_opened_ != nullptr) {
        on_audio_channel_opened_();
    }
    return true;
}

void HttpProtocol::CloseAudioChannel(bool send_goodbye) {
    (void)send_goodbye;
    if (!channel_opened_.exchange(false)) {
        return;
    }

    recording_ = false;
    tts_playback_active_ = false;
    if (session_ != nullptr) {
        session_->Close();  // stops the turn and the streams, flushes memory
    }
    // Release the session (worker tasks + ASR/TTS WebSockets) and the client now
    // so sockets/fds are reclaimed on disconnect instead of lingering until the
    // next OpenAudioChannel.
    ReleaseSession();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_wake_word_.clear();
        pending_listening_mode_.store(kListeningModeManualStop);
    }

    if (on_disconnected_ != nullptr) {
        on_disconnected_();
    }
    if (on_audio_channel_closed_ != nullptr) {
        on_audio_channel_closed_();
    }
}

bool HttpProtocol::IsAudioChannelOpened() const {
    return channel_opened_ && !error_occurred_ && !IsTimeout();
}

bool HttpProtocol::IsTtsPlaybackActive() const {
    return tts_playback_active_.load();
}

bool HttpProtocol::SendAudio(std::unique_ptr<AudioStreamPacket> packet) {
    if (!channel_opened_ || packet == nullptr || packet->payload.empty()) {
        return true;
    }

    // Drop mic audio while TTS is playing (unless realtime mode), matching the
    // half-duplex device behavior.
    if (tts_playback_active_ && pending_listening_mode_.load() != kListeningModeRealtime) {
        last_incoming_time_ = std::chrono::steady_clock::now();
        return true;
    }

    if (recording_ && session_ != nullptr) {
        session_->PushAudio(packet->payload);
    }
    last_incoming_time_ = std::chrono::steady_clock::now();
    return true;
}

ListeningMode HttpProtocol::GetPreferredListeningMode(ListeningMode mode) const {
    // The HTTP path always uses manual-stop turn-taking.
    return mode == kListeningModeManualStop ? mode : kListeningModeManualStop;
}

bool HttpProtocol::RequestLlmReply(const std::string& text) {
    if (!channel_opened_ || text.empty() || session_ == nullptr) {
        return false;
    }
    recording_ = false;
    if (TryHandleClearMemoryCommand(text)) {
        return true;
    }
    return session_->SubmitUserText(text);
}

void HttpProtocol::SendWakeWordDetected(const std::string& wake_word) {
    std::lock_guard<std::mutex> lock(mutex_);
    last_wake_word_ = wake_word;
}

infini_ai::ListeningMode ToSdkListeningMode(ListeningMode mode) {
    switch (mode) {
        case kListeningModeRealtime:
            return infini_ai::ListeningMode::kRealtime;
        case kListeningModeManualStop:
            return infini_ai::ListeningMode::kManualStop;
        default:
            return infini_ai::ListeningMode::kAutoStop;
    }
}

void HttpProtocol::SendStartListening(ListeningMode mode) {
    pending_listening_mode_.store(mode);
    if (!channel_opened_ || session_ == nullptr) {
        return;
    }
    // Defensive: being asked to listen means TTS playback is over. Clear the
    // mic-gate flag in case a stale TTS-finish event did not arrive.
    tts_playback_active_ = false;
    recording_ = true;
    session_->StartListening(ToSdkListeningMode(mode));
}

void HttpProtocol::SendStopListening() {
    recording_ = false;
    if (!channel_opened_ || session_ == nullptr) {
        return;
    }
    session_->StopListening();
}

void HttpProtocol::SendFinishAsrTask() {
    // The session finalizes ASR on StopListening; finish-task is folded in.
    SendStopListening();
}

void HttpProtocol::SendAbortSpeaking(AbortReason reason) {
    (void)reason;
    recording_ = false;
    tts_playback_active_ = false;
    if (session_ != nullptr) {
        session_->AbortReply();
    }
    EmitTts("stop");
}

void HttpProtocol::SendMcpMessage(const std::string& message) {
    (void)message;
    ESP_LOGW(TAG, "MCP passthrough is not supported in HTTP direct mode");
}

bool HttpProtocol::SendText(const std::string& text) {
    (void)text;
    return true;
}

void HttpProtocol::OnTtsStartCallback(std::function<void(const std::string&)> callback) {
    on_tts_start_callback_ = std::move(callback);
}

// ---- Clear-memory command (host policy) ------------------------------------

bool HttpProtocol::TryHandleClearMemoryCommand(const std::string& user_text) {
    if (!IsClearMemoryCommandText(user_text)) {
        return false;
    }
    if (session_ != nullptr) {
        session_->AbortReply();
        session_->ClearMemory();
    }
    // Show the canned confirmation (also drives TTS via the Application's
    // sentence_start handling).
    EmitText("asr", user_text.c_str());
    EmitTts("sentence_start", kMemoryClearedReply);
    EmitTts("stop");
    ESP_LOGI(TAG, "Clear-memory command handled");
    return true;
}

// ---- Event translation -----------------------------------------------------

void HttpProtocol::EmitJson(cJSON* root) {
    if (root == nullptr || on_incoming_json_ == nullptr) {
        return;
    }
    on_incoming_json_(root);
    last_incoming_time_ = std::chrono::steady_clock::now();
}

void HttpProtocol::EmitText(const char* type, const char* text) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", type);
    cJSON_AddStringToObject(root, "text", text);
    EmitJson(root);
    cJSON_Delete(root);
}

void HttpProtocol::EmitTts(const char* state, const char* text) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "tts");
    cJSON_AddStringToObject(root, "state", state);
    if (text != nullptr) {
        cJSON_AddStringToObject(root, "text", text);
    }
    EmitJson(root);
    cJSON_Delete(root);
}

void HttpProtocol::EmitLlmEmotion(const char* emotion) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "llm");
    cJSON_AddStringToObject(root, "emotion", emotion);
    EmitJson(root);
    cJSON_Delete(root);
}
