#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "feishu/pbbp2.h"
#include "feishu/wstypes.h"

namespace xcore {
namespace feishu {
namespace longconn {

struct Event {
    pbbp2::Frame* frame;
    int64_t received_ms;
};

// Starts a WebSocket session. The service task must call stop() before
// starting a new session. events/event_bit are signaled for connection state
// changes and whenever a complete event frame is queued.
esp_err_t start(const char* url, int service_id, const WsClientConfig& config,
                EventGroupHandle_t events, EventBits_t event_bit);

// Stops and destroys the current session, drains queued events and drops any
// partially reassembled frames. Must not be called from the WebSocket task.
void stop();

bool active();
bool is_connected();

// Non-blocking dequeue. The returned frame and event must be released with
// release_event(). No new event is queued after stop() completes.
bool take_event(Event* out);
void release_event(Event* event);

// Send a Feishu pbbp2 ping control frame.
esp_err_t send_ping();

// Send the response for a received data frame. The frame is modified in place.
esp_err_t send_ack(pbbp2::Frame* frame, int code, uint32_t biz_rt_ms);

WsClientConfig config();
int64_t last_pong_mono_ms();
void get_last_error(char* out, size_t cap);

}  // namespace longconn
}  // namespace feishu
}  // namespace xcore
