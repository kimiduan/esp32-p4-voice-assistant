#include "providers/aliyun/tts_cosyvoice.h"

#include "internal/http_util.h"
#include "internal/log_util.h"
#include "providers/aliyun/tts_cosyvoice_protocol.h"

#include <esp_log.h>
#include <http.h>
#include <web_socket.h>

#include <algorithm>
#include <utility>

#define TAG "INFINI_TTS"

namespace infini_ai {
namespace providers {
namespace {

namespace proto = aliyun_tts;
using internal::JoinUrl;
using internal::LogBodyOrRedacted;
using internal::LogSize;
using internal::NormalizeAuthHeader;

constexpr int kStreamingTtsChunkDurationMs = 60;
constexpr int kStreamingTtsPrebufferDurationMs = 180;

int CalculatePcmFrameDurationMs(size_t payload_size, int sample_rate) {
    if (sample_rate <= 0) {
        return 20;
    }
    const size_t samples = payload_size / sizeof(int16_t);
    if (samples == 0) {
        return 20;
    }
    const int duration_ms =
        static_cast<int>((samples * 1000ULL) / static_cast<uint64_t>(sample_rate));
    return duration_ms > 0 ? duration_ms : 20;
}

size_t CalculatePcmBytesForDurationMs(int sample_rate, int duration_ms) {
    if (sample_rate <= 0 || duration_ms <= 0) {
        return 0;
    }
    const uint64_t samples =
        (static_cast<uint64_t>(sample_rate) * static_cast<uint64_t>(duration_ms)) / 1000ULL;
    return static_cast<size_t>(samples) * sizeof(int16_t);
}

std::unique_ptr<AudioChunk> MakePcmAudioChunk(const uint8_t* data, size_t len, int sample_rate) {
    auto chunk = std::make_unique<AudioChunk>();
    chunk->encoding = AudioEncoding::kPcm;
    chunk->sample_rate = sample_rate;
    chunk->frame_duration_ms = CalculatePcmFrameDurationMs(len, sample_rate);
    chunk->data.assign(data, data + len);
    return chunk;
}

// Says goodbye and drops the caller's reference. If it was the last one this
// waits for the socket's receive task, so no callback runs afterwards.
void CloseAndRelease(std::shared_ptr<WebSocket>& websocket) {
    if (websocket != nullptr) {
        websocket->Close();
        websocket.reset();
    }
}

}  // namespace

TtsAliyunCosyvoice::TtsAliyunCosyvoice(
    const Platform& platform,
    const TtsConfig& config,
    ErrorCallback on_error,
    AudioCallback on_audio,
    StartCallback on_start,
    FinishCallback on_finish,
    int connect_id)
    : platform_(platform),
      config_(config),
      on_error_(std::move(on_error)),
      on_audio_(std::move(on_audio)),
      on_start_(std::move(on_start)),
      on_finish_(std::move(on_finish)),
      connect_id_(connect_id) {
}

TtsAliyunCosyvoice::~TtsAliyunCosyvoice() {
    StopStreaming();
}

bool TtsAliyunCosyvoice::SupportsStreaming() const {
    return proto::CanStream(config_);
}

std::shared_ptr<WebSocket> TtsAliyunCosyvoice::DetachStreamLocked() {
    if (streaming_ctx_ != nullptr) {
        streaming_ctx_->detached = true;
        streaming_ctx_.reset();
    }
    ResetStreamingBufferLocked();
    return std::move(streaming_websocket_);
}

void TtsAliyunCosyvoice::DropStream(const std::shared_ptr<StreamingContext>& ctx) {
    std::shared_ptr<WebSocket> websocket;
    {
        std::lock_guard<std::mutex> lock(streaming_mutex_);
        if (streaming_ctx_ == ctx) {
            websocket = DetachStreamLocked();
        }
    }
    CloseAndRelease(websocket);
}

void TtsAliyunCosyvoice::CompleteTask(const std::shared_ptr<StreamingContext>& ctx, bool success,
                                      const std::string& error_message) {
    bool notify = false;
    {
        std::lock_guard<std::mutex> state_lock(ctx->mutex);
        if (ctx->finished || ctx->failed) {
            return;
        }
        ctx->started = false;
        ctx->finished = success;
        ctx->failed = !success;
        ctx->pending_text.clear();
        ctx->error_message = error_message;
        notify = ctx->accepted;
    }
    if (notify && !ctx->detached) {
        NotifyFinished();
    }
}

void TtsAliyunCosyvoice::HandleStreamingData(
    const std::shared_ptr<StreamingContext>& ctx, WebSocket& websocket, int sample_rate,
    const char* data, size_t len, bool binary) {
    if (ctx->detached) {
        return;
    }
    if (binary) {
        AppendStreamingAudio(ctx, sample_rate, reinterpret_cast<const uint8_t*>(data), len);
        return;
    }

    proto::StreamingEvent event;
    if (!proto::ParseEvent(data, len, event)) {
        ESP_LOGW(TAG, "TTS: failed to parse streaming event");
        return;
    }

    if (event.name == "task-started") {
        ESP_LOGI(TAG, "TTS task started");
        std::string pending_text;
        std::string task_id;
        {
            std::lock_guard<std::mutex> state_lock(ctx->mutex);
            ctx->started = true;
            pending_text.swap(ctx->pending_text);
            task_id = ctx->task_id;
        }
        if (!pending_text.empty()) {
            websocket.Send(proto::BuildContinueTaskRequest(task_id, pending_text));
            websocket.Send(proto::BuildFinishTaskRequest(task_id));
            if (on_start_) {
                on_start_(pending_text);
            }
        }
    } else if (event.name == "task-finished") {
        ESP_LOGI(TAG, "TTS task finished");
        EmitBufferedAudio(ctx, sample_rate, true);
        CompleteTask(ctx, true, "");
    } else if (event.name == "task-failed") {
        ESP_LOGE(TAG, "TTS failed: %s", event.error_message.c_str());
        CompleteTask(ctx, false, event.error_message);
    } else if (event.name == "result-generated") {
        if (event.output_type == "sentence-end") {
            EmitBufferedAudio(ctx, sample_rate, true);
        }
    }
}

// Returns false when the text will not be spoken; on_finish_ is then not called.
bool TtsAliyunCosyvoice::StartStreaming(const std::string& text) {
    const auto settings = proto::ResolveStreamingSettings(config_);
    if (!proto::CanStream(config_)) {
        ESP_LOGW(TAG, "StartStreaming: websocket config unavailable");
        return false;
    }

    std::shared_ptr<WebSocket> stale_websocket;
    std::shared_ptr<WebSocket> websocket;
    std::shared_ptr<StreamingContext> ctx;
    std::string task_id = proto::GenerateTaskId();
    bool need_connect = false;
    {
        std::lock_guard<std::mutex> lock(streaming_mutex_);
        if (streaming_ctx_ != nullptr) {
            bool reusable = streaming_websocket_->IsConnected();
            if (reusable) {
                std::lock_guard<std::mutex> state_lock(streaming_ctx_->mutex);
                if (!streaming_ctx_->finished && !streaming_ctx_->failed) {
                    ESP_LOGW(TAG, "Streaming TTS already running");
                    return true;
                }
                reusable = !streaming_ctx_->failed;
            }
            if (reusable) {
                ESP_LOGI(TAG, "StartStreaming: reusing existing TTS websocket");
            } else {
                stale_websocket = DetachStreamLocked();
            }
        }

        if (streaming_ctx_ == nullptr) {
            streaming_websocket_ =
                platform_.create_websocket ? platform_.create_websocket(connect_id_) : nullptr;
            if (streaming_websocket_ != nullptr) {
                streaming_ctx_ = std::make_shared<StreamingContext>();
                need_connect = true;
            }
        }
        websocket = streaming_websocket_;
        ctx = streaming_ctx_;
        if (ctx != nullptr) {
            std::lock_guard<std::mutex> state_lock(ctx->mutex);
            ctx->task_id = task_id;
            ctx->pending_text = text;
            ctx->accepted = false;
            ctx->started = false;
            ctx->finished = false;
            ctx->failed = false;
            ctx->error_message.clear();
        }
        ResetStreamingBufferLocked();
    }
    CloseAndRelease(stale_websocket);
    if (ctx == nullptr) {
        ESP_LOGE(TAG, "Failed to create websocket for TTS");
        return false;
    }

    if (need_connect) {
        const int tts_sample_rate = settings.sample_rate;
        websocket->SetReceiveBufferSize(8192);
        websocket->SetHeader("Authorization", NormalizeAuthHeader(settings.auth_token).c_str());
        // The socket outlives its callbacks (its destructor waits for the receive
        // task), so a plain pointer is safe here and avoids a reference cycle.
        websocket->OnData([this, ctx, tts_sample_rate, socket = websocket.get()](
                              const char* data, size_t len, bool binary) {
            HandleStreamingData(ctx, *socket, tts_sample_rate, data, len, binary);
        });
        websocket->OnError([this, ctx](int error_code) {
            ESP_LOGE(TAG, "TTS websocket error: %d", error_code);
            CompleteTask(ctx, false, "WebSocket error: " + std::to_string(error_code));
        });
        websocket->OnDisconnected([this, ctx]() {
            ESP_LOGI(TAG, "TTS websocket disconnected");
            CompleteTask(ctx, false, "WebSocket disconnected");
        });

        ESP_LOGI(TAG, "TTS: connecting to %s", settings.websocket_url.c_str());
        if (!websocket->Connect(settings.websocket_url.c_str())) {
            ESP_LOGE(TAG, "TTS: failed to connect websocket");
            DropStream(ctx);
            return false;
        }
    }
    if (ctx->detached) {
        ESP_LOGI(TAG, "StartStreaming: stopped while connecting");
        return false;
    }

    bool connection_lost = false;
    {
        std::lock_guard<std::mutex> state_lock(ctx->mutex);
        connection_lost = ctx->failed;
        ctx->accepted = !connection_lost;
    }
    if (connection_lost) {
        ESP_LOGE(TAG, "TTS: connection lost before the task started");
        DropStream(ctx);
        return false;
    }
    std::string run_task = proto::BuildRunTaskRequest(config_, task_id);
    ESP_LOGI(TAG, "TTS: sending run-task, payload_len=%u", LogSize(run_task));
    if (!websocket->Send(run_task)) {
        ESP_LOGE(TAG, "TTS: failed to send run-task");
        bool already_reported = false;
        {
            std::lock_guard<std::mutex> state_lock(ctx->mutex);
            already_reported = ctx->finished || ctx->failed;
            ctx->failed = true;
        }
        DropStream(ctx);
        return already_reported;
    }
    return true;
}

bool TtsAliyunCosyvoice::SendText(const std::string& text) {
    if (text.empty()) {
        // Empty text primes/opens a fresh streaming session without content.
        return StartStreaming(text);
    }

    std::shared_ptr<WebSocket> websocket;
    std::string task_id;
    {
        std::lock_guard<std::mutex> lock(streaming_mutex_);
        if (streaming_ctx_ != nullptr && streaming_websocket_->IsConnected()) {
            std::lock_guard<std::mutex> state_lock(streaming_ctx_->mutex);
            if (!streaming_ctx_->finished && !streaming_ctx_->failed) {
                if (!streaming_ctx_->started) {
                    streaming_ctx_->pending_text = text;
                    ESP_LOGI(TAG, "SendText: queued text until task-started");
                    return true;
                }
                websocket = streaming_websocket_;
                task_id = streaming_ctx_->task_id;
            }
        }
    }
    if (websocket == nullptr) {
        ESP_LOGI(TAG, "SendText: TTS not running, starting a new session");
        return StartStreaming(text);
    }

    websocket->Send(proto::BuildContinueTaskRequest(task_id, text));
    websocket->Send(proto::BuildFinishTaskRequest(task_id));
    if (on_start_) {
        on_start_(text);
    }
    return true;
}

void TtsAliyunCosyvoice::StopStreaming() {
    std::shared_ptr<WebSocket> websocket;
    {
        std::lock_guard<std::mutex> lock(streaming_mutex_);
        websocket = DetachStreamLocked();
    }
    CloseAndRelease(websocket);
}

bool TtsAliyunCosyvoice::Synthesize(const CancellationToken& cancel, const std::string& text) {
    if (text.empty()) {
        ReportError("TTS text is empty");
        return false;
    }
    if (!on_audio_) {
        ReportError("TTS audio callback is not configured");
        return false;
    }
    if (config_.api_key.empty()) {
        ReportError("TTS access token is empty");
        return false;
    }

    auto http = platform_.create_http ? platform_.create_http(connect_id_) : nullptr;
    if (http == nullptr) {
        ReportError("Failed to create TTS HTTP client");
        return false;
    }

    std::string request_body = proto::BuildHttpSpeechRequest(config_, text);
    if (request_body.empty()) {
        ReportError("Failed to build TTS HTTP request");
        return false;
    }

    http->SetTimeout(config_.timeout_ms);
    http->SetHeader("Authorization", NormalizeAuthHeader(config_.api_key));
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Accept", "audio/pcm");
    http->SetContent(std::move(request_body));

    const std::string url = JoinUrl(proto::ResolveHttpBaseUrl(config_), proto::ResolveSpeechPath(config_));
    ESP_LOGI(TAG, "TTS HTTP synth: model=%s voice=%s sample_rate=%d",
             proto::ResolveModel(config_).c_str(), proto::ResolveVoice(config_).c_str(),
             proto::ResolveSampleRate(config_));
    if (!http->Open("POST", url)) {
        ReportError("TTS HTTP connection failed");
        return false;
    }
    if (cancel.IsCancelled()) {
        http->Close();
        return false;
    }

    const int status_code = http->GetStatusCode();
    if (status_code != 200) {
        const std::string response_body = http->ReadAll();
        ESP_LOGE(TAG, "TTS HTTP request failed, status=%d, body_len=%u, detail=%s",
                 status_code, LogSize(response_body), LogBodyOrRedacted(response_body));
        http->Close();
        ReportError(Error{"aliyun", "tts.synthesize", "TTS HTTP request failed",
                          status_code, IsRetryableHttpStatus(status_code)});
        return false;
    }

    const int sample_rate = proto::ResolveSampleRate(config_);
    std::vector<uint8_t> pending;
    char buffer[1024];
    bool emitted_audio = false;
    while (true) {
        if (cancel.IsCancelled()) {
            http->Close();
            return false;
        }
        const int bytes_read = http->Read(buffer, sizeof(buffer));
        if (bytes_read < 0) {
            http->Close();
            ReportError("TTS HTTP audio stream failed");
            return false;
        }
        if (bytes_read == 0) {
            break;
        }

        pending.insert(pending.end(), reinterpret_cast<const uint8_t*>(buffer),
                       reinterpret_cast<const uint8_t*>(buffer) + bytes_read);
        const size_t pcm_bytes = pending.size() & ~static_cast<size_t>(sizeof(int16_t) - 1);
        if (pcm_bytes == 0) {
            continue;
        }
        on_audio_(MakePcmAudioChunk(pending.data(), pcm_bytes, sample_rate));
        emitted_audio = true;
        pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(pcm_bytes));
    }

