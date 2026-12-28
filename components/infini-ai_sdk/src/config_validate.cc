#include "infini_ai/config.h"

#include <string>

namespace infini_ai {
namespace {

bool IsHttpUrl(const std::string& url) {
    return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
}

bool IsWebSocketUrl(const std::string& url) {
    return url.rfind("ws://", 0) == 0 || url.rfind("wss://", 0) == 0;
}

std::string ValidateLlm(const LlmConfig& llm) {
    if (llm.api_key.empty()) {
        return "missing LLM API key";
    }
    if (llm.model.empty()) {
        return "missing LLM model";
    }
    // base_url may be empty: the provider falls back to its built-in default.
    if (!llm.base_url.empty() && !IsHttpUrl(llm.base_url)) {
        return "invalid LLM base URL: " + llm.base_url;
    }
    if (llm.chat_path.empty()) {
        return "missing LLM chat path";
    }
    if (llm.timeout_ms <= 0) {
        return "invalid LLM timeout";
    }
    return {};
}

std::string ValidateAsr(const AsrConfig& asr) {
    if (asr.api_key.empty()) {
        return "missing ASR API key";
    }
    if (asr.model.empty()) {
        return "missing ASR model";
    }
    if (asr.sample_rate <= 0) {
        return "invalid ASR sample rate";
    }
    if (asr.timeout_ms <= 0) {
        return "invalid ASR timeout";
    }
    if (asr.provider == AsrProvider::kAliyunParaformer) {
        // url may be empty: provider falls back to its default endpoint.
        if (!asr.aliyun.url.empty() && !IsWebSocketUrl(asr.aliyun.url)) {
            return "invalid ASR URL: " + asr.aliyun.url;
        }
        if (asr.aliyun.chunk_packets <= 0) {
            return "invalid ASR chunk packets";
        }
    }
    return {};
}

std::string ValidateTts(const TtsConfig& tts) {
    if (tts.api_key.empty()) {
        return "missing TTS API key";
    }
    if (tts.model.empty()) {
        return "missing TTS model";
    }
    if (tts.timeout_ms <= 0) {
        return "invalid TTS timeout";
    }
    if (tts.provider == TtsProvider::kAliyunCosyVoice) {
        if (!tts.aliyun.url.empty() && !IsWebSocketUrl(tts.aliyun.url)) {
            return "invalid TTS URL: " + tts.aliyun.url;
        }
        if (tts.aliyun.sample_rate <= 0) {
            return "invalid TTS sample rate";
        }
        if (tts.aliyun.volume < 0 || tts.aliyun.volume > 100) {
            return "invalid TTS volume";
        }
    }
    return {};
}

std::string ValidateVision(const VisionConfig& vision) {
    // Vision is optional. An unconfigured vision block is valid (disabled);
    // a partially configured one is an error.
    if (!vision.IsConfigured()) {
        const bool any =
            !vision.base_url.empty() || !vision.api_key.empty() || !vision.model.empty();
        if (!any) {
            return {};  // fully empty -> disabled, fine
        }
        if (vision.base_url.empty()) {
            return "missing vision base URL";
        }
        if (vision.api_key.empty()) {
            return "missing vision API key";
        }
        return "missing vision model";
    }
    if (!IsHttpUrl(vision.base_url)) {
        return "invalid vision base URL: " + vision.base_url;
    }
    if (vision.chat_path.empty()) {
        return "missing vision chat path";
    }
    if (vision.timeout_ms <= 0) {
        return "invalid vision timeout";
    }
    return {};
}

}  // namespace

std::string Validate(const Config& config) {
    std::string error = ValidateLlm(config.llm);
    if (!error.empty()) {
        return error;
    }
    error = ValidateAsr(config.asr);
    if (!error.empty()) {
        return error;
    }
    error = ValidateTts(config.tts);
    if (!error.empty()) {
        return error;
    }
    return ValidateVision(config.vision);
}

}  // namespace infini_ai
