#include "providers/infiniai/vision_infiniai.h"

#include "internal/http_util.h"
#include "internal/log_util.h"

#include <cJSON.h>
#include <mbedtls/base64.h>
#include <esp_log.h>

#include <cctype>
#include <cstring>
#include <utility>

#define TAG "INFINI_VISION"

namespace infini_ai {
namespace providers {
namespace {

using internal::JoinUrl;
using internal::LogBodyOrRedacted;
using internal::LogSize;
using internal::NormalizeAuthHeader;

// Output-format instruction for the vision model itself (not the assistant
// persona). Keeps the answer plain-text and tool-call-free.
constexpr const char* kVisionSystemPrompt =
    "You are the camera vision tool for a voice assistant. Answer the user's question based only on the image and the question. "
    "Respond in concise Chinese plain text with no markdown, no bullet points, and no tool-call wording.";
constexpr const char* kJpegDataUrlPrefix = "data:image/jpeg;base64,";
constexpr size_t kMaxVisionJpegBytes = 1024 * 1024;

std::string Trim(const std::string& value) {
    size_t start = 0;
    while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start])) != 0) {
        ++start;
    }
    size_t end = value.size();
    while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
        --end;
    }
    return value.substr(start, end - start);
}

// Encodes JPEG bytes into a single "data:image/jpeg;base64,..." URL string,
// building the prefix and base64 in one allocation.
std::string BuildJpegDataUrl(const std::string& data) {
    size_t encoded_len = 0;
    size_t output_len = 0;
    mbedtls_base64_encode(nullptr, 0, &encoded_len,
                          reinterpret_cast<const unsigned char*>(data.data()), data.size());

    std::string data_url;
    const size_t prefix_len = std::strlen(kJpegDataUrlPrefix);
    data_url.assign(kJpegDataUrlPrefix, prefix_len);
    data_url.resize(prefix_len + encoded_len);
    if (mbedtls_base64_encode(
            reinterpret_cast<unsigned char*>(data_url.data() + prefix_len),
            encoded_len, &output_len,
            reinterpret_cast<const unsigned char*>(data.data()), data.size()) != 0) {
        return "";
    }
    data_url.resize(prefix_len + output_len);
    return data_url;
}

std::string ExtractMessageContent(const cJSON* content) {
    if (cJSON_IsString(content) && content->valuestring != nullptr) {
        return content->valuestring;
    }
    if (!cJSON_IsArray(content)) {
        return "";
    }
    std::string result;
    const int item_count = cJSON_GetArraySize(content);
    for (int i = 0; i < item_count; ++i) {
        cJSON* item = cJSON_GetArrayItem(content, i);
        if (!cJSON_IsObject(item)) {
            continue;
        }
        cJSON* type = cJSON_GetObjectItem(item, "type");
        if (!cJSON_IsString(type) || type->valuestring == nullptr ||
            std::strcmp(type->valuestring, "text") != 0) {
            continue;
        }
        cJSON* text = cJSON_GetObjectItem(item, "text");
        if (cJSON_IsString(text) && text->valuestring != nullptr) {
            result += text->valuestring;
        }
    }
    return result;
}

}  // namespace

VisionInfiniAi::VisionInfiniAi(
    const Platform& platform,
    const VisionConfig& config,
    ErrorCallback on_error,
    int connect_id)
    : platform_(platform),
      config_(config),
      on_error_(std::move(on_error)),
      connect_id_(connect_id) {
}

