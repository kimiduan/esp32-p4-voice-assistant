#include "memory/summarizing_memory.h"

#include "internal/log_util.h"
#include "internal/text_util.h"

#include <esp_log.h>

#include <utility>

#define TAG "INFINI_MEM"

namespace infini_ai {
namespace memory {
namespace {

using internal::LogSize;
using internal::TrimWhitespace;
using internal::TruncateUtf8CodePoints;

// Mechanical framing for the summarization request. Chinese on purpose: this
// SDK targets Chinese end users, and the output language is anchored by the
// host-supplied summarizer_system_prompt.
std::string BuildSummaryPrompt(
    const std::string& existing_summary,
    const std::string& transcript,
    bool force) {
    std::string prompt = "已有记忆摘要：\n";
    prompt += existing_summary.empty() ? "无" : existing_summary;
    prompt += "\n\n最近对话：\n";
    prompt += transcript;
    prompt += "\n\n请输出更新后的长期记忆摘要。";
    prompt += force ? "这是本次会话结束前的最终整理，请合并本轮新增信息。"
                    : "这是阶段性整理，请保留稳定信息并避免冗长。";
    return prompt;
}

std::string BuildTranscript(const std::vector<ChatMessage>& history) {
    std::string transcript;
    transcript.reserve(512);
    for (const auto& message : history) {
        if (message.role.empty() || message.content.empty()) {
            continue;
        }
        transcript.append(message.role);
        transcript.append(": ");
        transcript.append(message.content);
        transcript.push_back('\n');
    }
    return TrimWhitespace(transcript);
}

}  // namespace

SummarizingMemory::SummarizingMemory(
    const Platform& platform,
    std::unique_ptr<LlmService> summarizer_llm,
    const SummarizingMemoryOptions& options)
    : platform_(platform),
      summarizer_llm_(std::move(summarizer_llm)),
      options_(options) {
}

std::string SummarizingMemory::Load(const CancellationToken& cancel) {
    (void)cancel;
    std::string stored;
    if (platform_.get_string) {
        platform_.get_string(options_.storage_namespace, options_.storage_key, stored);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    summary_ = TruncateUtf8CodePoints(stored, static_cast<size_t>(options_.max_summary_code_points));
    turn_count_ = 0;
    last_summary_turn_count_ = 0;

    if (summary_.empty()) {
        return "";
    }
    return options_.context_prefix + summary_;
}

void SummarizingMemory::OnTurnCompleted(
    const CancellationToken& cancel,
    const std::vector<ChatMessage>& history) {
    int turns_since_summary = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++turn_count_;
        last_history_ = history;
        turns_since_summary = turn_count_ - last_summary_turn_count_;
    }
    if (turns_since_summary < options_.summarize_every_turns) {
        return;
    }
    Summarize(cancel, history, /*force=*/false);
}

void SummarizingMemory::Flush(const CancellationToken& cancel) {
    // Re-summarize unconditionally from the most recent history so the final
    // persisted state captures the last turns of the session.
    std::vector<ChatMessage> history;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        history = last_history_;
    }
    Summarize(cancel, history, /*force=*/true);
}

void SummarizingMemory::Clear() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        summary_.clear();
        last_history_.clear();
        turn_count_ = 0;
        last_summary_turn_count_ = 0;
    }
    Persist("");
    ESP_LOGI(TAG, "Conversation memory cleared");
}

bool SummarizingMemory::Summarize(
    const CancellationToken& cancel,
    const std::vector<ChatMessage>& history,
    bool force) {
    std::string existing_summary;
    int turn_count = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        existing_summary = summary_;
        turn_count = turn_count_;
    }

    const std::string transcript = BuildTranscript(history);
    if (transcript.empty()) {
        return true;  // nothing to summarize
    }

    const std::string prompt = BuildSummaryPrompt(existing_summary, transcript, force);
    std::vector<ChatMessage> messages;
    messages.push_back({"user", prompt});

    std::string summary_text;
    if (summarizer_llm_ == nullptr ||
        !summarizer_llm_->Chat(cancel, messages, options_.summarizer_system_prompt, summary_text)) {
        return false;
    }

    summary_text = TruncateUtf8CodePoints(TrimWhitespace(summary_text),
                                          static_cast<size_t>(options_.max_summary_code_points));
    if (summary_text.empty()) {
        ESP_LOGW(TAG, "Memory summarize returned empty summary");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        summary_ = summary_text;
        last_summary_turn_count_ = turn_count;
    }
    Persist(summary_text);
    ESP_LOGI(TAG, "Memory updated at turn %d, summary_len=%u", turn_count, LogSize(summary_text));
    return true;
}

void SummarizingMemory::Persist(const std::string& summary) {
    if (!platform_.set_string) {
        return;
    }
    platform_.set_string(options_.storage_namespace, options_.storage_key, summary);
}

}  // namespace memory
}  // namespace infini_ai
