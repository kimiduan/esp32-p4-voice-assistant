#include "session/voice_chat_session_impl.h"

#include "internal/log_util.h"
#include "internal/text_util.h"

#include <esp_log.h>

#include <algorithm>
#include <utility>

#define TAG "INFINI_SESSION"

namespace infini_ai {
namespace session {
namespace {

using internal::LogSize;
using internal::TrimWhitespace;

constexpr size_t kMaxHistoryMessages = 12;

std::string BuildSystemPrompt(const std::string& base, const std::string& memory_context) {
    if (memory_context.empty()) {
        return base;
    }
    std::string prompt = base;
    if (!prompt.empty()) {
        prompt += "\n\n";
    }
    prompt += memory_context;
    return prompt;
}

}  // namespace

VoiceChatSessionImpl::VoiceChatSessionImpl(ServiceFactories factories)
    : factories_(std::move(factories)),
      llm_signal_(xSemaphoreCreateBinary()),
      tts_signal_(xSemaphoreCreateBinary()) {
}

VoiceChatSessionImpl::~VoiceChatSessionImpl() {
    alive_ = false;
    open_ = false;

    // Cancel any in-flight turn and tear down the streaming connections up front
    // so a worker blocked inside a provider call unwinds quickly (and its
    // WebSocket/HTTP socket is released) instead of running to its full timeout.
    CancelCurrentTurn();
    if (asr_ != nullptr) {
        asr_->StopStreaming();
    }
    if (tts_ != nullptr) {
        tts_->StopStreaming();
    }

    if (llm_signal_ != nullptr) {
        xSemaphoreGive(llm_signal_);
    }
    if (tts_signal_ != nullptr) {
        xSemaphoreGive(tts_signal_);
    }
    // The workers use this object, so there is no safe way to give up waiting: a
    // worker can be inside a network request that only ends with its timeout.
    for (int i = 1; workers_running_ > 0; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
        if (i % 500 == 0) {
            ESP_LOGW(TAG, "Still waiting for %d worker(s) to finish", workers_running_.load());
        }
    }
    if (llm_signal_ != nullptr) {
        vSemaphoreDelete(llm_signal_);
    }
    if (tts_signal_ != nullptr) {
        vSemaphoreDelete(tts_signal_);
    }
}

void VoiceChatSessionImpl::SetCallbacks(SessionCallbacks callbacks) {
    callbacks_ = std::move(callbacks);
}

void VoiceChatSessionImpl::RegisterTool(Tool tool) {
    tools_.push_back(std::move(tool));
}

void VoiceChatSessionImpl::SetSystemPrompt(const std::string& system_prompt) {
    system_prompt_ = system_prompt;
}

void VoiceChatSessionImpl::SetMemory(std::unique_ptr<ConversationMemory> memory) {
    memory_ = std::move(memory);
}

bool VoiceChatSessionImpl::IsOpen() const {
    return open_.load();
}

bool VoiceChatSessionImpl::IsSpeaking() const {
    return speaking_.load();
}

bool VoiceChatSessionImpl::EnsureWorkers() {
    if (llm_signal_ == nullptr || tts_signal_ == nullptr) {
        EmitError(Error{"session", "worker", "Failed to create worker signals", 0, false});
        return false;
    }
    if (!llm_worker_started_) {
        ++workers_running_;
        llm_worker_started_ =
            xTaskCreate([](void* arg) { static_cast<VoiceChatSessionImpl*>(arg)->LlmWorkerLoop(); },
                        "infini_llm", 1024 * 10, this, 5, nullptr) == pdPASS;
        if (!llm_worker_started_) {
            --workers_running_;
            EmitError(Error{"session", "worker", "Failed to create LLM worker", 0, false});
            return false;
        }
    }
    if (!tts_worker_started_) {
        ++workers_running_;
        tts_worker_started_ =
            xTaskCreate([](void* arg) { static_cast<VoiceChatSessionImpl*>(arg)->TtsWorkerLoop(); },
                        "infini_tts", 1024 * 10, this, 4, nullptr) == pdPASS;
        if (!tts_worker_started_) {
            --workers_running_;
            EmitError(Error{"session", "worker", "Failed to create TTS worker", 0, false});
            return false;
        }
    }
    return true;
}

bool VoiceChatSessionImpl::Open(const std::string& greeting_user_message) {
    if (!factories_.make_llm || !factories_.make_asr || !factories_.make_tts ||
        !factories_.get_config) {
        EmitError(Error{"session", "open", "Service factories not configured", 0, false});
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        history_.clear();
        memory_context_.clear();
        buffered_audio_.clear();
    }

    // Build the streaming ASR/TTS service holders for this session.
    // A final ASR sentence both surfaces the text and starts the turn (this is
    // what drives auto-stop turn-taking). An in-flight guard prevents a second
    // sentence from starting a duplicate turn while one is already running.
    asr_ = factories_.make_asr(
        [this](const Error& e) { EmitError(e); },
        [this](const std::string& text) {
            if (text.empty() || !open_) {
                return;
            }
            if (callbacks_.on_asr_text) {
                callbacks_.on_asr_text(text);
            }
            if (turn_in_flight_.exchange(true)) {
                ESP_LOGW(TAG, "ASR sentence ignored: a turn is already in flight");
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                last_streaming_asr_text_ = text;
            }
            BeginTurnFromUserText(text, /*use_streaming_tts=*/true);
        });
    tts_ = factories_.make_tts(
        [this](const Error& e) { EmitError(e); },
        [this](std::unique_ptr<AudioChunk> chunk) {
            if (callbacks_.on_audio_chunk && chunk != nullptr) {
                callbacks_.on_audio_chunk(std::move(chunk));
            }
        },
        [](const std::string& /*text*/) {
            // TTS streaming-start signal. The assistant sentence is already
            // surfaced by ExecuteLlm()/the greeting path, so we do NOT re-emit
            // on_assistant_sentence here (that caused the reply to display twice).
        },
        [this]() {
            // Streaming TTS finished.
            FinishSpeakingTurn();
        });

    if (!EnsureWorkers()) {
        return false;
    }

    const Config config = factories_.get_config();

    // Load long-term memory context (if a plugin is attached).
    if (memory_ != nullptr) {
        CancellationToken load_cancel;
        std::string context = memory_->Load(load_cancel);
        std::lock_guard<std::mutex> lock(mutex_);
        memory_context_ = context;
    }

    open_ = true;

    // Optional greeting turn: ask the LLM for an opener and speak it.
    if (!greeting_user_message.empty()) {
        std::string memory_context;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            memory_context = memory_context_;
        }
        auto greeting_llm = factories_.make_llm([this](const Error& e) { EmitError(e); }, nullptr);
        std::vector<ChatMessage> messages;
        messages.push_back({"user", greeting_user_message});
        std::string reply;
        CancellationToken greeting_cancel;
        {
            // Register it like any other turn so that it can be interrupted.
            std::lock_guard<std::mutex> lock(mutex_);
            current_turn_ = greeting_cancel;
            current_turn_valid_ = true;
        }
        if (greeting_llm != nullptr &&
            greeting_llm->Chat(greeting_cancel, messages,
                               BuildSystemPrompt(system_prompt_, memory_context), reply)) {
            reply = TrimWhitespace(reply);
            if (!reply.empty()) {
                ESP_LOGI(TAG, "greeting reply len=%u", LogSize(reply));
                if (callbacks_.on_assistant_sentence) {
                    callbacks_.on_assistant_sentence(reply);
                }
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    history_.push_back({"assistant", reply});
                }
                auto tts_request = std::make_unique<TtsRequest>();
                tts_request->text = reply;
                tts_request->cancel = greeting_cancel;
                tts_request->use_streaming_tts = true;
                QueueTts(std::move(tts_request));
            }
        }
    }

