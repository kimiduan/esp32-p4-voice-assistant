#include "lcd_display.h"
#include "gif/lvgl_gif.h"
#include "settings.h"
#include "assets.h"
#include "infini_ai_config_loader.h"
#include "lvgl_theme.h"
#include "assets/lang_config.h"

#include <vector>
#include <algorithm>
#include <atomic>
#include <memory>
#include <font_awesome.h>
#include <esp_log.h>
#include <esp_err.h>
#include <esp_lvgl_port.h>
#include <esp_psram.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cstring>
#include <src/misc/cache/lv_cache.h>

#include "board.h"
#include "application.h"

#define TAG "LcdDisplay"

LV_FONT_DECLARE(BUILTIN_TEXT_FONT);
LV_FONT_DECLARE(BUILTIN_ICON_FONT);
LV_FONT_DECLARE(font_wifi_config_30_4);
LV_FONT_DECLARE(font_awesome_30_4);

namespace {
struct WifiConfigTaskParams {
    LcdDisplay* display = nullptr;
    std::function<bool(const std::string&, const std::string&)> connect;
    std::string ssid;
    std::string password;
    std::string llm_api_key;
    std::string asr_api_key;
    std::string tts_api_key;
    const char* failure_message = "";
};

struct WifiConfigCloseTaskParams {
    std::function<void()> close_hotspot;
};

// Set while a connect / close-hotspot task runs, so repeated taps cannot start a
// second one. It outlives the panel, which may be closed and reopened meanwhile.
std::atomic<bool> g_wifi_config_busy{false};

enum class WifiConfigPage {
    kNetworks,  // scanned networks
    kPassword,  // password (and SSID when entered by hand)
    kApiKeys,   // LLM / ASR / TTS keys
};

struct WifiConfigUiContext {
    LcdDisplay* display = nullptr;
    WifiConfigCallbacks callbacks;
    LvglTheme* theme = nullptr;
    const lv_font_t* icon_font = nullptr;
    WifiConfigPage page = WifiConfigPage::kNetworks;

    lv_obj_t* status = nullptr;
    lv_obj_t* network_list = nullptr;
    lv_obj_t* password_page = nullptr;
    lv_obj_t* api_keys_page = nullptr;
    lv_obj_t* keyboard = nullptr;

    lv_obj_t* ssid_label = nullptr;  // name of the network picked from the list
    lv_obj_t* ssid = nullptr;        // text field, only used for manual entry
    lv_obj_t* password = nullptr;
    lv_obj_t* password_toggle_label = nullptr;
    lv_obj_t* llm_api_key = nullptr;
    lv_obj_t* asr_api_key = nullptr;
    lv_obj_t* tts_api_key = nullptr;
    lv_obj_t* tts_same_as_asr = nullptr;  // checkbox: reuse ASR key for TTS
    lv_obj_t* active = nullptr;           // field the keyboard types into

    lv_obj_t* close_hotspot_btn = nullptr;
    lv_obj_t* manual_btn = nullptr;
    lv_obj_t* refresh_btn = nullptr;
    lv_obj_t* back_btn = nullptr;
    lv_obj_t* api_keys_btn = nullptr;
    lv_obj_t* connect_btn = nullptr;

    std::vector<lv_obj_t*> letter_buttons;
    bool uppercase = false;

