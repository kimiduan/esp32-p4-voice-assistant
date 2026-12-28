#include "infini_ai/types.h"

#include <string>

namespace infini_ai {

std::string Error::ToString() const {
    std::string result = provider.empty() ? "http" : provider;
    if (!operation.empty()) {
        result += ".";
        result += operation;
    }
    if (status_code > 0) {
        result += " status=";
        result += std::to_string(status_code);
    }
    result += retryable ? " retryable" : " non-retryable";
    if (!message.empty()) {
        result += ": ";
        result += message;
    }
    return result;
}

bool IsRetryableHttpStatus(int status_code) {
    return status_code == 408 ||
           status_code == 409 ||
           status_code == 425 ||
           status_code == 429 ||
           status_code >= 500;
}

}  // namespace infini_ai