    return true;
}

void VoiceChatSessionImpl::Close() {
    if (!open_.exchange(false)) {
        return;
    }

    CancelCurrentTurn();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        history_.clear();
        memory_context_.clear();
        buffered_audio_.clear();
        pending_llm_.reset();
        pending_tts_.reset();
    }

    listening_ = false;
    speaking_ = false;

    if (asr_ != nullptr) {
        asr_->StopStreaming();
    }
    if (tts_ != nullptr) {
        tts_->StopStreaming();
    }

    // Final memory flush. This is a network request, so it comes after the
    // streams have been stopped: nothing is heard or spoken in the meantime.
    if (memory_ != nullptr) {
        CancellationToken flush_cancel;
        memory_->Flush(flush_cancel);
    }

    EmitState(SessionState::kIdle);
}

// ---- Listening / capture --------------------------------------------------

void VoiceChatSessionImpl::StartListening(ListeningMode mode) {
    if (!open_) {
        return;
    }
    listening_mode_ = mode;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        buffered_audio_.clear();
        last_streaming_asr_text_.clear();
    }

    const Config config = factories_.get_config();
    // Prefer streaming ASR if the provider supports it; otherwise buffer.
    if (asr_ != nullptr && asr_->SupportsStreaming()) {
        if (!asr_->StartStreaming()) {
            ESP_LOGW(TAG, "StartListening: streaming ASR unavailable, buffering");
        }
    }

    listening_ = true;
    EmitState(SessionState::kListening);
}

