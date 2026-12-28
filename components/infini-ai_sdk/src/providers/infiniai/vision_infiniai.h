#ifndef INFINI_AI_PROVIDERS_INFINIAI_VISION_H
#define INFINI_AI_PROVIDERS_INFINIAI_VISION_H

#include <functional>
#include <string>

#include "infini_ai/config.h"
#include "infini_ai/platform.h"
#include "infini_ai/types.h"
#include "infini_ai/vision.h"

namespace infini_ai {
namespace providers {

// Vision QA over an OpenAI-compatible multimodal chat endpoint (non-streaming).
class VisionInfiniAi : public VisionService {
public:
    using ErrorCallback = std::function<void(const Error&)>;

    VisionInfiniAi(
        const Platform& platform,
        const VisionConfig& config,
        ErrorCallback on_error,
        int connect_id);

    bool Explain(
        const CancellationToken& cancel,
        const std::string& question,
        const std::string& jpeg_data,
        std::string& out_answer) override;

private:
    void ReportError(const Error& error) const;
    void ReportError(const std::string& message) const;

    const Platform& platform_;
    VisionConfig config_;
    ErrorCallback on_error_;
    int connect_id_;
};

}  // namespace providers
}  // namespace infini_ai

#endif  // INFINI_AI_PROVIDERS_INFINIAI_VISION_H
