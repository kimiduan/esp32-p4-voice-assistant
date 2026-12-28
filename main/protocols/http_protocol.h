#ifndef HTTP_PROTOCOL_H
#define HTTP_PROTOCOL_H

#include "protocol.h"

#include <infini_ai/infini_ai.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

// Thin adapter between the XiaoZhi Protocol interface and the Infini-AI SDK.
//
// The conversation engine (ASR -> tools -> LLM -> TTS, workers, cancellation,
// history, memory) lives entirely in infini_ai::VoiceChatSession. This class
// only:
//   - builds the SDK Platform (board transports + NVS) and Config,
//   - maps Protocol calls onto session calls,
//   - translates typed session events into XiaoZhi JSON for the Application,
//   - keeps XiaoZhi-specific policy: listening modes, mic gating during TTS,
//     wake-word pre-buffering, and the local "clear memory" voice command.
class HttpProtocol : public Protocol {
public:
    enum class ProbeFailure {
        kNone,
        kConfig,
        kConnection,
    };

    HttpProtocol();
    ~HttpProtocol();

    static bool ProbeServer(int timeout_ms, std::string& error_message, ProbeFailure* failure = nullptr);

    bool Start() override;
    bool OpenAudioChannel() override;
    void CloseAudioChannel(bool send_goodbye = true) override;
    bool IsAudioChannelOpened() const override;
    bool IsTtsPlaybackActive() const override;
    bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) override;
    ListeningMode GetPreferredListeningMode(ListeningMode mode) const override;
    bool RequestLlmReply(const std::string& text) override;
    void SendWakeWordDetected(const std::string& wake_word) override;
    void SendStartListening(ListeningMode mode) override;
    void SendStopListening() override;
    void SendFinishAsrTask() override;
    void SendAbortSpeaking(AbortReason reason) override;
    void SendMcpMessage(const std::string& message) override;

private:
    bool SendText(const std::string& text) override;
    void OnTtsStartCallback(std::function<void(const std::string&)> callback) override;

    // Builds the SDK platform from the board + NVS settings.
    static infini_ai::Platform BuildPlatform();
    // Builds/refreshes the SDK client and a fresh session from current config.
    bool BuildSession(std::string& error_message);
    // Silences the current session at once and frees it in the background.
    void ReleaseSession();

    // Session event -> XiaoZhi JSON helpers.
    void EmitJson(cJSON* root);
    void EmitText(const char* type, const char* text);
    void EmitTts(const char* state, const char* text = nullptr);
    void EmitLlmEmotion(const char* emotion);

    // The local "clear memory" command (host policy, Chinese keywords).
    bool TryHandleClearMemoryCommand(const std::string& user_text);

    // Lets a session deliver events only while it is the current one. Events come
    // from worker and network tasks that can outlive the conversation.
    struct EventGate {
        std::mutex mutex;
        bool open = true;
    };
    std::shared_ptr<EventGate> event_gate_;

    std::unique_ptr<infini_ai::Client> client_;
    std::unique_ptr<infini_ai::VoiceChatSession> session_;
    std::unique_ptr<infini_ai::ConversationMemory> memory_;  // owned until handed to session

    mutable std::mutex mutex_;
    std::string system_prompt_;
    std::function<void(const std::string&)> on_tts_start_callback_;

    std::atomic<bool> channel_opened_{false};
    std::atomic<bool> tts_playback_active_{false};
    std::atomic<bool> recording_{false};
    std::atomic<ListeningMode> pending_listening_mode_{kListeningModeManualStop};
    std::string last_wake_word_;
};

#endif  // HTTP_PROTOCOL_H
