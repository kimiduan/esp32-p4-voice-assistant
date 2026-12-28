#include "providers/aliyun/asr_paraformer.h"

#include "internal/http_util.h"
#include "internal/log_util.h"
#include "providers/aliyun/asr_paraformer_protocol.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <web_socket.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <map>
#include <utility>

#define TAG "INFINI_ASR"

namespace infini_ai {
namespace providers {
namespace {

namespace proto = aliyun_asr;
using internal::LogSize;
using internal::NormalizeAuthHeader;

constexpr int kSyntheticSentenceKeyBase = 1000000000;

struct AsrSentence {
    std::string text;
    bool is_final = false;
};

// Buffered (one-shot) transcription state, owned by the WebSocket callbacks.
struct SessionState {
    std::mutex mutex;
    std::condition_variable cv;
    bool started = false;
    bool finished = false;
    bool failed = false;
    std::string error_message;
    std::map<int, AsrSentence> sentences;
    int next_synthetic_sentence_key = kSyntheticSentenceKeyBase;
};

void AppendTranscriptSegment(std::string& transcription, const std::string& segment) {
    if (segment.empty()) {
        return;
    }
    if (!transcription.empty()) {
        const unsigned char last = static_cast<unsigned char>(transcription.back());
        const unsigned char first = static_cast<unsigned char>(segment.front());
        if (std::isalnum(last) != 0 && std::isalnum(first) != 0) {
            transcription.push_back(' ');
        }
    }
    transcription += segment;
}

std::string JoinSentences(const std::map<int, AsrSentence>& sentences) {
    std::string transcription;
    for (const auto& entry : sentences) {
        AppendTranscriptSegment(transcription, entry.second.text);
    }
    return transcription;
}

int ChunkPackets(const AsrConfig& config) {
    return std::max(config.aliyun.chunk_packets, 1);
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

AsrAliyunParaformer::AsrAliyunParaformer(
    const Platform& platform,
    const AsrConfig& config,
    ErrorCallback on_error,
    SentenceCallback on_sentence,
    int connect_id)
    : platform_(platform),
      config_(config),
      on_error_(std::move(on_error)),
      on_sentence_(std::move(on_sentence)),
      connect_id_(connect_id) {
}

AsrAliyunParaformer::~AsrAliyunParaformer() {
    StopStreaming();
}

bool AsrAliyunParaformer::SupportsStreaming() const {
    return proto::CanStream(config_);
}

std::shared_ptr<WebSocket> AsrAliyunParaformer::DetachStreamLocked() {
    if (streaming_ctx_ != nullptr) {
        streaming_ctx_->detached = true;
        streaming_ctx_.reset();
    }
    return std::move(streaming_websocket_);
}

void AsrAliyunParaformer::DropStream(const std::shared_ptr<StreamingContext>& ctx) {
    std::shared_ptr<WebSocket> websocket;
    {
        std::lock_guard<std::mutex> lock(streaming_mutex_);
        if (streaming_ctx_ == ctx) {
            websocket = DetachStreamLocked();
        }
    }
    CloseAndRelease(websocket);
}

bool AsrAliyunParaformer::StartStreaming() {
    if (!proto::CanStream(config_)) {
        ESP_LOGW(TAG, "StartStreaming: websocket config unavailable");
        return false;
    }

    const auto settings = proto::ResolveSettings(config_);
    ESP_LOGI(TAG, "StartStreaming: url=%s", settings.websocket_url.c_str());

    std::shared_ptr<WebSocket> stale_websocket;
    std::shared_ptr<WebSocket> websocket;
    std::shared_ptr<StreamingContext> ctx;
    {
        std::lock_guard<std::mutex> lock(streaming_mutex_);
        if (streaming_ctx_ != nullptr) {
            bool stale = false;
            {
                std::lock_guard<std::mutex> state_lock(streaming_ctx_->mutex);
                stale = streaming_ctx_->failed || streaming_ctx_->finished;
            }
            if (!stale) {
                ESP_LOGW(TAG, "Streaming ASR already running");
                return true;
            }
            ESP_LOGI(TAG, "StartStreaming: replacing the previous ASR stream");
            stale_websocket = DetachStreamLocked();
        }

        streaming_websocket_ =
            platform_.create_websocket ? platform_.create_websocket(connect_id_) : nullptr;
        if (streaming_websocket_ != nullptr) {
            streaming_ctx_ = std::make_shared<StreamingContext>();
            streaming_ctx_->task_id = proto::GenerateTaskId();
        }
        websocket = streaming_websocket_;
        ctx = streaming_ctx_;
    }
    CloseAndRelease(stale_websocket);
    if (websocket == nullptr) {
        ReportError("Failed to create streaming ASR websocket");
        return false;
    }

    websocket->SetReceiveBufferSize(8192);
    websocket->SetHeader("Authorization", NormalizeAuthHeader(settings.auth_token).c_str());
    websocket->OnData([this, ctx](const char* data, size_t len, bool binary) {
        if (binary) {
            return;
        }
        proto::StreamingEvent event;
        if (!proto::ParseEvent(data, len, event)) {
            std::lock_guard<std::mutex> lock(ctx->mutex);
            ctx->failed = true;
            ctx->error_message = "Invalid streaming ASR response";
            ctx->cv.notify_all();
            return;
        }

        std::string sentence_text;
        bool should_emit_sentence = false;
        {
            std::lock_guard<std::mutex> lock(ctx->mutex);
            if (event.name == "task-started") {
                ctx->started = true;
                ctx->cv.notify_all();
                return;
            }
            if (event.name == "result-generated") {
                if (event.sentence_end && !event.text.empty()) {
                    ctx->transcription = event.text;
                    sentence_text = event.text;
                    should_emit_sentence = true;
                }
            }
            if (event.name == "task-finished") {
                ctx->finished = true;
                ctx->cv.notify_all();
                return;
            }
            if (event.name == "task-failed") {
                ctx->failed = true;
                if (!event.error_code.empty() && !event.error_message.empty()) {
                    ctx->error_message = event.error_code + ": " + event.error_message;
                } else if (!event.error_message.empty()) {
                    ctx->error_message = event.error_message;
                } else {
                    ctx->error_message = "Streaming ASR task failed";
                }
                ctx->cv.notify_all();
                return;
            }
        }

        if (should_emit_sentence && on_sentence_ && !ctx->detached) {
            on_sentence_(sentence_text);
        }
    });

    websocket->OnError([ctx](int error_code) {
        std::lock_guard<std::mutex> lock(ctx->mutex);
        if (!ctx->finished) {
            ctx->failed = true;
            ctx->error_message = "Streaming ASR websocket error: " + std::to_string(error_code);
        }
        ctx->cv.notify_all();
    });

    websocket->OnDisconnected([ctx]() {
        std::lock_guard<std::mutex> lock(ctx->mutex);
        if (!ctx->finished && !ctx->failed) {
            ctx->failed = true;
            ctx->error_message = "Streaming ASR websocket disconnected";
        }
        ctx->cv.notify_all();
    });

    if (!websocket->Connect(settings.websocket_url.c_str())) {
        ReportError("Streaming ASR websocket connect failed");
        DropStream(ctx);
        return false;
    }

    const std::string run_task = proto::BuildRunTaskRequest(config_, ctx->task_id);
    if (run_task.empty() || !websocket->Send(run_task)) {
        ReportError("Failed to send streaming ASR run-task");
        DropStream(ctx);
        return false;
    }

    std::string error_message;
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(config_.timeout_ms);
        std::unique_lock<std::mutex> lock(ctx->mutex);
        if (!ctx->cv.wait_until(lock, deadline, [ctx]() { return ctx->started || ctx->failed; })) {
            error_message = "Streaming ASR task-started timeout";
        } else if (ctx->failed) {
            error_message = ctx->error_message.empty() ? "Streaming ASR failed" : ctx->error_message;
        }
    }
    if (!error_message.empty()) {
        ReportError(error_message);
        DropStream(ctx);
        return false;
    }

    ESP_LOGI(TAG, "Streaming ASR started successfully");
    return true;
}

bool AsrAliyunParaformer::SendAudio(const std::vector<uint8_t>& opus_packet) {
    std::shared_ptr<WebSocket> dead_websocket;
    std::string error_message;
    {
        std::lock_guard<std::mutex> lock(streaming_mutex_);
        if (streaming_ctx_ == nullptr) {
            ESP_LOGW(TAG, "SendAudio: no active ASR session");
            return false;
        }

        bool ended = false;
        {
            std::lock_guard<std::mutex> state_lock(streaming_ctx_->mutex);
            ended = streaming_ctx_->failed || streaming_ctx_->finished;
            if (streaming_ctx_->failed) {
                error_message = streaming_ctx_->error_message;
            }
        }
        if (!ended) {
            return SendAudioLocked(opus_packet);
        }
        dead_websocket = DetachStreamLocked();
    }
    CloseAndRelease(dead_websocket);
    if (!error_message.empty()) {
        ReportError(error_message);
    }
    return false;
}

bool AsrAliyunParaformer::SendAudioLocked(const std::vector<uint8_t>& opus_packet) {
    if (!streaming_ctx_->headers_sent) {
        std::string opus_head_page = proto::BuildOpusHeadPage(
            proto::kInputSampleRateHz, streaming_ctx_->serial, streaming_ctx_->sequence++);
        if (!streaming_websocket_->Send(opus_head_page.data(), opus_head_page.size(), true)) {
            ReportError("Failed to send streaming ASR OpusHead");
            return false;
        }
        std::string opus_tags_page =
            proto::BuildOpusTagsPage(streaming_ctx_->serial, streaming_ctx_->sequence++);
        if (!streaming_websocket_->Send(opus_tags_page.data(), opus_tags_page.size(), true)) {
            ReportError("Failed to send streaming ASR OpusTags");
            return false;
        }
        streaming_ctx_->headers_sent = true;
    }

    streaming_ctx_->granule_position += proto::kOpusGranulePerPacket;
    std::string ogg_data = proto::BuildOggPage(
        std::string(reinterpret_cast<const char*>(opus_packet.data()), opus_packet.size()),
        0x00, streaming_ctx_->granule_position, streaming_ctx_->serial, streaming_ctx_->sequence++);

    const bool send_ok = streaming_websocket_->Send(ogg_data.data(), ogg_data.size(), true);
    if (send_ok) {
        streaming_ctx_->packets_sent++;
    } else {
        ReportError("Failed to stream ASR audio");
    }
    return send_ok;
}

bool AsrAliyunParaformer::FinishStreaming(std::string& out_text) {
    return FinishStreamingSession("FinishStreaming", out_text);
}

void AsrAliyunParaformer::StopStreaming() {
    std::shared_ptr<WebSocket> websocket;
    {
        std::lock_guard<std::mutex> lock(streaming_mutex_);
        websocket = DetachStreamLocked();
    }
    CloseAndRelease(websocket);
}

bool AsrAliyunParaformer::HasActiveStream() const {
    std::lock_guard<std::mutex> lock(streaming_mutex_);
    return streaming_ctx_ != nullptr;
}

bool AsrAliyunParaformer::FinishStreamingSession(const char* log_prefix, std::string& out_text) {
    out_text.clear();

    std::shared_ptr<StreamingContext> ctx;
    {
        std::lock_guard<std::mutex> lock(streaming_mutex_);
        if (streaming_ctx_ == nullptr) {
            ESP_LOGW(TAG, "%s: no streaming ASR context", log_prefix);
            return false;
        }
        ctx = streaming_ctx_;
        const std::string finish_task = proto::BuildFinishTaskRequest(ctx->task_id);
        ESP_LOGI(TAG, "%s: sending finish-task, payload_len=%u", log_prefix, LogSize(finish_task));
        streaming_websocket_->Send(finish_task);
    }

    std::string error_message;
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(config_.timeout_ms);
        std::unique_lock<std::mutex> lock(ctx->mutex);
        if (!ctx->cv.wait_until(lock, deadline, [ctx]() { return ctx->finished || ctx->failed; })) {
            error_message = "Streaming ASR timeout";
        } else {
            out_text = ctx->transcription;
            if (ctx->failed) {
                error_message = ctx->error_message.empty() ? "Streaming ASR failed" : ctx->error_message;
            }
        }
    }
    DropStream(ctx);
    if (!error_message.empty()) {
        ReportError(error_message);
        return false;
    }

