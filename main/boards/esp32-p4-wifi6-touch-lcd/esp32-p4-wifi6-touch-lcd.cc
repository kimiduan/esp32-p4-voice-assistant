#include "wifi_board.h"
#include "codecs/box_audio_codec.h"
#include "codecs/es8311_audio_codec.h"
#include "application.h"
#include "display/lcd_display.h"
// #include "display/no_display.h"
#include "button.h"

#include "esp_video.h"
#include "esp_video_init.h"
#include "esp_cam_sensor_xclk.h"

#include "esp_lcd_panel_ops.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_ldo_regulator.h"
#include "esp_heap_caps.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "usb/usb_host.h"
#include "usb/msc_host_vfs.h"

#include "esp_lcd_st7701.h"

#include "config.h"

#include <esp_log.h>
#include <inttypes.h>
#include <driver/i2c_master.h>
#include <esp_lvgl_port.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include "esp_lcd_touch_gt911.h"
#include "esp_timer.h"
#define TAG "InfiniAiEsp32p4"

static constexpr uint32_t USB_MSC_CONNECT_SETTLE_MS = 1200;
static constexpr uint32_t USB_MSC_RETRY_DELAY_MS = 700;
static constexpr int USB_MSC_MOUNT_RETRY_COUNT = 3;
static constexpr unsigned USB_HOST_PERIPHERAL_MAP = 0;

