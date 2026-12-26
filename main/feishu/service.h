#pragma once

#include <cstdint>

#include "esp_err.h"

namespace xcore {
namespace feishu {

struct Status {
    bool enabled;
    bool configured;
    bool bound;
    bool has_secret;
    char state[16];
    char last_error[160];
    uint64_t last_error_sec;
    char app_id[64];
    char mobile[32];
    uint64_t last_check;
    uint64_t last_wake;
};

struct RegistrationInfo {
    char state[16];
    char url[512];
    char user_code[32];
    char error[160];
    int interval;
    int expires_in;
};

esp_err_t init();
esp_err_t start();
Status status();
RegistrationInfo registration_info();

esp_err_t save_config(bool enabled, const char* app_id,
                      const char* app_secret_or_empty, const char* mobile);
esp_err_t request_reconnect();
esp_err_t request_registration_start();
esp_err_t request_registration_rebind();

}  // namespace feishu
}  // namespace xcore
