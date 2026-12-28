#ifndef INFINI_AI_CLIENT_H
#define INFINI_AI_CLIENT_H

#include <functional>
#include <memory>
#include <string>

#include "infini_ai/asr.h"
#include "infini_ai/config.h"
#include "infini_ai/llm.h"
#include "infini_ai/memory.h"
#include "infini_ai/platform.h"
#include "infini_ai/tts.h"
#include "infini_ai/types.h"
#include "infini_ai/vision.h"
#include "infini_ai/voice_session.h"

namespace infini_ai {

// Entry point to the SDK. Construct one with the host platform and a validated
// config, then create a VoiceChatSession (the usual case) or individual
// services. The client owns no global state: everything it needs is injected
// here, so multiple clients with different configs can coexist.
//
//   infini_ai::Platform platform = ...;        // host transports + KV store
//   infini_ai::Config config = ...;            // host-assembled config
//   auto client = infini_ai::Client::Create(platform, config);
//   auto session = client->CreateVoiceSession(callbacks);
//
// Service-level error reporting goes through the per-call error callback passed
// to each factory; VoiceChatSession surfaces errors via SessionCallbacks.
class Client {
public:
    using ErrorCallback = std::function<void(const Error&)>;

    virtual ~Client() = default;

    // Returns nullptr if `platform` is incomplete or `config` fails Validate();
    // pass a non-null `out_error` to learn why.
    static std::unique_ptr<Client> Create(
        const Platform& platform,
        const Config& config,
        std::string* out_error = nullptr);

    // Reachability/auth probe against the configured LLM endpoint.
    virtual bool Probe(int timeout_ms, Error& out_error) = 0;

    // Live config snapshot. Reconfigure() replaces it for subsequently created
    // sessions/services (existing ones keep their config).
    virtual const Config& config() const = 0;
    virtual bool Reconfigure(const Config& config, std::string* out_error = nullptr) = 0;

    // ---- High-level ----
    virtual std::unique_ptr<VoiceChatSession> CreateVoiceSession(
        SessionCallbacks callbacks) = 0;

    // Built-in summarizing memory plugin, backed by this client's LLM and the
    // platform KV store. Attach to a session via VoiceChatSession::SetMemory.
    virtual std::unique_ptr<ConversationMemory> CreateSummarizingMemory(
        const SummarizingMemoryOptions& options) = 0;

    // ---- Low-level services (advanced; the session uses these internally) ----
    virtual std::unique_ptr<LlmService> CreateLlmService(ErrorCallback on_error) = 0;
    virtual std::unique_ptr<AsrService> CreateAsrService(
        ErrorCallback on_error,
        AsrService::SentenceCallback on_sentence = nullptr) = 0;
    virtual std::unique_ptr<TtsService> CreateTtsService(
        ErrorCallback on_error,
        std::function<void(std::unique_ptr<AudioChunk>)> on_audio) = 0;
    virtual std::unique_ptr<VisionService> CreateVisionService(ErrorCallback on_error) = 0;
};

}  // namespace infini_ai

#endif  // INFINI_AI_CLIENT_H
