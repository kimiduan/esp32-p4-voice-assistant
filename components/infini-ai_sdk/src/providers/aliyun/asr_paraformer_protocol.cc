#include "providers/aliyun/asr_paraformer_protocol.h"

#include <cJSON.h>
#include <esp_random.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace infini_ai {
namespace providers {
namespace aliyun_asr {
namespace {

constexpr int kDefaultMaxSentenceSilenceMs = 800;
constexpr int kMinSentenceSilenceMs = 200;
constexpr int kMaxSentenceSilenceMs = 6000;
constexpr const char* kDefaultWebSocketUrl = "wss://dashscope.aliyuncs.com/api-ws/v1/inference";
constexpr const char* kDefaultModel = "paraformer-realtime-v2";

bool IsWebSocketUrl(const std::string& url) {
    return url.rfind("ws://", 0) == 0 || url.rfind("wss://", 0) == 0;
}

std::string ResolveWebSocketUrl(const AsrConfig& config) {
    if (IsWebSocketUrl(config.aliyun.url)) {
        return config.aliyun.url;
    }
    return kDefaultWebSocketUrl;
}

std::string ResolveModel(const AsrConfig& config) {
    return config.model.empty() ? kDefaultModel : config.model;
}

void AddUint16Le(std::string& out, uint16_t value) {
    out.push_back(static_cast<char>(value & 0xFF));
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
}

void AddUint32Le(std::string& out, uint32_t value) {
    out.push_back(static_cast<char>(value & 0xFF));
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
    out.push_back(static_cast<char>((value >> 16) & 0xFF));
    out.push_back(static_cast<char>((value >> 24) & 0xFF));
}

void AddUint64Le(std::string& out, uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
    }
}

uint32_t ComputeOggCrc(const std::string& page) {
    uint32_t crc = 0;
    for (unsigned char ch : page) {
        crc ^= static_cast<uint32_t>(ch) << 24;
        for (int i = 0; i < 8; ++i) {
            if ((crc & 0x80000000U) != 0U) {
                crc = (crc << 1) ^ 0x04C11DB7U;
            } else {
                crc <<= 1;
            }
        }
    }
    return crc;
}

std::string TrimAscii(const std::string& value) {
    size_t begin = 0;
    while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
        ++begin;
    }
    size_t end = value.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
        --end;
    }
    return value.substr(begin, end - begin);
}

std::string ToLowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

cJSON* GetObjectItemWithFallback(const cJSON* object, const char* first, const char* second = nullptr) {
    if (object == nullptr || first == nullptr) {
        return nullptr;
    }
    cJSON* item = cJSON_GetObjectItem(const_cast<cJSON*>(object), first);
    if (item != nullptr || second == nullptr) {
        return item;
    }
    return cJSON_GetObjectItem(const_cast<cJSON*>(object), second);
}

std::string SerializeJson(cJSON* root) {
    if (root == nullptr) {
        return {};
    }
    char* json = cJSON_PrintUnformatted(root);
    std::string result = json != nullptr ? json : "";
    if (json != nullptr) {
        cJSON_free(json);
    }
    cJSON_Delete(root);
    return result;
}

std::string NormalizeLanguageHint(const std::string& hint) {
    const std::string value = ToLowerAscii(TrimAscii(hint));
    if (value.empty()) {
        return {};
    }
    if (value == "zh" || value == "zh-cn" || value == "zh-hans" || value == "cmn") return "zh";
    if (value == "en" || value == "en-us" || value == "en-gb") return "en";
    if (value == "ja" || value == "ja-jp" || value == "jp") return "ja";
    if (value == "yue" || value == "zh-hk" || value == "zh-yue" || value == "cantonese") return "yue";
    if (value == "ko" || value == "ko-kr") return "ko";
    if (value == "de" || value == "de-de") return "de";
    if (value == "fr" || value == "fr-fr") return "fr";
    if (value == "ru" || value == "ru-ru") return "ru";
    return {};
}

void AddLanguageHint(std::vector<std::string>& hints, const std::string& raw_hint) {
    const std::string hint = NormalizeLanguageHint(raw_hint);
    if (hint.empty()) {
        return;
    }
    if (std::find(hints.begin(), hints.end(), hint) == hints.end()) {
        hints.push_back(hint);
    }
}