    ESP_LOGI(TAG, "%s: final transcription len=%u", log_prefix, LogSize(out_text));
    return true;
}

bool AsrAliyunParaformer::Transcribe(
    const CancellationToken& cancel,
    const std::vector<std::vector<uint8_t>>& audio_packets,
    std::string& out_text) {
    if (!proto::CanStream(config_)) {
        ReportError("ASR is not configured");
    }
    return TranscribeByWebSocket(cancel, audio_packets, out_text);
}

void AsrAliyunParaformer::ReportError(const std::string& message) const {
    if (on_error_) {
        on_error_(Error{"aliyun", "asr", message, 0, false});
    }
}

bool AsrAliyunParaformer::TranscribeByWebSocket(
    const CancellationToken& cancel,
    const std::vector<std::vector<uint8_t>>& audio_packets,
    std::string& out_text) const {
    const auto settings = proto::ResolveSettings(config_);

    std::vector<std::string> chunks = proto::BuildOpusOggChunks(
        audio_packets, settings.sample_rate, static_cast<size_t>(ChunkPackets(config_)));
    if (chunks.empty()) {
        ReportError("Aliyun ASR has no audio to send");
        return false;
    }

    ESP_LOGI(TAG, "ASR transcribe: sample_rate=%d, url=%s", settings.sample_rate,
             settings.websocket_url.c_str());

    auto websocket = platform_.create_websocket ? platform_.create_websocket(connect_id_) : nullptr;
    if (websocket == nullptr) {
        ReportError("Failed to create Aliyun ASR websocket");
        return false;
    }

    auto state = std::make_shared<SessionState>();
    websocket->SetReceiveBufferSize(8192);
    websocket->SetHeader("Authorization", NormalizeAuthHeader(settings.auth_token).c_str());

    websocket->OnData([state](const char* data, size_t len, bool binary) {
        if (binary) {
            return;
        }
        proto::StreamingEvent event;
        if (!proto::ParseEvent(data, len, event)) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->failed = true;
            state->error_message = "Invalid Aliyun ASR response";
            state->cv.notify_all();
            return;
        }

        std::lock_guard<std::mutex> lock(state->mutex);
        if (event.name == "task-started") {
            state->started = true;
            state->cv.notify_all();
            return;
        }
        if (event.name == "result-generated") {
            if (!event.heartbeat && !event.text.empty()) {
                const int sentence_key =
                    event.begin_time >= 0 ? event.begin_time : state->next_synthetic_sentence_key++;
                auto& sentence = state->sentences[sentence_key];
                sentence.text = event.text;
                sentence.is_final = event.sentence_end;
            }
            return;
        }
        if (event.name == "task-finished") {
            state->finished = true;
            state->cv.notify_all();
            return;
        }
        if (event.name == "task-failed") {
            state->failed = true;
            if (!event.error_code.empty() && !event.error_message.empty()) {
                state->error_message = event.error_code + ": " + event.error_message;
            } else if (!event.error_message.empty()) {
                state->error_message = event.error_message;
            } else {
                state->error_message = "Aliyun ASR task failed";
            }
            state->cv.notify_all();
        }
    });

