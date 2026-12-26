#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "esp_wifi_types.h"

namespace xcore {
namespace wifi {

struct NetInfo {
    bool connected;
    uint32_t ip;
    uint32_t netmask;
    uint32_t gateway;
    char ssid[33];
    int rssi;
    int channel;
};

esp_err_t start();
bool has_credentials();
bool is_connected();
NetInfo netinfo();
size_t setup_ap_client_count();
bool setup_ap_client_has_ip(uint32_t peer_ip_host_order);

esp_err_t scan(wifi_ap_record_t* out, size_t max, size_t* count);
esp_err_t provision(const char* ssid, const char* password);

esp_err_t open_setup_ap();
esp_err_t close_setup_ap();
bool setup_ap_active();

}  // namespace wifi
}  // namespace xcore
