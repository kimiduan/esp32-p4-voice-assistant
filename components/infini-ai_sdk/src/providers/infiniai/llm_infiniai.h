#ifndef INFINI_AI_PROVIDERS_INFINIAI_LLM_H
#define INFINI_AI_PROVIDERS_INFINIAI_LLM_H

#include <functional>
#include <string>
#include <vector>

#include "infini_ai/config.h"
#include "infini_ai/llm.h"
#include "infini_ai/platform.h"
#include "infini_ai/types.h"

namespace infini_ai {
namespace providers {

// OpenAI-compatible streaming chat (SSE). Backs LlmProvider::kInfiniAi.
// Holds a reference to the host Platform (owned by the Client, which outlives
// every service it creates).
class LlmInfiniAi : public LlmService {
public:
    using ErrorCallback = std::function<void(const Error&)>;
    // Fired with the accumulated assistant text each time a content delta
    // arrives, so the session can surface partial sentences. May be null.
    using DeltaCallback = std::function<void(const std::string& accumulated_text)>;

    LlmInfiniAi(
        const Platform& platform,
        const LlmConfig& config,
        ErrorCallback on_error,
        DeltaCallback on_delta,
        int connect_id);

    bool Probe(const CancellationToken& cancel) override;

    bool Chat(
        const CancellationToken& cancel,
        const std::vector<ChatMessage>& messages,
        const std::string& system_prompt,
        std::string& out_text) override;

    bool ChatWithTools(
        const CancellationToken& cancel,
        const std::vector<ChatMessage>& messages,
        const std::string& system_prompt,
        const std::vector<ToolDefinition>& tools,
        ChatResult& out_result) override;

private:
    void ReportError(const Error& error) const;
    void ReportError(const std::string& message) const;

    const Platform& platform_;
    LlmConfig config_;
    ErrorCallback on_error_;
    DeltaCallback on_delta_;
    int connect_id_;
};

}  // namespace providers
}  // namespace infini_ai

#endif  // INFINI_AI_PROVIDERS_INFINIAI_LLM_H
