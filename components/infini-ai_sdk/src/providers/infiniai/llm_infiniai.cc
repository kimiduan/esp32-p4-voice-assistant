#include "providers/infiniai/llm_infiniai.h"

#include "internal/http_util.h"
#include "internal/log_util.h"

#include <cJSON.h>
#include <esp_log.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/time.h>
#include <utility>

#define TAG "INFINI_LLM"

namespace infini_ai {
namespace providers {
namespace {

using internal::JoinUrl;
using internal::LogBodyOrRedacted;
using internal::LogSize;
using internal::NormalizeAuthHeader;

constexpr const char* kDefaultChatPath = "/chat/completions";
constexpr const char* kDefaultBaseUrl = "https://cloud.infini-ai.com/maas/v1";  // 无问芯穹

bool SetTime(time_t timestamp);

std::string ToLowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

std::string ResolveBaseUrl(const LlmConfig& config) {
    return config.base_url.empty() ? kDefaultBaseUrl : config.base_url;
}

std::string ResolveChatPath(const LlmConfig& config) {
    return config.chat_path.empty() ? kDefaultChatPath : config.chat_path;
}

bool IsQwenModel(const std::string& model) {
    return ToLowerAscii(model).find("qwen") != std::string::npos;
}

bool IsMinimaxM27Model(const std::string& model) {
    return ToLowerAscii(model) == "minimax-m2.7";
}

// Provider-specific knobs to disable chain-of-thought / thinking output.
void AddModelReasoningOptions(cJSON* root, const std::string& model) {
    if (IsMinimaxM27Model(model)) {
        cJSON_AddBoolToObject(root, "reasoning_split", true);
        return;
    }
    if (IsQwenModel(model)) {
        cJSON_AddBoolToObject(root, "enable_thinking", false);
        return;
    }
    cJSON* thinking = cJSON_CreateObject();
    cJSON_AddStringToObject(thinking, "type", "disabled");
    cJSON_AddItemToObject(root, "thinking", thinking);
}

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

// Strip chain-of-thought that some models emit inline in the content field as
// <think>...</think> (as opposed to the separate reasoning_content field, which
// is handled elsewhere). Without this the reasoning leaks into the on-screen
// reply and TTS. Handles multiple blocks and an unterminated trailing <think>
// (a truncated stream) by dropping everything from the opening tag.
std::string StripInlineThinkTags(const std::string& value) {
    static constexpr char kOpen[] = "<think>";
    static constexpr char kClose[] = "</think>";
    std::string out;
    out.reserve(value.size());
    size_t pos = 0;
    while (true) {
        size_t open = value.find(kOpen, pos);
        if (open == std::string::npos) {
            out.append(value, pos, std::string::npos);
            break;
        }
        out.append(value, pos, open - pos);
        size_t close = value.find(kClose, open + sizeof(kOpen) - 1);
        if (close == std::string::npos) {
            // Unterminated block: drop the remainder.
            break;
        }
        pos = close + sizeof(kClose) - 1;
    }
    return out;
}

// ---- Server time synchronization from the chat response -------------------
// The device often has no RTC; the first LLM response is used to set the clock.

int MonthFromHttpDate(const char* month) {
    static constexpr const char* kMonths[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
    };
    for (int i = 0; i < 12; ++i) {
        if (std::strcmp(month, kMonths[i]) == 0) {
            return i + 1;
        }
    }
    return 0;
}

int64_t DaysFromCivil(int year, unsigned month, unsigned day) {
    year -= month <= 2;
    const int era = (year >= 0 ? year : year - 399) / 400;
    const unsigned year_of_era = static_cast<unsigned>(year - era * 400);
    const unsigned shifted_month = static_cast<unsigned>(static_cast<int>(month) + (month > 2 ? -3 : 9));
    const unsigned day_of_year = (153 * shifted_month + 2) / 5 + day - 1;
    const unsigned day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(day_of_era) - 719468;
}

bool ParseHttpDate(const std::string& value, time_t& timestamp) {
    char weekday[4] = {};
    char month_text[4] = {};
    char timezone[4] = {};
    int day = 0;
    int year = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;

    const int parsed = std::sscanf(
        value.c_str(),
        "%3[A-Za-z], %d %3[A-Za-z] %d %d:%d:%d %3[A-Za-z]",
        weekday, &day, month_text, &year, &hour, &minute, &second, timezone);
    if (parsed != 8 || std::strcmp(timezone, "GMT") != 0) {
        return false;
    }

    const int month = MonthFromHttpDate(month_text);
    if (month == 0 || day < 1 || day > 31 || hour < 0 || hour > 23 ||
        minute < 0 || minute > 59 || second < 0 || second > 60) {
        return false;
    }

    const int64_t days = DaysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
    timestamp = static_cast<time_t>(days * 86400 + hour * 3600 + minute * 60 + second);
    return true;
}

bool SetTimeFromCreated(cJSON* root) {
    cJSON* created = cJSON_GetObjectItem(root, "created");
    if (!cJSON_IsNumber(created)) {
        return false;
    }
    return SetTime(static_cast<time_t>(created->valuedouble));
}

bool SetTimeFromProbePayload(const std::string& payload) {
    std::string json_payload = Trim(payload);
    if (json_payload.empty() || json_payload == "[DONE]") {
        return false;
    }
    if (json_payload.rfind("data:", 0) == 0) {
        json_payload = Trim(json_payload.substr(5));
    }

    cJSON* root = cJSON_Parse(json_payload.c_str());
    if (root == nullptr) {
        return false;
    }
    const bool time_set = SetTimeFromCreated(root);
    cJSON_Delete(root);
    return time_set;
}

bool SetTimeFromHttpDateHeader(const std::string& date_header) {
    time_t timestamp = 0;
    if (!ParseHttpDate(date_header, timestamp)) {
        return false;
    }
    return SetTime(timestamp);
}

bool SetTime(time_t timestamp) {
    struct timeval tv = {};
    tv.tv_sec = static_cast<time_t>(timestamp);
    tv.tv_usec = 0;
    tv.tv_sec += (8 * 60 * 60);  // 东8区
    ESP_LOGI(TAG, "Set timestamp: %lld", static_cast<long long>(timestamp));
    settimeofday(&tv, nullptr);
    return true;
}

// ---- Request / response JSON ----------------------------------------------

cJSON* BuildChatMessagesArray(
    const std::vector<ChatMessage>& messages,
    const std::string& system_prompt) {
    cJSON* message_array = cJSON_CreateArray();

    std::string combined_system_prompt = system_prompt;
    for (const auto& message : messages) {
        if (message.role != "system" || message.content.empty()) {
            continue;
        }
        if (!combined_system_prompt.empty()) {
            combined_system_prompt += "\n\n";
        }
        combined_system_prompt += message.content;
    }

    if (!combined_system_prompt.empty()) {
        cJSON* system = cJSON_CreateObject();
        cJSON_AddStringToObject(system, "role", "system");
        cJSON_AddStringToObject(system, "content", combined_system_prompt.c_str());
        cJSON_AddItemToArray(message_array, system);
    }

    for (const auto& message : messages) {
        if (message.role.empty() || message.content.empty() || message.role == "system") {
            continue;
        }
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "role", message.role.c_str());
        cJSON_AddStringToObject(item, "content", message.content.c_str());
        cJSON_AddItemToArray(message_array, item);
    }

