#pragma once

#include <cstddef>

struct cJSON;

namespace xcore {
namespace feishu {

constexpr size_t kWsUrlCap = 2048;
constexpr int kWsDefaultPingIntervalSec = 120;
constexpr int kWsDefaultReconnectIntervalSec = 120;
constexpr int kWsDefaultReconnectNonceSec = 30;
constexpr int kWsDefaultReconnectCount = -1;

struct WsClientConfig {
    int ping_interval_sec = kWsDefaultPingIntervalSec;
    int reconnect_interval_sec = kWsDefaultReconnectIntervalSec;
    int reconnect_nonce_sec = kWsDefaultReconnectNonceSec;
    int reconnect_count = kWsDefaultReconnectCount;
};

struct WsEndpoint {
    char url[kWsUrlCap];
    int service_id;
    WsClientConfig config;
};

// Applies the known client configuration fields from a JSON object. With
// clamp_out_of_range, numeric values outside the allowed range are clamped;
// otherwise they are ignored.
void apply_ws_client_config(const cJSON* object, WsClientConfig* config,
                            bool clamp_out_of_range);

}  // namespace feishu
}  // namespace xcore