static const st7701_lcd_init_cmd_t lcd_init_cmds[] = {
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x13}, 5, 0},
    {0xEF, (uint8_t[]){0x08}, 1, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x10}, 5, 0},
    {0xC0, (uint8_t[]){0x63, 0x00}, 2, 0},
    {0xC1, (uint8_t[]){0x0C, 0x02}, 2, 0},
    {0xC2, (uint8_t[]){0x01, 0x07}, 2, 0},
    {0xCC, (uint8_t[]){0x10}, 1, 0},
    {0xB0, (uint8_t[]){0xCD, 0x18, 0x1F, 0x0F, 0x13, 0x08, 0x09, 0x08, 0x08, 0x24, 0x03, 0x10, 0x0E, 0x21, 0x24, 0x0B}, 16, 0},
    {0xB1, (uint8_t[]){0xC3, 0x0F, 0x18, 0x0B, 0x0F, 0x05, 0x09, 0x09, 0x08, 0x24, 0x06, 0x13, 0x13, 0x28, 0x2D, 0x15}, 16, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x11}, 5, 0},
    {0xB0, (uint8_t[]){0x5D}, 1, 0},
    {0xB1, (uint8_t[]){0x3F}, 1, 0},
    {0xB2, (uint8_t[]){0x82}, 1, 0},
    {0xB3, (uint8_t[]){0x80}, 1, 0},
    {0xB5, (uint8_t[]){0x45}, 1, 0},
    {0xB7, (uint8_t[]){0x85}, 1, 0},
    {0xB8, (uint8_t[]){0x21}, 1, 0},
    {0xB9, (uint8_t[]){0x10, 0x1F}, 2, 0},
    {0xBB, (uint8_t[]){0x03}, 1, 0},
    {0xBC, (uint8_t[]){0x3E}, 1, 0},
    {0xC1, (uint8_t[]){0x78}, 1, 0},
    {0xC2, (uint8_t[]){0x78}, 1, 0},
    {0xD0, (uint8_t[]){0x88}, 1, 200},
    {0xE0, (uint8_t[]){0x00, 0x00, 0x02}, 3, 0},
    {0xE1, (uint8_t[]){0x04, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x20, 0x20}, 11, 0},
    {0xE2, (uint8_t[]){0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, 12, 0},
    {0xE3, (uint8_t[]){0x00, 0x00, 0x33, 0x00}, 4, 0},
    {0xE4, (uint8_t[]){0x22, 0x00}, 2, 0},
    {0xE5, (uint8_t[]){0x04, 0x34, 0x9A, 0xA0, 0x06, 0x34, 0x9A, 0xA0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, 16, 0},
    {0xE6, (uint8_t[]){0x00, 0x00, 0x33, 0x00}, 4, 0},
    {0xE7, (uint8_t[]){0x22, 0x00}, 2, 0},
    {0xE8, (uint8_t[]){0x05, 0x34, 0x9A, 0xA0, 0x07, 0x34, 0x9A, 0xA0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, 16, 0},
    {0xEB, (uint8_t[]){0x02, 0x00, 0x40, 0x40, 0x00, 0x00, 0x00}, 7, 0},
    {0xEC, (uint8_t[]){0x00, 0x00}, 2, 0},
    {0xED, (uint8_t[]){0xFA, 0x45, 0x0B, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xB0, 0x54, 0xAF}, 16, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x00}, 5, 200},
    {0x36, (uint8_t[]){0x00}, 0, 0},
    {0x11, (uint8_t[]){0x00}, 0, 200},
    {0x29, (uint8_t[]){0x00}, 0, 20},
};

class InfiniAiEsp32p4 : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    Button boot_button_;
    LcdDisplay *display_;
    EspVideo* camera_ = nullptr;
    sdmmc_card_t* sd_card_ = nullptr;
    sd_pwr_ctrl_handle_t sd_pwr_ctrl_ = nullptr;
    TaskHandle_t sd_card_task_ = nullptr;
    bool sd_card_inserted_ = false;
    TaskHandle_t usb_host_task_ = nullptr;
    TaskHandle_t usb_msc_task_ = nullptr;
    QueueHandle_t usb_msc_queue_ = nullptr;
    msc_host_device_handle_t usb_msc_device_ = nullptr;
    msc_host_vfs_handle_t usb_msc_vfs_ = nullptr;

    struct UsbMscMessage {
        enum {
            kDeviceConnected,
            kDeviceDisconnected,
        } id;
        union {
            uint8_t address;
            msc_host_device_handle_t device;
        } data;
    };


    esp_err_t i2c_device_probe(uint8_t addr) {
        return i2c_master_probe(i2c_bus_, addr, 100);
    }

    void InitializeCodecI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_1,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

    static esp_err_t bsp_enable_dsi_phy_power(void) {
#if MIPI_DSI_PHY_PWR_LDO_CHAN > 0
        // Turn on the power for MIPI DSI PHY, so it can go from "No Power" state to "Shutdown" state
        static esp_ldo_channel_handle_t phy_pwr_chan = NULL;
        esp_ldo_channel_config_t ldo_cfg = {
            .chan_id = MIPI_DSI_PHY_PWR_LDO_CHAN,
            .voltage_mv = MIPI_DSI_PHY_PWR_LDO_VOLTAGE_MV,
        };
        esp_ldo_acquire_channel(&ldo_cfg, &phy_pwr_chan);
        ESP_LOGI(TAG, "MIPI DSI PHY Powered on");
#endif // BSP_MIPI_DSI_PHY_PWR_LDO_CHAN > 0

        return ESP_OK;
    }

    void InitializeLCD() {
        bsp_enable_dsi_phy_power();
        esp_lcd_panel_io_handle_t io = NULL;
        esp_lcd_panel_handle_t disp_panel = NULL;

        esp_lcd_dsi_bus_handle_t mipi_dsi_bus = NULL;
        esp_lcd_dsi_bus_config_t bus_config = {
            .bus_id = 0,
            .num_data_lanes = 2,
            .lane_bit_rate_mbps = LCD_MIPI_DSI_LANE_BITRATE_MBPS,
        };
        esp_lcd_new_dsi_bus(&bus_config, &mipi_dsi_bus);

        ESP_LOGI(TAG, "Install MIPI DSI LCD control panel");
        // we use DBI interface to send LCD commands and parameters
        esp_lcd_dbi_io_config_t dbi_config = {
            .virtual_channel = 0,
            .lcd_cmd_bits = 8,
            .lcd_param_bits = 8,
        };
        esp_lcd_new_panel_io_dbi(mipi_dsi_bus, &dbi_config, &io);
        esp_lcd_dpi_panel_config_t dpi_config = {
            .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
            .dpi_clock_freq_mhz = 32,
            .pixel_format = LCD_COLOR_PIXEL_FORMAT_RGB565,
            .num_fbs = 1,
            .video_timing = {
                .h_size = DISPLAY_WIDTH,
                .v_size = DISPLAY_HEIGHT,
                .hsync_pulse_width = 12,
                .hsync_back_porch = 50,
                .hsync_front_porch = 70,
                .vsync_pulse_width = 4,
                .vsync_back_porch = 30,
                .vsync_front_porch = 20,
            },
            .flags = {
                .use_dma2d = true,
            },
        };
        st7701_vendor_config_t vendor_config = {
            .init_cmds = lcd_init_cmds,
            .init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]),
            .mipi_config = {
                .dsi_bus = mipi_dsi_bus,
                .dpi_config = &dpi_config,
            },
            .flags = {
                .use_mipi_interface = 1,
            },
        };

        const esp_lcd_panel_dev_config_t lcd_dev_config = {
            .reset_gpio_num = PIN_NUM_LCD_RST,
            .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
            .bits_per_pixel = 16,
            .vendor_config = &vendor_config,
        };
        esp_lcd_new_panel_st7701(io, &lcd_dev_config, &disp_panel);

        esp_lcd_panel_reset(disp_panel);
        esp_lcd_panel_init(disp_panel);

        display_ = new MipiLcdDisplay(io, disp_panel, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                       DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }
    // esp_lvgl_port wraps every touch poll in ESP_ERROR_CHECK, so a single I2C
    // glitch would abort() the whole device. Report "no touch" instead, and back
    // off so that an unresponsive panel cannot stall the LVGL task.
    static inline esp_err_t (*touch_read_data_)(esp_lcd_touch_handle_t tp) = nullptr;

    static esp_err_t ReadTouchDataTolerant(esp_lcd_touch_handle_t tp) {
        static uint32_t consecutive_failures = 0;
        static int64_t retry_at_us = 0;

        if (consecutive_failures > 0 && esp_timer_get_time() < retry_at_us) {
            return ESP_OK;
        }
        esp_err_t ret = touch_read_data_(tp);
        if (ret == ESP_OK) {
            consecutive_failures = 0;
            return ESP_OK;
        }

        portENTER_CRITICAL(&tp->data.lock);
        tp->data.points = 0;
        portEXIT_CRITICAL(&tp->data.lock);

        consecutive_failures++;
        const int backoff_ms = consecutive_failures < 10 ? 50 : 1000;
        retry_at_us = esp_timer_get_time() + backoff_ms * 1000LL;
        if (consecutive_failures == 1 || consecutive_failures % 60 == 0) {
            ESP_LOGW(TAG, "Touch read failed (%s), consecutive failures: %lu",
                     esp_err_to_name(ret), static_cast<unsigned long>(consecutive_failures));
        }
        return ESP_OK;
    }

    void ResetTouchController() {
        gpio_config_t rst_cfg = {};
        rst_cfg.pin_bit_mask = 1ULL << PIN_NUM_TOUCH_RST;
        rst_cfg.mode = GPIO_MODE_OUTPUT;
        gpio_set_level(PIN_NUM_TOUCH_RST, 0);
        gpio_config(&rst_cfg);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level(PIN_NUM_TOUCH_RST, 1);
        vTaskDelay(pdMS_TO_TICKS(60));
    }

    // Returns 0 when the controller does not answer on either address.
    uint8_t ProbeTouchAddress() {
        for (uint8_t addr : {ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS, ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP}) {
            if (i2c_device_probe(addr) == ESP_OK) {
                return addr;
            }
        }
        return 0;
    }

    // The GT911 latches its I2C address (0x5D or 0x14) from its INT pin on every
    // reset. INT is not controllable on this board, so the address can change on
    // each reset: always reset first, probe afterwards, and keep the driver from
    // resetting again (rst_gpio_num = NC). Touch is optional, so failures here
    // must leave the device usable.
    void InitializeTouch() {
        esp_lcd_touch_config_t tp_cfg = {};
        tp_cfg.x_max = DISPLAY_WIDTH;
        tp_cfg.y_max = DISPLAY_HEIGHT;
        tp_cfg.rst_gpio_num = GPIO_NUM_NC;
        tp_cfg.int_gpio_num = GPIO_NUM_NC;

        esp_lcd_touch_handle_t tp = nullptr;
        constexpr int kMaxAttempts = 3;
        for (int attempt = 1; attempt <= kMaxAttempts && tp == nullptr; attempt++) {
            ResetTouchController();
            const uint8_t addr = ProbeTouchAddress();
            if (addr == 0) {
                ESP_LOGW(TAG, "Touch panel not found on I2C bus, attempt %d/%d", attempt, kMaxAttempts);
                continue;
            }
            ESP_LOGI(TAG, "Touch panel found at address 0x%02X", addr);

            esp_lcd_panel_io_i2c_config_t io_cfg = {};
            io_cfg.dev_addr = addr;
            io_cfg.control_phase_bytes = 1;
            io_cfg.lcd_cmd_bits = 16;
            io_cfg.flags.disable_control_phase = 1;
            io_cfg.scl_speed_hz = 400 * 1000;

            esp_lcd_panel_io_handle_t io = nullptr;
            esp_err_t ret = esp_lcd_new_panel_io_i2c(i2c_bus_, &io_cfg, &io);
            if (ret == ESP_OK) {
                ret = esp_lcd_touch_new_i2c_gt911(io, &tp_cfg, &tp);
            }
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "Touch init failed (%s), attempt %d/%d", esp_err_to_name(ret), attempt, kMaxAttempts);
                tp = nullptr;
                if (io != nullptr) {
                    esp_lcd_panel_io_del(io);
                }
            }
        }
        if (tp == nullptr) {
            ESP_LOGE(TAG, "Touch panel unavailable, continue without touch");
            return;
        }

        touch_read_data_ = tp->read_data;
        tp->read_data = ReadTouchDataTolerant;
        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = lv_display_get_default(),
            .handle = tp,
        };
        if (lvgl_port_add_touch(&touch_cfg) == nullptr) {
            ESP_LOGE(TAG, "Failed to register touch input");
            return;
        }
        ESP_LOGI(TAG, "Touch panel initialized successfully");
    }

    void InitializeCamera() {
        esp_video_init_csi_config_t base_csi_config = {
            .sccb_config = {
                .init_sccb = false,
                .i2c_handle = i2c_bus_,
                .freq = 400000,
            },
            .reset_pin = GPIO_NUM_NC,
            .pwdn_pin  = GPIO_NUM_NC,
        };

        esp_video_init_config_t cam_config = {
            .csi      = &base_csi_config,
        };

        camera_ = new EspVideo(cam_config);
    }

    void SetSdCardPower(bool enabled) {
        gpio_set_level(SDCARD_POWER_EN_PIN, enabled ? 0 : 1);
    }

    bool IsSdCardInserted() {
        return gpio_get_level(SDCARD_DETECT_PIN) == SDCARD_DETECT_ACTIVE_LEVEL;
    }

    void EnsureSdIoPower() {
        if (sd_pwr_ctrl_ != nullptr) {
            return;
        }

        sd_pwr_ctrl_ldo_config_t ldo_cfg = {
            .ldo_chan_id = 4,
        };
        esp_err_t ret = sd_pwr_ctrl_new_on_chip_ldo(&ldo_cfg, &sd_pwr_ctrl_);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "SD IO LDO channel 4 enabled");
        } else {
            sd_pwr_ctrl_ = nullptr;
            ESP_LOGW(TAG, "Failed to enable SD IO LDO channel 4: %s", esp_err_to_name(ret));
        }
    }

    esp_err_t MountSdCard() {
        if (sd_card_ != nullptr) {
            return ESP_OK;
        }
        if (!IsSdCardInserted()) {
            ESP_LOGW(TAG, "TF card not detected on GPIO%d", SDCARD_DETECT_PIN);
            return ESP_ERR_NOT_FOUND;
        }

        SetSdCardPower(true);
        vTaskDelay(pdMS_TO_TICKS(100));
        EnsureSdIoPower();

        sdmmc_host_t host = SDMMC_HOST_DEFAULT();
        host.slot = SDMMC_HOST_SLOT_0;
        host.max_freq_khz = SDMMC_FREQ_DEFAULT;
        host.pwr_ctrl_handle = sd_pwr_ctrl_;

        sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
        slot_config.clk = SDCARD_SDMMC_CLK_PIN;
        slot_config.cmd = SDCARD_SDMMC_CMD_PIN;
        slot_config.d0 = SDCARD_SDMMC_D0_PIN;
        slot_config.width = SDCARD_SDMMC_BUS_WIDTH;
        if (SDCARD_SDMMC_BUS_WIDTH == 4) {
            slot_config.d1 = SDCARD_SDMMC_D1_PIN;
            slot_config.d2 = SDCARD_SDMMC_D2_PIN;
            slot_config.d3 = SDCARD_SDMMC_D3_PIN;
        }
        slot_config.d4 = GPIO_NUM_NC;
        slot_config.d5 = GPIO_NUM_NC;
        slot_config.d6 = GPIO_NUM_NC;
        slot_config.d7 = GPIO_NUM_NC;
        slot_config.cd = SDMMC_SLOT_NO_CD;
        slot_config.wp = SDMMC_SLOT_NO_WP;
        slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

        const esp_vfs_fat_sdmmc_mount_config_t mount_config = {
            .format_if_mount_failed = false,
            .max_files = 5,
            .allocation_unit_size = 64 * 1024,
            .disk_status_check_enable = true,
        };

        ESP_LOGI(TAG, "Mounting TF card at %s via SDMMC slot %d", SDCARD_MOUNT_POINT, host.slot);
        esp_err_t ret = esp_vfs_fat_sdmmc_mount(SDCARD_MOUNT_POINT, &host, &slot_config, &mount_config, &sd_card_);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to mount TF card: %s", esp_err_to_name(ret));
            sd_card_ = nullptr;
            return ret;
        }

        sdmmc_card_print_info(stdout, sd_card_);
        ESP_LOGI(TAG, "TF card mounted at %s", SDCARD_MOUNT_POINT);
        return ESP_OK;
    }

    void UnmountSdCard() {
        if (sd_card_ == nullptr) {
            SetSdCardPower(false);
            return;
        }

        esp_err_t ret = esp_vfs_fat_sdcard_unmount(SDCARD_MOUNT_POINT, sd_card_);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to unmount TF card: %s", esp_err_to_name(ret));
        } else {
            ESP_LOGI(TAG, "TF card unmounted");
        }
        sd_card_ = nullptr;
        SetSdCardPower(false);
    }

    void ReleaseSdIoPower() {
        if (sd_pwr_ctrl_ == nullptr) {
            return;
        }

        esp_err_t ret = sd_pwr_ctrl_del_on_chip_ldo(sd_pwr_ctrl_);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Failed to release SD IO LDO channel 4: %s", esp_err_to_name(ret));
        }
        sd_pwr_ctrl_ = nullptr;
    }

    static void SdCardDetectTask(void* arg) {
        static_cast<InfiniAiEsp32p4*>(arg)->RunSdCardDetectTask();
    }

    void RunSdCardDetectTask() {
        bool last_inserted = sd_card_inserted_;
        while (true) {
            bool inserted = IsSdCardInserted();
            if (inserted != last_inserted) {
                vTaskDelay(pdMS_TO_TICKS(80));
                inserted = IsSdCardInserted();
                if (inserted != last_inserted) {
                    if (inserted) {
                        ESP_LOGI(TAG, "TF card inserted");
                        MountSdCard();
                    } else {
                        ESP_LOGI(TAG, "TF card removed");
                        UnmountSdCard();
                    }
                    last_inserted = inserted;
                    sd_card_inserted_ = inserted;
                }
            }
            vTaskDelay(pdMS_TO_TICKS(500));
        }
    }

    void InitializeSdCard() {
        gpio_config_t power_cfg = {
            .pin_bit_mask = BIT64(SDCARD_POWER_EN_PIN),
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&power_cfg));
        SetSdCardPower(false);

        gpio_config_t detect_cfg = {
            .pin_bit_mask = BIT64(SDCARD_DETECT_PIN),
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&detect_cfg));

        int detect_level = gpio_get_level(SDCARD_DETECT_PIN);
        sd_card_inserted_ = detect_level == SDCARD_DETECT_ACTIVE_LEVEL;
        ESP_LOGI(TAG, "TF card detect GPIO%d level=%d inserted=%d",
                 SDCARD_DETECT_PIN, detect_level, sd_card_inserted_);

        if (sd_card_inserted_) {
            MountSdCard();
        }

        BaseType_t ret = xTaskCreate(SdCardDetectTask, "sdcard_detect", 4096, this, 3, &sd_card_task_);
        if (ret != pdPASS) {
            ESP_LOGE(TAG, "Failed to create TF card detect task");
            sd_card_task_ = nullptr;
        }
    }

    static void UsbMscEventCallback(const msc_host_event_t* event, void* arg) {
        auto* board = static_cast<InfiniAiEsp32p4*>(arg);
        if (board == nullptr || board->usb_msc_queue_ == nullptr) {
            return;
        }

        UsbMscMessage message = {};
        if (event->event == msc_host_event_t::MSC_DEVICE_CONNECTED) {
            ESP_LOGI(TAG, "USB MSC device connected, address=%d", event->device.address);
            message.id = UsbMscMessage::kDeviceConnected;
            message.data.address = event->device.address;
        } else if (event->event == msc_host_event_t::MSC_DEVICE_DISCONNECTED) {
            ESP_LOGI(TAG, "USB MSC device disconnected");
            message.id = UsbMscMessage::kDeviceDisconnected;
            message.data.device = event->device.handle;
        } else {
            ESP_LOGW(TAG, "Unsupported USB MSC event: %d", event->event);
            return;
        }

        xQueueSend(board->usb_msc_queue_, &message, portMAX_DELAY);
    }

    static void UsbHostTask(void* arg) {
        static_cast<InfiniAiEsp32p4*>(arg)->RunUsbHostTask();
    }

    void RunUsbHostTask() {
        while (true) {
            uint32_t event_flags = 0;
            esp_err_t ret = usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "USB host event loop stopped: %s", esp_err_to_name(ret));
                break;
            }

            if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
                ESP_ERROR_CHECK_WITHOUT_ABORT(usb_host_device_free_all());
            }
        }

        vTaskDelete(nullptr);
    }

    static void UsbMscTask(void* arg) {
        static_cast<InfiniAiEsp32p4*>(arg)->RunUsbMscTask();
    }

    void RunUsbMscTask() {
        while (true) {
            UsbMscMessage message = {};
            if (xQueueReceive(usb_msc_queue_, &message, portMAX_DELAY) != pdTRUE) {
                continue;
            }

            if (message.id == UsbMscMessage::kDeviceConnected) {
                MountUsbMsc(message.data.address);
            } else if (message.id == UsbMscMessage::kDeviceDisconnected) {
                if (message.data.device == usb_msc_device_) {
                    UnmountUsbMsc();
                }
            }
        }
    }

    esp_err_t MountUsbMsc(uint8_t address) {
        if (usb_msc_device_ != nullptr) {
            ESP_LOGW(TAG, "Only one USB MSC device is supported; ignoring address=%d", address);
            return ESP_ERR_INVALID_STATE;
        }

        vTaskDelay(pdMS_TO_TICKS(USB_MSC_CONNECT_SETTLE_MS));

        esp_err_t ret = ESP_FAIL;
        for (int attempt = 1; attempt <= USB_MSC_MOUNT_RETRY_COUNT; ++attempt) {
            ret = msc_host_install_device(address, &usb_msc_device_);
            if (ret == ESP_OK) {
                break;
            }

            ESP_LOGW(TAG, "Failed to install USB MSC device, attempt %d/%d: %s",
                     attempt, USB_MSC_MOUNT_RETRY_COUNT, esp_err_to_name(ret));
            usb_msc_device_ = nullptr;
            vTaskDelay(pdMS_TO_TICKS(USB_MSC_RETRY_DELAY_MS));
        }

        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "USB MSC device address=%d did not become ready", address);
            return ret;
        }

        // Keep max_files small: with CONFIG_FATFS_SECTOR_4096 + per-file cache,
        // each open file reserves a 4 KB buffer, and the USB MSC mount competes
        // for scarce internal RAM with LVGL/audio/Wi-Fi. 2 open files is enough
        // for typical read/write and avoids ESP_ERR_NO_MEM on mount.
        const esp_vfs_fat_mount_config_t mount_config = {
            .format_if_mount_failed = false,
            .max_files = 2,
            .allocation_unit_size = 0,
            .disk_status_check_enable = true,
            .use_one_fat = false,
        };

        ret = msc_host_vfs_register(usb_msc_device_, USB_MSC_MOUNT_POINT, &mount_config, &usb_msc_vfs_);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to mount USB MSC at %s: %s", USB_MSC_MOUNT_POINT, esp_err_to_name(ret));
            ESP_ERROR_CHECK_WITHOUT_ABORT(msc_host_uninstall_device(usb_msc_device_));
            usb_msc_device_ = nullptr;
            usb_msc_vfs_ = nullptr;
            return ret;
        }

        msc_host_device_info_t info = {};
        if (msc_host_get_device_info(usb_msc_device_, &info) == ESP_OK) {
            uint64_t capacity_mb = (uint64_t)info.sector_size * info.sector_count / (1024 * 1024);
            ESP_LOGI(TAG, "USB MSC mounted at %s, capacity=%llu MB, sector_size=%" PRIu32,
                     USB_MSC_MOUNT_POINT, capacity_mb, info.sector_size);
        } else {
            ESP_LOGI(TAG, "USB MSC mounted at %s", USB_MSC_MOUNT_POINT);
        }

        return ESP_OK;
    }

    void UnmountUsbMsc() {
        if (usb_msc_vfs_ != nullptr) {
            ESP_ERROR_CHECK_WITHOUT_ABORT(msc_host_vfs_unregister(usb_msc_vfs_));
            usb_msc_vfs_ = nullptr;
        }
        if (usb_msc_device_ != nullptr) {
            ESP_ERROR_CHECK_WITHOUT_ABORT(msc_host_uninstall_device(usb_msc_device_));
            usb_msc_device_ = nullptr;
        }
        ESP_LOGI(TAG, "USB MSC unmounted");
    }

    void InitializeUsbMsc() {
        usb_msc_queue_ = xQueueCreate(4, sizeof(UsbMscMessage));
        if (usb_msc_queue_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create USB MSC queue");
            return;
        }

        const usb_host_config_t host_config = {
            .skip_phy_setup = false,
            .root_port_unpowered = false,
            .intr_flags = ESP_INTR_FLAG_LEVEL1,
            .enum_filter_cb = nullptr,
            .fifo_settings_custom = {},
            .peripheral_map = USB_HOST_PERIPHERAL_MAP,
        };
        esp_err_t ret = usb_host_install(&host_config);
        if (ret == ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "USB host already installed");
        } else if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to install USB host: %s", esp_err_to_name(ret));
            vQueueDelete(usb_msc_queue_);
            usb_msc_queue_ = nullptr;
            return;
        }

        ESP_LOGI(TAG, "USB host installed, peripheral_map=0x%x", USB_HOST_PERIPHERAL_MAP);

        const msc_host_driver_config_t msc_config = {
            .create_backround_task = true,
            .task_priority = 5,
            .stack_size = 4096,
            .callback = UsbMscEventCallback,
            .callback_arg = this,
        };
        ret = msc_host_install(&msc_config);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to install USB MSC host driver: %s", esp_err_to_name(ret));
            vQueueDelete(usb_msc_queue_);
            usb_msc_queue_ = nullptr;
            return;
        }

        if (xTaskCreate(UsbHostTask, "usb_host", 4096, this, 10, &usb_host_task_) != pdPASS) {
            ESP_LOGE(TAG, "Failed to create USB host task");
            return;
        }
        if (xTaskCreate(UsbMscTask, "usb_msc", 4096, this, 5, &usb_msc_task_) != pdPASS) {
            ESP_LOGE(TAG, "Failed to create USB MSC task");
            return;
        }

        ESP_LOGI(TAG, "USB MSC host ready, mount point=%s", USB_MSC_MOUNT_POINT);
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            // During startup (before connected), pressing BOOT button enters Wi-Fi config mode without reboot
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
    }

