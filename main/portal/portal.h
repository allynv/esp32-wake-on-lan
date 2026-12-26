#pragma once

#include <cstdint>

#include "esp_err.h"

namespace xcore {
namespace portal {

esp_err_t start();
esp_err_t open();
esp_err_t close();
bool active();
void tick(uint32_t now_ms);

}  // namespace portal
}  // namespace xcore
