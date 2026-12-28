#ifndef INFINI_AI_LLM_H
#define INFINI_AI_LLM_H

#include <functional>
#include <string>
#include <vector>

#include "infini_ai/types.h"

namespace infini_ai {

// Synchronous LLM chat. Implementations are provider-specific (OpenAI-compatible
// today) and constructed via the factory in client.h; the host normally drives
// chat through VoiceChatSession rather than calling this directly.
class LlmService {
public:
    virtual ~LlmService() = default;

    // Lightweight reachability/auth check. Returns false and reports via the
    // service's error callback on failure.
    virtual bool Probe(const CancellationToken& cancel) = 0;

    // Plain chat completion. `system_prompt` may be empty. On success writes the
    // assistant reply into `out_text` and returns true.
    virtual bool Chat(
        const CancellationToken& cancel,
        const std::vector<ChatMessage>& messages,
        const std::string& system_prompt,
        std::string& out_text) = 0;

    // Chat completion that may emit tool calls. On success writes either text,
    // tool calls, or both into `out_result`.
    virtual bool ChatWithTools(
        const CancellationToken& cancel,
        const std::vector<ChatMessage>& messages,
        const std::string& system_prompt,
        const std::vector<ToolDefinition>& tools,
        ChatResult& out_result) = 0;
};

}  // namespace infini_ai

#endif  // INFINI_AI_LLM_H
