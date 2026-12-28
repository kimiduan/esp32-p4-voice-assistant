#ifndef INFINI_AI_TYPES_H
#define INFINI_AI_TYPES_H

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace infini_ai {

// How a listening turn is terminated.
enum class ListeningMode {
    kAutoStop,    // ASR endpointing decides when the user stopped speaking
    kManualStop,  // caller decides (push-to-talk)
    kRealtime,    // full-duplex; requires AEC on the device
};

// Copyable cancellation handle shared between a request issuer and executor.
// Cancelling is a one-way latch; a cancelled token never resets.
class CancellationToken {
public:
    CancellationToken() : state_(std::make_shared<std::atomic<bool>>(false)) {}

    void Cancel() { state_->store(true); }
    bool IsCancelled() const { return state_->load(); }

private:
    std::shared_ptr<std::atomic<bool>> state_;
};

// Structured error reported by services and sessions.
struct Error {
    std::string provider;   // e.g. "aliyun", "infiniai"
    std::string operation;  // e.g. "llm.chat", "asr.streaming.start"
    std::string message;    // human-readable detail (redacted, no payload bodies)
    int status_code = 0;    // HTTP status when applicable, 0 otherwise
    bool retryable = false;

    std::string ToString() const;
};

// True for HTTP status codes worth retrying (timeouts, conflicts, rate limits,
// and 5xx). Used to populate Error::retryable.
bool IsRetryableHttpStatus(int status_code);

// Audio payload encoding. Mic capture into ASR is Opus; TTS output is raw PCM.
enum class AudioEncoding {
    kOpus,  // Opus packet(s)
    kPcm,   // 16-bit signed mono little-endian PCM
};

// A chunk of audio. `encoding` states how to interpret `data`:
//   - TTS output:  kPcm  (16-bit signed mono PCM, decode-ready for playback)
//   - ASR input:   kOpus (one captured Opus packet)
struct AudioChunk {
    AudioEncoding encoding = AudioEncoding::kPcm;
    int sample_rate = 0;
    int frame_duration_ms = 0;
    std::vector<uint8_t> data;
};

// Chat conversation message. `role` is "user", "assistant", "system" or "tool".
struct ChatMessage {
    std::string role;
    std::string content;
};

// A tool the LLM may call. `parameters_json` is a JSON Schema object string.
struct ToolDefinition {
    std::string name;
    std::string description;
    std::string parameters_json;
};

// A tool invocation requested by the LLM. `arguments_json` is a JSON object string.
struct ToolCall {
    std::string id;
    std::string name;
    std::string arguments_json;
};

// Result of one chat completion. Either `assistant_text` is non-empty,
// or `tool_calls` lists the tools the model wants to invoke (or both).
struct ChatResult {
    std::string assistant_text;
    std::vector<ToolCall> tool_calls;
};

}  // namespace infini_ai

#endif  // INFINI_AI_TYPES_H