std::vector<std::string> ParseLanguageHintsValue(const std::string& raw_value) {
    std::vector<std::string> hints;
    const std::string value = TrimAscii(raw_value);
    if (value.empty()) {
        return hints;
    }

    if (value.front() == '[') {
        cJSON* root = cJSON_Parse(value.c_str());
        if (cJSON_IsArray(root)) {
            cJSON* item = nullptr;
            cJSON_ArrayForEach(item, root) {
                if (cJSON_IsString(item) && item->valuestring != nullptr) {
                    AddLanguageHint(hints, item->valuestring);
                }
            }
        }
        cJSON_Delete(root);
        return hints;
    }

    size_t begin = 0;
    while (begin < value.size()) {
        const size_t end = value.find_first_of(",;", begin);
        if (end == std::string::npos) {
            AddLanguageHint(hints, value.substr(begin));
            break;
        }
        AddLanguageHint(hints, value.substr(begin, end - begin));
        begin = end + 1;
    }
    return hints;
}

std::vector<std::string> BuildLanguageHints(const AsrConfig& config) {
    auto hints = ParseLanguageHintsValue(config.aliyun.language_hints);
    if (hints.empty()) {
        hints = ParseLanguageHintsValue(config.aliyun.transcription_language);
    }
    return hints;
}

bool SupportsV2Options(const std::string& model) {
    return model.find("-v2") != std::string::npos;
}

bool SupportsLanguageHints(const std::string& model) {
    return model == "paraformer-realtime-v2";
}

int GetSampleRate(const AsrConfig& config) {
    return config.sample_rate > 0 ? config.sample_rate : kInputSampleRateHz;
}

int ClampSentenceSilenceMs(int value) {
    if (value <= 0) {
        return kDefaultMaxSentenceSilenceMs;
    }
    return std::clamp(value, kMinSentenceSilenceMs, kMaxSentenceSilenceMs);
}

}  // namespace

Settings ResolveSettings(const AsrConfig& config) {
    Settings settings;
    settings.websocket_url = ResolveWebSocketUrl(config);
    settings.auth_token = config.api_key;
    settings.model = ResolveModel(config);
    settings.sample_rate = GetSampleRate(config);
    return settings;
}

bool CanStream(const AsrConfig& config) {
    const Settings settings = ResolveSettings(config);
    return !settings.websocket_url.empty() &&
           !settings.auth_token.empty() &&
           IsWebSocketUrl(settings.websocket_url);
}

bool PrefersStreaming(const AsrConfig& config) {
    std::string model = ToLowerAscii(ResolveModel(config));
    return model.find("realtime") != std::string::npos;
}

std::string GenerateTaskId() {
    uint8_t bytes[16];
    for (size_t i = 0; i < sizeof(bytes); i += sizeof(uint32_t)) {
        const uint32_t random_value = esp_random();
        const size_t copy_size = std::min(sizeof(random_value), sizeof(bytes) - i);
        std::memcpy(bytes + i, &random_value, copy_size);
    }
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0F) | 0x40);
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3F) | 0x80);

    char task_id[37];
    std::snprintf(task_id, sizeof(task_id),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5],
                  bytes[6], bytes[7], bytes[8], bytes[9],
                  bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
    return task_id;
}

std::string BuildOggPage(
    const std::string& packet,
    uint8_t header_type,
    uint64_t granule_position,
    uint32_t serial,
    uint32_t sequence_number) {
    std::string page;
    page.reserve(64 + packet.size());
    page.append("OggS", 4);
    page.push_back(0);
    page.push_back(static_cast<char>(header_type));
    AddUint64Le(page, granule_position);
    AddUint32Le(page, serial);
    AddUint32Le(page, sequence_number);
    AddUint32Le(page, 0);

    std::string lacing_values;
    size_t remaining = packet.size();
    while (remaining >= 255) {
        lacing_values.push_back(static_cast<char>(255));
        remaining -= 255;
    }
    lacing_values.push_back(static_cast<char>(remaining));
    page.push_back(static_cast<char>(lacing_values.size()));
    page.append(lacing_values);
    page.append(packet);

    uint32_t crc = ComputeOggCrc(page);
    page[22] = static_cast<char>(crc & 0xFF);
    page[23] = static_cast<char>((crc >> 8) & 0xFF);
    page[24] = static_cast<char>((crc >> 16) & 0xFF);
    page[25] = static_cast<char>((crc >> 24) & 0xFF);
    return page;
}

