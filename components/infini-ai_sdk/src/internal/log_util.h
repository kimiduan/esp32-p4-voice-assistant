#ifndef INFINI_AI_INTERNAL_LOG_UTIL_H
#define INFINI_AI_INTERNAL_LOG_UTIL_H

#include <cstddef>
#include <string>

namespace infini_ai {
namespace internal {

inline unsigned int LogSize(size_t size) {
    return static_cast<unsigned int>(size);
}

inline unsigned int LogSize(const std::string& value) {
    return LogSize(value.size());
}

inline bool LogBodiesEnabled() {
#ifdef CONFIG_XIAOZHI_HTTP_LOG_BODIES
    return true;
#else
    return false;
#endif
}

// Returns the body for logging only when body logging is explicitly enabled,
// otherwise a redaction marker. Keeps prompts/transcripts/payloads out of logs.
inline const char* LogBodyOrRedacted(const std::string& value) {
    return LogBodiesEnabled() ? value.c_str() : "<redacted>";
}

}  // namespace internal
}  // namespace infini_ai

#endif  // INFINI_AI_INTERNAL_LOG_UTIL_H
