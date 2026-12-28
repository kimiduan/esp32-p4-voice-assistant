#ifndef INFINI_AI_VOICE_SESSION_H
#define INFINI_AI_VOICE_SESSION_H

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "infini_ai/config.h"
#include "infini_ai/memory.h"
#include "infini_ai/types.h"

namespace infini_ai {

// ---- Events -----------------------------------------------------------------

// Lifecycle state of a voice turn. The host maps these onto its own UI/protocol;
// the SDK never emits a foreign wire format, only these typed events.
enum class SessionState {
    kIdle,        // not listening, not speaking
    kListening,   // capturing user audio for ASR
    kThinking,    // ASR done, LLM in flight
    kSpeaking,    // TTS audio is being produced/played
};

// Typed callbacks the host installs once. All fire on SDK worker threads; the
// host is responsible for marshalling to its own task if needed. Any callback
// may be left unset.
struct SessionCallbacks {
    // Recognized user speech (streaming partials and/or the final transcript).
    std::function<void(const std::string& text)> on_asr_text;
    // A complete assistant sentence, before/as its audio is synthesized.
    std::function<void(const std::string& text)> on_assistant_sentence;
    // A chunk of synthesized speech to play.
    std::function<void(std::unique_ptr<AudioChunk> chunk)> on_audio_chunk;
    // An emotion label for the assistant's reply (e.g. "happy", "neutral").
    std::function<void(const std::string& emotion)> on_emotion;
    // Turn lifecycle transitions.
    std::function<void(SessionState state)> on_state_changed;
    // A structured error. The session aborts the current turn before reporting.
    std::function<void(const Error& error)> on_error;
};

// A host-provided tool the model may call mid-turn. The executor runs on a
// worker thread, may block on I/O, must honor `cancel`, and returns the textual
// observation fed back to the model. Returning empty aborts the tool path.
//
// `intent_keywords` is an optional reliability shortcut: if any keyword is found
// (as a substring) in the user's text, the session runs this tool directly for
// that turn instead of relying on the model to emit a tool call. This keeps
// small models from "talking about" an action instead of taking it. The host
// supplies the keywords (so any language stays in host config, not the SDK).
struct Tool {
    ToolDefinition definition;
    std::function<std::string(
        const CancellationToken& cancel,
        const ToolCall& call)> execute;
    std::vector<std::string> intent_keywords;
};

// ---- Session ----------------------------------------------------------------

// One voice conversation: drives ASR -> (tools) -> LLM -> TTS, owns the worker
// threads and request queue, manages conversation history and optional memory.
// This is the engine that the HTTP protocol adapter wraps; it knows nothing
// about XiaoZhi wire formats, NVS, or board hardware.
//
// Long-term memory is an optional plugin (see memory.h). With no plugin the
// session keeps only in-turn history and forgets on Close().
//
// Threading: public methods are safe to call from the host's main task. A turn
// runs asynchronously across internal workers; results surface via callbacks.
// A newly started turn cancels any turn still in flight.
class VoiceChatSession {
public:
    virtual ~VoiceChatSession() = default;

    // ---- Setup (call before Open) ----
    virtual void SetCallbacks(SessionCallbacks callbacks) = 0;
    virtual void RegisterTool(Tool tool) = 0;
    virtual void SetSystemPrompt(const std::string& system_prompt) = 0;
    // Attach an optional long-term memory plugin. Pass nullptr (the default) for
    // a stateless session. Ownership transfers to the session.
    virtual void SetMemory(std::unique_ptr<ConversationMemory> memory) = 0;

    // ---- Lifecycle ----
    // Allocates workers, loads memory, runs the optional greeting turn. The
    // greeting (if non-empty) is sent to the LLM and spoken on open.
    virtual bool Open(const std::string& greeting_user_message = "") = 0;
    // Flushes memory, cancels in-flight work, tears down the turn. Idempotent.
    virtual void Close() = 0;
    virtual bool IsOpen() const = 0;

    // ---- Listening / capture ----
    virtual void StartListening(ListeningMode mode) = 0;
    // Feed one Opus packet captured from the mic. Ignored unless listening.
    virtual void PushAudio(const std::vector<uint8_t>& opus_packet) = 0;
    // End capture; triggers ASR -> LLM -> TTS for the captured audio.
    virtual void StopListening() = 0;

    // ---- Direct text turn (skips ASR), e.g. wake-word or typed input ----
    virtual bool SubmitUserText(const std::string& text) = 0;

    // ---- Barge-in ----
    // Cancel the in-flight reply and stop any TTS playback.
    virtual void AbortReply() = 0;

    virtual bool IsSpeaking() const = 0;

    // Wipe long-term memory now (no-op if no memory plugin is attached). For a
    // host that implements a "forget everything" voice command.
    virtual void ClearMemory() = 0;
};

}  // namespace infini_ai

#endif  // INFINI_AI_VOICE_SESSION_H
