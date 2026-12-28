#ifndef INFINI_AI_CONFIG_LOADER_H
#define INFINI_AI_CONFIG_LOADER_H

#include <infini_ai/config.h>

#include <string>

// Builds an infini_ai::Config from Kconfig defaults plus optional NVS overrides.
//
// This is the app-side replacement for the old http_service_config loader. It is
// deliberately small: it reads the keys this firmware actually uses, applies the
// documented cross-service fallbacks (vision/ASR/TTS keys fall back to the LLM
// key), and lets the SDK provider defaults fill in endpoints/models when unset.
//
// The assistant persona/system prompt is NOT part of infini_ai::Config (the SDK
// keeps persona out of config); it is returned separately via `out_system_prompt`
// so the caller can pass it to VoiceChatSession::SetSystemPrompt.
//
// Returns true and fills the outputs on success; on failure returns false and
// writes a reason into `out_error`.
bool LoadInfiniAiConfig(
    infini_ai::Config& out,
    std::string& out_system_prompt,
    std::string& out_error);

#endif  // INFINI_AI_CONFIG_LOADER_H
