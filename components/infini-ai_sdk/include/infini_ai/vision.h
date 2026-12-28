#ifndef INFINI_AI_VISION_H
#define INFINI_AI_VISION_H

#include <string>

#include "infini_ai/types.h"

namespace infini_ai {

// Vision question-answering over a single still image (JPEG bytes). Backed by an
// OpenAI-compatible multimodal chat endpoint configured in VisionConfig.
class VisionService {
public:
    virtual ~VisionService() = default;

    // Answer `question` about `jpeg_data`. On success writes the answer into
    // `out_answer` and returns true.
    virtual bool Explain(
        const CancellationToken& cancel,
        const std::string& question,
        const std::string& jpeg_data,
        std::string& out_answer) = 0;
};

}  // namespace infini_ai

#endif  // INFINI_AI_VISION_H
