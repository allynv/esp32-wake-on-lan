#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

namespace xcore {
namespace devices {

constexpr size_t kMaxDevices = 16;
constexpr size_t kNameMax = 32;

struct Device {
    char name[kNameMax + 1];
    uint8_t mac[6];
    uint16_t port;
};

esp_err_t init();

size_t count();
size_t snapshot(Device* out);

esp_err_t add(const Device& device);
esp_err_t update(size_t index, const Device& device);
esp_err_t remove(size_t index);

}  // namespace devices
}  // namespace xcore
