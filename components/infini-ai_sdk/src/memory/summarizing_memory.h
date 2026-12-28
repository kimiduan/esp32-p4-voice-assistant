#ifndef INFINI_AI_MEMORY_SUMMARIZING_MEMORY_H
#define INFINI_AI_MEMORY_SUMMARIZING_MEMORY_H

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "infini_ai/llm.h"
#include "infini_ai/memory.h"
#include "infini_ai/platform.h"
#include "infini_ai/types.h"

namespace infini_ai {
namespace memory {

// Built-in ConversationMemory: keeps a capped plain-text summary in the
// Platform KV store, refreshing it via an LLM summarization pass every
// `summarize_every_turns` turns (and on Flush). All prompts/language come from
// SummarizingMemoryOptions; this class hard-codes none.
//
// The LLM used for summarization is supplied by the Client (a dedicated
// connection id) so it doesn't contend with the per-turn chat client.
class SummarizingMemory : public ConversationMemory {
public:
    SummarizingMemory(
        const Platform& platform,
        std::unique_ptr<LlmService> summarizer_llm,
        const SummarizingMemoryOptions& options);

    std::string Load(const CancellationToken& cancel) override;
    void OnTurnCompleted(
        const CancellationToken& cancel,
        const std::vector<ChatMessage>& history) override;
    void Flush(const CancellationToken& cancel) override;
    void Clear() override;

private:
    bool Summarize(
        const CancellationToken& cancel,
        const std::vector<ChatMessage>& history,
        bool force);
    void Persist(const std::string& summary);

    const Platform& platform_;
    std::unique_ptr<LlmService> summarizer_llm_;
    SummarizingMemoryOptions options_;

    std::mutex mutex_;
    std::string summary_;
    // Most recent history seen via OnTurnCompleted, so Flush() can re-summarize
    // the final turns (the Flush interface intentionally takes no history).
    std::vector<ChatMessage> last_history_;
    int turn_count_ = 0;
    int last_summary_turn_count_ = 0;
};

}  // namespace memory
}  // namespace infini_ai

#endif  // INFINI_AI_MEMORY_SUMMARIZING_MEMORY_H
