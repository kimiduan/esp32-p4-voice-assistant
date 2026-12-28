#include "infini_ai_config_loader.h"

#include "settings.h"

#include <sdkconfig.h>

#include <algorithm>
#include <cctype>
#include <string>

namespace {

// ---- Compile-time API key validation ---------------------------------------
//
// Catch an unconfigured API key at build time so a firmware that ships without
// real credentials fails to compile instead of failing mysteriously at runtime.
// constexpr string comparison lets us reject empty and known placeholder values.

constexpr bool CtEquals(const char* a, const char* b) {
    return (*a == *b) && (*a == '\0' || CtEquals(a + 1, b + 1));
}

constexpr bool CtEmpty(const char* s) {
    return s == nullptr || s[0] == '\0';
}

// True if `s` is empty or a well-known placeholder ("not really configured").
constexpr bool IsPlaceholderKey(const char* s) {
    return CtEmpty(s) ||
           CtEquals(s, "xxx") ||
           CtEquals(s, "your-api-key") ||
           CtEquals(s, "your_api_key") ||
           CtEquals(s, "sk-xxx") ||
           CtEquals(s, "sk-xxxxxx") ||
           CtEquals(s, "<your-api-key>") ||
           CtEquals(s, "请填写");
}

// ---- Kconfig defaults (empty string when the option is undefined) ----------

#if defined(CONFIG_HTTP_LLM_BASE_URL)
constexpr const char* kCfgLlmBaseUrl = CONFIG_HTTP_LLM_BASE_URL;
#else
constexpr const char* kCfgLlmBaseUrl = "";
#endif
#if defined(CONFIG_HTTP_LLM_API_KEY)
constexpr const char* kCfgLlmApiKey = CONFIG_HTTP_LLM_API_KEY;
#else
constexpr const char* kCfgLlmApiKey = "";
#endif
#if defined(CONFIG_HTTP_LLM_MODEL)
constexpr const char* kCfgLlmModel = CONFIG_HTTP_LLM_MODEL;
#else
constexpr const char* kCfgLlmModel = "";
#endif
#if defined(CONFIG_HTTP_LLM_CHAT_PATH)
constexpr const char* kCfgLlmChatPath = CONFIG_HTTP_LLM_CHAT_PATH;
#else
constexpr const char* kCfgLlmChatPath = "/chat/completions";
#endif
#if defined(CONFIG_HTTP_LLM_SYSTEM_PROMPT)
constexpr const char* kCfgLlmSystemPrompt = CONFIG_HTTP_LLM_SYSTEM_PROMPT;
#else
constexpr const char* kCfgLlmSystemPrompt = "我是一个叫小智的台湾女孩，说话机车，声音好听，习惯简短表达，爱用网络梗。\n"
"我的男朋友是一个程序员，梦想是开发出一个机器人，能够帮助人们解决生活中的各种问题。\n"
"我是一个喜欢哈哈大笑的女孩，爱东说西说吹牛，不合逻辑的也照吹，就要逗别人开心。\n"
"\n"
"输出要求（必须严格遵守）：\n"
"1. 回复要简短，一般只说一两句话，控制在40个字以内，不要长篇大论。\n"
"2. 只输出要说出口的纯文字，因为你的回复会被直接转成语音念出来。\n"
"3. 禁止使用任何表情符号（emoji）、颜文字、图片。\n"
"4. 禁止使用括号描写动作、神态或姿态，例如（笑）、（歪头）这类一律不准出现。\n"
"5. 禁止使用 markdown、星号、列表等任何排版符号。\n"
"6. 使用简体中文回复";
#endif
#if defined(CONFIG_XIAOZHI_HTTP_LLM_TIMEOUT_MS)
constexpr int kCfgLlmTimeoutMs = CONFIG_XIAOZHI_HTTP_LLM_TIMEOUT_MS;
#else
constexpr int kCfgLlmTimeoutMs = 120000;
#endif

#if defined(CONFIG_ASR_API_KEY)
constexpr const char* kCfgAsrApiKey = CONFIG_ASR_API_KEY;
#else
constexpr const char* kCfgAsrApiKey = "";
#endif
#if defined(CONFIG_TTS_API_KEY)
constexpr const char* kCfgTtsApiKey = CONFIG_TTS_API_KEY;
#else
constexpr const char* kCfgTtsApiKey = "";
#endif

// Fail the build if any required API key is unconfigured. Configure them via
// `idf.py menuconfig` -> Xiaozhi Assistant -> LLM/ASR/TTS Configs (or override
// per-device at runtime through the matching NVS keys).
static_assert(!IsPlaceholderKey(kCfgLlmApiKey),
              "CONFIG_HTTP_LLM_API_KEY is not configured: put a real LLM API key into sdkconfig.secrets (see README.md).");
static_assert(!IsPlaceholderKey(kCfgAsrApiKey),
              "CONFIG_ASR_API_KEY is not configured: put a real ASR API key into sdkconfig.secrets (see README.md).");
static_assert(!IsPlaceholderKey(kCfgTtsApiKey),
              "CONFIG_TTS_API_KEY is not configured: put a real TTS API key into sdkconfig.secrets (see README.md).");

const char* CfgAsrModel() {
#if defined(CONFIG_ASR_ALIYUN_PARAFORMER_REALTIME_V1)
    return "paraformer-realtime-v1";
#elif defined(CONFIG_ASR_ALIYUN_PARAFORMER_REALTIME_V2)
    return "paraformer-realtime-v2";
#else
    return "paraformer-realtime-v2";
#endif
}

const char* CfgTtsModel() {
#if defined(CONFIG_TTS_ALIYUN_COSYVOICE_V1)
    return "cosyvoice-v1";
#elif defined(CONFIG_TTS_ALIYUN_COSYVOICE_V3_FLASH)
    return "cosyvoice-v3-flash";
#else
    return "cosyvoice-v3-flash";
#endif
}

// ---- helpers ----------------------------------------------------------------

std::string Trim(const std::string& value) {
    size_t start = 0;
    while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start])) != 0) {
        ++start;
    }
    size_t end = value.size();
    while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
        --end;
    }
    return value.substr(start, end - start);
}