void VoiceChatSessionImpl::PushAudio(const std::vector<uint8_t>& opus_packet) {
    if (!listening_ || opus_packet.empty()) {
        return;
    }
    if (asr_ != nullptr && asr_->HasActiveStream()) {
        asr_->SendAudio(opus_packet);
        return;
    }
    // Buffered path: accumulate for a one-shot transcription on StopListening.
    std::lock_guard<std::mutex> lock(mutex_);
    buffered_audio_.push_back(opus_packet);
}

void VoiceChatSessionImpl::StopListening() {
    if (!open_) {
        return;
    }
    listening_ = false;

    if (asr_ != nullptr && asr_->HasActiveStream()) {
        // Streaming path: a final ASR sentence may have already started the turn
        // (via the sentence callback). Finalize the stream to flush the tail; if
        // that tail is new text and no turn is in flight, start the turn here.
        std::string transcript;
        if (!asr_->FinishStreaming(transcript) || transcript.empty()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (transcript == last_streaming_asr_text_) {
                last_streaming_asr_text_.clear();
                return;  // already handled by the sentence callback
            }
        }
        if (turn_in_flight_.exchange(true)) {
            return;  // a turn is already running; drop this tail
        }
        if (callbacks_.on_asr_text) {
            callbacks_.on_asr_text(transcript);
        }
        BeginTurnFromUserText(transcript, /*use_streaming_tts=*/true);
        return;
    }

    // Buffered path: transcribe what we captured, then start a turn.
    std::vector<std::vector<uint8_t>> audio;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        audio.swap(buffered_audio_);
    }
    if (audio.empty()) {
        EmitState(SessionState::kIdle);
        return;
    }

    EmitState(SessionState::kThinking);
    CancellationToken cancel;
    std::string transcript;
    if (asr_ == nullptr || !asr_->Transcribe(cancel, audio, transcript) || transcript.empty()) {
        EmitState(SessionState::kIdle);
        return;
    }
    if (callbacks_.on_asr_text) {
        callbacks_.on_asr_text(transcript);
    }
    BeginTurnFromUserText(transcript, /*use_streaming_tts=*/false);
}

bool VoiceChatSessionImpl::SubmitUserText(const std::string& text) {
    if (!open_ || text.empty()) {
        return false;
    }
    listening_ = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        buffered_audio_.clear();
    }
    BeginTurnFromUserText(text, /*use_streaming_tts=*/true);
    return true;
}

void VoiceChatSessionImpl::ClearMemory() {
    // Also drop in-session history so the cleared state is immediate.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        history_.clear();
        memory_context_.clear();
    }
    if (memory_ != nullptr) {
        memory_->Clear();
    }
}

void VoiceChatSessionImpl::AbortReply() {
    CancelCurrentTurn();
    speaking_ = false;
    if (tts_ != nullptr) {
        tts_->StopStreaming();
    }
    EmitState(SessionState::kIdle);
}

// ---- Turn lifecycle -------------------------------------------------------

