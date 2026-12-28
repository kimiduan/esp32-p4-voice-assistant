#ifndef INFINI_AI_PROVIDERS_ALIYUN_TTS_H
#define INFINI_AI_PROVIDERS_ALIYUN_TTS_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "infini_ai/config.h"
#include "infini_ai/platform.h"
#include "infini_ai/tts.h"
#include "infini_ai/types.h"

namespace infini_ai {
namespace providers {

// Aliyun DashScope CosyVoice TTS. Streaming runs over WebSocket (run/continue/
// finish task) with client-side prebuffering; buffered Synthesize() uses the
// HTTP /audio/speech endpoint. Synthesized PCM is delivered via the audio
// callback as AudioChunk{encoding=kPcm}. Backs TtsProvider::kAliyunCosyVoice.
//
// Locking: WebSocket lifetime + the PCM prebuffer are guarded by
// streaming_mutex_; the streaming context's task/flags by StreamingContext::mutex.
//
// Ownership: socket callbacks run on the WebSocket's receive task. They capture
// the StreamingContext, which deliberately does not own the WebSocket: that
// would be a reference cycle (socket never freed). Destroying the WebSocket
// waits for its receive task, so it must happen outside streaming_mutex_ and
// never from a callback.
class TtsAliyunCosyvoice : public TtsService {
public:
    using ErrorCallback = std::function<void(const Error&)>;
    using AudioCallback = std::function<void(std::unique_ptr<AudioChunk>)>;
    using StartCallback = std::function<void(const std::string& text)>;
    using FinishCallback = std::function<void()>;

    TtsAliyunCosyvoice(
        const Platform& platform,
        const TtsConfig& config,
        ErrorCallback on_error,
        AudioCallback on_audio,
        StartCallback on_start,
        FinishCallback on_finish,
        int connect_id);
    ~TtsAliyunCosyvoice() override;

    bool Synthesize(const CancellationToken& cancel, const std::string& text) override;

    bool SupportsStreaming() const override;
    bool SendText(const std::string& text) override;
    void StopStreaming() override;

private:
    struct StreamingContext {
        std::atomic<bool> detached{false};  // stopped or replaced: ignore late events
        mutable std::mutex mutex;
        std::string task_id;
        std::string pending_text;
        bool accepted = false;  // run-task sent: the end is reported by on_finish_
        bool started = false;
        bool finished = false;
        bool failed = false;
        std::string error_message;
    };

    bool StartStreaming(const std::string& text);
    void ReportError(const Error& error) const;
    void ReportError(const std::string& message) const;
    void ResetStreamingBufferLocked();
    std::vector<std::unique_ptr<AudioChunk>> TakeBufferedChunksLocked(int sample_rate, bool flush_all);
    void EmitBufferedAudio(const std::shared_ptr<StreamingContext>& ctx, int sample_rate, bool flush_all);
    void AppendStreamingAudio(const std::shared_ptr<StreamingContext>& ctx, int sample_rate,
                              const uint8_t* data, size_t len);
    void HandleStreamingData(const std::shared_ptr<StreamingContext>& ctx, class WebSocket& websocket,
                             int sample_rate, const char* data, size_t len, bool binary);
    // Marks the running task as ended and reports it once through on_finish_.
    void CompleteTask(const std::shared_ptr<StreamingContext>& ctx, bool success,
                      const std::string& error_message);
    // Takes the current stream out of service. The caller closes and releases the
    // returned socket after unlocking streaming_mutex_.
    std::shared_ptr<class WebSocket> DetachStreamLocked();
    void DropStream(const std::shared_ptr<StreamingContext>& ctx);
    void NotifyFinished();

    const Platform& platform_;
    TtsConfig config_;
    ErrorCallback on_error_;
    AudioCallback on_audio_;
    StartCallback on_start_;
    FinishCallback on_finish_;
    int connect_id_;
    std::mutex streaming_mutex_;
    std::shared_ptr<StreamingContext> streaming_ctx_;
    std::shared_ptr<class WebSocket> streaming_websocket_;  // set together with streaming_ctx_
    std::vector<uint8_t> streaming_audio_buffer_;
    bool streaming_audio_buffer_primed_ = false;
};

}  // namespace providers
}  // namespace infini_ai

#endif  // INFINI_AI_PROVIDERS_ALIYUN_TTS_H