    http->Close();
    if (!pending.empty()) {
        ESP_LOGW(TAG, "Dropping trailing TTS HTTP PCM bytes: %u", LogSize(pending.size()));
    }
    if (!emitted_audio) {
        ReportError("TTS HTTP returned empty audio");
        return false;
    }
    return true;
}

void TtsAliyunCosyvoice::ResetStreamingBufferLocked() {
    streaming_audio_buffer_.clear();
    streaming_audio_buffer_primed_ = false;
}

std::vector<std::unique_ptr<AudioChunk>> TtsAliyunCosyvoice::TakeBufferedChunksLocked(
    int sample_rate, bool flush_all) {
    std::vector<std::unique_ptr<AudioChunk>> chunks;
    if (sample_rate <= 0) {
        ResetStreamingBufferLocked();
        return chunks;
    }

    size_t chunk_bytes = CalculatePcmBytesForDurationMs(sample_rate, kStreamingTtsChunkDurationMs);
    size_t prebuffer_bytes = CalculatePcmBytesForDurationMs(sample_rate, kStreamingTtsPrebufferDurationMs);
    chunk_bytes &= ~static_cast<size_t>(sizeof(int16_t) - 1);
    prebuffer_bytes &= ~static_cast<size_t>(sizeof(int16_t) - 1);
    if (chunk_bytes == 0) {
        chunk_bytes = sizeof(int16_t);
    }

    if (flush_all) {
        size_t pcm_bytes = streaming_audio_buffer_.size() & ~static_cast<size_t>(sizeof(int16_t) - 1);
        if (pcm_bytes > 0) {
            chunks.push_back(MakePcmAudioChunk(streaming_audio_buffer_.data(), pcm_bytes, sample_rate));
        }
        if (pcm_bytes != streaming_audio_buffer_.size()) {
            ESP_LOGW(TAG, "Dropping trailing TTS PCM bytes: %u",
                     LogSize(streaming_audio_buffer_.size() - pcm_bytes));
        }
        ResetStreamingBufferLocked();
        return chunks;
    }

    if (!streaming_audio_buffer_primed_) {
        if (streaming_audio_buffer_.size() < prebuffer_bytes) {
            return chunks;
        }
        streaming_audio_buffer_primed_ = true;
        ESP_LOGI(TAG, "TTS playback buffer primed: %u bytes", LogSize(streaming_audio_buffer_.size()));
    }

    size_t available_bytes = streaming_audio_buffer_.size() & ~static_cast<size_t>(sizeof(int16_t) - 1);
    while (available_bytes >= chunk_bytes) {
        chunks.push_back(MakePcmAudioChunk(streaming_audio_buffer_.data(), chunk_bytes, sample_rate));
        streaming_audio_buffer_.erase(
            streaming_audio_buffer_.begin(),
            streaming_audio_buffer_.begin() + static_cast<std::ptrdiff_t>(chunk_bytes));
        available_bytes = streaming_audio_buffer_.size() & ~static_cast<size_t>(sizeof(int16_t) - 1);
    }
    return chunks;
}

void TtsAliyunCosyvoice::EmitBufferedAudio(
    const std::shared_ptr<StreamingContext>& ctx, int sample_rate, bool flush_all) {
    std::vector<std::unique_ptr<AudioChunk>> chunks;
    {
        std::lock_guard<std::mutex> lock(streaming_mutex_);
        if (streaming_ctx_ != ctx) {
            return;
        }
        chunks = TakeBufferedChunksLocked(sample_rate, flush_all);
    }
    if (!on_audio_) {
        return;
    }
    for (auto& chunk : chunks) {
        // on_audio_ may block while the playback queue is full; re-check so that
        // an interruption takes effect after at most one chunk.
        if (ctx->detached) {
            return;
        }
        on_audio_(std::move(chunk));
    }
}

void TtsAliyunCosyvoice::AppendStreamingAudio(
    const std::shared_ptr<StreamingContext>& ctx, int sample_rate, const uint8_t* data, size_t len) {
    if (data == nullptr || len == 0) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(streaming_mutex_);
        if (streaming_ctx_ != ctx) {
            return;
        }
        streaming_audio_buffer_.insert(streaming_audio_buffer_.end(), data, data + len);
    }
    EmitBufferedAudio(ctx, sample_rate, false);
}

void TtsAliyunCosyvoice::NotifyFinished() {
    if (on_finish_) {
        on_finish_();
    }
}

void TtsAliyunCosyvoice::ReportError(const Error& error) const {
    if (on_error_) {
        on_error_(error);
    }
}

void TtsAliyunCosyvoice::ReportError(const std::string& message) const {
    ReportError(Error{"aliyun", "tts", message, 0, false});
}

}  // namespace providers
}  // namespace infini_ai
