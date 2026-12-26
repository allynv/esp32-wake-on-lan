#pragma once

#include "cJSON.h"

namespace xcore {
namespace feishu {

// Returns object[key] when it is a string, otherwise nullptr.
inline const char* json_string(const cJSON* object, const char* key)
{
    if (!cJSON_IsObject(object) || key == nullptr)
    {
        return nullptr;
    }
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) && item->valuestring != nullptr
               ? item->valuestring
               : nullptr;
}

}  // namespace feishu
}  // namespace xcore