std::string BuildOpusHeadPage(int sample_rate_hz, uint32_t serial, uint32_t sequence_number) {
    std::string opus_head;
    opus_head.append("OpusHead", 8);
    opus_head.push_back(1);
    opus_head.push_back(1);
    AddUint16Le(opus_head, 0);
    AddUint32Le(opus_head, static_cast<uint32_t>(sample_rate_hz));
    AddUint16Le(opus_head, 0);
    opus_head.push_back(0);
    return BuildOggPage(opus_head, 0x02, 0, serial, sequence_number);
}

std::string BuildOpusTagsPage(uint32_t serial, uint32_t sequence_number) {
    std::string opus_tags;
    opus_tags.append("OpusTags", 8);
    const std::string vendor = "xiaozhi-esp32";
    AddUint32Le(opus_tags, static_cast<uint32_t>(vendor.size()));
    opus_tags.append(vendor);
    AddUint32Le(opus_tags, 0);
    return BuildOggPage(opus_tags, 0x00, 0, serial, sequence_number);
}

std::vector<std::string> BuildOpusOggChunks(
    const std::vector<std::vector<uint8_t>>& packets,
    int sample_rate_hz,
    size_t packets_per_chunk) {
    std::vector<std::string> chunks;
    if (packets.empty()) {
        return chunks;
    }
    if (packets_per_chunk == 0) {
        packets_per_chunk = 1;
    }

    const uint32_t serial = 0x1234ABCD;
    uint32_t sequence = 0;
    uint64_t granule_position = 0;
    std::string current_chunk;

    current_chunk += BuildOpusHeadPage(sample_rate_hz, serial, sequence++);
    current_chunk += BuildOpusTagsPage(serial, sequence++);

    size_t chunk_packet_count = 0;
    for (size_t i = 0; i < packets.size(); ++i) {
        std::string packet(reinterpret_cast<const char*>(packets[i].data()), packets[i].size());
        granule_position += kOpusGranulePerPacket;
        uint8_t flags = 0;
        if (i + 1 == packets.size()) {
            flags |= 0x04;
        }
        current_chunk += BuildOggPage(packet, flags, granule_position, serial, sequence++);
        ++chunk_packet_count;

        if (chunk_packet_count >= packets_per_chunk || i + 1 == packets.size()) {
            chunks.push_back(std::move(current_chunk));
            current_chunk.clear();
            chunk_packet_count = 0;
        }
    }
    return chunks;
}

std::string BuildRunTaskRequest(const AsrConfig& config, const std::string& task_id) {
    const std::string model = ResolveModel(config);
    const int sample_rate = GetSampleRate(config);

    cJSON* root = cJSON_CreateObject();
    cJSON* header = cJSON_CreateObject();
    cJSON_AddStringToObject(header, "action", "run-task");
    cJSON_AddStringToObject(header, "task_id", task_id.c_str());
    cJSON_AddStringToObject(header, "streaming", "duplex");
    cJSON_AddItemToObject(root, "header", header);

    cJSON* payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "task_group", "audio");
    cJSON_AddStringToObject(payload, "task", "asr");
    cJSON_AddStringToObject(payload, "function", "recognition");
    cJSON_AddStringToObject(payload, "model", model.c_str());

    cJSON* parameters = cJSON_CreateObject();
    cJSON_AddStringToObject(parameters, "format", "opus");
    cJSON_AddNumberToObject(parameters, "sample_rate", sample_rate);
    cJSON_AddBoolToObject(parameters, "disfluency_removal_enabled", false);
    cJSON_AddBoolToObject(parameters, "punctuation_prediction_enabled", config.aliyun.enable_punc);
    cJSON_AddBoolToObject(parameters, "inverse_text_normalization_enabled", config.aliyun.enable_itn);

    if (SupportsLanguageHints(model)) {
        const auto language_hints = BuildLanguageHints(config);
        if (!language_hints.empty()) {
            cJSON* hints = cJSON_CreateArray();
            for (const auto& hint : language_hints) {
                cJSON_AddItemToArray(hints, cJSON_CreateString(hint.c_str()));
            }
            cJSON_AddItemToObject(parameters, "language_hints", hints);
        }
    }

    if (SupportsV2Options(model)) {
        // Semantic punctuation is left off so max_sentence_silence applies,
        // matching the device's turn-by-turn capture model.
        cJSON_AddBoolToObject(parameters, "semantic_punctuation_enabled", false);
        cJSON_AddNumberToObject(parameters, "max_sentence_silence",
                                ClampSentenceSilenceMs(config.aliyun.max_sentence_silence_ms));
        cJSON_AddBoolToObject(parameters, "multi_threshold_mode_enabled", false);
        cJSON_AddBoolToObject(parameters, "heartbeat", false);
    }

    cJSON_AddItemToObject(payload, "parameters", parameters);
    cJSON_AddItemToObject(payload, "input", cJSON_CreateObject());
    cJSON_AddItemToObject(root, "payload", payload);

    return SerializeJson(root);
}

