#include "providers/aliyun/tts_cosyvoice_protocol.h"

#include <cJSON.h>
#include <esp_random.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace infini_ai {
namespace providers {
namespace aliyun_tts {
namespace {

constexpr const char* kWebSocketUrl = "wss://dashscope.aliyuncs.com/api-ws/v1/inference";
constexpr const char* kCompatibleBaseUrl = "https://dashscope.aliyuncs.com/compatible-mode/v1";
constexpr const char* kSpeechPath = "/audio/speech";
constexpr const char* kDefaultModel = "cosyvoice-v3-flash";
constexpr const char* kDefaultVoice = "longantai_v3";

bool IsWebSocketUrl(const std::string& url) {
    return url.rfind("ws://", 0) == 0 || url.rfind("wss://", 0) == 0;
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

}  // namespace

std::string ResolveHttpBaseUrl(const TtsConfig& config) {
    // The HTTP fallback uses the compatible-mode REST base; the configured
    // aliyun.url is the WebSocket endpoint, so it is not reused here.
    (void)config;
    return kCompatibleBaseUrl;
}

std::string ResolveSpeechPath(const TtsConfig& config) {
    return config.aliyun.speech_path.empty() ? kSpeechPath : config.aliyun.speech_path;
}

std::string ResolveModel(const TtsConfig& config) {
    return config.model.empty() ? kDefaultModel : config.model;
}

std::string ResolveVoice(const TtsConfig& config) {
    return config.aliyun.voice.empty() ? kDefaultVoice : config.aliyun.voice;
}

int ResolveSampleRate(const TtsConfig& config) {
    return config.aliyun.sample_rate > 0 ? config.aliyun.sample_rate : kDefaultSampleRate;
}

StreamingSettings ResolveStreamingSettings(const TtsConfig& config) {
    StreamingSettings settings;
    settings.websocket_url = IsWebSocketUrl(config.aliyun.url) ? config.aliyun.url : kWebSocketUrl;
    settings.auth_token = config.api_key;
    settings.model = ResolveModel(config);
    settings.voice = ResolveVoice(config);
    settings.sample_rate = ResolveSampleRate(config);
    settings.volume = config.aliyun.volume;
    settings.rate = config.aliyun.speed;
    settings.pitch = config.aliyun.pitch;
    return settings;
}

bool CanStream(const TtsConfig& config) {
    const StreamingSettings settings = ResolveStreamingSettings(config);
    return !settings.websocket_url.empty() &&
           !settings.auth_token.empty() &&
           IsWebSocketUrl(settings.websocket_url);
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

std::string BuildHttpSpeechRequest(const TtsConfig& config, const std::string& text) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", ResolveModel(config).c_str());
    cJSON_AddStringToObject(root, "input", text.c_str());
    cJSON_AddStringToObject(root, "voice", ResolveVoice(config).c_str());
    cJSON_AddStringToObject(root, "response_format", "pcm");
    cJSON_AddNumberToObject(root, "sample_rate", ResolveSampleRate(config));
    cJSON_AddNumberToObject(root, "volume", config.aliyun.volume);
    cJSON_AddNumberToObject(root, "rate", config.aliyun.speed);
    cJSON_AddNumberToObject(root, "pitch", config.aliyun.pitch);
    return SerializeJson(root);
}

std::string BuildRunTaskRequest(const TtsConfig& config, const std::string& task_id) {
    const StreamingSettings settings = ResolveStreamingSettings(config);

    cJSON* root = cJSON_CreateObject();
    cJSON* header = cJSON_CreateObject();
    cJSON_AddStringToObject(header, "action", "run-task");
    cJSON_AddStringToObject(header, "task_id", task_id.c_str());
    cJSON_AddStringToObject(header, "streaming", "duplex");
    cJSON_AddItemToObject(root, "header", header);

    cJSON* payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "task_group", "audio");
    cJSON_AddStringToObject(payload, "task", "tts");
    cJSON_AddStringToObject(payload, "function", "SpeechSynthesizer");
    cJSON_AddStringToObject(payload, "model", settings.model.c_str());

    cJSON* parameters = cJSON_CreateObject();
    cJSON_AddStringToObject(parameters, "text_type", "PlainText");
    cJSON_AddStringToObject(parameters, "voice", settings.voice.c_str());
    cJSON_AddStringToObject(parameters, "format", "pcm");
    cJSON_AddNumberToObject(parameters, "sample_rate", settings.sample_rate);
    cJSON_AddNumberToObject(parameters, "volume", settings.volume);
    cJSON_AddNumberToObject(parameters, "rate", settings.rate);
    cJSON_AddNumberToObject(parameters, "pitch", settings.pitch);
    cJSON_AddItemToObject(payload, "parameters", parameters);
    cJSON_AddItemToObject(payload, "input", cJSON_CreateObject());
    cJSON_AddItemToObject(root, "payload", payload);
    return SerializeJson(root);
}

std::string BuildContinueTaskRequest(const std::string& task_id, const std::string& text) {
    cJSON* root = cJSON_CreateObject();
    cJSON* header = cJSON_CreateObject();
    cJSON_AddStringToObject(header, "action", "continue-task");
    cJSON_AddStringToObject(header, "task_id", task_id.c_str());
    cJSON_AddStringToObject(header, "streaming", "duplex");
    cJSON_AddItemToObject(root, "header", header);

    cJSON* payload = cJSON_CreateObject();
    cJSON* input = cJSON_CreateObject();
    cJSON_AddStringToObject(input, "text", text.c_str());
    cJSON_AddItemToObject(payload, "input", input);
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

    bool success = false;
    cJSON* header = cJSON_GetObjectItem(root, "header");
    cJSON* event_name = GetObjectItemWithFallback(header, "event");
    if (cJSON_IsString(event_name) && event_name->valuestring != nullptr) {
        event.name = event_name->valuestring;
        success = true;
    }

    if (event.name == "task-failed") {
        cJSON* error_message = GetObjectItemWithFallback(header, "error_message", "errorMessage");
        if (cJSON_IsString(error_message) && error_message->valuestring != nullptr) {
            event.error_message = error_message->valuestring;
        }
    } else if (event.name == "result-generated") {
        cJSON* payload_root = cJSON_GetObjectItem(root, "payload");
        cJSON* output = cJSON_GetObjectItem(payload_root, "output");
        cJSON* type = cJSON_GetObjectItem(output, "type");
        if (cJSON_IsString(type) && type->valuestring != nullptr) {
            event.output_type = type->valuestring;
        }
        cJSON* sentence = cJSON_GetObjectItem(output, "sentence");
        cJSON* text = cJSON_GetObjectItem(sentence, "text");
        if (cJSON_IsString(text) && text->valuestring != nullptr) {
            event.sentence_text = text->valuestring;
        }
    }

    cJSON_Delete(root);
    return success;
}

}  // namespace aliyun_tts
}  // namespace providers
}  // namespace infini_ai
