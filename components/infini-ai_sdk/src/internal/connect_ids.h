#ifndef INFINI_AI_INTERNAL_CONNECT_IDS_H
#define INFINI_AI_INTERNAL_CONNECT_IDS_H

namespace infini_ai {
namespace internal {

// Stable per-channel connection ids handed to Platform::create_http /
// create_websocket. Distinct ids let the host pool/pin connections so
// concurrent channels (e.g. streaming LLM while summarizing memory) don't
// collide. Values preserve the original HttpProtocol assignments.
enum ConnectId {
    kTts = 1,
    kAsr = 2,
    kLlmStreaming = 3,   // primary per-turn chat
    kLlmGreeting = 4,    // open-session greeting
    kLlmMemory = 5,      // background memory summarization
    kVision = 6,
};

}  // namespace internal
}  // namespace infini_ai

#endif  // INFINI_AI_INTERNAL_CONNECT_IDS_H
