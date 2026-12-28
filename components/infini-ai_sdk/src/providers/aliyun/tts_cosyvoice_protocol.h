#ifndef INFINI_AI_PROVIDERS_ALIYUN_TTS_PROTOCOL_H
#define INFINI_AI_PROVIDERS_ALIYUN_TTS_PROTOCOL_H

#include <cstddef>
#include <string>

#include "infini_ai/config.h"

// Pure protocol helpers for Aliyun DashScope CosyVoice TTS: endpoint/default
// resolution, HTTP speech request JSON, WebSocket run/continue/finish task
// JSON, and streaming event parsing. No network or session state lives here.
namespace infini_ai {
namespace providers {
namespace aliyun_tts {

inline constexpr int kDefaultSampleRate = 22050;

struct StreamingSettings {
    std::string websocket_url;
    std::string auth_token;
    std::string model;
    std::string voice;
    int sample_rate = kDefaultSampleRate;
    int volume = 50;
    float rate = 1.0f;
    float pitch = 1.0f;
};

struct StreamingEvent {
    std::string name;
    std::string output_type;
    std::string sentence_text;
    std::string error_message;
};

std::string ResolveHttpBaseUrl(const TtsConfig& config);
std::string ResolveSpeechPath(const TtsConfig& config);
std::string ResolveModel(const TtsConfig& config);
std::string ResolveVoice(const TtsConfig& config);
int ResolveSampleRate(const TtsConfig& config);
StreamingSettings ResolveStreamingSettings(const TtsConfig& config);
bool CanStream(const TtsConfig& config);
std::string GenerateTaskId();
std::string BuildHttpSpeechRequest(const TtsConfig& config, const std::string& text);
std::string BuildRunTaskRequest(const TtsConfig& config, const std::string& task_id);
std::string BuildContinueTaskRequest(const std::string& task_id, const std::string& text);
std::string BuildFinishTaskRequest(const std::string& task_id);
bool ParseEvent(const char* data, size_t len, StreamingEvent& event);

}  // namespace aliyun_tts
}  // namespace providers
}  // namespace infini_ai

#endif  // INFINI_AI_PROVIDERS_ALIYUN_TTS_PROTOCOL_H
