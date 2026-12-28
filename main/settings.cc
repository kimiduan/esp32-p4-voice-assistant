#include "settings.h"

#include <esp_log.h>
#include <nvs_flash.h>
#include <utility>

#define TAG "Settings"

Settings::Settings(const std::string& ns, bool read_write) : ns_(ns), read_write_(read_write) {
    nvs_open(ns.c_str(), read_write_ ? NVS_READWRITE : NVS_READONLY, &nvs_handle_);
}

Settings::~Settings() {
    if (nvs_handle_ != 0) {
        if (read_write_ && dirty_) {
            ESP_ERROR_CHECK(nvs_commit(nvs_handle_));
        }
        nvs_close(nvs_handle_);
    }
}

bool Settings::TryGetString(const std::string& key, std::string& value) {
    value.clear();
    if (nvs_handle_ == 0) {
        return false;
    }

    size_t length = 0;
    if (nvs_get_str(nvs_handle_, key.c_str(), nullptr, &length) != ESP_OK) {
        return false;
    }

    std::string buffer(length, '\0');
    if (nvs_get_str(nvs_handle_, key.c_str(), buffer.data(), &length) != ESP_OK) {
        return false;
    }
    while (!buffer.empty() && buffer.back() == '\0') {
        buffer.pop_back();
    }
    value = std::move(buffer);
    return true;
}

bool Settings::TryGetInt(const std::string& key, int32_t& value) {
    if (nvs_handle_ == 0) {
        return false;
    }
    return nvs_get_i32(nvs_handle_, key.c_str(), &value) == ESP_OK;
}

bool Settings::TryGetBool(const std::string& key, bool& value) {
    if (nvs_handle_ == 0) {
        return false;
    }

    uint8_t raw_value = 0;
    if (nvs_get_u8(nvs_handle_, key.c_str(), &raw_value) != ESP_OK) {
        return false;
    }
    value = raw_value != 0;
    return true;
}

std::string Settings::GetString(const std::string& key, const std::string& default_value) {
    std::string value;
    if (!TryGetString(key, value)) {
        return default_value;
    }
    return value;
}

void Settings::SetString(const std::string& key, const std::string& value) {
    if (read_write_) {
        ESP_ERROR_CHECK(nvs_set_str(nvs_handle_, key.c_str(), value.c_str()));
        dirty_ = true;
    } else {
        ESP_LOGW(TAG, "Namespace %s is not open for writing", ns_.c_str());
    }
}

int32_t Settings::GetInt(const std::string& key, int32_t default_value) {
    int32_t value;
    if (!TryGetInt(key, value)) {
        return default_value;
    }
    return value;
}

void Settings::SetInt(const std::string& key, int32_t value) {
    if (read_write_) {
        ESP_ERROR_CHECK(nvs_set_i32(nvs_handle_, key.c_str(), value));
        dirty_ = true;
    } else {
        ESP_LOGW(TAG, "Namespace %s is not open for writing", ns_.c_str());
    }
}

bool Settings::GetBool(const std::string& key, bool default_value) {
    bool value = false;
    if (!TryGetBool(key, value)) {
        return default_value;
    }
    return value;
}

void Settings::SetBool(const std::string& key, bool value) {
    if (read_write_) {
        ESP_ERROR_CHECK(nvs_set_u8(nvs_handle_, key.c_str(), value ? 1 : 0));
        dirty_ = true;
    } else {
        ESP_LOGW(TAG, "Namespace %s is not open for writing", ns_.c_str());
    }
}

void Settings::EraseKey(const std::string& key) {
    if (read_write_) {
        auto ret = nvs_erase_key(nvs_handle_, key.c_str());
        if (ret != ESP_ERR_NVS_NOT_FOUND) {
            ESP_ERROR_CHECK(ret);
        }
        dirty_ = true;
    } else {
        ESP_LOGW(TAG, "Namespace %s is not open for writing", ns_.c_str());
    }
}

void Settings::EraseAll() {
    if (read_write_) {
        ESP_ERROR_CHECK(nvs_erase_all(nvs_handle_));
        dirty_ = true;
    } else {
        ESP_LOGW(TAG, "Namespace %s is not open for writing", ns_.c_str());
    }
}
