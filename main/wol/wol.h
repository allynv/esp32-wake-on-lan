#pragma once

#include <cstdint>

#include "esp_err.h"

#include "devices/store.h"

namespace xcore {
namespace wol {

struct Result {
    const char* error = nullptr;  // nullptr 表示成功
    uint8_t packets = 0;
    char target[16] = {};
};

esp_err_t parse_mac(const char* text, uint8_t out[6]);
void format_mac(const uint8_t mac[6], char out[18]);
Result send(const devices::Device& device);

}  // namespace wol
}  // namespace xcore
