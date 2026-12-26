#pragma once

#include "esp_err.h"

struct cJSON;

namespace xcore {
namespace board_info {

void init();
void record_current_task_stack();
bool is_valid_timezone_offset(int offset_minutes);
esp_err_t set_timezone_offset(int offset_minutes);
cJSON* json();

}  // namespace board_info
}  // namespace xcore
