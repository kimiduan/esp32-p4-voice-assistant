#ifndef INFINI_AI_SESSION_VOICE_CHAT_SESSION_IMPL_H
#define INFINI_AI_SESSION_VOICE_CHAT_SESSION_IMPL_H

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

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
namespace session {

// Factory hooks the Client provides so the session can build provider services
// on demand without depending on the concrete Client type. Each returns a fresh
// service bound to the client's platform/config.
struct ServiceFactories {
    // LLM for the main per-turn chat (streaming deltas surface via on_delta).
    std::function<std::unique_ptr<LlmService>(
        std::function<void(const Error&)> on_error,
        std::function<void(const std::string& accumulated_text)> on_delta)> make_llm;
    // ASR bound to a streaming-sentence callback.
    std::function<std::unique_ptr<AsrService>(
        std::function<void(const Error&)> on_error,
        AsrService::SentenceCallback on_sentence)> make_asr;
    // TTS bound to audio + streaming start/finish callbacks.
    std::function<std::unique_ptr<TtsService>(
        std::function<void(const Error&)> on_error,
        std::function<void(std::unique_ptr<AudioChunk>)> on_audio,
        std::function<void(const std::string&)> on_start,
        std::function<void()> on_finish)> make_tts;
    // Vision for tool calls (may be unset if vision unconfigured).
    std::function<std::unique_ptr<VisionService>(
        std::function<void(const Error&)> on_error)> make_vision;
    // Snapshot of the current config.
    std::function<Config()> get_config;
};

// Concrete VoiceChatSession. Owns three worker tasks (ASR/LLM/TTS), a one-slot
// request mailbox per stage, a single per-turn CancellationToken, conversation
// history, the optional memory plugin, and registered tools. Surfaces progress
// only through SessionCallbacks (no wire formats).
class VoiceChatSessionImpl : public VoiceChatSession {
public:
    explicit VoiceChatSessionImpl(ServiceFactories factories);
    // Blocks until both workers have returned, which can take as long as the
    // network request they are in. Destroy sessions from a background task.
    ~VoiceChatSessionImpl() override;

    void SetCallbacks(SessionCallbacks callbacks) override;
    void RegisterTool(Tool tool) override;
    void SetSystemPrompt(const std::string& system_prompt) override;
    void SetMemory(std::unique_ptr<ConversationMemory> memory) override;

    bool Open(const std::string& greeting_user_message = "") override;
    void Close() override;
    bool IsOpen() const override;

    void StartListening(ListeningMode mode) override;
    void PushAudio(const std::vector<uint8_t>& opus_packet) override;
    void StopListening() override;

    bool SubmitUserText(const std::string& text) override;

    void AbortReply() override;
    bool IsSpeaking() const override;
    void ClearMemory() override;

private:
    // A queued LLM request: produce an assistant reply for `user_text`.
    struct LlmRequest {
        std::string user_text;
        CancellationToken cancel;
        std::vector<ChatMessage> history;
        std::string memory_context;
        bool speak_reply = true;       // synthesize the reply to audio
        bool use_streaming_tts = true;  // streaming vs buffered TTS
    };

    // A queued TTS request: speak `text`.
    struct TtsRequest {
        std::string text;
        CancellationToken cancel;
        bool use_streaming_tts = true;
        bool emit_done_on_finish = false;  // emit kIdle after buffered synth
    };

    // ---- workers ----
    bool EnsureWorkers();
    void LlmWorkerLoop();
    void TtsWorkerLoop();
    void QueueLlm(std::unique_ptr<LlmRequest> request);
    void QueueTts(std::unique_ptr<TtsRequest> request);
    void ExecuteLlm(std::unique_ptr<LlmRequest> request);
    void ExecuteTts(std::unique_ptr<TtsRequest> request);

    // ---- turn lifecycle ----
    // A cancelled turn must not report anything anymore: whoever cancelled it has
    // already told the host that it is over, and a new turn may be running.
    void CancelCurrentTurn();
    bool BeginSpeaking(const CancellationToken& turn);
    void FinishTurn(const CancellationToken& turn);
    void FinishSpeakingTurn();

    // ---- turn helpers ----
    void BeginTurnFromUserText(const std::string& user_text, bool use_streaming_tts);
    bool GenerateReply(
        const Config& config,
        const CancellationToken& cancel,
        const std::vector<ChatMessage>& history,
        const std::string& memory_context,
        const std::string& user_text,
        std::string& out_reply);
    std::string DispatchTool(const CancellationToken& cancel, const ToolCall& call);
    std::vector<ToolDefinition> ToolDefinitions() const;
    // Returns the first tool whose intent_keywords match the user text, or null.
    const Tool* MatchIntentTool(const std::string& user_text) const;
    // Runs a follow-up LLM call that turns a tool observation into a reply.
    bool FollowUpWithToolResult(
        LlmService& llm,
        const CancellationToken& cancel,
        const std::vector<ChatMessage>& history,
        const std::string& system_prompt,
        const std::string& user_text,
        const std::string& tool_result,
        std::string& out_reply);

    // ---- conversation/state ----
    void AppendTurn(const std::string& user_text, const std::string& assistant_text);
    void EmitState(SessionState state);
    void EmitError(const Error& error);

    ServiceFactories factories_;
    SessionCallbacks callbacks_;
    std::string system_prompt_;
    std::unique_ptr<ConversationMemory> memory_;
    std::vector<Tool> tools_;

    // Makes "is this turn still current?" and the events that follow from the
    // answer one step. Lock order: turn_mutex_ before mutex_.
    std::mutex turn_mutex_;
    CancellationToken speaking_turn_;  // the turn being spoken (turn_mutex_)

    mutable std::mutex mutex_;
    std::vector<ChatMessage> history_;
    std::string memory_context_;       // injected into the system prompt
    CancellationToken current_turn_;   // cancels the in-flight turn
    bool current_turn_valid_ = false;
    std::string last_streaming_asr_text_;  // dedup: text that already started a turn

    std::unique_ptr<AsrService> asr_;  // streaming ASR session holder
    std::unique_ptr<TtsService> tts_;  // streaming TTS session holder

    std::atomic<bool> alive_{true};
    std::atomic<bool> open_{false};
    std::atomic<bool> speaking_{false};
    std::atomic<bool> listening_{false};
    std::atomic<bool> turn_in_flight_{false};  // a turn (LLM->TTS) is active
    std::atomic<ListeningMode> listening_mode_{ListeningMode::kAutoStop};

    bool llm_worker_started_ = false;
    bool tts_worker_started_ = false;
    std::atomic<int> workers_running_{0};  // decremented last thing by each worker
    SemaphoreHandle_t llm_signal_ = nullptr;
    SemaphoreHandle_t tts_signal_ = nullptr;
    std::unique_ptr<LlmRequest> pending_llm_;
    std::unique_ptr<TtsRequest> pending_tts_;
    std::vector<std::vector<uint8_t>> buffered_audio_;  // for buffered ASR path
};

}  // namespace session
}  // namespace infini_ai

#endif  // INFINI_AI_SESSION_VOICE_CHAT_SESSION_IMPL_H
