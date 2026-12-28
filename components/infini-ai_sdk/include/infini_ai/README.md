# Infini-AI SDK — Public API

A transport- and storage-agnostic SDK for building a streaming **ASR → LLM → TTS**
voice assistant on ESP32-class devices. The host injects networking and storage;
the SDK owns the conversation engine.

> **Status:** this directory is the API contract (step 1 of the refactor). The
> `src/` implementation that backs these headers is being migrated from
> `http_request/` and the app-side `HttpProtocol`. Until that lands, these
> headers are the design surface under review, not yet wired into the build.

## Layering

```
Host (board, NVS, XiaoZhi protocol adapter)
        │  injects Platform + Config, installs typed callbacks
        ▼
infini_ai::Client ── CreateVoiceSession ─▶ VoiceChatSession   (the engine)
        │                                        │
        │ CreateLlmService / CreateAsrService /   │ drives, owns workers + queue
        │ CreateTtsService / CreateVisionService  ▼
        └──────────────────────────────▶ LlmService / AsrService / TtsService
                                                 │
                                          providers/aliyun, providers/openai
```

The host never sees a XiaoZhi wire format inside the SDK and the SDK never reads
NVS or touches a board: those concerns meet only in the host's thin adapter.

## Design rules

1. **Explicit injection, no globals.** `Platform` (HTTP/WebSocket factories + KV
   store) and `Config` are passed to `Client::Create`. Multiple clients with
   different configs can coexist; there is no `Register…()` global state.
2. **Typed events, not serialized messages.** `SessionCallbacks` delivers
   `on_asr_text`, `on_assistant_sentence`, `on_audio_chunk`, `on_emotion`,
   `on_state_changed`, `on_error`. No JSON is fabricated for in-process delivery.
3. **One cancellation type.** `CancellationToken` replaces the ad-hoc
   `shared_ptr<atomic<bool>>` + boolean-flag combinations. Starting a new turn
   cancels the in-flight one.
4. **Host owns policy.** Tools (`RegisterTool`) and the system prompt are
   supplied by the host. Long-term memory is an **optional plugin**
   (`ConversationMemory`, see `memory.h`) attached via `SetMemory`; a session
   with no plugin is stateless across turns. The built-in summarizing plugin
   takes all prompts/language/cadence from the host. The SDK ships no hard-coded
   Chinese prompts, keyword lists, or command phrases.
5. **Provider specifics stay in sub-structs.** Common config holds
   provider/api_key/model/timeout; `AliyunAsrConfig`, `AliyunTtsConfig`, etc.
   hold the rest, so a new provider never widens the shared structs.

## Adding a provider

1. Add an enumerator to the relevant `…Provider` enum in `config.h` and a
   provider-specific config sub-struct if needed.
2. Implement the matching `LlmService` / `AsrService` / `TtsService` interface
   under `src/providers/<name>/`.
3. Route the new enumerator in the client's service factory (`src/`). No public
   header changes and no edits to other providers.

## Minimal example

```cpp
#include <infini_ai/infini_ai.h>

infini_ai::Platform platform = MakePlatformFromBoard();   // host
infini_ai::Config   config   = LoadConfigFromNvs();       // host

std::string err;
auto client = infini_ai::Client::Create(platform, config, &err);
if (!client) { /* report err */ }

infini_ai::SessionCallbacks cb;
cb.on_assistant_sentence = [](const std::string& t){ /* show text */ };
cb.on_audio_chunk        = [](auto chunk){ /* enqueue PCM */ };
cb.on_error              = [](const infini_ai::Error& e){ /* e.ToString() */ };

auto session = client->CreateVoiceSession(std::move(cb));
session->SetSystemPrompt(persona);
session->RegisterTool(MakeCameraTool());                 // host-defined
session->SetMemory(client->CreateSummarizingMemory(mem));// optional; omit for stateless
session->Open("Hello");

// per turn:
session->StartListening(infini_ai::ListeningMode::kManualStop);
session->PushAudio(opus_packet);           // repeatedly
session->StopListening();
```