    return message_array;
}

cJSON* BuildChatToolsArray(const std::vector<ToolDefinition>& tools) {
    cJSON* tool_array = cJSON_CreateArray();
    for (const auto& tool : tools) {
        if (tool.name.empty()) {
            continue;
        }
        cJSON* tool_item = cJSON_CreateObject();
        cJSON_AddStringToObject(tool_item, "type", "function");

        cJSON* function = cJSON_CreateObject();
        cJSON_AddStringToObject(function, "name", tool.name.c_str());
        if (!tool.description.empty()) {
            cJSON_AddStringToObject(function, "description", tool.description.c_str());
        }

        cJSON* parameters = nullptr;
        if (!tool.parameters_json.empty()) {
            parameters = cJSON_Parse(tool.parameters_json.c_str());
        }
        if (parameters == nullptr) {
            parameters = cJSON_CreateObject();
            cJSON_AddStringToObject(parameters, "type", "object");
        }
        cJSON_AddItemToObject(function, "parameters", parameters);
        cJSON_AddItemToObject(tool_item, "function", function);
        cJSON_AddItemToArray(tool_array, tool_item);
    }
    return tool_array;
}

enum class StreamFinishReason {
    kNone,
    kStop,
    kToolCalls,
};

void AppendContentText(cJSON* content, std::string& delta_text, std::string& assistant_text) {
    if (cJSON_IsString(content) && content->valuestring != nullptr) {
        delta_text += content->valuestring;
        assistant_text += content->valuestring;
        return;
    }
    if (!cJSON_IsArray(content)) {
        return;
    }
    const int item_count = cJSON_GetArraySize(content);
    for (int i = 0; i < item_count; ++i) {
        cJSON* item = cJSON_GetArrayItem(content, i);
        if (cJSON_IsString(item) && item->valuestring != nullptr) {
            delta_text += item->valuestring;
            assistant_text += item->valuestring;
            continue;
        }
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
            delta_text += text->valuestring;
            assistant_text += text->valuestring;
        }
    }
}

void AccumulateToolCalls(cJSON* tool_call_array, std::vector<ToolCall>& tool_calls) {
    if (!cJSON_IsArray(tool_call_array)) {
        return;
    }
    const int tool_call_count = cJSON_GetArraySize(tool_call_array);
    for (int i = 0; i < tool_call_count; ++i) {
        cJSON* tool_call = cJSON_GetArrayItem(tool_call_array, i);
        if (!cJSON_IsObject(tool_call)) {
            continue;
        }
        cJSON* index_item = cJSON_GetObjectItem(tool_call, "index");
        int index = cJSON_IsNumber(index_item) ? index_item->valueint : i;
        if (index < 0) {
            continue;
        }
        if (tool_calls.size() <= static_cast<size_t>(index)) {
            tool_calls.resize(static_cast<size_t>(index) + 1);
        }
        auto& accumulated_call = tool_calls[static_cast<size_t>(index)];

        cJSON* id = cJSON_GetObjectItem(tool_call, "id");
        if (cJSON_IsString(id) && id->valuestring != nullptr) {
            accumulated_call.id = id->valuestring;
        }
        cJSON* function = cJSON_GetObjectItem(tool_call, "function");
        if (!cJSON_IsObject(function)) {
            continue;
        }
        cJSON* name = cJSON_GetObjectItem(function, "name");
        if (cJSON_IsString(name) && name->valuestring != nullptr) {
            accumulated_call.name = name->valuestring;
        }
        cJSON* arguments = cJSON_GetObjectItem(function, "arguments");
        if (cJSON_IsString(arguments) && arguments->valuestring != nullptr) {
            accumulated_call.arguments_json += arguments->valuestring;
            continue;
        }
        if (cJSON_IsObject(arguments) || cJSON_IsArray(arguments)) {
            char* json = cJSON_PrintUnformatted(arguments);
            if (json != nullptr) {
                accumulated_call.arguments_json += json;
                cJSON_free(json);
            }
        }
    }
}

bool ParseChatStreamChunk(
    const std::string& payload,
    std::string& reasoning_text,
    std::string& assistant_text,
    std::string& delta_text,
    std::vector<ToolCall>& tool_calls,
    StreamFinishReason& finish_reason) {
    finish_reason = StreamFinishReason::kNone;
    delta_text.clear();

    cJSON* root = cJSON_Parse(payload.c_str());
    if (root == nullptr) {
        ESP_LOGW(TAG, "Failed to parse chat stream chunk, len=%u, payload=%s",
                 LogSize(payload), LogBodyOrRedacted(payload));
        return true;
    }

    cJSON* choices = cJSON_GetObjectItem(root, "choices");
    cJSON* first_choice = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : nullptr;
    cJSON* delta = first_choice != nullptr ? cJSON_GetObjectItem(first_choice, "delta") : nullptr;
    cJSON* message = first_choice != nullptr ? cJSON_GetObjectItem(first_choice, "message") : nullptr;
    if (cJSON_IsObject(delta)) {
        cJSON* reasoning = cJSON_GetObjectItem(delta, "reasoning_content");
        if (cJSON_IsString(reasoning) && reasoning->valuestring != nullptr) {
            reasoning_text += reasoning->valuestring;
        }
        AppendContentText(cJSON_GetObjectItem(delta, "content"), delta_text, assistant_text);
        AccumulateToolCalls(cJSON_GetObjectItem(delta, "tool_calls"), tool_calls);
    } else if (cJSON_IsObject(message)) {
        AppendContentText(cJSON_GetObjectItem(message, "content"), delta_text, assistant_text);
        AccumulateToolCalls(cJSON_GetObjectItem(message, "tool_calls"), tool_calls);
    }

    cJSON* finish_reason_item =
        first_choice != nullptr ? cJSON_GetObjectItem(first_choice, "finish_reason") : nullptr;
    if (cJSON_IsString(finish_reason_item) && finish_reason_item->valuestring != nullptr) {
        if (strcmp(finish_reason_item->valuestring, "stop") == 0) {
            finish_reason = StreamFinishReason::kStop;
        } else if (strcmp(finish_reason_item->valuestring, "tool_calls") == 0) {
            finish_reason = StreamFinishReason::kToolCalls;
        }
    }

    cJSON_Delete(root);
    return true;
}

}  // namespace