void VoiceChatSessionImpl::CancelCurrentTurn() {
    std::lock_guard<std::mutex> turn_lock(turn_mutex_);
    std::lock_guard<std::mutex> lock(mutex_);
    if (current_turn_valid_) {
        current_turn_.Cancel();
        current_turn_valid_ = false;
    }
}

bool VoiceChatSessionImpl::BeginSpeaking(const CancellationToken& turn) {
    std::lock_guard<std::mutex> turn_lock(turn_mutex_);
    if (turn.IsCancelled() || !open_) {
        return false;
    }
    speaking_turn_ = turn;
    speaking_ = true;
    EmitState(SessionState::kSpeaking);
    return true;
}

void VoiceChatSessionImpl::FinishTurn(const CancellationToken& turn) {
    std::lock_guard<std::mutex> turn_lock(turn_mutex_);
    if (turn.IsCancelled()) {
        return;
    }
    speaking_ = false;
    EmitState(SessionState::kIdle);
}

void VoiceChatSessionImpl::FinishSpeakingTurn() {
    CancellationToken turn;
    {
        std::lock_guard<std::mutex> turn_lock(turn_mutex_);
        turn = speaking_turn_;
    }
    FinishTurn(turn);
}

// ---- Turn orchestration ---------------------------------------------------

void VoiceChatSessionImpl::BeginTurnFromUserText(const std::string& user_text, bool use_streaming_tts) {
    turn_in_flight_ = true;  // single authority; guards against overlapping turns
    auto request = std::make_unique<LlmRequest>();
    request->user_text = user_text;
    request->cancel = CancellationToken();
    request->speak_reply = true;
    request->use_streaming_tts = use_streaming_tts;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // New turn cancels any in-flight turn, which stays silent from now on.
        if (current_turn_valid_) {
            current_turn_.Cancel();
        }
        current_turn_ = request->cancel;
        current_turn_valid_ = true;
        request->history = history_;
        request->memory_context = memory_context_;
    }
    EmitState(SessionState::kThinking);
    QueueLlm(std::move(request));
}

void VoiceChatSessionImpl::QueueLlm(std::unique_ptr<LlmRequest> request) {
    if (request == nullptr || !llm_worker_started_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_llm_ = std::move(request);
    }
    xSemaphoreGive(llm_signal_);
}

void VoiceChatSessionImpl::QueueTts(std::unique_ptr<TtsRequest> request) {
    if (request == nullptr || !tts_worker_started_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_tts_ = std::move(request);
    }
    xSemaphoreGive(tts_signal_);
}

void VoiceChatSessionImpl::LlmWorkerLoop() {
    while (alive_) {
        xSemaphoreTake(llm_signal_, portMAX_DELAY);
        if (!alive_) {
            break;
        }
        std::unique_ptr<LlmRequest> request;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            request = std::move(pending_llm_);
        }
        if (request != nullptr) {
            ExecuteLlm(std::move(request));
        }
    }
    --workers_running_;  // the session may be gone right after this
    vTaskDelete(nullptr);
}

void VoiceChatSessionImpl::TtsWorkerLoop() {
    while (alive_) {
        xSemaphoreTake(tts_signal_, portMAX_DELAY);
        if (!alive_) {
            break;
        }
        std::unique_ptr<TtsRequest> request;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            request = std::move(pending_tts_);
        }
        if (request != nullptr) {
            ExecuteTts(std::move(request));
        }
    }
    --workers_running_;  // the session may be gone right after this
    vTaskDelete(nullptr);
}