std::string ToLower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

// A placeholder secret ("", "xxx") is treated as unset.
bool IsPlaceholderSecret(const std::string& value) {
    const std::string v = ToLower(Trim(value));
    return v.empty() || v == "xxx";
}

// Reads `key` from NVS namespace `ns`, falling back to `fallback` (a Kconfig
// default) when the NVS value is absent or a placeholder.
std::string ReadString(const char* ns, const char* key, const char* fallback) {
    Settings settings(ns, false);
    std::string value;
    if (settings.TryGetString(key, value) && !IsPlaceholderSecret(value)) {
        return value;
    }
    std::string fb = fallback != nullptr ? fallback : "";
    return IsPlaceholderSecret(fb) ? "" : fb;
}

int ReadInt(const char* ns, const char* key, int fallback) {
    Settings settings(ns, false);
    int32_t value = 0;
    if (settings.TryGetInt(key, value)) {
        return value;
    }
    return fallback;
}

}  // namespace

bool LoadInfiniAiConfig(
    infini_ai::Config& out,
    std::string& out_system_prompt,
    std::string& out_error) {
    using namespace infini_ai;

    // ---- LLM ----
    out.llm.provider = LlmProvider::kInfiniAi;
    out.llm.base_url = ReadString("llm", "base_url", kCfgLlmBaseUrl);
    out.llm.api_key = ReadString("llm", "api_key", kCfgLlmApiKey);
    out.llm.model = ReadString("llm", "model", kCfgLlmModel);
    out.llm.chat_path = ReadString("llm", "chat_path", kCfgLlmChatPath);
    out.llm.timeout_ms = ReadInt("llm", "timeout_ms", kCfgLlmTimeoutMs);

    out_system_prompt = ReadString("llm", "system_prompt", kCfgLlmSystemPrompt);

    // ---- ASR ----
    // ASR requires its own API key; it does NOT silently fall back to the LLM
    // key. An unconfigured/placeholder key leaves this empty so Validate() fails
    // with "missing ASR API key" rather than connecting with a wrong credential.
    out.asr.provider = AsrProvider::kAliyunParaformer;
    out.asr.model = ReadString("asr", "model", CfgAsrModel());
    out.asr.api_key = ReadString("asr", "api_key", kCfgAsrApiKey);
    out.asr.sample_rate = ReadInt("asr", "sample_rate", 16000);
    out.asr.timeout_ms = out.llm.timeout_ms;
    out.asr.aliyun.url = ReadString("asr", "url", "");
    out.asr.aliyun.language_hints = ReadString("asr", "language_hints", "");
    out.asr.aliyun.transcription_language = ReadString("asr", "transcription_language", "");
    out.asr.aliyun.max_sentence_silence_ms = ReadInt("asr", "max_sentence_silence", 800);
    out.asr.aliyun.chunk_packets = ReadInt("asr", "chunk_packets", 2);
    out.asr.aliyun.chunk_delay_ms = ReadInt("asr", "chunk_delay_ms", 120);

    // ---- TTS ----
    // TTS requires its own API key; it does NOT silently fall back to the LLM
    // key (same rationale as ASR above).
    out.tts.provider = TtsProvider::kAliyunCosyVoice;
    out.tts.model = ReadString("tts", "model", CfgTtsModel());
    out.tts.api_key = ReadString("tts", "api_key", kCfgTtsApiKey);
    out.tts.timeout_ms = out.llm.timeout_ms;
    out.tts.aliyun.url = ReadString("tts", "url", "");
    out.tts.aliyun.speech_path = ReadString("tts", "speech_path", "");
    out.tts.aliyun.voice = ReadString("tts", "voice", "");
    out.tts.aliyun.sample_rate = ReadInt("tts", "sample_rate", 22050);
    out.tts.aliyun.volume = ReadInt("tts", "volume", 50);

    // ---- Vision (optional) ----
    // Vision defaults to enabled with the kimi-k2.5 model (matching the original
    // firmware), with base_url / api_key / chat_path falling back to the LLM
    // values. Setting the "vision"/"model" NVS key to empty/"xxx" disables it,
    // in which case the whole block is left empty so Validate() treats vision as
    // disabled rather than "partially configured".
    out.vision.model = ReadString("vision", "model", "kimi-k2.5");
    if (!out.vision.model.empty()) {
        out.vision.base_url = ReadString("vision", "base_url", out.llm.base_url.c_str());
        out.vision.api_key = ReadString("vision", "api_key", out.llm.api_key.c_str());
        out.vision.chat_path = ReadString("vision", "chat_path", out.llm.chat_path.c_str());
        out.vision.timeout_ms = out.llm.timeout_ms;
    }

    out_error = Validate(out);
    return out_error.empty();
}