LlmInfiniAi::LlmInfiniAi(
    const Platform& platform,
    const LlmConfig& config,
    ErrorCallback on_error,
    DeltaCallback on_delta,
    int connect_id)
    : platform_(platform),
      config_(config),
      on_error_(std::move(on_error)),
      on_delta_(std::move(on_delta)),
      connect_id_(connect_id) {
    ESP_LOGI(TAG, "LLM provider: url=%s", ResolveBaseUrl(config_).c_str());
}

bool LlmInfiniAi::Probe(const CancellationToken& cancel) {
    auto http = platform_.create_http ? platform_.create_http(connect_id_) : nullptr;
    if (http == nullptr) {
        ReportError("Failed to create HTTP client");
        return false;
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", config_.model.c_str());
    AddModelReasoningOptions(root, config_.model);

    cJSON* messages = cJSON_CreateArray();
    cJSON* user = cJSON_CreateObject();
    cJSON_AddStringToObject(user, "role", "user");
    cJSON_AddStringToObject(user, "content", "ping");
    cJSON_AddItemToArray(messages, user);
    cJSON_AddItemToObject(root, "messages", messages);

    char* json_str = cJSON_PrintUnformatted(root);
    std::string request_body(json_str != nullptr ? json_str : "");
    cJSON_free(json_str);
    cJSON_Delete(root);

    ESP_LOGI(TAG, "Probe: model=%s, body_len=%u", config_.model.c_str(), LogSize(request_body));

    http->SetTimeout(config_.timeout_ms);
    http->SetHeader("Authorization", NormalizeAuthHeader(config_.api_key));
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Accept", "text/event-stream");
    http->SetContent(std::move(request_body));

    if (!http->Open("POST", JoinUrl(ResolveBaseUrl(config_), ResolveChatPath(config_)))) {
        ReportError("HTTP LLM connection failed");
        return false;
    }
    if (cancel.IsCancelled()) {
        http->Close();
        return false;
    }

    int status_code = http->GetStatusCode();
    if (status_code != 200) {
        ESP_LOGW(TAG, "LLM probe failed, status=%d", status_code);
        http->Close();
        ReportError("HTTP LLM request failed");
        return false;
    }

    std::string date_header = http->GetResponseHeader("Date");
    if (date_header.empty()) {
        date_header = http->GetResponseHeader("date");
    }

    char buffer[512];
    bool server_time_set = false;

    while (!server_time_set) {
        if (cancel.IsCancelled()) {
            http->Close();
            return false;
        }
        int bytes_read = http->Read(buffer, sizeof(buffer));
        if (bytes_read < 0) {
            http->Close();
            ReportError("HTTP LLM probe stream failed");
            return false;
        }
        if (bytes_read == 0) {
            break;
        }
        server_time_set = SetTimeFromProbePayload(std::string(buffer, bytes_read));
    }

    if (!server_time_set && !date_header.empty()) {
        if (!SetTimeFromHttpDateHeader(date_header)) {
            ESP_LOGW(TAG, "Failed to parse HTTP Date header: %s", date_header.c_str());
        }
    }
    http->Close();
    ESP_LOGI(TAG, "LLM probe succeeded");
    return true;
}

bool LlmInfiniAi::Chat(
    const CancellationToken& cancel,
    const std::vector<ChatMessage>& messages,
    const std::string& system_prompt,
    std::string& out_text) {
    ChatResult result;
    if (!ChatWithTools(cancel, messages, system_prompt, {}, result)) {
        return false;
    }
    if (!result.tool_calls.empty()) {
        ReportError("HTTP LLM returned unexpected tool calls");
        return false;
    }
    out_text = std::move(result.assistant_text);
    return true;
}

bool LlmInfiniAi::ChatWithTools(
    const CancellationToken& cancel,
    const std::vector<ChatMessage>& messages,
    const std::string& system_prompt,
    const std::vector<ToolDefinition>& tools,
    ChatResult& out_result) {
    auto http = platform_.create_http ? platform_.create_http(connect_id_) : nullptr;
    if (http == nullptr) {
        ReportError("Failed to create HTTP client");
        return false;
    }

    out_result.assistant_text.clear();
    out_result.tool_calls.clear();

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", config_.model.c_str());
    AddModelReasoningOptions(root, config_.model);
    cJSON_AddBoolToObject(root, "stream", true);
    cJSON_AddItemToObject(root, "messages", BuildChatMessagesArray(messages, system_prompt));
    if (!tools.empty()) {
        cJSON_AddItemToObject(root, "tools", BuildChatToolsArray(tools));
        cJSON_AddStringToObject(root, "tool_choice", "auto");
    }

    char* json_str = cJSON_PrintUnformatted(root);
    std::string request_body(json_str != nullptr ? json_str : "");
    ESP_LOGI(TAG, "Chat: model=%s, messages=%u, tools=%u, body_len=%u",
             config_.model.c_str(), LogSize(messages.size()), LogSize(tools.size()),
             LogSize(request_body));
    cJSON_free(json_str);
    cJSON_Delete(root);

    http->SetTimeout(config_.timeout_ms);
    http->SetHeader("Authorization", NormalizeAuthHeader(config_.api_key));
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Accept", "text/event-stream");
    http->SetContent(std::move(request_body));

    if (!http->Open("POST", JoinUrl(ResolveBaseUrl(config_), ResolveChatPath(config_)))) {
        ReportError("HTTP LLM connection failed");
        return false;
    }
    if (cancel.IsCancelled()) {
        http->Close();
        return false;
    }

    int status_code = http->GetStatusCode();
    if (status_code != 200) {
        const std::string response_body = http->ReadAll();
        ESP_LOGE(TAG, "LLM request failed, status=%d, body_len=%u, detail=%s",
                 status_code, LogSize(response_body), LogBodyOrRedacted(response_body));
        http->Close();
        ReportError(Error{
            "infiniai", "llm.chat", "HTTP LLM request failed",
            status_code, IsRetryableHttpStatus(status_code)});
        return false;
    }

    std::string sse_buffer;
    std::string event_payload;
    std::string reasoning_text;
    std::vector<ToolCall> tool_calls;
    char buffer[512];
    bool done = false;

    while (!done) {
        if (cancel.IsCancelled()) {
            http->Close();
            return false;
        }
        int bytes_read = http->Read(buffer, sizeof(buffer));
        if (bytes_read < 0) {
            http->Close();
            ReportError("HTTP LLM stream failed");
            return false;
        }
        if (bytes_read == 0) {
            break;
        }

        sse_buffer.append(buffer, bytes_read);
        size_t newline_pos = 0;
        while ((newline_pos = sse_buffer.find('\n')) != std::string::npos) {
            std::string line = sse_buffer.substr(0, newline_pos);
            sse_buffer.erase(0, newline_pos + 1);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }

            if (line.empty()) {
                if (event_payload.empty()) {
                    continue;
                }
                std::string payload = Trim(event_payload);
                event_payload.clear();
                if (payload == "[DONE]") {
                    done = true;
                    break;
                }

                std::string delta_text;
                StreamFinishReason chunk_finish_reason = StreamFinishReason::kNone;
                if (!ParseChatStreamChunk(payload, reasoning_text, out_result.assistant_text,
                                          delta_text, tool_calls, chunk_finish_reason)) {
                    http->Close();
                    ReportError("HTTP LLM chunk parse failed");
                    return false;
                }
                if (!delta_text.empty() && on_delta_) {
                    on_delta_(out_result.assistant_text);
                }
                if (chunk_finish_reason != StreamFinishReason::kNone) {
                    done = true;
                    break;
                }
                continue;
            }

            if (line.rfind("data:", 0) == 0) {
                std::string payload = line.substr(5);
                if (!payload.empty() && payload.front() == ' ') {
                    payload.erase(0, 1);
                }
                if (!event_payload.empty()) {
                    event_payload += '\n';
                }
                event_payload += payload;
            }
        }
    }

    http->Close();
    if (!reasoning_text.empty()) {
        ESP_LOGD(TAG, "LLM reasoning text len=%u", LogSize(reasoning_text));
    }

    // Remove any inline <think>...</think> reasoning the model folded into the
    // content so it never reaches the display or TTS.
    out_result.assistant_text = StripInlineThinkTags(out_result.assistant_text);

    for (const auto& tool_call : tool_calls) {
        if (!tool_call.name.empty()) {
            out_result.tool_calls.push_back(tool_call);
        }
    }

    if (!out_result.tool_calls.empty()) {
        return true;
    }
    if (out_result.assistant_text.empty()) {
        ReportError("HTTP LLM returned empty text");
        return false;
    }
    return true;
}

void LlmInfiniAi::ReportError(const Error& error) const {
    if (on_error_) {
        on_error_(error);
    }
}

void LlmInfiniAi::ReportError(const std::string& message) const {
    ReportError(Error{"infiniai", "llm", message, 0, false});
}

}  // namespace providers
}  // namespace infini_ai