void VoiceChatSessionImpl::ExecuteLlm(std::unique_ptr<LlmRequest> request) {
    if (request == nullptr) {
        return;
    }
    if (request->cancel.IsCancelled() || !open_) {
        return;
    }

    const Config config = factories_.get_config();
    std::string reply;
    if (!GenerateReply(config, request->cancel, request->history, request->memory_context,
                       request->user_text, reply) ||
        reply.empty()) {
        FinishTurn(request->cancel);
        return;
    }

    {
        std::lock_guard<std::mutex> turn_lock(turn_mutex_);
        if (request->cancel.IsCancelled() || !open_) {
            return;
        }
        // Record the turn and emit the assistant sentence + a neutral emotion
        // (matching the original always-neutral behavior).
        AppendTurn(request->user_text, reply);
        if (callbacks_.on_emotion) {
            callbacks_.on_emotion("neutral");
        }
        if (callbacks_.on_assistant_sentence) {
            callbacks_.on_assistant_sentence(reply);
        }
    }

    // Notify the memory plugin of the completed turn.
    if (memory_ != nullptr) {
        std::vector<ChatMessage> history;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            history = history_;
        }
        memory_->OnTurnCompleted(request->cancel, history);
        // Memory may have refreshed the persisted summary; reload context lazily
        // on next Open. (We avoid re-injecting mid-session to keep prompts stable.)
    }

    if (!request->speak_reply) {
        FinishTurn(request->cancel);
        return;
    }

    auto tts_request = std::make_unique<TtsRequest>();
    tts_request->text = std::move(reply);
    tts_request->cancel = request->cancel;
    tts_request->use_streaming_tts = request->use_streaming_tts;
    tts_request->emit_done_on_finish = !request->use_streaming_tts;
    QueueTts(std::move(tts_request));
}

void VoiceChatSessionImpl::ExecuteTts(std::unique_ptr<TtsRequest> request) {
    if (request == nullptr) {
        return;
    }
    if (request->text.empty() || tts_ == nullptr) {
        FinishTurn(request->cancel);
        return;
    }
    if (!BeginSpeaking(request->cancel)) {
        return;
    }

    if (request->use_streaming_tts && tts_->SupportsStreaming()) {
        const bool streaming = tts_->SendText(request->text);
        if (request->cancel.IsCancelled()) {
            // Interrupted while connecting: the interruption may have come before
            // there was a stream to stop.
            tts_->StopStreaming();
            return;
        }
        if (streaming) {
            // Streaming finish callback will clear speaking_ and emit kIdle.
            return;
        }
        ESP_LOGW(TAG, "ExecuteTts: streaming unavailable, falling back to buffered synth");
    }

    const bool synthesized = tts_->Synthesize(request->cancel, request->text);
    if (!synthesized) {
        ESP_LOGW(TAG, "ExecuteTts: buffered TTS synth failed");
    }
    FinishTurn(request->cancel);
}

bool VoiceChatSessionImpl::GenerateReply(
    const Config& config,
    const CancellationToken& cancel,
    const std::vector<ChatMessage>& history,
    const std::string& memory_context,
    const std::string& user_text,
    std::string& out_reply) {
    out_reply.clear();
    if (cancel.IsCancelled()) {
        return false;
    }

    std::vector<ChatMessage> messages = history;
    if (!user_text.empty()) {
        messages.push_back({"user", user_text});
    }
    const std::string system_prompt = BuildSystemPrompt(system_prompt_, memory_context);

    auto llm = factories_.make_llm(
        [this, cancel](const Error& e) {
            if (!cancel.IsCancelled()) {
                EmitError(e);
            }
        },
        nullptr);
    if (llm == nullptr) {
        return false;
    }

    const auto tools = ToolDefinitions();

    // Intent shortcut: if the user text matches a tool's host-provided keywords,
    // run that tool directly rather than relying on the model to emit a tool
    // call (small models often "talk about" the action instead of taking it).
    {
        const Tool* intent_tool = MatchIntentTool(user_text);
        if (intent_tool != nullptr) {
            ESP_LOGI(TAG, "GenerateReply: intent -> tool '%s'",
                     intent_tool->definition.name.c_str());
            ToolCall direct_call;
            direct_call.name = intent_tool->definition.name;
            std::string tool_result =
                intent_tool->execute ? intent_tool->execute(cancel, direct_call) : "";
            if (cancel.IsCancelled()) {
                return false;
            }
            if (!tool_result.empty()) {
                return FollowUpWithToolResult(*llm, cancel, history, system_prompt, user_text,
                                              tool_result, out_reply);
            }
            // Tool produced nothing useful; fall through to the normal LLM path.
        }
    }

    if (tools.empty()) {
        // Simple path: plain streaming chat.
        return llm->Chat(cancel, messages, system_prompt, out_reply) &&
               !(out_reply = TrimWhitespace(out_reply)).empty();
    }

    // Tool path: first ask with tools, dispatch any tool call, then a follow-up.
    ChatResult result;
    if (!llm->ChatWithTools(cancel, messages, system_prompt, tools, result)) {
        return false;
    }
    if (cancel.IsCancelled()) {
        return false;
    }

    if (result.tool_calls.empty()) {
        out_reply = TrimWhitespace(result.assistant_text);
        return !out_reply.empty();
    }

    // Execute the first supported tool call.
    std::string tool_result;
    for (const auto& call : result.tool_calls) {
        tool_result = DispatchTool(cancel, call);
        if (!tool_result.empty()) {
            break;
        }
    }
    if (cancel.IsCancelled()) {
        return false;
    }
    if (tool_result.empty()) {
        // No usable tool result; fall back to any direct text.
        out_reply = TrimWhitespace(result.assistant_text);
        return !out_reply.empty();
    }

    return FollowUpWithToolResult(*llm, cancel, history, system_prompt, user_text,
                                  tool_result, out_reply);
}