public:
    InfiniAiEsp32p4() :
        boot_button_(BOOT_BUTTON_GPIO) {
        InitializeCodecI2c();
        InitializeLCD();
        InitializeTouch();
        InitializeCamera();
        InitializeSdCard();
        InitializeUsbMsc();
        InitializeButtons();
        GetBacklight()->RestoreBrightness();
    }

    ~InfiniAiEsp32p4() {
        if (sd_card_task_ != nullptr) {
            vTaskDelete(sd_card_task_);
            sd_card_task_ = nullptr;
        }
        if (usb_msc_task_ != nullptr) {
            vTaskDelete(usb_msc_task_);
            usb_msc_task_ = nullptr;
        }
        UnmountUsbMsc();
        ESP_ERROR_CHECK_WITHOUT_ABORT(msc_host_uninstall());
        if (usb_host_task_ != nullptr) {
            usb_host_lib_unblock();
            vTaskDelete(usb_host_task_);
            usb_host_task_ = nullptr;
        }
        ESP_ERROR_CHECK_WITHOUT_ABORT(usb_host_uninstall());
        if (usb_msc_queue_ != nullptr) {
            vQueueDelete(usb_msc_queue_);
            usb_msc_queue_ = nullptr;
        }
        UnmountSdCard();
        ReleaseSdIoPower();
    }

    virtual AudioCodec* GetAudioCodec() override {
        static Es8311AudioCodec audio_codec(
            i2c_bus_,
            I2C_NUM_1,
            AUDIO_INPUT_SAMPLE_RATE,
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK,
            AUDIO_I2S_GPIO_BCLK,
            AUDIO_I2S_GPIO_WS,
            AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_PA_PIN,
            AUDIO_CODEC_ES8311_ADDR);
        return &audio_codec;
    }

    virtual Display *GetDisplay() override {
        return display_;
    }

    virtual Camera* GetCamera() override {
        return camera_;
    }

    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }

};

DECLARE_BOARD(InfiniAiEsp32p4);
