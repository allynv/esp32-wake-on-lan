#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

namespace xcore {
namespace feishu {
namespace pbbp2 {

constexpr size_t kMaxHeaders = 16;
constexpr size_t kHeaderKeyCap = 32;
constexpr size_t kHeaderValueCap = 128;
constexpr size_t kPayloadEncodingCap = 32;
constexpr size_t kPayloadTypeCap = 48;
constexpr size_t kLogIdNewCap = 64;
constexpr size_t kMaxPayload = 8 * 1024;
constexpr size_t kMaxEncodedFrame = 16 * 1024;

// Values of the "method" field.
constexpr int32_t kMethodControl = 0;
constexpr int32_t kMethodData = 1;

struct Header {
    char key[kHeaderKeyCap];
    char value[kHeaderValueCap];
};

struct Frame {
    uint64_t seq_id;
    uint64_t log_id;
    int32_t service;
    int32_t method;
    Header headers[kMaxHeaders];
    size_t header_count;
    char payload_encoding[kPayloadEncodingCap];
    char payload_type[kPayloadTypeCap];
    uint8_t payload[kMaxPayload];
    size_t payload_len;
    char log_id_new[kLogIdNewCap];
};

void clear(Frame* frame);

// Decode one complete pbbp2 protobuf frame. Returns ESP_ERR_INVALID_ARG for
// malformed or oversized input and ESP_ERR_INVALID_SIZE when the frame does
// not fit the fixed in-memory representation.
esp_err_t decode(const uint8_t* data, size_t length, Frame* out);

// Encode a frame into caller-provided storage. *out_length is set on success.
esp_err_t encode(const Frame& frame, uint8_t* out, size_t capacity,
                 size_t* out_length);

const char* find_header(const Frame& frame, const char* key);

// Replace an existing header or append one. Returns false when out of space.
bool set_header(Frame* frame, const char* key, const char* value);

// Build a Feishu application-level ping control frame.
void build_ping(int32_t service_id, Frame* out);

// Convert a received data frame into its response form: payload becomes a JSON
// result and a biz_rt header is added. The frame keeps its method and headers.
bool set_response(Frame* frame, int code, uint32_t biz_rt_ms);

// On-device protocol round-trip test used by the optional Kconfig self-test.
bool self_test();

}  // namespace pbbp2
}  // namespace feishu
}  // namespace xcore