    lv_timer_t* timer = nullptr;
    std::vector<WifiNetworkInfo> networks;  // same order as the rows of network_list
    uint32_t scan_count = 0;
    WifiNetworkInfo selected;
    bool manual_entry = false;
    // The firmware or NVS already holds all API keys, so entering them is optional.
    bool api_keys_configured = false;
};

void WifiConfigSetActive(WifiConfigUiContext* ctx, lv_obj_t* textarea) {
    if (ctx->active != nullptr && ctx->active != textarea) {
        lv_obj_remove_state(ctx->active, LV_STATE_FOCUSED);
    }
    ctx->active = textarea;
    if (textarea != nullptr) {
        lv_obj_add_state(textarea, LV_STATE_FOCUSED);  // shows the cursor
    }
}

void WifiConfigShowPage(WifiConfigUiContext* ctx, WifiConfigPage page) {
    ctx->page = page;
    const bool networks = page == WifiConfigPage::kNetworks;
    const bool password = page == WifiConfigPage::kPassword;
    const bool api_keys = page == WifiConfigPage::kApiKeys;

    lv_obj_set_flag(ctx->network_list, LV_OBJ_FLAG_HIDDEN, !networks);
    lv_obj_set_flag(ctx->password_page, LV_OBJ_FLAG_HIDDEN, !password);
    lv_obj_set_flag(ctx->api_keys_page, LV_OBJ_FLAG_HIDDEN, !api_keys);
    lv_obj_set_flag(ctx->keyboard, LV_OBJ_FLAG_HIDDEN, networks);
    lv_obj_set_flag(ctx->ssid_label, LV_OBJ_FLAG_HIDDEN, ctx->manual_entry);
    lv_obj_set_flag(ctx->ssid, LV_OBJ_FLAG_HIDDEN, !ctx->manual_entry);

    lv_obj_set_flag(ctx->close_hotspot_btn, LV_OBJ_FLAG_HIDDEN, !networks);
    lv_obj_set_flag(ctx->manual_btn, LV_OBJ_FLAG_HIDDEN, !networks);
    lv_obj_set_flag(ctx->refresh_btn, LV_OBJ_FLAG_HIDDEN, !networks);
    lv_obj_set_flag(ctx->back_btn, LV_OBJ_FLAG_HIDDEN, networks);
    lv_obj_set_flag(ctx->api_keys_btn, LV_OBJ_FLAG_HIDDEN, !password);
    lv_obj_set_flag(ctx->connect_btn, LV_OBJ_FLAG_HIDDEN,
                    networks || (password && !ctx->api_keys_configured));

    if (networks) {
        WifiConfigSetActive(ctx, nullptr);
        lv_label_set_text(ctx->status, "正在扫描，请稍候...");
        if (ctx->callbacks.request_scan) {
            ctx->callbacks.request_scan();
        }
    } else if (password) {
        WifiConfigSetActive(ctx, ctx->manual_entry ? ctx->ssid : ctx->password);
        lv_label_set_text(ctx->status, ctx->manual_entry ? "请输入SSID和密码" : "请输入密码");
    } else {
        WifiConfigSetActive(ctx, ctx->llm_api_key);
        lv_label_set_text(ctx->status, ctx->api_keys_configured ? "API Key已配置，留空则不修改"
                                                               : "请填写 LLM / ASR / TTS API Key");
    }
}

const char* WifiConfigSignalIcon(int rssi) {
    if (rssi >= -65) {
        return FONT_AWESOME_WIFI;
    }
    return rssi >= -75 ? FONT_AWESOME_WIFI_FAIR : FONT_AWESOME_WIFI_WEAK;
}

void WifiConfigStartConnect(WifiConfigUiContext* ctx);

void WifiConfigNetworkClicked(lv_event_t* e) {
    auto* ctx = static_cast<WifiConfigUiContext*>(lv_event_get_user_data(e));
    auto* row = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    int32_t index = lv_obj_get_index(row);
    if (index < 0 || index >= static_cast<int32_t>(ctx->networks.size()) || g_wifi_config_busy) {
        return;
    }
    const auto& network = ctx->networks[index];
    if (!network.supported) {
        lv_label_set_text(ctx->status, "暂不支持企业认证的WiFi");
        return;
    }

    ctx->selected = network;
    ctx->manual_entry = false;
    lv_label_set_text_fmt(ctx->ssid_label, "WiFi: %s", network.ssid.c_str());
    lv_textarea_set_text(ctx->password, "");
    if (network.secured) {
        WifiConfigShowPage(ctx, WifiConfigPage::kPassword);
    } else if (ctx->api_keys_configured) {
        WifiConfigStartConnect(ctx);
    } else {
        WifiConfigShowPage(ctx, WifiConfigPage::kApiKeys);
    }
}

void WifiConfigRebuildNetworkList(WifiConfigUiContext* ctx) {
    auto* theme = ctx->theme;
    const int32_t scroll_y = lv_obj_get_scroll_y(ctx->network_list);
    lv_obj_clean(ctx->network_list);

    for (const auto& network : ctx->networks) {
        auto row = lv_button_create(ctx->network_list);
        lv_obj_set_size(row, lv_pct(100), 60);
        lv_obj_set_style_radius(row, theme->spacing(4), 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_bg_color(row, theme->chat_background_color(), 0);
        lv_obj_set_style_text_color(row, theme->text_color(), 0);
        lv_obj_set_style_text_opa(row, network.supported ? LV_OPA_COVER : LV_OPA_50, 0);
        lv_obj_set_style_pad_hor(row, theme->spacing(6), 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_set_style_pad_column(row, theme->spacing(6), 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(row, WifiConfigNetworkClicked, LV_EVENT_CLICKED, ctx);

        auto signal = lv_label_create(row);
        lv_obj_set_style_text_font(signal, ctx->icon_font, 0);
        lv_label_set_text(signal, WifiConfigSignalIcon(network.rssi));

        auto name = lv_label_create(row);
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_height(name, lv_font_get_line_height(lv_obj_get_style_text_font(name, LV_PART_MAIN)));
        lv_obj_set_flex_grow(name, 1);
        lv_label_set_text(name, network.ssid.c_str());

        if (network.secured) {
            auto lock_icon = lv_label_create(row);
            lv_obj_set_style_text_font(lock_icon, ctx->icon_font, 0);
            lv_label_set_text(lock_icon, FONT_AWESOME_LOCK);
        }
    }

    lv_obj_update_layout(ctx->network_list);
    lv_obj_scroll_to_y(ctx->network_list, scroll_y, LV_ANIM_OFF);
}

// Picks up new scan results and reflects a running connect task in the buttons.
void WifiConfigTimerCallback(lv_timer_t* timer) {
    auto* ctx = static_cast<WifiConfigUiContext*>(lv_timer_get_user_data(timer));
    const bool busy = g_wifi_config_busy;
    lv_obj_set_state(ctx->connect_btn, LV_STATE_DISABLED, busy);
    lv_obj_set_state(ctx->close_hotspot_btn, LV_STATE_DISABLED, busy);
    if (busy || ctx->page != WifiConfigPage::kNetworks || !ctx->callbacks.get_networks) {
        return;
    }

    // Never replace the rows under the user's finger.
    if (lv_obj_is_scrolling(ctx->network_list)) {
        return;
    }
    for (auto* indev = lv_indev_get_next(nullptr); indev != nullptr; indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) {
            return;
        }
    }

    std::vector<WifiNetworkInfo> networks;
    const uint32_t scan_count = ctx->callbacks.get_networks(networks);
    if (scan_count == ctx->scan_count) {
        return;
    }
    ctx->scan_count = scan_count;
    ctx->networks = std::move(networks);
    WifiConfigRebuildNetworkList(ctx);
    lv_label_set_text(ctx->status, ctx->networks.empty() ? "未找到WiFi，请点击刷新"
                                                         : "请选择WiFi，仅支持2.4G网络");
}

static constexpr const char* KEY_SHIFT = "SH";
static constexpr const char* KEY_BACKSPACE = "BK";
static constexpr const char* KEY_SPACE = "␣";
static constexpr const char* KEY_SHIFT_ICON = FONT_AWESOME_KEYBOARD_SHIFT;
static constexpr const char* KEY_BACKSPACE_ICON = FONT_AWESOME_KEYBOARD_BACKSPACE;
static constexpr const char* KEY_CLOSE_ICON = FONT_AWESOME_KEYBOARD_CLOSE;

// Fonts tried in order: theme font, glyphs built in for this panel, then the full
// Chinese font of the assets partition, which network names may need.
lv_font_t* GetWifiConfigTextFont(const lv_font_t* base_font) {
    static lv_font_t wifi_text_font;
    static lv_font_t wifi_builtin_font;
    static std::unique_ptr<LvglCBinFont> full_font;

    // Looked up every time, since an assets update may have moved the data.
    void* data = nullptr;
    size_t size = 0;
    std::unique_ptr<LvglCBinFont> font;
    if (Assets::GetInstance().GetAssetData("font_puhui_common_30_4.bin", data, size)) {
        font = std::make_unique<LvglCBinFont>(data);
    }
    wifi_builtin_font = font_wifi_config_30_4;
    wifi_builtin_font.fallback = font != nullptr ? font->font() : nullptr;
    wifi_text_font = *base_font;
    wifi_text_font.fallback = &wifi_builtin_font;
    full_font = std::move(font);
    return &wifi_text_font;
}

// Persist an API key into the NVS namespace its consumer reads from
// (see infini_ai_config_loader.cc: namespaces "llm"/"asr"/"tts", key "api_key").
void SaveApiKey(const char* ns, const std::string& value) {
    if (value.empty()) {
        return;
    }
    Settings settings(ns, true);
    settings.SetString("api_key", value);
}

bool AreApiKeysConfigured() {
    infini_ai::Config config;
    std::string system_prompt;
    std::string error;
    return LoadInfiniAiConfig(config, system_prompt, error);
}

void WifiConfigConnectTask(void* arg) {
    {
        std::unique_ptr<WifiConfigTaskParams> params(static_cast<WifiConfigTaskParams*>(arg));
        // Save the API keys before connecting so they are in place once the device
        // switches to station mode and starts a session. Empty keys are left alone.
        SaveApiKey("llm", params->llm_api_key);
        SaveApiKey("asr", params->asr_api_key);
        SaveApiKey("tts", params->tts_api_key);
        bool success = params->connect && params->connect(params->ssid, params->password);
        auto* display = params->display;
        auto* failure_message = params->failure_message;
        g_wifi_config_busy = false;
        Application::GetInstance().Schedule([display, success, failure_message]() {
            if (display == nullptr) {
                return;
            }
            if (success) {
                display->ShowNotification("WiFi连接成功", 5000);
                display->HideWifiConfigButton();
            } else {
                display->SetWifiConfigStatus(failure_message);
                display->ShowNotification(failure_message, 6000);
            }
        });
    }
    vTaskDelete(NULL);  // never returns, so everything above must be destroyed by now
}

void WifiConfigCloseHotspotTask(void* arg) {
    {
        std::unique_ptr<WifiConfigCloseTaskParams> params(static_cast<WifiConfigCloseTaskParams*>(arg));
        if (params->close_hotspot) {
            params->close_hotspot();
        }
        g_wifi_config_busy = false;
    }
    vTaskDelete(NULL);
}

// Validates the input and connects in a background task.
void WifiConfigStartConnect(WifiConfigUiContext* ctx) {
    const std::string ssid = ctx->manual_entry ? lv_textarea_get_text(ctx->ssid) : ctx->selected.ssid;
    const std::string password = lv_textarea_get_text(ctx->password);
    const std::string llm_key = lv_textarea_get_text(ctx->llm_api_key);
    const std::string asr_key = lv_textarea_get_text(ctx->asr_api_key);
    const std::string tts_key = lv_textarea_get_text(ctx->tts_api_key);

    if (ssid.empty()) {
        lv_label_set_text(ctx->status, "SSID不能为空");
        return;
    }
    if (!ctx->manual_entry && ctx->selected.secured && password.empty()) {
        lv_label_set_text(ctx->status, "密码不能为空");
        return;
    }
    if (!ctx->api_keys_configured && (llm_key.empty() || asr_key.empty() || tts_key.empty())) {
        lv_label_set_text(ctx->status, "请填写所有 API Key");
        return;
    }
    if (!ctx->callbacks.connect) {
        lv_label_set_text(ctx->status, "WiFi连接接口不可用");
        return;
    }
    if (g_wifi_config_busy.exchange(true)) {
        return;
    }

    lv_label_set_text(ctx->status, "正在连接，请稍候...");
    lv_obj_add_state(ctx->connect_btn, LV_STATE_DISABLED);

    auto* params = new WifiConfigTaskParams();
    params->display = ctx->display;
    params->connect = ctx->callbacks.connect;
    params->ssid = ssid;
    params->password = password;
    params->llm_api_key = llm_key;
    params->asr_api_key = asr_key;
    params->tts_api_key = tts_key;
    params->failure_message = ctx->manual_entry ? "WiFi连接失败，请检查SSID和密码" : "WiFi连接失败，请检查密码";
    if (xTaskCreate(WifiConfigConnectTask, "wifi_cfg_ui", 6144, params, 3, NULL) != pdPASS) {
        delete params;
        g_wifi_config_busy = false;
        lv_label_set_text(ctx->status, "连接任务启动失败");
    }
}
}  // namespace

void LcdDisplay::InitializeLcdThemes() {
    auto text_font = std::make_shared<LvglBuiltInFont>(&BUILTIN_TEXT_FONT);
    auto icon_font = std::make_shared<LvglBuiltInFont>(&BUILTIN_ICON_FONT);
    auto large_icon_font = std::make_shared<LvglBuiltInFont>(&font_awesome_30_4);

    // light theme
    auto light_theme = new LvglTheme("light");
    light_theme->set_background_color(lv_color_hex(0xFFFFFF));
    light_theme->set_text_color(lv_color_hex(0x000000));
    light_theme->set_chat_background_color(lv_color_hex(0xE0E0E0));
    light_theme->set_user_bubble_color(lv_color_hex(0x00FF00));
    light_theme->set_assistant_bubble_color(lv_color_hex(0xDDDDDD));
    light_theme->set_system_bubble_color(lv_color_hex(0xFFFFFF));
    light_theme->set_system_text_color(lv_color_hex(0x000000));
    light_theme->set_border_color(lv_color_hex(0x000000));
    light_theme->set_low_battery_color(lv_color_hex(0x000000));
    light_theme->set_text_font(text_font);
    light_theme->set_icon_font(icon_font);
    light_theme->set_large_icon_font(large_icon_font);

    // dark theme
    auto dark_theme = new LvglTheme("dark");
    dark_theme->set_background_color(lv_color_hex(0x000000));
    dark_theme->set_text_color(lv_color_hex(0xFFFFFF));
    dark_theme->set_chat_background_color(lv_color_hex(0x1F1F1F));
    dark_theme->set_user_bubble_color(lv_color_hex(0x00FF00));
    dark_theme->set_assistant_bubble_color(lv_color_hex(0x222222));
    dark_theme->set_system_bubble_color(lv_color_hex(0x000000));
    dark_theme->set_system_text_color(lv_color_hex(0xFFFFFF));
    dark_theme->set_border_color(lv_color_hex(0xFFFFFF));
    dark_theme->set_low_battery_color(lv_color_hex(0xFF0000));
    dark_theme->set_text_font(text_font);
    dark_theme->set_icon_font(icon_font);
    dark_theme->set_large_icon_font(large_icon_font);

    auto& theme_manager = LvglThemeManager::GetInstance();
    theme_manager.RegisterTheme("light", light_theme);
    theme_manager.RegisterTheme("dark", dark_theme);
}

LcdDisplay::LcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width, int height)
    : panel_io_(panel_io), panel_(panel) {
    width_ = width;
    height_ = height;

    // Initialize LCD themes
    InitializeLcdThemes();

    // Load theme from settings
    Settings settings("display", false);
    std::string theme_name = settings.GetString("theme", "light");
    current_theme_ = LvglThemeManager::GetInstance().GetTheme(theme_name);

    // Create a timer to hide the preview image
    esp_timer_create_args_t preview_timer_args = {
        .callback = [](void* arg) {
            LcdDisplay* display = static_cast<LcdDisplay*>(arg);
            display->SetPreviewImage(nullptr);
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "preview_timer",
        .skip_unhandled_events = false,
    };
    esp_timer_create(&preview_timer_args, &preview_timer_);
}

SpiLcdDisplay::SpiLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                           int width, int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y, bool swap_xy)
    : LcdDisplay(panel_io, panel, width, height) {

    // draw white
    std::vector<uint16_t> buffer(width_, 0xFFFF);
    for (int y = 0; y < height_; y++) {
        esp_lcd_panel_draw_bitmap(panel_, 0, y, width_, y + 1, buffer.data());
    }

    // Set the display to on
    ESP_LOGI(TAG, "Turning display on");
    {
        esp_err_t __err = esp_lcd_panel_disp_on_off(panel_, true);
        if (__err == ESP_ERR_NOT_SUPPORTED) {
            ESP_LOGW(TAG, "Panel does not support disp_on_off; assuming ON");
        } else {
            ESP_ERROR_CHECK(__err);
        }
    }

    ESP_LOGI(TAG, "Initialize LVGL library");
    lv_init();

#if CONFIG_SPIRAM
    // lv image cache, currently only PNG is supported
    size_t psram_size_mb = esp_psram_get_size() / 1024 / 1024;
    if (psram_size_mb >= 8) {
        lv_image_cache_resize(2 * 1024 * 1024, true);
        ESP_LOGI(TAG, "Use 2MB of PSRAM for image cache");
    } else if (psram_size_mb >= 2) {
        lv_image_cache_resize(512 * 1024, true);
        ESP_LOGI(TAG, "Use 512KB of PSRAM for image cache");
    }
#endif

    ESP_LOGI(TAG, "Initialize LVGL port");
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_priority = 1;
#if CONFIG_SOC_CPU_CORES_NUM > 1
    port_cfg.task_affinity = 1;
#endif
    lvgl_port_init(&port_cfg);

    ESP_LOGI(TAG, "Adding LCD display");
    const lvgl_port_display_cfg_t display_cfg = {
        .io_handle = panel_io_,
        .panel_handle = panel_,
        .control_handle = nullptr,
        .buffer_size = static_cast<uint32_t>(width_ * 20),
        .double_buffer = false,
        .trans_size = 0,
        .hres = static_cast<uint32_t>(width_),
        .vres = static_cast<uint32_t>(height_),
        .monochrome = false,
        .rotation = {
            .swap_xy = swap_xy,
            .mirror_x = mirror_x,
            .mirror_y = mirror_y,
        },
        .color_format = LV_COLOR_FORMAT_RGB565,
        .flags = {
            .buff_dma = 1,
            .buff_spiram = 0,
            .sw_rotate = 0,
            .swap_bytes = 1,
            .full_refresh = 0,
            .direct_mode = 0,
        },
    };

    display_ = lvgl_port_add_disp(&display_cfg);
    if (display_ == nullptr) {
        ESP_LOGE(TAG, "Failed to add display");
        return;
    }

    if (offset_x != 0 || offset_y != 0) {
        lv_display_set_offset(display_, offset_x, offset_y);
    }
}


// RGB LCD implementation
RgbLcdDisplay::RgbLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                           int width, int height, int offset_x, int offset_y,
                           bool mirror_x, bool mirror_y, bool swap_xy)
    : LcdDisplay(panel_io, panel, width, height) {

    // draw white
    std::vector<uint16_t> buffer(width_, 0xFFFF);
    for (int y = 0; y < height_; y++) {
        esp_lcd_panel_draw_bitmap(panel_, 0, y, width_, y + 1, buffer.data());
    }

    ESP_LOGI(TAG, "Initialize LVGL library");
    lv_init();

    ESP_LOGI(TAG, "Initialize LVGL port");
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_priority = 1;
    port_cfg.timer_period_ms = 50;
    lvgl_port_init(&port_cfg);

    ESP_LOGI(TAG, "Adding LCD display");
    const lvgl_port_display_cfg_t display_cfg = {
        .io_handle = panel_io_,
        .panel_handle = panel_,
        .buffer_size = static_cast<uint32_t>(width_ * 20),
        .double_buffer = true,
        .hres = static_cast<uint32_t>(width_),
        .vres = static_cast<uint32_t>(height_),
        .rotation = {
            .swap_xy = swap_xy,
            .mirror_x = mirror_x,
            .mirror_y = mirror_y,
        },
        .flags = {
            .buff_dma = 1,
            .swap_bytes = 0,
            .full_refresh = 1,
            .direct_mode = 1,
        },
    };

    const lvgl_port_display_rgb_cfg_t rgb_cfg = {
        .flags = {
            .bb_mode = true,
            .avoid_tearing = true,
        }
    };
    
    display_ = lvgl_port_add_disp_rgb(&display_cfg, &rgb_cfg);
    if (display_ == nullptr) {
        ESP_LOGE(TAG, "Failed to add RGB display");
        return;
    }
    
    if (offset_x != 0 || offset_y != 0) {
        lv_display_set_offset(display_, offset_x, offset_y);
    }
}

