#include "feishu/pbbp2.h"

#include <cstdlib>
#include <cstring>

#include "esp_log.h"
#include "sdkconfig.h"

namespace xcore {
namespace feishu {
namespace pbbp2 {
namespace {

#if CONFIG_XCORE_FEISHU_PROTOCOL_SELFTEST
constexpr const char* kTag = "pbbp2_test";

Frame* allocate_frame()
{
    return static_cast<Frame*>(std::calloc(1, sizeof(Frame)));
}

bool round_trip_ping()
{
    Frame* frame = allocate_frame();
    Frame* decoded = allocate_frame();
    uint8_t* encoded = static_cast<uint8_t*>(std::malloc(kMaxEncodedFrame));
    if (frame == nullptr || decoded == nullptr || encoded == nullptr)
    {
        std::free(frame);
        std::free(decoded);
        std::free(encoded);
        return false;
    }

    build_ping(42, frame);
    size_t length = 0;
    const esp_err_t encoded_error =
        encode(*frame, encoded, kMaxEncodedFrame, &length);
    const esp_err_t decoded_error =
        encoded_error == ESP_OK ? decode(encoded, length, decoded)
                                : ESP_ERR_INVALID_STATE;
    const char* type = find_header(*decoded, "type");
    const bool ok = encoded_error == ESP_OK && decoded_error == ESP_OK &&
                    decoded->method == kMethodControl &&
                    decoded->service == 42 && type != nullptr &&
                    std::strcmp(type, "ping") == 0;
    std::free(frame);
    std::free(decoded);
    std::free(encoded);
    return ok;
}

bool round_trip_event()
{
    Frame* work = allocate_frame();
    Frame* scratch = allocate_frame();
    uint8_t* encoded = static_cast<uint8_t*>(std::malloc(kMaxEncodedFrame));
    if (work == nullptr || scratch == nullptr || encoded == nullptr)
    {
        std::free(work);
        std::free(scratch);
        std::free(encoded);
        return false;
    }

    work->seq_id = 123;
    work->log_id = 456;
    work->service = 7;
    work->method = kMethodData;
    set_header(work, "type", "event");
    set_header(work, "message_id", "om_test");
    set_header(work, "trace_id", "trace_test");
    set_header(work, "sum", "1");
    set_header(work, "seq", "0");
    std::memcpy(work->payload_encoding, "json", 5);
    std::memcpy(work->payload_type, "event", 6);
    const char* body = "{\"header\":{\"event_type\":\"im.message.receive_v1\"}}";
    work->payload_len = std::strlen(body);
    std::memcpy(work->payload, body, work->payload_len);

    size_t length = 0;
    bool ok = encode(*work, encoded, kMaxEncodedFrame, &length) == ESP_OK &&
              decode(encoded, length, scratch) == ESP_OK;
    if (ok)
    {
        const char* type = find_header(*scratch, "type");
        ok = scratch->seq_id == 123 && scratch->log_id == 456 &&
             scratch->service == 7 && scratch->method == kMethodData &&
             scratch->payload_len == std::strlen(body) &&
             std::memcmp(scratch->payload, body, scratch->payload_len) == 0 &&
             type != nullptr && std::strcmp(type, "event") == 0;
    }
    if (ok && set_response(scratch, 200, 1234) &&
        encode(*scratch, encoded, kMaxEncodedFrame, &length) == ESP_OK &&
        decode(encoded, length, work) == ESP_OK)
    {
        ok = work->payload_len == 12 &&
             std::memcmp(work->payload, "{\"code\":200}", 12) == 0 &&
             find_header(*work, "biz_rt") != nullptr &&
             work->method == kMethodData &&
             decode(encoded, length > 1 ? length - 1 : length, scratch) !=
                 ESP_OK;
    }
    else
    {
        ok = false;
    }
    std::free(work);
    std::free(scratch);
    std::free(encoded);
    return ok;
}
#endif

}  // namespace

bool self_test()
{
#if CONFIG_XCORE_FEISHU_PROTOCOL_SELFTEST
    const bool ping_ok = round_trip_ping();
    const bool event_ok = round_trip_event();
    ESP_LOGI(kTag, "pbbp2 self-test %s (ping=%s event=%s)",
             ping_ok && event_ok ? "ok" : "FAILED",
             ping_ok ? "ok" : "failed", event_ok ? "ok" : "failed");
    return ping_ok && event_ok;
#else
    return true;
#endif
}

}  // namespace pbbp2
}  // namespace feishu
}  // namespace xcore
