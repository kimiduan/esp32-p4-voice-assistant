#ifndef INFINI_AI_MEMORY_H
#define INFINI_AI_MEMORY_H

#include <memory>
#include <string>
#include <vector>

#include "infini_ai/types.h"

namespace infini_ai {

// Optional long-term conversation memory, injected as a plugin.
//
// A VoiceChatSession with no memory plugin keeps only its in-turn history and
// forgets everything on Close(). Hosts that want durable memory attach an
// implementation; the SDK provides a default summarizing implementation
// (CreateSummarizingMemory) but hosts may supply their own.
//
// The session calls this plugin at well-defined points. All methods may block
// on I/O (LLM calls, storage) and must honor `cancel`. Implementations own
// their own persistence via the Platform KV store.
class ConversationMemory {
public:
    virtual ~ConversationMemory() = default;

    // Called when a session opens. Returns the memory context string to inject
    // into the system prompt (empty if none). The session prepends nothing of
    // its own; the returned text is used verbatim.
    virtual std::string Load(const CancellationToken& cancel) = 0;

    // Called after each completed user/assistant turn. The plugin decides
    // whether to (re)summarize and persist. `history` is the recent dialogue.
    virtual void OnTurnCompleted(
        const CancellationToken& cancel,
        const std::vector<ChatMessage>& history) = 0;

    // Called on Close() to force a final flush of pending memory.
    virtual void Flush(const CancellationToken& cancel) = 0;

    // Wipe persisted and in-memory state (e.g. a "clear memory" command).
    virtual void Clear() = 0;
};

// Configuration for the built-in summarizing memory plugin. The plugin runs an
// LLM summarization pass every `summarize_every_turns` turns and persists a
// capped plain-text summary to the Platform KV store. All prompts and language
// are host-supplied so the SDK ships no hard-coded text.
struct SummarizingMemoryOptions {
    std::string storage_namespace;
    std::string storage_key;
    std::string summarizer_system_prompt;  // instructs the summary model
    std::string context_prefix;            // prepended to the summary on Load()
    int summarize_every_turns = 5;
    int max_summary_code_points = 500;
};

}  // namespace infini_ai

#endif  // INFINI_AI_MEMORY_H