bool VisionInfiniAi::Explain(
    const CancellationToken& cancel,
    const std::string& question,
    const std::string& jpeg_data,
    std::string& out_answer) {
    if (jpeg_data.empty()) {
        ReportError("Vision image data is empty");
        return false;
    }
    if (jpeg_data.size() > kMaxVisionJpegBytes) {
        ReportError("Vision image data is too large");
        return false;
    }

    std::string data_url = BuildJpegDataUrl(jpeg_data);
    if (data_url.empty()) {
        ReportError("Failed to base64 encode image");
        return false;
    }

    auto http = platform_.create_http ? platform_.create_http(connect_id_) : nullptr;
    if (http == nullptr) {
        ReportError("Failed to create HTTP client");
        return false;
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", config_.model.c_str());
    cJSON_AddBoolToObject(root, "stream", false);

    cJSON* messages = cJSON_CreateArray();
    cJSON* system = cJSON_CreateObject();
    cJSON_AddStringToObject(system, "role", "system");
    cJSON_AddStringToObject(system, "content", kVisionSystemPrompt);
    cJSON_AddItemToArray(messages, system);

    cJSON* user = cJSON_CreateObject();
    cJSON_AddStringToObject(user, "role", "user");
    cJSON* content = cJSON_CreateArray();

    cJSON* text_item = cJSON_CreateObject();
    cJSON_AddStringToObject(text_item, "type", "text");
    cJSON_AddStringToObject(text_item, "text", question.c_str());
    cJSON_AddItemToArray(content, text_item);

    cJSON* image_item = cJSON_CreateObject();
    cJSON_AddStringToObject(image_item, "type", "image_url");
    cJSON* image_url = cJSON_CreateObject();
    // String reference avoids copying the (large) data URL into the cJSON tree.
    cJSON_AddItemToObject(image_url, "url", cJSON_CreateStringReference(data_url.c_str()));
    cJSON_AddItemToObject(image_item, "image_url", image_url);
    cJSON_AddItemToArray(content, image_item);

    cJSON_AddItemToObject(user, "content", content);
    cJSON_AddItemToArray(messages, user);
    cJSON_AddItemToObject(root, "messages", messages);

    char* json_str = cJSON_PrintUnformatted(root);
    std::string request_body(json_str != nullptr ? json_str : "");
    cJSON_free(json_str);
    cJSON_Delete(root);

    http->SetTimeout(config_.timeout_ms);
    http->SetHeader("Authorization", NormalizeAuthHeader(config_.api_key));
    http->SetHeader("Content-Type", "application/json");
    http->SetContent(std::move(request_body));

    if (!http->Open("POST", JoinUrl(config_.base_url, config_.chat_path))) {
        ReportError("HTTP vision connection failed");
        return false;
    }
    if (cancel.IsCancelled()) {
        http->Close();
        return false;
    }

    const int status_code = http->GetStatusCode();
    std::string response_body = http->ReadAll();
    http->Close();

    if (status_code != 200) {
        ESP_LOGE(TAG, "Vision request failed, status=%d, body_len=%u, detail=%s",
                 status_code, LogSize(response_body), LogBodyOrRedacted(response_body));
        ReportError(Error{"vision", "vision.chat", "HTTP vision request failed",
                          status_code, IsRetryableHttpStatus(status_code)});
        return false;
    }

    cJSON* response = cJSON_Parse(response_body.c_str());
    if (response == nullptr) {
        ReportError("Failed to parse vision response");
        return false;
    }

    cJSON* choices = cJSON_GetObjectItem(response, "choices");
    cJSON* first_choice = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : nullptr;
    cJSON* message = first_choice != nullptr ? cJSON_GetObjectItem(first_choice, "message") : nullptr;
    cJSON* content_item = message != nullptr ? cJSON_GetObjectItem(message, "content") : nullptr;
    out_answer = Trim(ExtractMessageContent(content_item));
    cJSON_Delete(response);

    if (out_answer.empty()) {
        ReportError("HTTP vision returned empty text");
        return false;
    }
    return true;
}

void VisionInfiniAi::ReportError(const Error& error) const {
    if (on_error_) {
        on_error_(error);
    }
}

void VisionInfiniAi::ReportError(const std::string& message) const {
    ReportError(Error{"vision", "vision", message, 0, false});
}

}  // namespace providers
}  // namespace infini_ai
