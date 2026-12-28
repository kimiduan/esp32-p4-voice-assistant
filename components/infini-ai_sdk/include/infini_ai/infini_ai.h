#ifndef INFINI_AI_H
#define INFINI_AI_H

// Umbrella header for the Infini-AI SDK public API. Include this to get the full
// surface, or include individual headers under infini_ai/ for lighter coupling.
//
// Typical usage:
//   #include <infini_ai/infini_ai.h>
//   auto client  = infini_ai::Client::Create(platform, config);
//   auto session = client->CreateVoiceSession(callbacks);
//   session->Open("Hello");

#include "infini_ai/asr.h"
#include "infini_ai/client.h"
#include "infini_ai/config.h"
#include "infini_ai/llm.h"
#include "infini_ai/memory.h"
#include "infini_ai/platform.h"
#include "infini_ai/tts.h"
#include "infini_ai/types.h"
#include "infini_ai/vision.h"
#include "infini_ai/voice_session.h"

#endif  // INFINI_AI_H
