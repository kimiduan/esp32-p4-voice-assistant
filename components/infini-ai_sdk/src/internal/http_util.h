#ifndef INFINI_AI_INTERNAL_HTTP_UTIL_H
#define INFINI_AI_INTERNAL_HTTP_UTIL_H

#include <string>

namespace infini_ai {
namespace internal {

// Wraps a bare key as "Bearer <key>"; leaves an already-prefixed value
// (contains a space) untouched. Empty in -> empty out.
inline std::string NormalizeAuthHeader(const std::string& api_key) {
    if (api_key.empty()) {
        return "";
    }
    if (api_key.find(' ') != std::string::npos) {
        return api_key;
    }
    return "Bearer " + api_key;
}

// Joins base + path with exactly one '/' between them.
inline std::string JoinUrl(const std::string& base_url, const std::string& path) {
    if (base_url.empty()) {
        return path;
    }
    if (path.empty()) {
        return base_url;
    }
    if (base_url.back() == '/' && path.front() == '/') {
        return base_url.substr(0, base_url.size() - 1) + path;
    }
    if (base_url.back() != '/' && path.front() != '/') {
        return base_url + "/" + path;
    }
    return base_url + path;
}

}  // namespace internal
}  // namespace infini_ai

#endif  // INFINI_AI_INTERNAL_HTTP_UTIL_H
