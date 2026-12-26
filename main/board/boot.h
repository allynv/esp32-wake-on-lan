#pragma once

#include <cstdint>

#include "esp_err.h"

namespace xcore {

// Detects a single long press of the active-low BOOT button.
class BootButton {
public:
    BootButton(int gpio, uint32_t long_press_ms);
    esp_err_t init();
    bool poll(uint32_t now_ms);

private:
    int gpio_;
    uint32_t long_press_ms_;
    bool initialized_ = false;
    bool raw_pressed_ = false;
    bool stable_pressed_ = false;
    bool triggered_ = false;
    uint32_t raw_change_ms_ = 0;
    uint32_t press_start_ms_ = 0;
};

}  // namespace xcore
