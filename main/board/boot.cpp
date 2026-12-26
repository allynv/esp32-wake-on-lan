#include "board/boot.h"

#include "driver/gpio.h"
#include "esp_log.h"

namespace xcore {
namespace {

constexpr const char *kTag = "boot";
constexpr uint32_t kDebounceMs = 40;

}  // namespace

BootButton::BootButton(int gpio, uint32_t long_press_ms)
    : gpio_(gpio), long_press_ms_(long_press_ms)
{
}

esp_err_t BootButton::init()
{
    if (gpio_ < 0 || gpio_ > 48) {
        ESP_LOGE(kTag, "BOOT 按键 GPIO 无效: %d", gpio_);
        return ESP_ERR_INVALID_ARG;
    }

    gpio_config_t config = {};
    config.pin_bit_mask = 1ULL << gpio_;
    config.mode = GPIO_MODE_INPUT;
    config.pull_up_en = GPIO_PULLUP_ENABLE;
    config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    config.intr_type = GPIO_INTR_DISABLE;

    const esp_err_t err = gpio_config(&config);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "配置 BOOT 按键 GPIO 失败: %s", esp_err_to_name(err));
        return err;
    }
    initialized_ = true;
    raw_pressed_ = false;
    stable_pressed_ = false;
    triggered_ = false;
    raw_change_ms_ = 0;
    press_start_ms_ = 0;
    return ESP_OK;
}

bool BootButton::poll(uint32_t now_ms)
{
    if (!initialized_) {
        return false;
    }

    const bool raw_pressed = gpio_get_level(static_cast<gpio_num_t>(gpio_)) == 0;
    if (raw_pressed != raw_pressed_) {
        raw_pressed_ = raw_pressed;
        raw_change_ms_ = now_ms;
    }

    if (raw_pressed_ != stable_pressed_ && now_ms - raw_change_ms_ >= kDebounceMs) {
        stable_pressed_ = raw_pressed_;
        if (stable_pressed_) {
            press_start_ms_ = now_ms;
            triggered_ = false;
        }
    }

    if (stable_pressed_ && !triggered_ && now_ms - press_start_ms_ >= long_press_ms_) {
        triggered_ = true;
        return true;
    }
    return false;
}

}  // namespace xcore
