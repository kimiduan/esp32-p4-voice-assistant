#ifndef INFINI_AI_PROVIDERS_ALIYUN_ASR_PROTOCOL_H
#define INFINI_AI_PROVIDERS_ALIYUN_ASR_PROTOCOL_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "infini_ai/config.h"

// Pure protocol helpers for Aliyun DashScope paraformer realtime ASR:
// endpoint/model resolution, Ogg/Opus framing, run/finish task JSON, and
// streaming event parsing. No network or session state lives here.
namespace infini_ai {
namespace providers {
namespace aliyun_asr {

inline constexpr int kInputSampleRateHz = 16000;
inline constexpr int kOpusGranulePerPacket = 2880;

struct Settings {
    std::string websocket_url;
    std::string auth_token;
    std::string model;
    int sample_rate = kInputSampleRateHz;
};

struct StreamingEvent {
    std::string name;
    std::string error_code;
    std::string error_message;
    std::string text;
    int begin_time = -1;
    bool sentence_end = false;
    bool heartbeat = false;
};

Settings ResolveSettings(const AsrConfig& config);
bool CanStream(const AsrConfig& config);
bool PrefersStreaming(const AsrConfig& config);

std::string GenerateTaskId();

std::string BuildOggPage(
    const std::string& packet,
    uint8_t header_type,
    uint64_t granule_position,
    uint32_t serial,
    uint32_t sequence_number);
std::string BuildOpusHeadPage(int sample_rate_hz, uint32_t serial, uint32_t sequence_number);
std::string BuildOpusTagsPage(uint32_t serial, uint32_t sequence_number);
std::vector<std::string> BuildOpusOggChunks(
    const std::vector<std::vector<uint8_t>>& packets,
    int sample_rate_hz,
    size_t packets_per_chunk);

std::string BuildRunTaskRequest(const AsrConfig& config, const std::string& task_id);
std::string BuildFinishTaskRequest(const std::string& task_id);
bool ParseEvent(const char* data, size_t len, StreamingEvent& event);

}  // namespace aliyun_asr
}  // namespace providers
}  // namespace infini_ai

#endif  // INFINI_AI_PROVIDERS_ALIYUN_ASR_PROTOCOL_H
