#ifndef INFINI_AI_PROVIDERS_ALIYUN_ASR_H
#define INFINI_AI_PROVIDERS_ALIYUN_ASR_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "infini_ai/asr.h"
#include "infini_ai/config.h"
#include "infini_ai/platform.h"
#include "infini_ai/types.h"

namespace infini_ai {
namespace providers {

// Aliyun DashScope paraformer realtime ASR over WebSocket. Supports both
// buffered Transcribe() and the streaming session API. Backs
// AsrProvider::kAliyunParaformer.
//
// Locking: the WebSocket lifetime is guarded by streaming_mutex_; the streaming
// context's mutable state is guarded by StreamingContext::mutex.
//
// Ownership: socket callbacks run on the WebSocket's receive task and capture
// the StreamingContext, which deliberately does not own the WebSocket: that
// would be a reference cycle (socket never freed). Destroying the WebSocket
// waits for its receive task, so it must happen without holding either mutex
// and never from a callback.
class AsrAliyunParaformer : public AsrService {
public:
    using ErrorCallback = std::function<void(const Error&)>;
    using SentenceCallback = AsrService::SentenceCallback;

    AsrAliyunParaformer(
        const Platform& platform,
        const AsrConfig& config,
        ErrorCallback on_error,
        SentenceCallback on_sentence,
        int connect_id);
    ~AsrAliyunParaformer() override;

    bool Transcribe(
        const CancellationToken& cancel,
        const std::vector<std::vector<uint8_t>>& audio_packets,
        std::string& out_text) override;

    bool SupportsStreaming() const override;
    bool StartStreaming() override;
    bool SendAudio(const std::vector<uint8_t>& opus_packet) override;
    bool FinishStreaming(std::string& out_text) override;
    void StopStreaming() override;
    bool HasActiveStream() const override;

private:
    struct StreamingContext {
        std::atomic<bool> detached{false};  // stopped or replaced: ignore late sentences
        std::string task_id;
        std::string transcription;
        bool started = false;
        bool finished = false;
        bool failed = false;
        std::string error_message;
        uint32_t serial = 0x1234ABCD;
        uint32_t sequence = 0;
        uint64_t granule_position = 0;
        bool headers_sent = false;
        int packets_sent = 0;
        mutable std::mutex mutex;
        std::condition_variable cv;
    };

    void ReportError(const std::string& message) const;
    // Takes the current stream out of service. The caller closes and releases the
    // returned socket after unlocking streaming_mutex_.
    std::shared_ptr<class WebSocket> DetachStreamLocked();
    void DropStream(const std::shared_ptr<StreamingContext>& ctx);
    bool SendAudioLocked(const std::vector<uint8_t>& opus_packet);
    bool FinishStreamingSession(const char* log_prefix, std::string& out_text);
    bool TranscribeByWebSocket(
        const CancellationToken& cancel,
        const std::vector<std::vector<uint8_t>>& audio_packets,
        std::string& out_text) const;

    const Platform& platform_;
    AsrConfig config_;
    ErrorCallback on_error_;
    SentenceCallback on_sentence_;
    int connect_id_;
    mutable std::mutex streaming_mutex_;
    std::shared_ptr<StreamingContext> streaming_ctx_;
    std::shared_ptr<class WebSocket> streaming_websocket_;  // set together with streaming_ctx_
};

}  // namespace providers
}  // namespace infini_ai

#endif  // INFINI_AI_PROVIDERS_ALIYUN_ASR_H
