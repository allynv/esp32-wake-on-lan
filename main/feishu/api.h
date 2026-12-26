#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "feishu/wstypes.h"

namespace xcore {
namespace feishu {

struct ApiError {
    int code;
    int http_status;
    bool transport;
    char message[96];
    char log_id[64];
};

struct Token {
    char value[256];
    uint64_t expire_at_mono_ms;
};

struct Message {
    char message_id[64];
    uint64_t create_time_ms;
    char msg_type[24];
    bool deleted;
    char sender_id[128];
    char sender_type[16];
    char sender_id_type[16];
    char text[512];
};

struct RegistrationStart {
    char device_code[1024];
    char user_code[32];
    char verification_uri_complete[512];
    uint32_t expires_in;
    uint32_t interval;
};

enum class RegistrationPollStatus {
    Pending,
    SlowDown,
    AccessDenied,
    Expired,
    Authorized,
    Failed,
};

struct RegistrationPoll {
    RegistrationPollStatus status;
    char app_id[64];
    char app_secret[128];
    char open_id[128];
    char tenant_brand[16];
    char error[160];
};

esp_err_t fetch_token(const char* app_id, const char* app_secret, Token* out,
                      ApiError* err);
esp_err_t resolve_open_id(const char* token, const char* mobile,
                          char out_open_id[128], ApiError* err);
esp_err_t send_text_to_open_id(const char* token, const char* open_id,
                               const char* text, char out_chat_id[128],
                               ApiError* err);
esp_err_t send_text_to_chat(const char* token, const char* chat_id,
                            const char* text, ApiError* err);
esp_err_t list_messages(const char* token, const char* chat_id,
                        uint64_t start_sec, uint64_t end_sec,
                        const char* page_token,
                        Message* out, size_t max_out, size_t* out_count,
                        bool* has_more, char next_token[256], ApiError* err);
esp_err_t fetch_ws_endpoint(const char* app_id, const char* app_secret,
                            WsEndpoint* out, ApiError* err);
esp_err_t registration_begin(RegistrationStart* out, ApiError* err);
esp_err_t registration_poll(const char* device_code, RegistrationPoll* out,
                            ApiError* err);

}  // namespace feishu
}  // namespace xcore