    websocket->OnError([state](int error_code) {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->finished) {
            state->failed = true;
            state->error_message = "Aliyun ASR websocket error: " + std::to_string(error_code);
        }
        state->cv.notify_all();
    });

    websocket->OnDisconnected([state]() {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->finished && !state->failed) {
            state->failed = true;
            state->error_message = "Aliyun ASR websocket disconnected";
        }
        state->cv.notify_all();
    });

    if (!websocket->Connect(settings.websocket_url.c_str())) {
        const int last_error = websocket->GetLastError();
        ReportError(last_error != 0
                        ? "Aliyun ASR websocket connection failed: " + std::to_string(last_error)
                        : "Aliyun ASR websocket connection failed");
        return false;
    }

    const std::string task_id = proto::GenerateTaskId();
    const std::string run_task = proto::BuildRunTaskRequest(config_, task_id);
    if (run_task.empty() || !websocket->Send(run_task)) {
        websocket->Close();
        ReportError("Failed to send Aliyun ASR run-task");
        return false;
    }

    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(config_.timeout_ms);
        std::unique_lock<std::mutex> lock(state->mutex);
        if (!state->cv.wait_until(lock, deadline, [&state, &cancel]() {
                return state->started || state->failed || cancel.IsCancelled();
            })) {
            lock.unlock();
            websocket->Close();
            ReportError("Aliyun ASR task-started timeout");
            return false;
        }
        if (cancel.IsCancelled()) {
            lock.unlock();
            websocket->Close();
            return false;
        }
        if (state->failed) {
            const std::string error_message = state->error_message;
            lock.unlock();
            websocket->Close();
            ReportError(error_message.empty() ? "Aliyun ASR failed" : error_message);
            return false;
        }
    }

    for (size_t i = 0; i < chunks.size(); ++i) {
        if (cancel.IsCancelled()) {
            websocket->Close();
            return false;
        }
        if (!websocket->Send(chunks[i].data(), chunks[i].size(), true)) {
            websocket->Close();
            ReportError("Failed to stream Aliyun ASR audio");
            return false;
        }
        if (i + 1 < chunks.size() && config_.aliyun.chunk_delay_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(config_.aliyun.chunk_delay_ms));
        }
    }

    const std::string finish_task = proto::BuildFinishTaskRequest(task_id);
    if (finish_task.empty() || !websocket->Send(finish_task)) {
        websocket->Close();
        ReportError("Failed to send Aliyun ASR finish-task");
        return false;
    }

    std::string candidate_transcription;
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(config_.timeout_ms);
        std::unique_lock<std::mutex> lock(state->mutex);
        if (!state->cv.wait_until(lock, deadline, [&state, &cancel]() {
                return state->finished || state->failed || cancel.IsCancelled();
            })) {
            lock.unlock();
            websocket->Close();
            ReportError("Aliyun ASR timeout");
            return false;
        }

        candidate_transcription = JoinSentences(state->sentences);
        if (cancel.IsCancelled()) {
            lock.unlock();
            websocket->Close();
            return false;
        }
        if (state->failed) {
            const std::string error_message = state->error_message;
            lock.unlock();
            websocket->Close();
            ReportError(error_message.empty() ? "Aliyun ASR failed" : error_message);
            return false;
        }
        if (!state->finished) {
            lock.unlock();
            websocket->Close();
            ReportError("Aliyun ASR did not finish");
            return false;
        }
    }

    websocket->Close();

    if (candidate_transcription.empty()) {
        ReportError("Aliyun ASR returned empty text");
        return false;
    }

    out_text = std::move(candidate_transcription);
    return true;
}

}  // namespace providers
}  // namespace infini_ai