std::string BuildFinishTaskRequest(const std::string& task_id) {
    cJSON* root = cJSON_CreateObject();
    cJSON* header = cJSON_CreateObject();
    cJSON_AddStringToObject(header, "action", "finish-task");
    cJSON_AddStringToObject(header, "task_id", task_id.c_str());
    cJSON_AddStringToObject(header, "streaming", "duplex");
    cJSON_AddItemToObject(root, "header", header);

    cJSON* payload = cJSON_CreateObject();
    cJSON_AddItemToObject(payload, "input", cJSON_CreateObject());
    cJSON_AddItemToObject(root, "payload", payload);

    return SerializeJson(root);
}

bool ParseEvent(const char* data, size_t len, StreamingEvent& event) {
    if (data == nullptr || len == 0) {
        return false;
    }

    const std::string payload(data, len);
    cJSON* root = cJSON_Parse(payload.c_str());
    if (root == nullptr) {
        return false;
    }

    cJSON* header = cJSON_GetObjectItem(root, "header");
    cJSON* event_name = GetObjectItemWithFallback(header, "event");
    if (!cJSON_IsString(event_name) || event_name->valuestring == nullptr) {
        cJSON_Delete(root);
        return false;
    }

    event.name = event_name->valuestring;

    if (event.name == "task-failed") {
        cJSON* error_code = GetObjectItemWithFallback(header, "error_code", "errorCode");
        cJSON* error_message = GetObjectItemWithFallback(header, "error_message", "errorMessage");
        if (cJSON_IsString(error_code) && error_code->valuestring != nullptr) {
            event.error_code = error_code->valuestring;
        }
        if (cJSON_IsString(error_message) && error_message->valuestring != nullptr) {
            event.error_message = error_message->valuestring;
        }
    } else if (event.name == "result-generated") {
        cJSON* payload_root = cJSON_GetObjectItem(root, "payload");
        cJSON* output = cJSON_GetObjectItem(payload_root, "output");
        cJSON* sentence = cJSON_GetObjectItem(output, "sentence");
        if (cJSON_IsObject(sentence)) {
            cJSON* begin_time = GetObjectItemWithFallback(sentence, "begin_time", "beginTime");
            cJSON* end_time = GetObjectItemWithFallback(sentence, "end_time", "endTime");
            cJSON* text = cJSON_GetObjectItem(sentence, "text");
            cJSON* heartbeat = cJSON_GetObjectItem(sentence, "heartbeat");
            cJSON* sentence_end = GetObjectItemWithFallback(sentence, "sentence_end", "sentenceEnd");

            if (cJSON_IsNumber(begin_time)) {
                event.begin_time = begin_time->valueint;
            }
            if (cJSON_IsString(text) && text->valuestring != nullptr) {
                event.text = text->valuestring;
            }
            if (cJSON_IsTrue(heartbeat)) {
                event.heartbeat = true;
            }
            if (cJSON_IsTrue(sentence_end) || cJSON_IsNumber(end_time)) {
                event.sentence_end = true;
            }
        }
    }

    cJSON_Delete(root);
    return true;
}

}  // namespace aliyun_asr
}  // namespace providers
}  // namespace infini_ai
