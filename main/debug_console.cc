#include "debug_console.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_console.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "sdkconfig.h"

#define TAG "DebugConsole"

namespace {

esp_console_repl_t* g_repl = nullptr;

int CmdFree(int argc, char** argv) {
    (void)argc;
    (void)argv;

    printf("free heap: %lu bytes\r\n", static_cast<unsigned long>(esp_get_free_heap_size()));
    printf("min free heap: %lu bytes\r\n", static_cast<unsigned long>(esp_get_minimum_free_heap_size()));
    printf("internal free: %u bytes\r\n", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    printf("spiram free: %u bytes\r\n", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return 0;
}

int CmdRestart(int argc, char** argv) {
    (void)argc;
    (void)argv;

    printf("restarting...\r\n");
    fflush(stdout);
    esp_restart();
    return 0;
}

int CmdSdStat(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "/sdcard";
    struct stat st = {};
    if (stat(path, &st) != 0) {
        printf("%s: %s\r\n", path, strerror(errno));
        return 1;
    }

    printf("%s mounted, mode=0%o\r\n", path, static_cast<unsigned>(st.st_mode));
    return 0;
}

int CmdLs(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "/sdcard";
    DIR* dir = opendir(path);
    if (dir == nullptr) {
        printf("%s: %s\r\n", path, strerror(errno));
        return 1;
    }

    struct dirent* entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        char child_path[256];
        int written = snprintf(child_path, sizeof(child_path), "%s/%s", path, entry->d_name);
        struct stat st = {};
        if (written > 0 && written < static_cast<int>(sizeof(child_path)) && stat(child_path, &st) == 0) {
            printf("%c %8ld %s\r\n", S_ISDIR(st.st_mode) ? 'd' : '-', static_cast<long>(st.st_size), entry->d_name);
        } else {
            printf("?          %s\r\n", entry->d_name);
        }
    }

    closedir(dir);
    return 0;
}

int CmdCat(int argc, char** argv) {
    if (argc < 2) {
        printf("usage: cat <file>\r\n");
        return 1;
    }

    FILE* file = fopen(argv[1], "r");
    if (file == nullptr) {
        printf("%s: %s\r\n", argv[1], strerror(errno));
        return 1;
    }

    char buffer[256];
    while (fgets(buffer, sizeof(buffer), file) != nullptr) {
        fputs(buffer, stdout);
    }
    if (ferror(file)) {
        printf("\r\nread error: %s\r\n", strerror(errno));
        fclose(file);
        return 1;
    }

    fclose(file);
    printf("\r\n");
    return 0;
}

void RegisterCommand(const char* name, const char* help, const char* hint, esp_console_cmd_func_t func) {
    const esp_console_cmd_t command = {
        .command = name,
        .help = help,
        .hint = hint,
        .func = func,
        .argtable = nullptr,
        .func_w_context = nullptr,
        .context = nullptr,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_console_cmd_register(&command));
}

void RegisterDebugCommands() {
    esp_console_register_help_command();
    RegisterCommand("free", "Show heap usage", nullptr, CmdFree);
    RegisterCommand("restart", "Restart the device", nullptr, CmdRestart);
    RegisterCommand("sdstat", "Check that a path is mounted", "[path]", CmdSdStat);
    RegisterCommand("ls", "List a directory", "[path]", CmdLs);
    RegisterCommand("cat", "Print a text file", "<file>", CmdCat);
}

}  // namespace

esp_err_t StartDebugConsole(void) {
    if (g_repl != nullptr) {
        return ESP_OK;
    }

    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "xiaozhi> ";
    repl_config.max_cmdline_length = 256;
    repl_config.task_stack_size = 4096;
    repl_config.task_priority = 2;

    RegisterDebugCommands();

#if defined(CONFIG_ESP_CONSOLE_UART_DEFAULT) || defined(CONFIG_ESP_CONSOLE_UART_CUSTOM)
    esp_console_dev_uart_config_t dev_config = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    esp_err_t ret = esp_console_new_repl_uart(&dev_config, &repl_config, &g_repl);
#elif defined(CONFIG_ESP_CONSOLE_USB_CDC)
    esp_console_dev_usb_cdc_config_t dev_config = ESP_CONSOLE_DEV_CDC_CONFIG_DEFAULT();
    esp_err_t ret = esp_console_new_repl_usb_cdc(&dev_config, &repl_config, &g_repl);
#elif defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG)
    esp_console_dev_usb_serial_jtag_config_t dev_config = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    esp_err_t ret = esp_console_new_repl_usb_serial_jtag(&dev_config, &repl_config, &g_repl);
#else
    ESP_LOGW(TAG, "ESP console is disabled in sdkconfig");
    return ESP_ERR_NOT_SUPPORTED;
#endif

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "failed to create REPL: %s", esp_err_to_name(ret));
        g_repl = nullptr;
        return ret;
    }

    ret = esp_console_start_repl(g_repl);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "failed to start REPL: %s", esp_err_to_name(ret));
        return ret;
    }

    ESP_LOGI(TAG, "serial console ready, prompt=xiaozhi>");
    return ESP_OK;
}
