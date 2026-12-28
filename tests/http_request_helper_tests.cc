#include "http_request/asr/asr_aliyun_paraformer_protocol.h"
#include "http_request/http_service_error.h"
#include "http_request/http_service_provider.h"
#include "http_request/tts/tts_aliyun_cosyvoice_protocol.h"

#include <cJSON.h>

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

extern "C" uint32_t esp_random(void) {
    static uint32_t value = 0x12345678;
    value = value * 1664525U + 1013904223U;
    return value;
}

namespace {

const cJSON* GetObject(const cJSON* object, const char* key) {
    return cJSON_GetObjectItem(const_cast<cJSON*>(object), key);
}

std::string GetString(const cJSON* object, const char* key) {
    const cJSON* item = GetObject(object, key);
    return cJSON_IsString(item) && item->valuestring != nullptr ? item->valuestring : "";
}

int GetInt(const cJSON* object, const char* key) {
    const cJSON* item = GetObject(object, key);
    return cJSON_IsNumber(item) ? item->valueint : 0;
}

void TestProviderNormalization() {
    assert(NormalizeHttpServiceProviderName(" openai-compatible ") == "openai_compatible");
    assert(NormalizeHttpServiceProviderName("aliyun_cosyvoice") == "aliyun");
    assert(IsSupportedHttpAsrProviderName("aliyun_paraformer"));
    assert(IsSupportedHttpLlmProviderName("deepseek"));
    assert(IsSupportedHttpTtsProviderName("http-request"));
}

void TestStructuredErrorFormatting() {
    const std::string formatted = FormatHttpServiceError({
        "aliyun",
        "tts.synthesize",
        "failed",
        503,
        IsRetryableHttpStatus(503),
    });
    assert(formatted.find("aliyun.tts.synthesize") != std::string::npos);
    assert(formatted.find("status=503") != std::string::npos);
    assert(formatted.find("retryable") != std::string::npos);
}

void TestAsrProtocol() {
    AsrServiceConfig config;
    config.provider = "aliyun";
    config.model = "paraformer-realtime-v2";
    config.api_key = "test-key";
    config.audio_format = "opus";
    config.audio_rate = 16000;
    config.language_hints = "[\"zh-CN\",\"en-US\"]";

    const std::string task_id = asr_aliyun_paraformer_detail::GenerateTaskId();
    assert(task_id.size() == 36);

    const std::string run_task =
        asr_aliyun_paraformer_detail::BuildStreamingRunTaskRequest(config, task_id);
    cJSON* root = cJSON_Parse(run_task.c_str());
    assert(root != nullptr);
    const cJSON* header = GetObject(root, "header");
    const cJSON* payload = GetObject(root, "payload");
    const cJSON* parameters = GetObject(payload, "parameters");
    assert(GetString(header, "action") == "run-task");
    assert(GetString(header, "task_id") == task_id);
    assert(GetString(parameters, "format") == "opus");
    assert(GetInt(parameters, "sample_rate") == 16000);
    assert(cJSON_IsArray(GetObject(parameters, "language_hints")));
    cJSON_Delete(root);

    const char* event_json =
        "{\"header\":{\"event\":\"result-generated\"},\"payload\":{\"output\":{\"sentence\":{\"begin_time\":12,\"text\":\"hello\",\"sentence_end\":true}}}}";
    asr_aliyun_paraformer_detail::StreamingEvent event;
    assert(asr_aliyun_paraformer_detail::ParseStreamingEvent(event_json, std::strlen(event_json), event));
    assert(event.name == "result-generated");
    assert(event.text == "hello");
    assert(event.begin_time == 12);
    assert(event.sentence_end);

    const std::string page = asr_aliyun_paraformer_detail::BuildOggPage("abc", 0, 2880, 1, 2);
    assert(page.size() > 27);
    assert(page.compare(0, 4, "OggS") == 0);
}

void TestTtsProtocol() {
    TtsServiceConfig config;
    config.provider = "aliyun";
    config.api_key = "test-key";
    config.model = "cosyvoice-v3-flash";
    config.voice = "longantai_v3";
    config.sample_rate = 22050;
    config.volume = 60;

    const std::string task_id = tts_aliyun_cosyvoice_detail::GenerateTaskId();
    assert(task_id.size() == 36);

    const std::string speech = tts_aliyun_cosyvoice_detail::BuildHttpSpeechRequest(config, "hello");
    cJSON* speech_root = cJSON_Parse(speech.c_str());
    assert(speech_root != nullptr);
    assert(GetString(speech_root, "model") == "cosyvoice-v3-flash");
    assert(GetString(speech_root, "voice") == "longantai_v3");
    assert(GetString(speech_root, "response_format") == "pcm");
    assert(GetInt(speech_root, "sample_rate") == 22050);
    cJSON_Delete(speech_root);

    const std::string run_task =
        tts_aliyun_cosyvoice_detail::BuildStreamingRunTaskRequest(config, task_id);
    cJSON* run_root = cJSON_Parse(run_task.c_str());
    assert(run_root != nullptr);
    const cJSON* payload = GetObject(run_root, "payload");
    const cJSON* parameters = GetObject(payload, "parameters");
    assert(GetString(payload, "task") == "tts");
    assert(GetString(parameters, "voice") == "longantai_v3");
    cJSON_Delete(run_root);

    const char* event_json =
        "{\"header\":{\"event\":\"result-generated\"},\"payload\":{\"output\":{\"type\":\"sentence-end\",\"sentence\":{\"text\":\"done\"}}}}";
    tts_aliyun_cosyvoice_detail::StreamingEvent event;
    assert(tts_aliyun_cosyvoice_detail::ParseStreamingEvent(event_json, std::strlen(event_json), event));
    assert(event.name == "result-generated");
    assert(event.output_type == "sentence-end");
    assert(event.sentence_text == "done");
}

}  // namespace

int main() {
    TestProviderNormalization();
    TestStructuredErrorFormatting();
    TestAsrProtocol();
    TestTtsProtocol();
    std::cout << "http_request helper tests passed\n";
    return 0;
}
