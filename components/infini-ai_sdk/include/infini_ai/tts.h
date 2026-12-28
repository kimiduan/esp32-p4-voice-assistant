#ifndef INFINI_AI_TTS_H
#define INFINI_AI_TTS_H

#include <functional>
#include <memory>
#include <string>

#include "infini_ai/types.h"

namespace infini_ai {

// Text-to-speech. Supports two modes:
//   - buffered:  Synthesize() one text, blocks until all audio is emitted.
//   - streaming: SendText()* feeds text incrementally; audio arrives as it is
//                produced and StreamingFinished fires when the engine drains.
// Synthesized audio is delivered through the AudioChunk callback supplied at
// construction (see client.h), not returned.
class TtsService {
public:
    virtual ~TtsService() = default;

    // ---- Buffered ----
    virtual bool Synthesize(const CancellationToken& cancel, const std::string& text) = 0;

    // ---- Streaming (optional; default no-op stubs return false) ----
    virtual bool SupportsStreaming() const { return false; }
    // Feed a piece of text. Empty text opens/primes the stream without content.
    virtual bool SendText(const std::string& text) { (void)text; return false; }
    virtual void StopStreaming() {}
};

}  // namespace infini_ai

#endif  // INFINI_AI_TTS_H
