#include "infini_ai/client.h"

#include "internal/connect_ids.h"
#include "memory/summarizing_memory.h"
#include "providers/aliyun/asr_paraformer.h"
#include "providers/aliyun/tts_cosyvoice.h"
#include "providers/infiniai/llm_infiniai.h"
#include "providers/infiniai/vision_infiniai.h"
#include "session/voice_chat_session_impl.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <utility>

namespace infini_ai {
namespace {

class ClientImpl : public Client {
public:
    ClientImpl(const Platform& platform, const Config& config)
        : platform_(platform), config_(config) {}

    bool Probe(int timeout_ms, Error& out_error) override {
        Config probe_config = config();
        probe_config.llm.timeout_ms = std::min(probe_config.llm.timeout_ms, timeout_ms);

        Error captured;
        bool have_error = false;
        auto llm = std::make_unique<providers::LlmInfiniAi>(
            platform_, probe_config.llm,
            [&captured, &have_error](const Error& e) { captured = e; have_error = true; },
            nullptr, internal::kLlmGreeting);

        CancellationToken cancel;
        if (llm->Probe(cancel)) {
            return true;
        }
        out_error = have_error ? captured
                               : Error{"infiniai", "llm.probe", "probe failed", 0, false};
        return false;
    }

    const Config& config() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return config_;
    }

    bool Reconfigure(const Config& config, std::string* out_error) override {
        std::string error = Validate(config);
        if (!error.empty()) {
            if (out_error != nullptr) {
                *out_error = error;
            }
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        config_ = config;
        return true;
    }

    std::unique_ptr<VoiceChatSession> CreateVoiceSession(SessionCallbacks callbacks) override {
        session::ServiceFactories factories;
        factories.make_llm =
            [this](std::function<void(const Error&)> on_error,
                   std::function<void(const std::string&)> on_delta) {
                return std::make_unique<providers::LlmInfiniAi>(
                    platform_, config().llm, std::move(on_error), std::move(on_delta),
                    internal::kLlmStreaming);
            };
        factories.make_asr =
            [this](std::function<void(const Error&)> on_error,
                   AsrService::SentenceCallback on_sentence) {
                return std::make_unique<providers::AsrAliyunParaformer>(
                    platform_, config().asr, std::move(on_error), std::move(on_sentence),
                    internal::kAsr);
            };
        factories.make_tts =
            [this](std::function<void(const Error&)> on_error,
                   std::function<void(std::unique_ptr<AudioChunk>)> on_audio,
                   std::function<void(const std::string&)> on_start,
                   std::function<void()> on_finish) {
                return std::make_unique<providers::TtsAliyunCosyvoice>(
                    platform_, config().tts, std::move(on_error), std::move(on_audio),
                    std::move(on_start), std::move(on_finish), internal::kTts);
            };
        factories.make_vision =
            [this](std::function<void(const Error&)> on_error)
                -> std::unique_ptr<VisionService> {
                if (!config().vision.IsConfigured()) {
                    return nullptr;
                }
                return std::make_unique<providers::VisionInfiniAi>(
                    platform_, config().vision, std::move(on_error), internal::kVision);
            };
        factories.get_config = [this]() { return config(); };

        auto impl = std::make_unique<session::VoiceChatSessionImpl>(std::move(factories));
        impl->SetCallbacks(std::move(callbacks));
        return impl;
    }

    std::unique_ptr<ConversationMemory> CreateSummarizingMemory(
        const SummarizingMemoryOptions& options) override {
        auto summarizer = std::make_unique<providers::LlmInfiniAi>(
            platform_, config().llm, nullptr, nullptr, internal::kLlmMemory);
        return std::make_unique<memory::SummarizingMemory>(
            platform_, std::move(summarizer), options);
    }

    std::unique_ptr<LlmService> CreateLlmService(ErrorCallback on_error) override {
        return std::make_unique<providers::LlmInfiniAi>(
            platform_, config().llm, std::move(on_error), nullptr, internal::kLlmStreaming);
    }

    std::unique_ptr<AsrService> CreateAsrService(
        ErrorCallback on_error, AsrService::SentenceCallback on_sentence) override {
        return std::make_unique<providers::AsrAliyunParaformer>(
            platform_, config().asr, std::move(on_error), std::move(on_sentence), internal::kAsr);
    }

    std::unique_ptr<TtsService> CreateTtsService(
        ErrorCallback on_error,
        std::function<void(std::unique_ptr<AudioChunk>)> on_audio) override {
        // Streaming start/finish callbacks are wired by the session (milestone C);
        // the low-level factory exposes only error + audio.
        return std::make_unique<providers::TtsAliyunCosyvoice>(
            platform_, config().tts, std::move(on_error), std::move(on_audio),
            nullptr, nullptr, internal::kTts);
    }

    std::unique_ptr<VisionService> CreateVisionService(ErrorCallback on_error) override {
        return std::make_unique<providers::VisionInfiniAi>(
            platform_, config().vision, std::move(on_error), internal::kVision);
    }

    // Provider services hold `const Platform&` / config snapshots tied to this
    // client; the client must outlive everything it creates.
    const Platform& platform_ref() const { return platform_; }

private:
    mutable std::mutex mutex_;
    Platform platform_;
    Config config_;
};

}  // namespace

std::unique_ptr<Client> Client::Create(
    const Platform& platform, const Config& config, std::string* out_error) {
    if (!platform.IsValid()) {
        if (out_error != nullptr) {
            *out_error = "platform is incomplete";
        }
        return nullptr;
    }
    std::string error = Validate(config);
    if (!error.empty()) {
        if (out_error != nullptr) {
            *out_error = error;
        }
        return nullptr;
    }
    return std::make_unique<ClientImpl>(platform, config);
}

}  // namespace infini_ai