MipiLcdDisplay::MipiLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                            int width, int height,  int offset_x, int offset_y,
                            bool mirror_x, bool mirror_y, bool swap_xy)
    : LcdDisplay(panel_io, panel, width, height) {

    ESP_LOGI(TAG, "Initialize LVGL library");
    lv_init();

    ESP_LOGI(TAG, "Initialize LVGL port");
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_port_init(&port_cfg);

    ESP_LOGI(TAG, "Adding LCD display");
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = panel_io,
        .panel_handle = panel,
        .control_handle = nullptr,
        .buffer_size = static_cast<uint32_t>(width_ * 50),
        .double_buffer = false,
        .hres = static_cast<uint32_t>(width_),
        .vres = static_cast<uint32_t>(height_),
        .monochrome = false,
        /* Rotation values must be same as used in esp_lcd for initial settings of the screen */
        .rotation = {
            .swap_xy = swap_xy,
            .mirror_x = mirror_x,
            .mirror_y = mirror_y,
        },
        .flags = {
            .buff_dma = true,
            .buff_spiram =false,
            .sw_rotate = true,
        },
    };

    const lvgl_port_display_dsi_cfg_t dpi_cfg = {
        .flags = {
            .avoid_tearing = false,
        }
    };
    display_ = lvgl_port_add_disp_dsi(&disp_cfg, &dpi_cfg);
    if (display_ == nullptr) {
        ESP_LOGE(TAG, "Failed to add display");
        return;
    }

    if (offset_x != 0 || offset_y != 0) {
        lv_display_set_offset(display_, offset_x, offset_y);
    }
}

LcdDisplay::~LcdDisplay() {
    SetPreviewImage(nullptr);
    
    // Clean up GIF controller
    if (gif_controller_) {
        gif_controller_->Stop();
        gif_controller_.reset();
    }
    
    if (preview_timer_ != nullptr) {
        esp_timer_stop(preview_timer_);
        esp_timer_delete(preview_timer_);
    }

    if (preview_image_ != nullptr) {
        lv_obj_del(preview_image_);
    }
    if (chat_message_label_ != nullptr) {
        lv_obj_del(chat_message_label_);
    }
    if (wifi_config_panel_ != nullptr) {
        lv_obj_del(wifi_config_panel_);
        wifi_config_status_label_ = nullptr;
    }
    if (wifi_config_button_ != nullptr) {
        lv_obj_del(wifi_config_button_);
    }
    if (emoji_label_ != nullptr) {
        lv_obj_del(emoji_label_);
    }
    if (emoji_image_ != nullptr) {
        lv_obj_del(emoji_image_);
    }
    if (emoji_box_ != nullptr) {
        lv_obj_del(emoji_box_);
    }
    if (content_ != nullptr) {
        lv_obj_del(content_);
    }
    if (bottom_bar_ != nullptr) {
        lv_obj_del(bottom_bar_);
    }
    if (status_bar_ != nullptr) {
        lv_obj_del(status_bar_);
    }
    if (top_bar_ != nullptr) {
        lv_obj_del(top_bar_);
    }
    if (side_bar_ != nullptr) {
        lv_obj_del(side_bar_);
    }
    if (container_ != nullptr) {
        lv_obj_del(container_);
    }
    if (display_ != nullptr) {
        lv_display_delete(display_);
    }

    if (panel_ != nullptr) {
        esp_lcd_panel_del(panel_);
    }
    if (panel_io_ != nullptr) {
        esp_lcd_panel_io_del(panel_io_);
    }
}

bool LcdDisplay::Lock(int timeout_ms) {
    return lvgl_port_lock(timeout_ms);
}

void LcdDisplay::Unlock() {
    lvgl_port_unlock();
}

