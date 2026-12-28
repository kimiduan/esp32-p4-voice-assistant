#ifndef INFINI_AI_ASR_H
#define INFINI_AI_ASR_H

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "infini_ai/types.h"

namespace infini_ai {

// Speech-to-text. Supports two modes:
//   - buffered:  collect all audio, then Transcribe() once.
//   - streaming: StartStreaming() -> SendAudio()* -> FinishStreaming().
// A provider that lacks streaming returns false from StartStreaming(); callers
// fall back to the buffered path. Audio is Opus packets as captured on device.
class AsrService {
public:
    // Partial/final recognized sentences pushed during a streaming session.
    using SentenceCallback = std::function<void(const std::string& text)>;

    virtual ~AsrService() = default;

    // ---- Buffered ----
    virtual bool Transcribe(
        const CancellationToken& cancel,
        const std::vector<std::vector<uint8_t>>& audio_packets,
        std::string& out_text) = 0;

    // ---- Streaming (optional; default no-op stubs return false) ----
    virtual bool SupportsStreaming() const { return false; }
    virtual bool StartStreaming() { return false; }
    virtual bool SendAudio(const std::vector<uint8_t>& opus_packet) { (void)opus_packet; return false; }
    // Ends the session and returns the final transcript.
    virtual bool FinishStreaming(std::string& out_text) { out_text.clear(); return false; }
    virtual void StopStreaming() {}
    virtual bool HasActiveStream() const { return false; }
};

}  // namespace infini_ai

#endif  // INFINI_AI_ASR_H
