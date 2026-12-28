#ifndef INFINI_AI_PLATFORM_H
#define INFINI_AI_PLATFORM_H

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <http.h>
#include <web_socket.h>

namespace infini_ai {

// Host-supplied platform services the SDK needs but does not own.
//
// The SDK is transport- and storage-agnostic: the host injects factories for
// HTTP/WebSocket clients (so the SDK never depends on a concrete board or
// network stack) and a key/value store (so it never depends on a concrete NVS
// implementation). All members must be set before passing this to a client.
//
// `connect_id` is an opaque per-channel identifier the host may use to pool or
// pin connections; the SDK passes distinct ids for concurrent channels.
struct Platform {
    std::function<std::unique_ptr<Http>(int connect_id)> create_http;
    std::function<std::unique_ptr<WebSocket>(int connect_id)> create_websocket;

    // Read-only key/value access, namespaced. Return false if the key is absent.
    std::function<bool(const std::string& ns, const std::string& key, std::string& out)> get_string;
    std::function<bool(const std::string& ns, const std::string& key, int32_t& out)> get_int;
    std::function<bool(const std::string& ns, const std::string& key, bool& out)> get_bool;

    // Optional: persist a string value. Used by long-term memory; may be empty
    // if the host disables persistence.
    std::function<bool(const std::string& ns, const std::string& key, const std::string& value)> set_string;

    bool IsValid() const {
        return create_http && create_websocket && get_string && get_int && get_bool;
    }
};

}  // namespace infini_ai

#endif  // INFINI_AI_PLATFORM_H