const Tool* VoiceChatSessionImpl::MatchIntentTool(const std::string& user_text) const {
    if (user_text.empty()) {
        return nullptr;
    }
    for (const auto& tool : tools_) {
        for (const auto& keyword : tool.intent_keywords) {
            if (!keyword.empty() && user_text.find(keyword) != std::string::npos) {
                return &tool;
            }
        }
    }
    return nullptr;
}

bool VoiceChatSessionImpl::FollowUpWithToolResult(
    LlmService& llm,
    const CancellationToken& cancel,
    const std::vector<ChatMessage>& history,
    const std::string& system_prompt,
    const std::string& user_text,
    const std::string& tool_result,
    std::string& out_reply) {
    // Feed the tool observation back to the model for a natural-language answer.
    std::vector<ChatMessage> followup = history;
    std::string followup_user = user_text;
    followup_user += "\n\n[工具结果]\n";
    followup_user += tool_result;
    followup.push_back({"user", followup_user});

    if (!llm.Chat(cancel, followup, system_prompt, out_reply)) {
        return false;
    }
    out_reply = TrimWhitespace(out_reply);
    return !out_reply.empty();
}

std::string VoiceChatSessionImpl::DispatchTool(const CancellationToken& cancel, const ToolCall& call) {
    for (const auto& tool : tools_) {
        if (tool.definition.name == call.name && tool.execute) {
            return tool.execute(cancel, call);
        }
    }
    ESP_LOGW(TAG, "DispatchTool: no handler for tool '%s'", call.name.c_str());
    return "";
}

std::vector<ToolDefinition> VoiceChatSessionImpl::ToolDefinitions() const {
    std::vector<ToolDefinition> defs;
    defs.reserve(tools_.size());
    for (const auto& tool : tools_) {
        defs.push_back(tool.definition);
    }
    return defs;
}

void VoiceChatSessionImpl::AppendTurn(const std::string& user_text, const std::string& assistant_text) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!user_text.empty()) {
        history_.push_back({"user", user_text});
    }
    if (!assistant_text.empty()) {
        history_.push_back({"assistant", assistant_text});
    }
    if (history_.size() > kMaxHistoryMessages) {
        const size_t remove = history_.size() - kMaxHistoryMessages;
        history_.erase(history_.begin(), history_.begin() + static_cast<std::ptrdiff_t>(remove));
    }
}

void VoiceChatSessionImpl::EmitState(SessionState state) {
    // kIdle is the universal "turn over / not busy" signal: clear the in-flight
    // guard so the next ASR sentence can start a fresh turn.
    if (state == SessionState::kIdle) {
        turn_in_flight_ = false;
    }
    if (callbacks_.on_state_changed) {
        callbacks_.on_state_changed(state);
    }
}

void VoiceChatSessionImpl::EmitError(const Error& error) {
    if (callbacks_.on_error) {
        callbacks_.on_error(error);
    }
}

}  // namespace session
}  // namespace infini_ai
