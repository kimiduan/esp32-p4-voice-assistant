#ifndef INFINI_AI_CONFIG_H
#define INFINI_AI_CONFIG_H

#include <string>

namespace infini_ai {

// Configuration is split into a small common core per service plus an optional
// provider-specific block. A new provider adds its own block and leaves the
// common core untouched, so adding providers never grows the shared structs.
//
// The host builds these from whatever source it likes (Kconfig, NVS, a config
// server) and hands them to the client once. The SDK does not read storage to
// assemble config; it only reads what it is given.

// ---- Provider identity -----------------------------------------------------

enum class LlmProvider {
    kInfiniAi,
};

enum class AsrProvider {
    kAliyunParaformer,
};

enum class TtsProvider {
    kAliyunCosyVoice,
};

// ---- Provider-specific blocks ----------------------------------------------

// Aliyun DashScope realtime ASR (paraformer) over WebSocket.
struct AliyunAsrConfig {
    std::string url;  // wss:// endpoint; empty -> provider default
    std::string transcription_language;
    std::string language_hints;
    int max_sentence_silence_ms = 800;
    int chunk_packets = 2;
    int chunk_delay_ms = 120;
    bool enable_itn = true;
    bool enable_punc = true;
    // Force buffered (non-streaming) transcription even when streaming is available.
    bool force_nonstream = false;
};

// Aliyun DashScope CosyVoice TTS over WebSocket (streaming) or HTTP (buffered).
struct AliyunTtsConfig {
    std::string url;          // wss:// endpoint; empty -> provider default
    std::string speech_path;  // HTTP fallback path; empty -> provider default
    std::string voice;
    int sample_rate = 22050;
    float speed = 1.0f;
    float pitch = 1.0f;
    int volume = 50;
};

// ---- Per-service config ----------------------------------------------------

struct LlmConfig {
    LlmProvider provider = LlmProvider::kInfiniAi;
    std::string base_url;
    std::string api_key;
    std::string model;
    std::string chat_path = "/chat/completions";
    int timeout_ms = 120000;
};

struct AsrConfig {
    AsrProvider provider = AsrProvider::kAliyunParaformer;
    std::string api_key;
    std::string model;
    int sample_rate = 16000;
    int timeout_ms = 120000;
    AliyunAsrConfig aliyun;  // used when provider == kAliyunParaformer
};

struct TtsConfig {
    TtsProvider provider = TtsProvider::kAliyunCosyVoice;
    std::string api_key;
    std::string model;
    int timeout_ms = 120000;
    AliyunTtsConfig aliyun;  // used when provider == kAliyunCosyVoice
};

// Vision is an LLM call with an attached image; it reuses the OpenAI-compatible
// chat shape but may point at a different model/endpoint.
struct VisionConfig {
    std::string base_url;
    std::string api_key;
    std::string model;
    std::string chat_path = "/chat/completions";
    int timeout_ms = 120000;

    bool IsConfigured() const {
        return !base_url.empty() && !api_key.empty() && !model.empty();
    }
};

struct Config {
    LlmConfig llm;
    AsrConfig asr;
    TtsConfig tts;
    VisionConfig vision;  // optional; IsConfigured() == false disables vision
};

// Returns empty string when valid, otherwise a human-readable reason for the
// first problem found (missing key, missing model, bad URL, ...).
std::string Validate(const Config& config);

}  // namespace infini_ai

#endif  // INFINI_AI_CONFIG_H
