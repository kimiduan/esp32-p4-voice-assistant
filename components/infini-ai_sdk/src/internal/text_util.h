#ifndef INFINI_AI_INTERNAL_TEXT_UTIL_H
#define INFINI_AI_INTERNAL_TEXT_UTIL_H

#include <cstddef>
#include <string>

namespace infini_ai {
namespace internal {

inline std::string TrimWhitespace(const std::string& value) {
    size_t start = 0;
    while (start < value.size() &&
           std::isspace(static_cast<unsigned char>(value[start])) != 0) {
        ++start;
    }
    size_t end = value.size();
    while (end > start &&
           std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
        --end;
    }
    return value.substr(start, end - start);
}

// Truncates to at most `max_code_points` UTF-8 code points (not bytes),
// never splitting a multi-byte sequence, then trims surrounding whitespace.
inline std::string TruncateUtf8CodePoints(const std::string& value, size_t max_code_points) {
    if (max_code_points == 0 || value.empty()) {
        return "";
    }
    size_t index = 0;
    size_t count = 0;
    while (index < value.size() && count < max_code_points) {
        const unsigned char ch = static_cast<unsigned char>(value[index]);
        size_t char_len = 1;
        if ((ch & 0x80U) == 0U) {
            char_len = 1;
        } else if ((ch & 0xE0U) == 0xC0U) {
            char_len = 2;
        } else if ((ch & 0xF0U) == 0xE0U) {
            char_len = 3;
        } else if ((ch & 0xF8U) == 0xF0U) {
            char_len = 4;
        }
        if (index + char_len > value.size()) {
            break;
        }
        index += char_len;
        ++count;
    }
    return TrimWhitespace(value.substr(0, index));
}

}  // namespace internal
}  // namespace infini_ai

#endif  // INFINI_AI_INTERNAL_TEXT_UTIL_H