#if CONFIG_USE_WECHAT_MESSAGE_STYLE
void LcdDisplay::SetupUI() {
    // Prevent duplicate calls - if already called, return early
    if (setup_ui_called_) {
        ESP_LOGW(TAG, "SetupUI() called multiple times, skipping duplicate call");
        return;
    }
    
    Display::SetupUI();  // Mark SetupUI as called
    DisplayLockGuard lock(this);

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();
    auto large_icon_font = lvgl_theme->large_icon_font()->font();

    auto screen = lv_screen_active();
    lv_obj_set_style_text_font(screen, text_font, 0);
    lv_obj_set_style_text_color(screen, lvgl_theme->text_color(), 0);
    lv_obj_set_style_bg_color(screen, lvgl_theme->background_color(), 0);

    /* Container */
    container_ = lv_obj_create(screen);
    lv_obj_set_size(container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_radius(container_, 0, 0);
    lv_obj_set_flex_flow(container_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(container_, 0, 0);
    lv_obj_set_style_border_width(container_, 0, 0);
    lv_obj_set_style_pad_row(container_, 0, 0);
    lv_obj_set_style_bg_color(container_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_border_color(container_, lvgl_theme->border_color(), 0);

    /* Layer 1: Top bar - for status icons */
    top_bar_ = lv_obj_create(container_);
    lv_obj_set_size(top_bar_, LV_HOR_RES, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(top_bar_, 0, 0);
    lv_obj_set_style_bg_opa(top_bar_, LV_OPA_50, 0);  // 50% opacity background
    lv_obj_set_style_bg_color(top_bar_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_border_width(top_bar_, 0, 0);
    lv_obj_set_style_pad_all(top_bar_, 0, 0);
    lv_obj_set_style_pad_top(top_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_bottom(top_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_left(top_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_pad_right(top_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_flex_flow(top_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_bar_, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(top_bar_, LV_SCROLLBAR_MODE_OFF);

    // Left icon
    network_label_ = lv_label_create(top_bar_);
    lv_label_set_text(network_label_, "");
    lv_obj_set_style_text_font(network_label_, icon_font, 0);
    lv_obj_set_style_text_color(network_label_, lvgl_theme->text_color(), 0);

    // Right icons container
    lv_obj_t* right_icons = lv_obj_create(top_bar_);
    lv_obj_set_size(right_icons, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(right_icons, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(right_icons, 0, 0);
    lv_obj_set_style_pad_all(right_icons, 0, 0);
    lv_obj_set_flex_flow(right_icons, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right_icons, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    mute_label_ = lv_label_create(right_icons);
    lv_label_set_text(mute_label_, "");
    lv_obj_set_style_text_font(mute_label_, icon_font, 0);
    lv_obj_set_style_text_color(mute_label_, lvgl_theme->text_color(), 0);

    battery_label_ = lv_label_create(right_icons);
    lv_label_set_text(battery_label_, "");
    lv_obj_set_style_text_font(battery_label_, icon_font, 0);
    lv_obj_set_style_text_color(battery_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_margin_left(battery_label_, lvgl_theme->spacing(2), 0);

    /* Layer 2: Status bar - for center text labels */
    status_bar_ = lv_obj_create(screen);
    lv_obj_set_size(status_bar_, LV_HOR_RES, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(status_bar_, 0, 0);
    lv_obj_set_style_bg_opa(status_bar_, LV_OPA_TRANSP, 0);  // Transparent background
    lv_obj_set_style_border_width(status_bar_, 0, 0);
    lv_obj_set_style_pad_all(status_bar_, 0, 0);
    lv_obj_set_style_pad_top(status_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_bottom(status_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_scrollbar_mode(status_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(status_bar_, LV_LAYOUT_NONE, 0);  // Use absolute positioning
    lv_obj_align(status_bar_, LV_ALIGN_TOP_MID, 0, 0);  // Overlap with top_bar_

    notification_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(notification_label_, LV_HOR_RES * 0.8);
    lv_obj_set_style_text_align(notification_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(notification_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(notification_label_, "");
    lv_obj_align(notification_label_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);

    status_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(status_label_, LV_HOR_RES * 0.8);
    lv_label_set_long_mode(status_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(status_label_, Lang::Strings::INITIALIZING);
    lv_obj_align(status_label_, LV_ALIGN_CENTER, 0, 0);
    
    /* Content - Chat area */
    content_ = lv_obj_create(container_);
    lv_obj_set_style_radius(content_, 0, 0);
    lv_obj_set_width(content_, LV_HOR_RES);
    lv_obj_set_flex_grow(content_, 1);
    lv_obj_set_style_pad_all(content_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_border_width(content_, 0, 0);
    lv_obj_set_style_bg_color(content_, lvgl_theme->chat_background_color(), 0); // Background for chat area

    // Enable scrolling for chat content
    lv_obj_set_scrollbar_mode(content_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(content_, LV_DIR_VER);
    
    // Create a flex container for chat messages
    lv_obj_set_flex_flow(content_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(content_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(content_, lvgl_theme->spacing(4), 0); // Space between messages

    // We'll create chat messages dynamically in SetChatMessage
    chat_message_label_ = nullptr;

    low_battery_popup_ = lv_obj_create(screen);
    lv_obj_set_scrollbar_mode(low_battery_popup_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(low_battery_popup_, LV_HOR_RES * 0.9, text_font->line_height * 2);
    lv_obj_align(low_battery_popup_, LV_ALIGN_BOTTOM_MID, 0, -lvgl_theme->spacing(4));
    lv_obj_set_style_bg_color(low_battery_popup_, lvgl_theme->low_battery_color(), 0);
    lv_obj_set_style_radius(low_battery_popup_, lvgl_theme->spacing(4), 0);
    low_battery_label_ = lv_label_create(low_battery_popup_);
    lv_label_set_text(low_battery_label_, Lang::Strings::BATTERY_NEED_CHARGE);
    lv_obj_set_style_text_color(low_battery_label_, lv_color_white(), 0);
    lv_obj_center(low_battery_label_);
    lv_obj_add_flag(low_battery_popup_, LV_OBJ_FLAG_HIDDEN);

    emoji_image_ = lv_img_create(screen);
    lv_obj_align(emoji_image_, LV_ALIGN_TOP_MID, 0, text_font->line_height + lvgl_theme->spacing(8));

    // Display AI logo while booting
    emoji_label_ = lv_label_create(screen);
    lv_obj_center(emoji_label_);
    lv_obj_set_style_text_font(emoji_label_, large_icon_font, 0);
    lv_obj_set_style_text_color(emoji_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(emoji_label_, FONT_AWESOME_MICROCHIP_AI);
}
#if CONFIG_IDF_TARGET_ESP32P4
#define  MAX_MESSAGES 40
#else
#define  MAX_MESSAGES 20
#endif
void LcdDisplay::SetChatMessage(const char* role, const char* content) {
    if (!setup_ui_called_) {
        ESP_LOGW(TAG, "SetChatMessage('%s', '%s') called before SetupUI() - message will be lost!", role, content);
    }
    DisplayLockGuard lock(this);
    if (content_ == nullptr) {
        if (setup_ui_called_) {
            ESP_LOGW(TAG, "SetChatMessage('%s', '%s') failed: content_ is nullptr (SetupUI() was called but container not created)", role, content);
        }
        return;
    }
    
    // Check if message count exceeds limit
    uint32_t child_count = lv_obj_get_child_cnt(content_);
    if (child_count >= MAX_MESSAGES) {
        // Delete the oldest message (first child object)
        lv_obj_t* first_child = lv_obj_get_child(content_, 0);
        if (first_child != nullptr) {
            lv_obj_del(first_child);
            // Refresh child count after deletion
            child_count = lv_obj_get_child_cnt(content_);
        }
        // Scroll to the last message immediately (get last_child after deletion)
        if (child_count > 0) {
            lv_obj_t* last_child = lv_obj_get_child(content_, child_count - 1);
            if (last_child != nullptr && lv_obj_is_valid(last_child)) {
                lv_obj_scroll_to_view_recursive(last_child, LV_ANIM_OFF);
            }
        }
    }
    
    // Collapse system messages (if it's a system message, check if the last message is also a system message)
    if (strcmp(role, "system") == 0) {
        // Refresh child count to get accurate count after potential deletion above
        child_count = lv_obj_get_child_cnt(content_);
        if (child_count > 0) {
            // Get the last message container
            lv_obj_t* last_container = lv_obj_get_child(content_, child_count - 1);
            if (last_container != nullptr && lv_obj_is_valid(last_container) && lv_obj_get_child_cnt(last_container) > 0) {
                // Get the bubble inside the container
                lv_obj_t* last_bubble = lv_obj_get_child(last_container, 0);
                if (last_bubble != nullptr && lv_obj_is_valid(last_bubble)) {
                    // Check if bubble type is system message
                    void* bubble_type_ptr = lv_obj_get_user_data(last_bubble);
                    if (bubble_type_ptr != nullptr && strcmp((const char*)bubble_type_ptr, "system") == 0) {
                        // If the last message is also a system message, delete it
                        lv_obj_del(last_container);
                    }
                }
            }
        }
    } else {
        // Hide the centered AI logo
        lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
    }

    // Avoid empty message boxes
    if(strlen(content) == 0) {
        return;
    }

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);

    // Create a message bubble
    lv_obj_t* msg_bubble = lv_obj_create(content_);
    lv_obj_set_style_radius(msg_bubble, 8, 0);
    lv_obj_set_scrollbar_mode(msg_bubble, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_border_width(msg_bubble, 0, 0);
    lv_obj_set_style_pad_all(msg_bubble, lvgl_theme->spacing(4), 0);

    // Create the message text
    lv_obj_t* msg_text = lv_label_create(msg_bubble);
    lv_label_set_text(msg_text, content);
    
    // Calculate bubble width constraints
    lv_coord_t max_width = LV_HOR_RES * 85 / 100 - 16;  // 85% of screen width
    lv_coord_t min_width = 20;  
    
    // Let LVGL calculate the natural text width first
    lv_obj_set_width(msg_text, LV_SIZE_CONTENT);
    lv_obj_update_layout(msg_text);
    lv_coord_t text_width = lv_obj_get_width(msg_text);
    
    // Ensure text width is not less than minimum width
    if (text_width < min_width) {
        text_width = min_width;
    }

    // Constrain to max width
    lv_coord_t bubble_width = (text_width < max_width) ? text_width : max_width;
    
    // Set message text width
    lv_obj_set_width(msg_text, bubble_width);
    lv_label_set_long_mode(msg_text, LV_LABEL_LONG_WRAP);

    // Set bubble width
    lv_obj_set_width(msg_bubble, bubble_width);
    lv_obj_set_height(msg_bubble, LV_SIZE_CONTENT);

    // Set alignment and style based on message role
    if (strcmp(role, "user") == 0) {
        // User messages are right-aligned with green background
        lv_obj_set_style_bg_color(msg_bubble, lvgl_theme->user_bubble_color(), 0);
        lv_obj_set_style_bg_opa(msg_bubble, LV_OPA_70, 0);
        // Set text color for contrast
        lv_obj_set_style_text_color(msg_text, lvgl_theme->text_color(), 0);
        
        // Set custom attribute to mark bubble type
        lv_obj_set_user_data(msg_bubble, (void*)"user");
        
        // Set appropriate width for content
        lv_obj_set_width(msg_bubble, LV_SIZE_CONTENT);
        lv_obj_set_height(msg_bubble, LV_SIZE_CONTENT);
        
        // Don't grow
        lv_obj_set_style_flex_grow(msg_bubble, 0, 0);
    } else if (strcmp(role, "assistant") == 0) {
        // Assistant messages are left-aligned with white background
        lv_obj_set_style_bg_color(msg_bubble, lvgl_theme->assistant_bubble_color(), 0);
        lv_obj_set_style_bg_opa(msg_bubble, LV_OPA_70, 0);
        // Set text color for contrast
        lv_obj_set_style_text_color(msg_text, lvgl_theme->text_color(), 0);
        
        // Set custom attribute to mark bubble type
        lv_obj_set_user_data(msg_bubble, (void*)"assistant");
        
        // Set appropriate width for content
        lv_obj_set_width(msg_bubble, LV_SIZE_CONTENT);
        lv_obj_set_height(msg_bubble, LV_SIZE_CONTENT);
        
        // Don't grow
        lv_obj_set_style_flex_grow(msg_bubble, 0, 0);
    } else if (strcmp(role, "system") == 0) {
        // System messages are center-aligned with light gray background
        lv_obj_set_style_bg_color(msg_bubble, lvgl_theme->system_bubble_color(), 0);
        lv_obj_set_style_bg_opa(msg_bubble, LV_OPA_70, 0);
        // Set text color for contrast
        lv_obj_set_style_text_color(msg_text, lvgl_theme->system_text_color(), 0);
        
        // Set custom attribute to mark bubble type
        lv_obj_set_user_data(msg_bubble, (void*)"system");
        
        // Set appropriate width for content
        lv_obj_set_width(msg_bubble, LV_SIZE_CONTENT);
        lv_obj_set_height(msg_bubble, LV_SIZE_CONTENT);
        
        // Don't grow
        lv_obj_set_style_flex_grow(msg_bubble, 0, 0);
    }
    
    // Create a full-width container for user messages to ensure right alignment
    if (strcmp(role, "user") == 0) {
        // Create a full-width container
        lv_obj_t* container = lv_obj_create(content_);
        lv_obj_set_width(container, LV_HOR_RES);
        lv_obj_set_height(container, LV_SIZE_CONTENT);
        
        // Make container transparent and borderless
        lv_obj_set_style_bg_opa(container, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(container, 0, 0);
        lv_obj_set_style_pad_all(container, 0, 0);
        
        // Move the message bubble into this container
        lv_obj_set_parent(msg_bubble, container);
        
        // Right align the bubble in the container
        lv_obj_align(msg_bubble, LV_ALIGN_RIGHT_MID, -25, 0);
        
        // Auto-scroll to this container
        lv_obj_scroll_to_view_recursive(container, LV_ANIM_ON);
    } else if (strcmp(role, "system") == 0) {
        // Create full-width container for system messages to ensure center alignment
        lv_obj_t* container = lv_obj_create(content_);
        lv_obj_set_width(container, LV_HOR_RES);
        lv_obj_set_height(container, LV_SIZE_CONTENT);
        
        lv_obj_set_style_bg_opa(container, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(container, 0, 0);
        lv_obj_set_style_pad_all(container, 0, 0);
        
        lv_obj_set_parent(msg_bubble, container);
        lv_obj_align(msg_bubble, LV_ALIGN_CENTER, 0, 0);
        lv_obj_scroll_to_view_recursive(container, LV_ANIM_ON);
    } else {
        // For assistant messages
        // Left align assistant messages
        lv_obj_align(msg_bubble, LV_ALIGN_LEFT_MID, 0, 0);

        // Auto-scroll to the message bubble
        lv_obj_scroll_to_view_recursive(msg_bubble, LV_ANIM_ON);
    }
    
    // Store reference to the latest message label
    chat_message_label_ = msg_text;
}

void LcdDisplay::SetPreviewImage(std::unique_ptr<LvglImage> image) {
    DisplayLockGuard lock(this);
    if (content_ == nullptr) {
        return;
    }

    if (image == nullptr) {
        return;
    }
    
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    // Create a message bubble for image preview
    lv_obj_t* img_bubble = lv_obj_create(content_);
    lv_obj_set_style_radius(img_bubble, 8, 0);
    lv_obj_set_scrollbar_mode(img_bubble, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_border_width(img_bubble, 0, 0);
    lv_obj_set_style_pad_all(img_bubble, lvgl_theme->spacing(4), 0);
    
    // Set image bubble background color (similar to system message)
    lv_obj_set_style_bg_color(img_bubble, lvgl_theme->assistant_bubble_color(), 0);
    lv_obj_set_style_bg_opa(img_bubble, LV_OPA_70, 0);
    
    // Set custom attribute to mark bubble type
    lv_obj_set_user_data(img_bubble, (void*)"image");

    // Create the image object inside the bubble
    lv_obj_t* preview_image = lv_image_create(img_bubble);
    
    // Calculate appropriate size for the image
    lv_coord_t max_width = LV_HOR_RES * 70 / 100;  // 70% of screen width
    lv_coord_t max_height = LV_VER_RES * 50 / 100; // 50% of screen height
    
    // Calculate zoom factor to fit within maximum dimensions
    auto img_dsc = image->image_dsc();
    lv_coord_t img_width = img_dsc->header.w;
    lv_coord_t img_height = img_dsc->header.h;
    if (img_width == 0 || img_height == 0) {
        img_width = max_width;
        img_height = max_height;
        ESP_LOGW(TAG, "Invalid image dimensions: %ld x %ld, using default dimensions: %ld x %ld", img_width, img_height, max_width, max_height);
    }
    
    lv_coord_t zoom_w = (max_width * 256) / img_width;
    lv_coord_t zoom_h = (max_height * 256) / img_height;
    lv_coord_t zoom = (zoom_w < zoom_h) ? zoom_w : zoom_h;
    
    // Ensure zoom doesn't exceed 256 (100%)
    if (zoom > 256) zoom = 256;
    
    // Set image properties
    lv_image_set_src(preview_image, img_dsc);
    lv_image_set_scale(preview_image, zoom);
    
    // Add event handler to clean up LvglImage when image is deleted
    // We need to transfer ownership of the unique_ptr to the event callback
    LvglImage* raw_image = image.release(); // Release ownership of smart pointer
    lv_obj_add_event_cb(preview_image, [](lv_event_t* e) {
        LvglImage* img = (LvglImage*)lv_event_get_user_data(e);
        if (img != nullptr) {
            delete img; // Properly release memory by deleting LvglImage object
        }
    }, LV_EVENT_DELETE, (void*)raw_image);
    
    // Calculate actual scaled image dimensions
    lv_coord_t scaled_width = (img_width * zoom) / 256;
    lv_coord_t scaled_height = (img_height * zoom) / 256;
    
    // Set bubble size to be 16 pixels larger than the image (8 pixels on each side)
    lv_obj_set_width(img_bubble, scaled_width + 16);
    lv_obj_set_height(img_bubble, scaled_height + 16);
    
    // Don't grow in flex layout
    lv_obj_set_style_flex_grow(img_bubble, 0, 0);
    
    // Center the image within the bubble
    lv_obj_center(preview_image);
    
    // Left align the image bubble like assistant messages
    lv_obj_align(img_bubble, LV_ALIGN_LEFT_MID, 0, 0);

    // Auto-scroll to the image bubble
    lv_obj_scroll_to_view_recursive(img_bubble, LV_ANIM_ON);
}

void LcdDisplay::ClearChatMessages() {
    DisplayLockGuard lock(this);
    if (content_ == nullptr) {
        return;
    }
    
    // Use lv_obj_clean to delete all children of content_ (chat message bubbles)
    lv_obj_clean(content_);
    
    // Reset chat_message_label_ as it has been deleted
    chat_message_label_ = nullptr;
    
    // Show the centered AI logo (emoji_label_) again
    if (emoji_label_ != nullptr) {
        lv_obj_remove_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
    }
    
    ESP_LOGI(TAG, "Chat messages cleared");
}
#else
void LcdDisplay::SetupUI() {
    // Prevent duplicate calls - if already called, return early
    if (setup_ui_called_) {
        ESP_LOGW(TAG, "SetupUI() called multiple times, skipping duplicate call");
        return;
    }
    
    Display::SetupUI();  // Mark SetupUI as called
    DisplayLockGuard lock(this);
    LvglTheme* lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();
    auto large_icon_font = lvgl_theme->large_icon_font()->font();

    auto screen = lv_screen_active();
    lv_obj_set_style_text_font(screen, text_font, 0);
    lv_obj_set_style_text_color(screen, lvgl_theme->text_color(), 0);
    lv_obj_set_style_bg_color(screen, lvgl_theme->background_color(), 0);

    /* Container - used as background */
    container_ = lv_obj_create(screen);
    lv_obj_set_size(container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_radius(container_, 0, 0);
    lv_obj_set_style_pad_all(container_, 0, 0);
    lv_obj_set_style_border_width(container_, 0, 0);
    lv_obj_set_style_bg_color(container_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_border_color(container_, lvgl_theme->border_color(), 0);

    /* Bottom layer: emoji_box_ - centered display */
    emoji_box_ = lv_obj_create(screen);
    lv_obj_set_size(emoji_box_, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(emoji_box_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(emoji_box_, 0, 0);
    lv_obj_set_style_border_width(emoji_box_, 0, 0);
    lv_obj_align(emoji_box_, LV_ALIGN_CENTER, 0, 0);

    emoji_label_ = lv_label_create(emoji_box_);
    lv_obj_set_style_text_font(emoji_label_, large_icon_font, 0);
    lv_obj_set_style_text_color(emoji_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(emoji_label_, FONT_AWESOME_MICROCHIP_AI);

    emoji_image_ = lv_img_create(emoji_box_);
    lv_obj_center(emoji_image_);
    lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);

    /* Middle layer: preview_image_ - centered display */
    preview_image_ = lv_image_create(screen);
    lv_obj_set_size(preview_image_, width_ / 2, height_ / 2);
    lv_obj_align(preview_image_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);

    /* Layer 1: Top bar - for status icons */
    top_bar_ = lv_obj_create(screen);
    lv_obj_set_size(top_bar_, LV_HOR_RES, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(top_bar_, 0, 0);
    lv_obj_set_style_bg_opa(top_bar_, LV_OPA_50, 0);  // 50% opacity background
    lv_obj_set_style_bg_color(top_bar_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_border_width(top_bar_, 0, 0);
    lv_obj_set_style_pad_all(top_bar_, 0, 0);
    lv_obj_set_style_pad_top(top_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_bottom(top_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_left(top_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_pad_right(top_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_flex_flow(top_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_bar_, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(top_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_align(top_bar_, LV_ALIGN_TOP_MID, 0, 0);

    // Left icon
    network_label_ = lv_label_create(top_bar_);
    lv_label_set_text(network_label_, "");
    lv_obj_set_style_text_font(network_label_, icon_font, 0);
    lv_obj_set_style_text_color(network_label_, lvgl_theme->text_color(), 0);

    // Right icons container
    lv_obj_t* right_icons = lv_obj_create(top_bar_);
    lv_obj_set_size(right_icons, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(right_icons, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(right_icons, 0, 0);
    lv_obj_set_style_pad_all(right_icons, 0, 0);
    lv_obj_set_flex_flow(right_icons, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right_icons, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    mute_label_ = lv_label_create(right_icons);
    lv_label_set_text(mute_label_, "");
    lv_obj_set_style_text_font(mute_label_, icon_font, 0);
    lv_obj_set_style_text_color(mute_label_, lvgl_theme->text_color(), 0);

    battery_label_ = lv_label_create(right_icons);
    lv_label_set_text(battery_label_, "");
    lv_obj_set_style_text_font(battery_label_, icon_font, 0);
    lv_obj_set_style_text_color(battery_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_margin_left(battery_label_, lvgl_theme->spacing(2), 0);

    /* Layer 2: Status bar - for center text labels */
    status_bar_ = lv_obj_create(screen);
    lv_obj_set_size(status_bar_, LV_HOR_RES, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(status_bar_, 0, 0);
    lv_obj_set_style_bg_opa(status_bar_, LV_OPA_TRANSP, 0);  // Transparent background
    lv_obj_set_style_border_width(status_bar_, 0, 0);
    lv_obj_set_style_pad_all(status_bar_, 0, 0);
    lv_obj_set_style_pad_top(status_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_bottom(status_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_scrollbar_mode(status_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(status_bar_, LV_LAYOUT_NONE, 0);  // Use absolute positioning
    lv_obj_align(status_bar_, LV_ALIGN_TOP_MID, 0, 0);  // Overlap with top_bar_

    notification_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(notification_label_, LV_HOR_RES * 0.75);
    lv_obj_set_style_text_align(notification_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(notification_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(notification_label_, "");
    lv_obj_align(notification_label_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);

    status_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(status_label_, LV_HOR_RES * 0.75);
    lv_label_set_long_mode(status_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(status_label_, Lang::Strings::INITIALIZING);
    lv_obj_align(status_label_, LV_ALIGN_CENTER, 0, 0);

#if CONFIG_USE_MULTILINE_CHAT_MESSAGE
    /* Bottom bar - auto height, grows upward with wrapped text */
    bottom_bar_ = lv_obj_create(screen);
    lv_obj_set_width(bottom_bar_, LV_HOR_RES);
    lv_obj_set_height(bottom_bar_, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(bottom_bar_, 0, 0);
    lv_obj_set_style_bg_color(bottom_bar_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_bg_opa(bottom_bar_, LV_OPA_50, 0);
    lv_obj_set_style_text_color(bottom_bar_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_pad_all(bottom_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_border_width(bottom_bar_, 0, 0);
    lv_obj_set_scrollbar_mode(bottom_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, 0);

    /* chat_message_label_ placed in bottom_bar_, multiline wrapped display */
    chat_message_label_ = lv_label_create(bottom_bar_);
    lv_label_set_text(chat_message_label_, "");
    lv_obj_set_width(chat_message_label_, LV_HOR_RES - lvgl_theme->spacing(8));
    lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(chat_message_label_, lvgl_theme->text_color(), 0);
    lv_obj_align(chat_message_label_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);  // Hide until there is content
#else
    /* Top layer: Bottom bar - fixed height at bottom */
    bottom_bar_ = lv_obj_create(screen);
    lv_obj_set_size(bottom_bar_, LV_HOR_RES, text_font->line_height + lvgl_theme->spacing(8));
    lv_obj_set_style_radius(bottom_bar_, 0, 0);
    lv_obj_set_style_bg_color(bottom_bar_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_text_color(bottom_bar_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_pad_all(bottom_bar_, 0, 0);
    lv_obj_set_style_pad_left(bottom_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_pad_right(bottom_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_border_width(bottom_bar_, 0, 0);
    lv_obj_set_scrollbar_mode(bottom_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, 0);

    /* chat_message_label_ placed in bottom_bar_, single-line horizontal scroll */
    chat_message_label_ = lv_label_create(bottom_bar_);
    lv_label_set_text(chat_message_label_, "");
    lv_obj_set_width(chat_message_label_, LV_HOR_RES - lvgl_theme->spacing(8));
    lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(chat_message_label_, lvgl_theme->text_color(), 0);
    lv_obj_align(chat_message_label_, LV_ALIGN_CENTER, 0, 0);

    // Start scrolling after a delay (short text won't scroll)
    static lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_delay(&a, 1000);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_obj_set_style_anim(chat_message_label_, &a, LV_PART_MAIN);
    lv_obj_set_style_anim_duration(chat_message_label_, lv_anim_speed_clamped(60, 300, 60000), LV_PART_MAIN);
    lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);  // Hide until there is content
#endif

    low_battery_popup_ = lv_obj_create(screen);
    lv_obj_set_scrollbar_mode(low_battery_popup_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(low_battery_popup_, LV_HOR_RES * 0.9, text_font->line_height * 2);
    lv_obj_align(low_battery_popup_, LV_ALIGN_BOTTOM_MID, 0, -lvgl_theme->spacing(4));
    lv_obj_set_style_bg_color(low_battery_popup_, lvgl_theme->low_battery_color(), 0);
    lv_obj_set_style_radius(low_battery_popup_, lvgl_theme->spacing(4), 0);
    
    low_battery_label_ = lv_label_create(low_battery_popup_);
    lv_label_set_text(low_battery_label_, Lang::Strings::BATTERY_NEED_CHARGE);
    lv_obj_set_style_text_color(low_battery_label_, lv_color_white(), 0);
    lv_obj_center(low_battery_label_);
    lv_obj_add_flag(low_battery_popup_, LV_OBJ_FLAG_HIDDEN);
}

void LcdDisplay::SetPreviewImage(std::unique_ptr<LvglImage> image) {
    DisplayLockGuard lock(this);
    if (preview_image_ == nullptr) {
        ESP_LOGE(TAG, "Preview image is not initialized");
        return;
    }

    if (image == nullptr) {
        esp_timer_stop(preview_timer_);
        lv_obj_remove_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
        preview_image_cached_.reset();
        if (gif_controller_) {
            gif_controller_->Start();
        }
        return;
    }

    preview_image_cached_ = std::move(image);
    auto img_dsc = preview_image_cached_->image_dsc();
    lv_image_set_src(preview_image_, img_dsc);
    if (img_dsc->header.w > 0 && img_dsc->header.h > 0) {
        // zoom factor 0.5
        lv_image_set_scale(preview_image_, 128 * width_ / img_dsc->header.w);
    }

    // Hide emoji_box_
    if (gif_controller_) {
        gif_controller_->Stop();
    }
    lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
    esp_timer_stop(preview_timer_);
    ESP_ERROR_CHECK(esp_timer_start_once(preview_timer_, PREVIEW_IMAGE_DURATION_MS * 1000));
}

void LcdDisplay::SetChatMessage(const char* role, const char* content) {
    if (!setup_ui_called_) {
        ESP_LOGW(TAG, "SetChatMessage('%s', '%s') called before SetupUI() - message will be lost!", role, content);
    }
    DisplayLockGuard lock(this);
    if (chat_message_label_ == nullptr) {
        if (setup_ui_called_) {
            ESP_LOGW(TAG, "SetChatMessage('%s', '%s') failed: chat_message_label_ is nullptr (SetupUI() was called but label not created)", role, content);
        }
        return;
    }
    lv_label_set_text(chat_message_label_, content);
    // Show bottom_bar_ only when there is content (and subtitle is not globally hidden)
    if (bottom_bar_ != nullptr) {
        if (content == nullptr || content[0] == '\0') {
            lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
        } else if (!hide_subtitle_) {
            lv_obj_remove_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
        }
    }
#if CONFIG_USE_MULTILINE_CHAT_MESSAGE
    // Re-align bottom_bar_ after text change so it stays anchored to the bottom
    // as its height adapts to the wrapped content.
    if (bottom_bar_ != nullptr) {
        lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, 0);
    }
#endif
}

void LcdDisplay::ClearChatMessages() {
    DisplayLockGuard lock(this);
    // In non-wechat mode, just clear the chat message label and hide the bar
    if (chat_message_label_ != nullptr) {
        lv_label_set_text(chat_message_label_, "");
    }
    if (bottom_bar_ != nullptr) {
        lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    }
}
#endif

void LcdDisplay::ShowWifiConfigButton(const WifiConfigCallbacks& callbacks) {
    DisplayLockGuard lock(this);
    wifi_config_callbacks_ = callbacks;
    if (wifi_config_button_ != nullptr) {
        lv_obj_remove_flag(wifi_config_button_, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto screen = lv_screen_active();
    wifi_config_button_ = lv_button_create(screen);
    lv_obj_set_size(wifi_config_button_, 84, 40);
    lv_obj_align(wifi_config_button_, LV_ALIGN_BOTTOM_RIGHT, -lvgl_theme->spacing(4), -lvgl_theme->spacing(4));
    lv_obj_set_style_radius(wifi_config_button_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_bg_color(wifi_config_button_, lv_color_hex(0x2563EB), 0);
    lv_obj_set_style_border_width(wifi_config_button_, 0, 0);
    lv_obj_set_style_shadow_width(wifi_config_button_, 0, 0);

    auto label = lv_label_create(wifi_config_button_);
    lv_label_set_text(label, "设置");
    lv_obj_set_style_text_font(label, GetWifiConfigTextFont(lvgl_theme->text_font()->font()), 0);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_center(label);

    lv_obj_add_event_cb(wifi_config_button_, [](lv_event_t* e) {
        auto* display = static_cast<LcdDisplay*>(lv_event_get_user_data(e));
        display->ShowWifiConfigPanel();
    }, LV_EVENT_CLICKED, this);
}

void LcdDisplay::HideWifiConfigButton() {
    DisplayLockGuard lock(this);
    if (wifi_config_panel_ != nullptr) {
        lv_obj_del(wifi_config_panel_);
        wifi_config_panel_ = nullptr;
        wifi_config_status_label_ = nullptr;
    }
    if (wifi_config_button_ != nullptr) {
        lv_obj_del(wifi_config_button_);
        wifi_config_button_ = nullptr;
    }
    wifi_config_callbacks_ = {};
}

void LcdDisplay::ShowWifiConfigPanel() {
#if LV_USE_TEXTAREA
    DisplayLockGuard lock(this);
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = GetWifiConfigTextFont(lvgl_theme->text_font()->font());
    auto icon_font = lvgl_theme->icon_font()->font();
    auto screen = lv_screen_active();

    if (wifi_config_panel_ != nullptr) {
        lv_obj_move_foreground(wifi_config_panel_);
        return;
    }

    wifi_config_panel_ = lv_obj_create(screen);
    lv_obj_set_size(wifi_config_panel_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_radius(wifi_config_panel_, 0, 0);
    lv_obj_set_style_border_width(wifi_config_panel_, 0, 0);
    lv_obj_set_style_pad_top(wifi_config_panel_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_pad_bottom(wifi_config_panel_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_pad_left(wifi_config_panel_, 0, 0);
    lv_obj_set_style_pad_right(wifi_config_panel_, 0, 0);
    lv_obj_set_style_bg_color(wifi_config_panel_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_text_color(wifi_config_panel_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_text_font(wifi_config_panel_, text_font, 0);
    lv_obj_set_flex_flow(wifi_config_panel_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(wifi_config_panel_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(wifi_config_panel_, lvgl_theme->spacing(3), 0);
    lv_obj_set_scrollbar_mode(wifi_config_panel_, LV_SCROLLBAR_MODE_OFF);

    auto* ctx = new WifiConfigUiContext();
    ctx->display = this;
    ctx->callbacks = wifi_config_callbacks_;
    ctx->theme = lvgl_theme;
    ctx->icon_font = icon_font;
    ctx->api_keys_configured = AreApiKeysConfigured();
    lv_obj_add_event_cb(wifi_config_panel_, [](lv_event_t* e) {
        auto* ctx = static_cast<WifiConfigUiContext*>(lv_event_get_user_data(e));
        if (ctx->timer != nullptr) {
            lv_timer_delete(ctx->timer);
        }
        delete ctx;
    }, LV_EVENT_DELETE, ctx);

    auto header = lv_obj_create(wifi_config_panel_);
    lv_obj_set_width(header, LV_HOR_RES - lvgl_theme->spacing(8));
    lv_obj_set_height(header, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    auto title = lv_label_create(header);
    lv_label_set_text(title, "连接WiFi");

    auto close_btn = lv_button_create(header);
    lv_obj_set_size(close_btn, 40, 32);
    auto close_label = lv_label_create(close_btn);
    lv_label_set_text(close_label, KEY_CLOSE_ICON);
    lv_obj_set_style_text_font(close_label, icon_font, 0);
    lv_obj_center(close_label);
    lv_obj_add_event_cb(close_btn, [](lv_event_t* e) {
        auto* display = static_cast<LcdDisplay*>(lv_event_get_user_data(e));
        if (display->wifi_config_panel_ != nullptr) {
            lv_obj_del(display->wifi_config_panel_);
            display->wifi_config_panel_ = nullptr;
            display->wifi_config_status_label_ = nullptr;
        }
    }, LV_EVENT_CLICKED, this);

    ctx->status = lv_label_create(wifi_config_panel_);
    wifi_config_status_label_ = ctx->status;
    lv_obj_set_width(ctx->status, LV_HOR_RES - lvgl_theme->spacing(8));
    lv_label_set_long_mode(ctx->status, LV_LABEL_LONG_WRAP);

    // Only one page is shown at a time; the keyboard below the last two is shared.
    ctx->network_list = lv_obj_create(wifi_config_panel_);
    lv_obj_set_width(ctx->network_list, LV_HOR_RES - lvgl_theme->spacing(8));
    lv_obj_set_flex_grow(ctx->network_list, 1);
    lv_obj_set_style_bg_opa(ctx->network_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ctx->network_list, 0, 0);
    lv_obj_set_style_pad_all(ctx->network_list, 0, 0);
    lv_obj_set_style_pad_row(ctx->network_list, lvgl_theme->spacing(3), 0);
    lv_obj_set_flex_flow(ctx->network_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(ctx->network_list, LV_DIR_VER);

    auto make_page = [this, lvgl_theme]() {
        auto page = lv_obj_create(wifi_config_panel_);
        lv_obj_set_width(page, LV_HOR_RES);
        lv_obj_set_height(page, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(page, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(page, 0, 0);
        lv_obj_set_style_pad_all(page, 0, 0);
        lv_obj_set_style_pad_row(page, lvgl_theme->spacing(2), 0);
        lv_obj_set_flex_flow(page, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(page, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_scrollbar_mode(page, LV_SCROLLBAR_MODE_OFF);
        return page;
    };
    ctx->password_page = make_page();
    ctx->api_keys_page = make_page();

    auto make_textarea = [ctx, lvgl_theme](lv_obj_t* parent, const char* placeholder, bool password) {
        auto ta = lv_textarea_create(parent);
        lv_obj_set_width(ta, LV_HOR_RES - lvgl_theme->spacing(8));
        lv_obj_set_height(ta, 42);
        lv_textarea_set_one_line(ta, true);
        lv_textarea_set_placeholder_text(ta, placeholder);
        lv_textarea_set_password_mode(ta, password);
        lv_obj_set_style_radius(ta, lvgl_theme->spacing(2), 0);
        lv_obj_set_style_border_width(ta, 1, 0);
        lv_obj_set_style_pad_all(ta, lvgl_theme->spacing(2), 0);
        lv_obj_add_event_cb(ta, [](lv_event_t* e) {
            auto* ctx = static_cast<WifiConfigUiContext*>(lv_event_get_user_data(e));
            WifiConfigSetActive(ctx, static_cast<lv_obj_t*>(lv_event_get_target(e)));
        }, LV_EVENT_FOCUSED, ctx);
        return ta;
    };

    ctx->ssid_label = lv_label_create(ctx->password_page);
    lv_label_set_long_mode(ctx->ssid_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(ctx->ssid_label, LV_HOR_RES - lvgl_theme->spacing(8), lv_font_get_line_height(text_font));
    ctx->ssid = make_textarea(ctx->password_page, "SSID", false);

    auto password_row = lv_obj_create(ctx->password_page);
    lv_obj_set_size(password_row, LV_HOR_RES - lvgl_theme->spacing(8), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(password_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(password_row, 0, 0);
    lv_obj_set_style_pad_all(password_row, 0, 0);
    lv_obj_set_style_pad_column(password_row, lvgl_theme->spacing(2), 0);
    lv_obj_set_flex_flow(password_row, LV_FLEX_FLOW_ROW);
    ctx->password = make_textarea(password_row, "密码", true);
    lv_obj_set_flex_grow(ctx->password, 1);

    auto password_toggle = lv_button_create(password_row);
    lv_obj_set_size(password_toggle, 84, 42);
    lv_obj_set_style_pad_all(password_toggle, 0, 0);
    lv_obj_remove_flag(password_toggle, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    ctx->password_toggle_label = lv_label_create(password_toggle);
    lv_label_set_text(ctx->password_toggle_label, "显示");
    lv_obj_center(ctx->password_toggle_label);
    lv_obj_add_event_cb(password_toggle, [](lv_event_t* e) {
        auto* ctx = static_cast<WifiConfigUiContext*>(lv_event_get_user_data(e));
        const bool hide = !lv_textarea_get_password_mode(ctx->password);
        lv_textarea_set_password_mode(ctx->password, hide);
        lv_label_set_text(ctx->password_toggle_label, hide ? "显示" : "隐藏");
    }, LV_EVENT_CLICKED, ctx);

    ctx->llm_api_key = make_textarea(ctx->api_keys_page, "LLM API Key", false);
    ctx->asr_api_key = make_textarea(ctx->api_keys_page, "ASR API Key", false);
    ctx->tts_api_key = make_textarea(ctx->api_keys_page, "TTS API Key", false);

    // Checkbox: reuse the ASR key for TTS so the user only types it once.
    ctx->tts_same_as_asr = lv_checkbox_create(ctx->api_keys_page);
    lv_checkbox_set_text(ctx->tts_same_as_asr, "TTS和ASR API Key相同");
    lv_obj_add_event_cb(ctx->tts_same_as_asr, [](lv_event_t* e) {
        auto* ctx = static_cast<WifiConfigUiContext*>(lv_event_get_user_data(e));
        bool same = lv_obj_has_state(ctx->tts_same_as_asr, LV_STATE_CHECKED);
        if (same) {
            lv_textarea_set_text(ctx->tts_api_key, lv_textarea_get_text(ctx->asr_api_key));
            lv_obj_add_state(ctx->tts_api_key, LV_STATE_DISABLED);
            if (ctx->active == ctx->tts_api_key) {
                WifiConfigSetActive(ctx, ctx->asr_api_key);
            }
        } else {
            lv_obj_remove_state(ctx->tts_api_key, LV_STATE_DISABLED);
        }
    }, LV_EVENT_VALUE_CHANGED, ctx);

    // While "same as ASR" is checked, keep the TTS field mirroring the ASR field.
    lv_obj_add_event_cb(ctx->asr_api_key, [](lv_event_t* e) {
        auto* ctx = static_cast<WifiConfigUiContext*>(lv_event_get_user_data(e));
        if (lv_obj_has_state(ctx->tts_same_as_asr, LV_STATE_CHECKED)) {
            lv_textarea_set_text(ctx->tts_api_key, lv_textarea_get_text(ctx->asr_api_key));
        }
    }, LV_EVENT_VALUE_CHANGED, ctx);

    auto keyboard = lv_obj_create(wifi_config_panel_);
    ctx->keyboard = keyboard;
    lv_obj_set_width(keyboard, LV_HOR_RES);
    lv_obj_set_flex_grow(keyboard, 1);
    lv_obj_set_style_bg_opa(keyboard, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(keyboard, 0, 0);
    lv_obj_set_style_pad_all(keyboard, 0, 0);
    lv_obj_set_style_pad_row(keyboard, 4, 0);
    lv_obj_set_flex_flow(keyboard, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(keyboard, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(keyboard, LV_SCROLLBAR_MODE_OFF);

    const lv_coord_t key_gap = 2;
    lv_coord_t key_size = (LV_HOR_RES - key_gap * 9) / 10;

    auto key_event = [](lv_event_t* e) {
        auto* ctx = static_cast<WifiConfigUiContext*>(lv_event_get_user_data(e));
        if (ctx->active == nullptr) {
            return;
        }
        auto* btn = static_cast<lv_obj_t*>(lv_event_get_target(e));
        auto* label = lv_obj_get_child(btn, 0);
        const char* text = lv_label_get_text(label);
        if (strcmp(text, KEY_BACKSPACE) == 0 || strcmp(text, KEY_BACKSPACE_ICON) == 0) {
            lv_textarea_delete_char(ctx->active);
        } else if (strcmp(text, KEY_SPACE) == 0) {
            lv_textarea_add_text(ctx->active, " ");
        } else if (strcmp(text, KEY_SHIFT) == 0 || strcmp(text, KEY_SHIFT_ICON) == 0) {
            ctx->uppercase = !ctx->uppercase;
            for (auto* letter_btn : ctx->letter_buttons) {
                auto* letter_label = lv_obj_get_child(letter_btn, 0);
                const char* letter = lv_label_get_text(letter_label);
                char updated[2] = {letter[0], '\0'};
                if (updated[0] >= 'a' && updated[0] <= 'z') {
                    updated[0] = updated[0] - 'a' + 'A';
                } else if (updated[0] >= 'A' && updated[0] <= 'Z') {
                    updated[0] = updated[0] - 'A' + 'a';
                }
                lv_label_set_text(letter_label, updated);
            }
        } else {
            lv_textarea_add_text(ctx->active, text);
        }
    };

    auto add_row = [keyboard, ctx, key_event, lvgl_theme, text_font, icon_font, key_size, key_gap](const char* keys[], size_t count) {
        auto row = lv_obj_create(keyboard);
        lv_obj_set_width(row, LV_HOR_RES);
        lv_obj_set_height(row, key_size);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_style_pad_column(row, key_gap, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        for (size_t i = 0; i < count; ++i) {
            auto btn = lv_button_create(row);
            lv_obj_set_size(btn, key_size, key_size);
            lv_obj_set_style_radius(btn, lvgl_theme->spacing(1), 0);
            lv_obj_set_style_pad_all(btn, 0, 0);
            lv_obj_set_style_shadow_width(btn, 0, 0);
            // Keep the focus (and cursor) in the text field while typing.
            lv_obj_remove_flag(btn, LV_OBJ_FLAG_CLICK_FOCUSABLE);
            if (strcmp(keys[i], KEY_SHIFT) == 0 || strcmp(keys[i], KEY_BACKSPACE) == 0 || strcmp(keys[i], KEY_SPACE) == 0) {
                lv_obj_set_style_bg_color(btn, lv_color_hex(0x4B5563), 0);
            }
            auto label = lv_label_create(btn);
            if (strcmp(keys[i], KEY_SHIFT) == 0) {
                lv_label_set_text(label, KEY_SHIFT_ICON);
                lv_obj_set_style_text_font(label, icon_font, 0);
            } else if (strcmp(keys[i], KEY_BACKSPACE) == 0) {
                lv_label_set_text(label, KEY_BACKSPACE_ICON);
                lv_obj_set_style_text_font(label, icon_font, 0);
            } else {
                lv_label_set_text(label, keys[i]);
                lv_obj_set_style_text_font(label, text_font, 0);
            }
            lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_center(label);
            lv_obj_add_event_cb(btn, key_event, LV_EVENT_CLICKED, ctx);
            if (strlen(keys[i]) == 1 && keys[i][0] >= 'a' && keys[i][0] <= 'z') {
                ctx->letter_buttons.push_back(btn);
            }
        }
    };

    const char* row1[] = {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"};
    const char* row2[] = {"q", "w", "e", "r", "t", "y", "u", "i", "o", "p"};
    const char* row3[] = {"a", "s", "d", "f", "g", "h", "j", "k", "l", KEY_BACKSPACE};
    const char* row4[] = {KEY_SHIFT, "z", "x", "c", "v", KEY_SPACE, "b", "n", "m", KEY_SHIFT};


    const char* row5[] = {"`", "~", "!", "@", "#", "$", "%", "^", "&", "*"};
    const char* row6[] = {"(", ")", "-", "_", "=", "+", "[", "]", "{", "}"};
    const char* row7[] = {"\\", "|", ";", ":", "'", "\""};
    const char* row8[] = {",", "<", ".", ">", "/", "?"};
    add_row(row1, sizeof(row1) / sizeof(row1[0]));
    add_row(row2, sizeof(row2) / sizeof(row2[0]));
    add_row(row3, sizeof(row3) / sizeof(row3[0]));
    add_row(row4, sizeof(row4) / sizeof(row4[0]));
    add_row(row5, sizeof(row5) / sizeof(row5[0]));
    add_row(row6, sizeof(row6) / sizeof(row6[0]));
    add_row(row7, sizeof(row7) / sizeof(row7[0]));
    add_row(row8, sizeof(row8) / sizeof(row8[0]));

    auto actions = lv_obj_create(wifi_config_panel_);
    lv_obj_set_width(actions, LV_HOR_RES - lvgl_theme->spacing(8));
    lv_obj_set_height(actions, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(actions, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(actions, 0, 0);
    lv_obj_set_style_pad_all(actions, 0, 0);
    lv_obj_set_style_pad_column(actions, lvgl_theme->spacing(2), 0);
    lv_obj_set_flex_flow(actions, LV_FLEX_FLOW_ROW);

    auto make_action = [actions, ctx](const char* text, uint32_t color, lv_event_cb_t callback) {
        auto btn = lv_button_create(actions);
        lv_obj_set_height(btn, 44);
        lv_obj_set_flex_grow(btn, 1);
        lv_obj_set_style_pad_all(btn, 0, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(color), 0);
        auto label = lv_label_create(btn);
        lv_label_set_text(label, text);
        lv_obj_center(label);
        lv_obj_add_event_cb(btn, callback, LV_EVENT_CLICKED, ctx);
        return btn;
    };

    // Network page
    ctx->close_hotspot_btn = make_action("关闭热点", 0x4B5563, [](lv_event_t* e) {
        auto* ctx = static_cast<WifiConfigUiContext*>(lv_event_get_user_data(e));
        if (!ctx->callbacks.close_hotspot || g_wifi_config_busy.exchange(true)) {
            return;
        }
        lv_label_set_text(ctx->status, "正在关闭热点并切换Station模式");
        auto* params = new WifiConfigCloseTaskParams();
        params->close_hotspot = ctx->callbacks.close_hotspot;
        if (xTaskCreate(WifiConfigCloseHotspotTask, "wifi_cfg_close", 4096, params, 3, NULL) != pdPASS) {
            delete params;
            g_wifi_config_busy = false;
            lv_label_set_text(ctx->status, "关闭热点任务启动失败");
        }
    });
    // For hidden networks, which a scan cannot find.
    ctx->manual_btn = make_action("手动输入", 0x4B5563, [](lv_event_t* e) {
        auto* ctx = static_cast<WifiConfigUiContext*>(lv_event_get_user_data(e));
        if (g_wifi_config_busy) {
            return;
        }
        ctx->manual_entry = true;
        lv_textarea_set_text(ctx->password, "");
        WifiConfigShowPage(ctx, WifiConfigPage::kPassword);
    });
    ctx->refresh_btn = make_action("刷新", 0x2563EB, [](lv_event_t* e) {
        auto* ctx = static_cast<WifiConfigUiContext*>(lv_event_get_user_data(e));
        if (!g_wifi_config_busy) {
            WifiConfigShowPage(ctx, WifiConfigPage::kNetworks);
        }
    });

    // Password and API key pages
    ctx->back_btn = make_action("返回", 0x4B5563, [](lv_event_t* e) {
        auto* ctx = static_cast<WifiConfigUiContext*>(lv_event_get_user_data(e));
        if (g_wifi_config_busy) {
            return;
        }
        const bool has_password_page = ctx->manual_entry || ctx->selected.secured;
        WifiConfigShowPage(ctx, ctx->page == WifiConfigPage::kApiKeys && has_password_page
                                    ? WifiConfigPage::kPassword
                                    : WifiConfigPage::kNetworks);
    });
    ctx->api_keys_btn = make_action(ctx->api_keys_configured ? "API Key" : "下一步",
                                    ctx->api_keys_configured ? 0x4B5563 : 0x2563EB, [](lv_event_t* e) {
        auto* ctx = static_cast<WifiConfigUiContext*>(lv_event_get_user_data(e));
        if (!g_wifi_config_busy) {
            WifiConfigShowPage(ctx, WifiConfigPage::kApiKeys);
        }
    });
    ctx->connect_btn = make_action("连接", 0x16A34A, [](lv_event_t* e) {
        WifiConfigStartConnect(static_cast<WifiConfigUiContext*>(lv_event_get_user_data(e)));
    });

    WifiConfigShowPage(ctx, WifiConfigPage::kNetworks);
    ctx->timer = lv_timer_create(WifiConfigTimerCallback, 500, ctx);
    lv_timer_ready(ctx->timer);  // show what earlier scans already found right away

    lv_obj_move_foreground(wifi_config_panel_);
#else
    ESP_LOGW(TAG, "LVGL text area is disabled; WiFi config panel cannot be shown");
#endif
}

void LcdDisplay::SetWifiConfigStatus(const char* status) {
    DisplayLockGuard lock(this);
    if (wifi_config_status_label_ != nullptr) {
        lv_label_set_text(wifi_config_status_label_, status);
    }
}

void LcdDisplay::SetEmotion(const char* emotion) {
    if (!setup_ui_called_) {
        ESP_LOGW(TAG, "SetEmotion('%s') called before SetupUI() - emotion will not be displayed!", emotion);
    }
    // Stop any running GIF animation
    if (gif_controller_) {
        DisplayLockGuard lock(this);
        gif_controller_->Stop();
        gif_controller_.reset();
    }
    
    if (emoji_image_ == nullptr) {
        if (setup_ui_called_) {
            ESP_LOGW(TAG, "SetEmotion('%s') failed: emoji_image_ is nullptr (SetupUI() was called but emoji image not created)", emotion);
        }
        return;
    }

    auto emoji_collection = static_cast<LvglTheme*>(current_theme_)->emoji_collection();
    auto image = emoji_collection != nullptr ? emoji_collection->GetEmojiImage(emotion) : nullptr;
    if (image == nullptr) {
        const char* utf8 = font_awesome_get_utf8(emotion);
        if (utf8 != nullptr && emoji_label_ != nullptr) {
            DisplayLockGuard lock(this);
            lv_label_set_text(emoji_label_, utf8);
            lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    DisplayLockGuard lock(this);
    if (image->IsGif()) {
        // Create new GIF controller
        gif_controller_ = std::make_unique<LvglGif>(image->image_dsc());
        
        if (gif_controller_->IsLoaded()) {
            // Set up frame update callback
            gif_controller_->SetFrameCallback([this]() {
                lv_image_set_src(emoji_image_, gif_controller_->image_dsc());
            });
            
            // Set initial frame and start animation
            lv_image_set_src(emoji_image_, gif_controller_->image_dsc());
            gif_controller_->Start();
            
            // Show GIF, hide others
            lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
        } else {
            ESP_LOGE(TAG, "Failed to load GIF for emotion: %s", emotion);
            gif_controller_.reset();
        }
    } else {
        lv_image_set_src(emoji_image_, image->image_dsc());
        lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
    }

#if CONFIG_USE_WECHAT_MESSAGE_STYLE
    // In WeChat message style, if emotion is neutral, don't display it
    uint32_t child_count = lv_obj_get_child_cnt(content_);
    if (strcmp(emotion, "neutral") == 0 && child_count > 0) {
        // Stop GIF animation if running
        if (gif_controller_) {
            gif_controller_->Stop();
            gif_controller_.reset();
        }
        
        lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
    }
#endif
}

void LcdDisplay::SetTheme(Theme* theme) {
    DisplayLockGuard lock(this);
    
    auto lvgl_theme = static_cast<LvglTheme*>(theme);
    
    // Get the active screen
    lv_obj_t* screen = lv_screen_active();

    // Set font
    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();
    auto large_icon_font = lvgl_theme->large_icon_font()->font();

    if (text_font->line_height >= 40) {
        lv_obj_set_style_text_font(mute_label_, large_icon_font, 0);
        lv_obj_set_style_text_font(battery_label_, large_icon_font, 0);
        lv_obj_set_style_text_font(network_label_, large_icon_font, 0);
    } else {
        lv_obj_set_style_text_font(mute_label_, icon_font, 0);
        lv_obj_set_style_text_font(battery_label_, icon_font, 0);
        lv_obj_set_style_text_font(network_label_, icon_font, 0);
    }

    // Set parent text color
    lv_obj_set_style_text_font(screen, text_font, 0);
    lv_obj_set_style_text_color(screen, lvgl_theme->text_color(), 0);

    // Set background image
    if (lvgl_theme->background_image() != nullptr) {
        lv_obj_set_style_bg_image_src(container_, lvgl_theme->background_image()->image_dsc(), 0);
    } else {
        lv_obj_set_style_bg_image_src(container_, nullptr, 0);
        lv_obj_set_style_bg_color(container_, lvgl_theme->background_color(), 0);
    }
    
    // Update top bar background color with 50% opacity
    if (top_bar_ != nullptr) {
        lv_obj_set_style_bg_opa(top_bar_, LV_OPA_50, 0);
        lv_obj_set_style_bg_color(top_bar_, lvgl_theme->background_color(), 0);
    }
    
    // Update status bar elements
    lv_obj_set_style_text_color(network_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_text_color(status_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_text_color(notification_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_text_color(mute_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_text_color(battery_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_text_color(emoji_label_, lvgl_theme->text_color(), 0);

    // If we have the chat message style, update all message bubbles
#if CONFIG_USE_WECHAT_MESSAGE_STYLE
    // Set content background opacity
    lv_obj_set_style_bg_opa(content_, LV_OPA_TRANSP, 0);

    // Iterate through all children of content (message containers or bubbles)
    uint32_t child_count = lv_obj_get_child_cnt(content_);
    for (uint32_t i = 0; i < child_count; i++) {
        lv_obj_t* obj = lv_obj_get_child(content_, i);
        if (obj == nullptr) continue;
        
        lv_obj_t* bubble = nullptr;
        
        // Check if this object is a container or bubble
        // If it's a container (user or system message), get its child as bubble
        // If it's a bubble (assistant message), use it directly
        if (lv_obj_get_child_cnt(obj) > 0) {
            // Might be a container, check if it's a user or system message container
            // User and system message containers are transparent
            lv_opa_t bg_opa = lv_obj_get_style_bg_opa(obj, LV_PART_MAIN);
            if (bg_opa == LV_OPA_TRANSP) {
                // This is a user or system message container
                bubble = lv_obj_get_child(obj, 0);
            } else {
                // This might be an assistant message bubble itself
                bubble = obj;
            }
        } else {
            // No child elements, might be other UI elements, skip
            continue;
        }
        
        if (bubble == nullptr) continue;
        
        // Use saved user data to identify bubble type
        void* bubble_type_ptr = lv_obj_get_user_data(bubble);
        if (bubble_type_ptr != nullptr) {
            const char* bubble_type = static_cast<const char*>(bubble_type_ptr);
            
            // Apply correct color based on bubble type
            if (strcmp(bubble_type, "user") == 0) {
                lv_obj_set_style_bg_color(bubble, lvgl_theme->user_bubble_color(), 0);
            } else if (strcmp(bubble_type, "assistant") == 0) {
                lv_obj_set_style_bg_color(bubble, lvgl_theme->assistant_bubble_color(), 0); 
            } else if (strcmp(bubble_type, "system") == 0) {
                lv_obj_set_style_bg_color(bubble, lvgl_theme->system_bubble_color(), 0);
            } else if (strcmp(bubble_type, "image") == 0) {
                lv_obj_set_style_bg_color(bubble, lvgl_theme->system_bubble_color(), 0);
            }
            
            // Update border color
            lv_obj_set_style_border_color(bubble, lvgl_theme->border_color(), 0);
            
            // Update text color for the message
            if (lv_obj_get_child_cnt(bubble) > 0) {
                lv_obj_t* text = lv_obj_get_child(bubble, 0);
                if (text != nullptr) {
                    // Set text color based on bubble type
                    if (strcmp(bubble_type, "system") == 0) {
                        lv_obj_set_style_text_color(text, lvgl_theme->system_text_color(), 0);
                    } else {
                        lv_obj_set_style_text_color(text, lvgl_theme->text_color(), 0);
                    }
                }
            }
        } else {
            ESP_LOGW(TAG, "child[%lu] Bubble type is not found", i);
        }
    }
#else
    // Simple UI mode - just update the main chat message
    if (chat_message_label_ != nullptr) {
        lv_obj_set_style_text_color(chat_message_label_, lvgl_theme->text_color(), 0);
    }
    
    if (emoji_label_ != nullptr) {
        lv_obj_set_style_text_color(emoji_label_, lvgl_theme->text_color(), 0);
    }
    
    // Update bottom bar background color with 50% opacity
    if (bottom_bar_ != nullptr) {
        lv_obj_set_style_bg_opa(bottom_bar_, LV_OPA_50, 0);
        lv_obj_set_style_bg_color(bottom_bar_, lvgl_theme->background_color(), 0);
    }
#endif
    
    // Update low battery popup
    lv_obj_set_style_bg_color(low_battery_popup_, lvgl_theme->low_battery_color(), 0);

    // No errors occurred. Save theme to settings
    Display::SetTheme(lvgl_theme);
}

void LcdDisplay::SetHideSubtitle(bool hide) {
    DisplayLockGuard lock(this);
    hide_subtitle_ = hide;
    
    // Immediately update UI visibility based on the setting
    if (bottom_bar_ != nullptr) {
        if (hide) {
            lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
        } else {
            // Only show if there is actual content to display
            const char* text = (chat_message_label_ != nullptr) ? lv_label_get_text(chat_message_label_) : nullptr;
            if (text != nullptr && text[0] != '\0') {
                lv_obj_remove_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
}
