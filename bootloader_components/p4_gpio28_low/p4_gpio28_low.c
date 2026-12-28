#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32P4
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "hal/gpio_ll.h"
#include "soc/gpio_struct.h"

#define TP_INT_GPIO_NUM   28
#define TP_RESET_GPIO_NUM 23
#endif

void bootloader_hooks_include(void)
{
}

#if CONFIG_IDF_TARGET_ESP32P4
void bootloader_before_init(void)
{
    gpio_ll_set_level(&GPIO, TP_INT_GPIO_NUM, 0);
    esp_rom_gpio_pad_select_gpio(TP_INT_GPIO_NUM);
    gpio_ll_matrix_out_default(&GPIO, TP_INT_GPIO_NUM);
    gpio_ll_output_enable(&GPIO, TP_INT_GPIO_NUM);

    gpio_ll_set_level(&GPIO, TP_RESET_GPIO_NUM, 0);
    esp_rom_gpio_pad_select_gpio(TP_RESET_GPIO_NUM);
    gpio_ll_matrix_out_default(&GPIO, TP_RESET_GPIO_NUM);
    gpio_ll_output_enable(&GPIO, TP_RESET_GPIO_NUM);

    esp_rom_delay_us(6000);
    gpio_ll_set_level(&GPIO, TP_RESET_GPIO_NUM, 1);
}
#endif
