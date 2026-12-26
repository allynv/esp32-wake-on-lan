#include "feishu/api.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "feishu/json.h"

namespace xcore {
namespace feishu {
namespace {

constexpr const char* kBaseUrl = "https://open.feishu.cn";
constexpr const char* kRegistrationUrl =
    "https://accounts.feishu.cn/oauth/v1/app/registration";
constexpr size_t kResponseCap = 16 * 1024;
constexpr size_t kUrlCap = 2048;
constexpr size_t kEncodedCap = 1024;
constexpr int kTimeoutMs = 15000;
constexpr uint64_t kDefaultTokenExpireSec = 7200;

struct HttpContext {
    char* body;
    size_t capacity;
    size_t length;
    bool overflow;
    char log_id[64];
};

struct ExtraHeader {
    const char* key;
    const char* value;
};

struct HttpRequestOptions {
    const char* method;
    const char* url;
    const char* token;
    const char* content_type;
    const char* body;
    const ExtraHeader* extra_headers;
    size_t extra_header_count;
    bool check_business_code;
};

static void copy_text(char* dst, size_t cap, const char* src)
{
    if (dst == nullptr || cap == 0)
    {
        return;
    }
    if (src == nullptr)
    {
        dst[0] = '\0';
        return;
    }
    strlcpy(dst, src, cap);
}

static esp_err_t http_event(esp_http_client_event_t* event)
{
    auto* context = static_cast<HttpContext*>(event->user_data);
    if (context == nullptr)
    {
        return ESP_OK;
    }
    if (event->event_id == HTTP_EVENT_ON_HEADER)
    {
        if (event->header_key != nullptr && event->header_value != nullptr &&
            strcasecmp(event->header_key, "X-Tt-Logid") == 0)
        {
            copy_text(context->log_id, sizeof(context->log_id),
                      event->header_value);
        }
        return ESP_OK;
    }
    if (event->event_id != HTTP_EVENT_ON_DATA || event->data == nullptr ||
        event->data_len <= 0)
    {
        return ESP_OK;
    }
    const size_t chunk = static_cast<size_t>(event->data_len);
    if (context->length + chunk > context->capacity)
    {
        context->overflow = true;
        return ESP_FAIL;
    }
    std::memcpy(context->body + context->length, event->data, chunk);
    context->length += chunk;
    context->body[context->length] = '\0';
    return ESP_OK;
}

static void clear_error(ApiError* err)
{
    if (err != nullptr)
    {
        std::memset(err, 0, sizeof(*err));
        err->code = -1;
    }
}

static void set_error(ApiError* err, int code, int http_status, bool transport,
                      const char* message, const char* log_id)
{
    if (err == nullptr)
    {
        return;
    }
    err->code = code;
    err->http_status = http_status;
    err->transport = transport;
    copy_text(err->message, sizeof(err->message), message);
    copy_text(err->log_id, sizeof(err->log_id), log_id);
}

static void describe_http_error(esp_err_t err, char* out, size_t cap)
{
    if (out == nullptr || cap == 0)
    {
        return;
    }
    const char* hint = nullptr;
    switch (err)
    {
    case ESP_ERR_HTTP_EAGAIN:
        std::snprintf(out, cap, "等待飞书响应头超时（%d 秒无新数据，%s）",
                      kTimeoutMs / 1000, esp_err_to_name(err));
        return;
    case ESP_ERR_HTTP_CONNECT:
        hint = "无法连接飞书";
        break;
    case ESP_ERR_HTTP_CONNECTING:
        hint = "正在连接飞书";
        break;
    case ESP_ERR_HTTP_READ_TIMEOUT:
        hint = "读取飞书响应超时";
        break;
    case ESP_ERR_HTTP_FETCH_HEADER:
        hint = "读取飞书响应头失败";
        break;
    case ESP_ERR_HTTP_CONNECTION_CLOSED:
        hint = "飞书关闭了连接";
        break;
    case ESP_ERR_HTTP_INCOMPLETE_DATA:
        hint = "飞书响应数据不完整";
        break;
    case ESP_ERR_HTTP_WRITE_DATA:
        hint = "向飞书发送请求失败";
        break;
    case ESP_ERR_HTTP_MAX_REDIRECT:
        hint = "飞书接口重定向次数过多";
        break;
    case ESP_ERR_HTTP_HEADER_TOO_LONG:
        hint = "飞书请求头过长";
        break;
    default:
        break;
    }
    if (hint != nullptr)
    {
        std::snprintf(out, cap, "%s（%s）", hint, esp_err_to_name(err));
    }
    else
    {
        std::snprintf(out, cap, "请求飞书失败（%s）", esp_err_to_name(err));
    }
}

static cJSON* http_json(const HttpRequestOptions& options, ApiError* err)
{
    clear_error(err);

    char* response = static_cast<char*>(std::malloc(kResponseCap + 1));
    if (response == nullptr)
    {
        set_error(err, -1, 0, true, "内存不足", "");
        return nullptr;
    }
    response[0] = '\0';

    HttpContext context = {};
    context.body = response;
    context.capacity = kResponseCap;

    esp_http_client_config_t config = {};
    config.url = options.url;
    config.method = std::strcmp(options.method, "POST") == 0
                        ? HTTP_METHOD_POST
                        : HTTP_METHOD_GET;
    config.timeout_ms = kTimeoutMs;
    config.buffer_size = 2048;
    config.disable_auto_redirect = true;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.event_handler = http_event;
    config.user_data = &context;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr)
    {
        std::free(response);
        set_error(err, -1, 0, true, "初始化 HTTP 客户端失败", "");
        return nullptr;
    }

    esp_http_client_set_header(client, "Accept", "application/json");
    for (size_t i = 0; i < options.extra_header_count; ++i)
    {
        if (options.extra_headers[i].key != nullptr &&
            options.extra_headers[i].value != nullptr)
        {
            esp_http_client_set_header(client, options.extra_headers[i].key,
                                       options.extra_headers[i].value);
        }
    }
    if (options.token != nullptr && options.token[0] != '\0')
    {
        char authorization[320];
        std::snprintf(authorization, sizeof(authorization), "Bearer %s",
                      options.token);
        esp_http_client_set_header(client, "Authorization", authorization);
    }
    if (options.body != nullptr)
    {
        if (options.content_type != nullptr)
        {
            esp_http_client_set_header(client, "Content-Type",
                                       options.content_type);
        }
        esp_http_client_set_post_field(client, options.body,
                                       static_cast<int>(std::strlen(options.body)));
    }

    const esp_err_t performed = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (context.overflow)
    {
        std::free(response);
        set_error(err, -1, status, false, "飞书响应超过内存上限", context.log_id);
        return nullptr;
    }
    if (performed != ESP_OK)
    {
        std::free(response);
        char message[96];
        describe_http_error(performed, message, sizeof(message));
        set_error(err, -1, status, true, message, context.log_id);
        return nullptr;
    }
    if (status >= 300 && status < 400)
    {
        std::free(response);
        set_error(err, -1, status, false, "飞书接口返回重定向", context.log_id);
        return nullptr;
    }

    cJSON* root = cJSON_Parse(response);
    std::free(response);
    if (root == nullptr)
    {
        char message[64];
        std::snprintf(message, sizeof(message), "飞书响应解析失败（HTTP %d）",
                      status);
        set_error(err, -1, status, false, message, context.log_id);
        return nullptr;
    }

    if (options.check_business_code)
    {
        const cJSON* code_item = cJSON_GetObjectItemCaseSensitive(root, "code");
        const int code = cJSON_IsNumber(code_item) ? code_item->valueint : 0;
        if (code != 0 || status < 200 || status >= 300)
        {
            const char* msg = json_string(root, "msg");
            char message[96];
            if (code != 0)
            {
                copy_text(message, sizeof(message), msg);
            }
            else
            {
                std::snprintf(message, sizeof(message), "HTTP %d", status);
            }
            set_error(err, code != 0 ? code : -1, status, false, message,
                      context.log_id);
            cJSON_Delete(root);
            return nullptr;
        }
    }

    if (err != nullptr)
    {
        err->code = 0;
        err->http_status = status;
        err->transport = false;
        err->message[0] = '\0';
        copy_text(err->log_id, sizeof(err->log_id), context.log_id);
    }
    return root;
}

static cJSON* request_json(const char* method, const char* url,
                           const char* token, const char* json_body,
                           ApiError* err, const ExtraHeader* extra_headers = nullptr,
                           size_t extra_header_count = 0)
{
    const HttpRequestOptions options = {
        method,
        url,
        token,
        json_body != nullptr ? "application/json; charset=utf-8" : nullptr,
        json_body,
        extra_headers,
        extra_header_count,
        true,
    };
    return http_json(options, err);
}

static bool percent_encode(const char* input, char* output, size_t cap)
{
    if (input == nullptr || output == nullptr || cap == 0)
    {
        return false;
    }
    static const char* kHex = "0123456789ABCDEF";
    size_t used = 0;
    for (const unsigned char* p =
             reinterpret_cast<const unsigned char*>(input);
         *p != '\0'; ++p)
    {
        const unsigned char c = *p;
        const bool unreserved =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
            c == '~';
        if (unreserved)
        {
            if (used + 1 >= cap)
            {
                return false;
            }
            output[used++] = static_cast<char>(c);
        }
        else
        {
            if (used + 3 >= cap)
            {
                return false;
            }
            output[used++] = '%';
            output[used++] = kHex[c >> 4];
            output[used++] = kHex[c & 0x0f];
        }
    }
    output[used] = '\0';
    return true;
}

static esp_err_t post_message_to_endpoint(const char* token,
                                          const char* receive_id_type,
                                          const char* receive_id,
                                          const char* text,
                                          char* out_chat_id, size_t out_cap,
                                          ApiError* err)
{
    cJSON* content = cJSON_CreateObject();
    cJSON* body = cJSON_CreateObject();
    if (content == nullptr || body == nullptr)
    {
        cJSON_Delete(content);
        cJSON_Delete(body);
        set_error(err, -1, 0, false, "内存不足", "");
        return ESP_FAIL;
    }
    cJSON_AddStringToObject(content, "text", text != nullptr ? text : "");
    char* content_json = cJSON_PrintUnformatted(content);
    cJSON_Delete(content);
    if (content_json == nullptr)
    {
        cJSON_Delete(body);
        set_error(err, -1, 0, false, "构造消息失败", "");
        return ESP_FAIL;
    }
    cJSON_AddStringToObject(body, "receive_id", receive_id);
    cJSON_AddStringToObject(body, "msg_type", "text");
    cJSON_AddStringToObject(body, "content", content_json);
    cJSON_free(content_json);

    char* body_json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (body_json == nullptr)
    {
        set_error(err, -1, 0, false, "构造消息失败", "");
        return ESP_FAIL;
    }

    char url[kUrlCap];
    const int written =
        std::snprintf(url, sizeof(url),
                      "%s/open-apis/im/v1/messages?receive_id_type=%s",
                      kBaseUrl, receive_id_type);
    cJSON* root = nullptr;
    esp_err_t result = ESP_FAIL;
    if (written > 0 && static_cast<size_t>(written) < sizeof(url))
    {
        root = request_json("POST", url, token, body_json, err);
        if (root != nullptr)
        {
            result = ESP_OK;
            if (out_chat_id != nullptr)
            {
                out_chat_id[0] = '\0';
                const char* chat_id = json_string(
                    cJSON_GetObjectItemCaseSensitive(root, "data"), "chat_id");
                if (chat_id != nullptr && chat_id[0] != '\0')
                {
                    copy_text(out_chat_id, out_cap, chat_id);
                }
                else if (receive_id_type != nullptr &&
                         std::strcmp(receive_id_type, "open_id") == 0)
                {
                    result = ESP_FAIL;
                    set_error(err, -1, 0, false,
                              "飞书响应缺少 data.chat_id", "");
                }
            }
            cJSON_Delete(root);
        }
    }
    else
    {
        set_error(err, -1, 0, false, "构造请求地址失败", "");
    }
    cJSON_free(body_json);
    return result;
}

static cJSON* request_registration_json(const char* form_body, ApiError* err)
{
    if (form_body == nullptr)
    {
        set_error(err, -1, 0, false, "请求内容为空", "");
        return nullptr;
    }
    const HttpRequestOptions options = {
        "POST",
        kRegistrationUrl,
        nullptr,
        "application/x-www-form-urlencoded",
        form_body,
        nullptr,
        0,
        false,
    };
    return http_json(options, err);
}

static bool json_string_field(const cJSON* root, const char* key, char* out,
                              size_t cap)
{
    const char* value = json_string(root, key);
    if (value == nullptr || std::strlen(value) >= cap)
    {
        return false;
    }
    copy_text(out, cap, value);
    return true;
}

static bool json_uint_field(const cJSON* root, const char* key, uint32_t* out,
                            uint32_t fallback)
{
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsNumber(item) && item->valuedouble > 0)
    {
        *out = static_cast<uint32_t>(item->valuedouble);
        return true;
    }
    if (cJSON_IsString(item) && item->valuestring != nullptr)
    {
        const unsigned long value =
            std::strtoul(item->valuestring, nullptr, 10);
        if (value > 0)
        {
            *out = static_cast<uint32_t>(value);
            return true;
        }
    }
    *out = fallback;
    return fallback > 0;
}

static bool is_feishu_host(const char* host, size_t length)
{
    if (host == nullptr || length == 0 || length >= 128)
    {
        return false;
    }
    char lower[128];
    for (size_t i = 0; i < length; ++i)
    {
        lower[i] = static_cast<char>(
            std::tolower(static_cast<unsigned char>(host[i])));
    }
    lower[length] = '\0';
    if (std::strcmp(lower, "feishu.cn") == 0)
    {
        return true;
    }
    return length > 10 && std::strcmp(lower + length - 10, ".feishu.cn") == 0;
}

static bool is_safe_verification_url(const char* url)
{
    if (url == nullptr || strncasecmp(url, "https://", 8) != 0)
    {
        return false;
    }
    for (const unsigned char* p =
             reinterpret_cast<const unsigned char*>(url);
         *p != '\0'; ++p)
    {
        if (*p < 0x20 || *p == 0x7f || *p == '@' || *p == '\\')
        {
            return false;
        }
    }
    const char* authority = url + 8;
    const char* end = authority;
    while (*end != '\0' && *end != '/' && *end != '?' && *end != '#' &&
           *end != ':')
    {
        ++end;
    }
    if (!is_feishu_host(authority, static_cast<size_t>(end - authority)))
    {
        return false;
    }
    if (*end == ':')
    {
        if (std::strncmp(end, ":443", 4) != 0)
        {
            return false;
        }
        const char next = end[4];
        if (next != '\0' && next != '/' && next != '?' && next != '#')
        {
            return false;
        }
    }
    return true;
}

static void registration_error_from_root(const cJSON* root, int http_status,
                                         ApiError* err)
{
    const cJSON* code_item = cJSON_GetObjectItemCaseSensitive(root, "code");
    const char* error = json_string(root, "error");
    const char* description = json_string(root, "error_description");
    if (error == nullptr)
    {
        error = "";
    }
    if (description == nullptr)
    {
        description = "";
    }
    char message[96];
    if (description[0] != '\0')
    {
        std::snprintf(message, sizeof(message), "飞书注册失败: %s", description);
    }
    else if (error[0] != '\0')
    {
        std::snprintf(message, sizeof(message), "飞书注册失败: %s", error);
    }
    else
    {
        std::snprintf(message, sizeof(message), "飞书注册失败（HTTP %d）",
                      http_status);
    }
    const int code = cJSON_IsNumber(code_item) ? code_item->valueint : -1;
    const char* log_id = err != nullptr ? err->log_id : "";
    char log_copy[64] = {};
    copy_text(log_copy, sizeof(log_copy), log_id);
    set_error(err, code, http_status, false, message, log_copy);
}

}  // namespace

esp_err_t fetch_token(const char* app_id, const char* app_secret, Token* out,
                      ApiError* err)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    out->value[0] = '\0';
    out->expire_at_mono_ms = 0;

    cJSON* body = cJSON_CreateObject();
    if (body == nullptr)
    {
        set_error(err, -1, 0, false, "内存不足", "");
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(body, "app_id", app_id != nullptr ? app_id : "");
    cJSON_AddStringToObject(body, "app_secret",
                            app_secret != nullptr ? app_secret : "");
    char* body_json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (body_json == nullptr)
    {
        set_error(err, -1, 0, false, "构造请求失败", "");
        return ESP_ERR_NO_MEM;
    }

    char url[kUrlCap];
    std::snprintf(url, sizeof(url),
                  "%s/open-apis/auth/v3/tenant_access_token/internal",
                  kBaseUrl);
    cJSON* root = request_json("POST", url, nullptr, body_json, err);
    cJSON_free(body_json);
    if (root == nullptr)
    {
        return ESP_FAIL;
    }

    const char* token_text = json_string(root, "tenant_access_token");
    const cJSON* expire_item =
        cJSON_GetObjectItemCaseSensitive(root, "expire");
    if (token_text == nullptr || token_text[0] == '\0')
    {
        set_error(err, -1, 0, false, "飞书响应缺少 tenant_access_token", "");
        cJSON_Delete(root);
        return ESP_FAIL;
    }
    copy_text(out->value, sizeof(out->value), token_text);
    uint64_t expire = kDefaultTokenExpireSec;
    if (cJSON_IsNumber(expire_item) && expire_item->valuedouble > 0)
    {
        expire = static_cast<uint64_t>(expire_item->valuedouble);
    }
    const uint64_t usable =
        expire > 300 ? expire - 300 : (expire > 60 ? 60 : expire);
    out->expire_at_mono_ms =
        static_cast<uint64_t>(esp_timer_get_time() / 1000) + usable * 1000;
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t resolve_open_id(const char* token, const char* mobile,
                          char out_open_id[128], ApiError* err)
{
    if (out_open_id == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    out_open_id[0] = '\0';

    cJSON* body = cJSON_CreateObject();
    cJSON* mobiles = cJSON_CreateArray();
    if (body == nullptr || mobiles == nullptr)
    {
        cJSON_Delete(body);
        cJSON_Delete(mobiles);
        set_error(err, -1, 0, false, "内存不足", "");
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddItemToArray(mobiles, cJSON_CreateString(mobile != nullptr ? mobile : ""));
    cJSON_AddItemToObject(body, "mobiles", mobiles);
    char* body_json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (body_json == nullptr)
    {
        set_error(err, -1, 0, false, "构造请求失败", "");
        return ESP_ERR_NO_MEM;
    }

    char url[kUrlCap];
    std::snprintf(url, sizeof(url),
                  "%s/open-apis/contact/v3/users/batch_get_id?user_id_type=open_id",
                  kBaseUrl);
    cJSON* root = request_json("POST", url, token, body_json, err);
    cJSON_free(body_json);
    if (root == nullptr)
    {
        return ESP_FAIL;
    }

    const cJSON* data = cJSON_GetObjectItemCaseSensitive(root, "data");
    const cJSON* user_list =
        data != nullptr ? cJSON_GetObjectItemCaseSensitive(data, "user_list")
                        : nullptr;
    const cJSON* first =
        cJSON_IsArray(user_list) ? cJSON_GetArrayItem(user_list, 0) : nullptr;
    const char* id = json_string(first, "user_id");
    if (id == nullptr || id[0] == '\0')
    {
        set_error(err, -1, 0, false, "没有查到用户 open_id", "");
        cJSON_Delete(root);
        return ESP_FAIL;
    }
    copy_text(out_open_id, 128, id);
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t send_text_to_open_id(const char* token, const char* open_id,
                               const char* text, char out_chat_id[128],
                               ApiError* err)
{
    if (out_chat_id == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    return post_message_to_endpoint(token, "open_id", open_id, text,
                                    out_chat_id, 128, err);
}

esp_err_t send_text_to_chat(const char* token, const char* chat_id,
                            const char* text, ApiError* err)
{
    return post_message_to_endpoint(token, "chat_id", chat_id, text, nullptr, 0,
                                    err);
}

esp_err_t list_messages(const char* token, const char* chat_id,
                        uint64_t start_sec, uint64_t end_sec,
                        const char* page_token,
                        Message* out, size_t max_out, size_t* out_count,
                        bool* has_more, char next_token[256], ApiError* err)
{
    if (out == nullptr || out_count == nullptr || has_more == nullptr ||
        next_token == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;
    *has_more = false;
    next_token[0] = '\0';

    char encoded_chat[512];
    if (!percent_encode(chat_id, encoded_chat, sizeof(encoded_chat)))
    {
        set_error(err, -1, 0, false, "会话 ID 过长", "");
        return ESP_ERR_INVALID_SIZE;
    }
    char encoded_token[1024];
    encoded_token[0] = '\0';
    if (page_token != nullptr && page_token[0] != '\0')
    {
        if (!percent_encode(page_token, encoded_token, sizeof(encoded_token)))
        {
            set_error(err, -1, 0, false, "分页标记过长", "");
            return ESP_ERR_INVALID_SIZE;
        }
    }

    char url[kUrlCap];
    int written = std::snprintf(
        url, sizeof(url),
        "%s/open-apis/im/v1/messages?container_id_type=chat&"
        "container_id=%s&sort_type=ByCreateTimeAsc&page_size=3&"
        "start_time=%llu",
        kBaseUrl, encoded_chat,
        static_cast<unsigned long long>(start_sec));
    if (end_sec != 0 && written > 0 &&
        static_cast<size_t>(written) < sizeof(url))
    {
        written = std::snprintf(
            url + written, sizeof(url) - static_cast<size_t>(written),
            "&end_time=%llu", static_cast<unsigned long long>(end_sec));
    }
    if (encoded_token[0] != '\0' && written > 0 &&
        static_cast<size_t>(written) < sizeof(url))
    {
        written = std::snprintf(
            url + written, sizeof(url) - static_cast<size_t>(written),
            "&page_token=%s", encoded_token);
    }
    if (written <= 0 || static_cast<size_t>(written) >= sizeof(url))
    {
        set_error(err, -1, 0, false, "构造请求地址失败", "");
        return ESP_ERR_INVALID_SIZE;
    }

    cJSON* root = request_json("GET", url, token, nullptr, err);
    if (root == nullptr)
    {
        return ESP_FAIL;
    }
    const cJSON* data = cJSON_GetObjectItemCaseSensitive(root, "data");
    if (!cJSON_IsObject(data))
    {
        set_error(err, -1, 0, false, "飞书响应缺少 data", "");
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    const cJSON* more_item = cJSON_GetObjectItemCaseSensitive(data, "has_more");
    *has_more = cJSON_IsTrue(more_item);
    copy_text(next_token, 256, json_string(data, "page_token"));

    const cJSON* items = cJSON_GetObjectItemCaseSensitive(data, "items");
    size_t count = 0;
    if (cJSON_IsArray(items))
    {
        for (int i = 0; i < cJSON_GetArraySize(items) && count < max_out; ++i)
        {
            const cJSON* item = cJSON_GetArrayItem(items, i);
            if (!cJSON_IsObject(item))
            {
                continue;
            }
            Message message = {};

            const char* message_id = json_string(item, "message_id");
            if (message_id == nullptr)
            {
                continue;
            }
            copy_text(message.message_id, sizeof(message.message_id), message_id);

            const char* create_time = json_string(item, "create_time");
            if (create_time != nullptr)
            {
                char* end = nullptr;
                const unsigned long long value =
                    std::strtoull(create_time, &end, 10);
                if (end != create_time)
                {
                    message.create_time_ms = static_cast<uint64_t>(value);
                }
            }

            copy_text(message.msg_type, sizeof(message.msg_type),
                      json_string(item, "msg_type"));

            const cJSON* deleted =
                cJSON_GetObjectItemCaseSensitive(item, "deleted");
            message.deleted = cJSON_IsTrue(deleted);

            const cJSON* sender =
                cJSON_GetObjectItemCaseSensitive(item, "sender");
            copy_text(message.sender_id, sizeof(message.sender_id),
                      json_string(sender, "id"));
            copy_text(message.sender_type, sizeof(message.sender_type),
                      json_string(sender, "sender_type"));
            copy_text(message.sender_id_type, sizeof(message.sender_id_type),
                      json_string(sender, "id_type"));

            const cJSON* body =
                cJSON_GetObjectItemCaseSensitive(item, "body");
            const char* content = json_string(body, "content");
            if (content != nullptr)
            {
                cJSON* content_json = cJSON_Parse(content);
                if (content_json != nullptr)
                {
                    const char* text = json_string(content_json, "text");
                    if (text != nullptr &&
                        std::strlen(text) < sizeof(message.text))
                    {
                        copy_text(message.text, sizeof(message.text), text);
                    }
                    cJSON_Delete(content_json);
                }
            }

            out[count++] = message;
        }
    }
    *out_count = count;
    cJSON_Delete(root);
    return ESP_OK;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F')
    {
        return c - 'A' + 10;
    }
    return -1;
}

static bool percent_decode(const char* input, char* out, size_t cap)
{
    if (input == nullptr || out == nullptr || cap == 0)
    {
        return false;
    }
    size_t used = 0;
    for (const char* p = input; *p != '\0'; ++p)
    {
        if (used + 1 >= cap)
        {
            return false;
        }
        if (*p == '%')
        {
            if (p[1] == '\0' || p[2] == '\0')
            {
                return false;
            }
            const int hi = hex_value(p[1]);
            const int lo = hex_value(p[2]);
            if (hi < 0 || lo < 0)
            {
                return false;
            }
            out[used++] = static_cast<char>((hi << 4) | lo);
            p += 2;
        }
        else
        {
            out[used++] = *p;
        }
    }
    out[used] = '\0';
    return true;
}

static bool query_param(const char* url, const char* key, char* out,
                        size_t cap)
{
    if (url == nullptr || key == nullptr || out == nullptr || cap == 0)
    {
        return false;
    }
    const char* query = std::strchr(url, '?');
    if (query == nullptr)
    {
        return false;
    }
    const size_t key_length = std::strlen(key);
    const char* p = query + 1;
    while (*p != '\0')
    {
        const char* end = std::strchr(p, '&');
        if (end == nullptr)
        {
            end = p + std::strlen(p);
        }
        if (static_cast<size_t>(end - p) > key_length &&
            std::strncmp(p, key, key_length) == 0 && p[key_length] == '=')
        {
            char encoded[128];
            const size_t value_length =
                static_cast<size_t>(end - p) - key_length - 1;
            if (value_length >= sizeof(encoded))
            {
                return false;
            }
            std::memcpy(encoded, p + key_length + 1, value_length);
            encoded[value_length] = '\0';
            return percent_decode(encoded, out, cap);
        }
        p = *end == '&' ? end + 1 : end;
    }
    return false;
}

static void apply_ws_config_field(const cJSON* object, const char* key,
                                  int minimum, int maximum, bool clamp,
                                  int* target)
{
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(item))
    {
        return;
    }
    int value = static_cast<int>(item->valuedouble);
    if (value < minimum)
    {
        if (!clamp)
        {
            return;
        }
        value = minimum;
    }
    if (value > maximum)
    {
        if (!clamp)
        {
            return;
        }
        value = maximum;
    }
    *target = value;
}

void apply_ws_client_config(const cJSON* object, WsClientConfig* config,
                            bool clamp_out_of_range)
{
    if (!cJSON_IsObject(object) || config == nullptr)
    {
        return;
    }
    apply_ws_config_field(object, "PingInterval", 5, 3600,
                          clamp_out_of_range, &config->ping_interval_sec);
    apply_ws_config_field(object, "ReconnectInterval", 1, 3600,
                          clamp_out_of_range, &config->reconnect_interval_sec);
    apply_ws_config_field(object, "ReconnectNonce", 0, 300,
                          clamp_out_of_range, &config->reconnect_nonce_sec);
    apply_ws_config_field(object, "ReconnectCount", -1, 1000000,
                          clamp_out_of_range, &config->reconnect_count);
}

esp_err_t fetch_ws_endpoint(const char* app_id, const char* app_secret,
                            WsEndpoint* out, ApiError* err)
{
    if (app_id == nullptr || app_secret == nullptr || out == nullptr)
    {
        set_error(err, -1, 0, false, "长连接端点参数无效", "");
        return ESP_ERR_INVALID_ARG;
    }
    std::memset(out, 0, sizeof(*out));
    out->config = WsClientConfig{};

    cJSON* body = cJSON_CreateObject();
    if (body == nullptr)
    {
        set_error(err, -1, 0, false, "内存不足", "");
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(body, "AppID", app_id);
    cJSON_AddStringToObject(body, "AppSecret", app_secret);
    char* body_json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (body_json == nullptr)
    {
        set_error(err, -1, 0, false, "构造请求失败", "");
        return ESP_ERR_NO_MEM;
    }

    char url[kUrlCap];
    std::snprintf(url, sizeof(url), "%s/callback/ws/endpoint", kBaseUrl);
    const ExtraHeader headers[] = {
        {"locale", "zh"},
        {"User-Agent", "XCore-Feishu/1.0"},
    };
    cJSON* root = request_json("POST", url, nullptr, body_json, err, headers,
                               sizeof(headers) / sizeof(headers[0]));
    cJSON_free(body_json);
    if (root == nullptr)
    {
        return ESP_FAIL;
    }

    const cJSON* data = cJSON_GetObjectItemCaseSensitive(root, "data");
    const char* url_text = json_string(data, "URL");
    if (url_text == nullptr || std::strlen(url_text) >= sizeof(out->url) ||
        std::strncmp(url_text, "wss://", 6) != 0)
    {
        set_error(err, -1, 0, false, "飞书长连接端点无效", "");
        cJSON_Delete(root);
        return ESP_FAIL;
    }
    copy_text(out->url, sizeof(out->url), url_text);

    char service_text[32] = {};
    if (!query_param(out->url, "service_id", service_text,
                     sizeof(service_text)))
    {
        set_error(err, -1, 0, false, "飞书长连接端点缺少 service_id", "");
        cJSON_Delete(root);
        return ESP_FAIL;
    }
    char* end = nullptr;
    const long service_id = std::strtol(service_text, &end, 10);
    if (end == service_text || end == nullptr || *end != '\0' ||
        service_id < 0 || service_id > 2147483647L)
    {
        set_error(err, -1, 0, false, "飞书长连接 service_id 无效", "");
        cJSON_Delete(root);
        return ESP_FAIL;
    }
    out->service_id = static_cast<int>(service_id);

    apply_ws_client_config(
        cJSON_GetObjectItemCaseSensitive(data, "ClientConfig"), &out->config,
        true);
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t registration_begin(RegistrationStart* out, ApiError* err)
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    std::memset(out, 0, sizeof(*out));

    cJSON* root = request_registration_json(
        "action=begin&archetype=PersonalAgent&auth_method=client_secret&"
        "request_user_info=open_id+tenant_brand",
        err);
    if (root == nullptr)
    {
        return ESP_FAIL;
    }

    const char* error = json_string(root, "error");
    if (error != nullptr && error[0] != '\0')
    {
        registration_error_from_root(root, err != nullptr ? err->http_status : 0,
                                     err);
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    const char* device_code = json_string(root, "device_code");
    if (device_code == nullptr ||
        std::strlen(device_code) >= sizeof(out->device_code) ||
        !json_string_field(root, "user_code", out->user_code,
                           sizeof(out->user_code)) ||
        !json_string_field(root, "verification_uri_complete",
                           out->verification_uri_complete,
                           sizeof(out->verification_uri_complete)) ||
        !is_safe_verification_url(out->verification_uri_complete))
    {
        set_error(err, -1, err != nullptr ? err->http_status : 0, false,
                  "飞书注册响应缺少必要字段或验证地址无效", "");
        cJSON_Delete(root);
        return ESP_FAIL;
    }
    copy_text(out->device_code, sizeof(out->device_code), device_code);
    if (!json_uint_field(root, "expires_in", &out->expires_in, 0) ||
        !json_uint_field(root, "interval", &out->interval, 5))
    {
        set_error(err, -1, err != nullptr ? err->http_status : 0, false,
                  "飞书注册响应字段无效", "");
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t registration_poll(const char* device_code, RegistrationPoll* out,
                            ApiError* err)
{
    if (device_code == nullptr || out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    std::memset(out, 0, sizeof(*out));
    out->status = RegistrationPollStatus::Failed;

    char encoded[2048];
    if (!percent_encode(device_code, encoded, sizeof(encoded)))
    {
        set_error(err, -1, 0, false, "设备授权码过长", "");
        return ESP_FAIL;
    }
    char form_body[3072];
    const int written =
        std::snprintf(form_body, sizeof(form_body),
                      "action=poll&device_code=%s", encoded);
    if (written <= 0 || static_cast<size_t>(written) >= sizeof(form_body))
    {
        set_error(err, -1, 0, false, "构造授权请求失败", "");
        return ESP_FAIL;
    }

    cJSON* root = request_registration_json(form_body, err);
    if (root == nullptr)
    {
        return ESP_FAIL;
    }

    const char* error = json_string(root, "error");
    if (error != nullptr && error[0] != '\0')
    {
        const char* description = json_string(root, "error_description");
        if (description == nullptr)
        {
            description = "";
        }
        if (std::strcmp(error, "authorization_pending") == 0)
        {
            out->status = RegistrationPollStatus::Pending;
        }
        else if (std::strcmp(error, "slow_down") == 0)
        {
            out->status = RegistrationPollStatus::SlowDown;
        }
        else if (std::strcmp(error, "access_denied") == 0)
        {
            out->status = RegistrationPollStatus::AccessDenied;
        }
        else if (std::strcmp(error, "expired_token") == 0 ||
                 std::strcmp(error, "invalid_grant") == 0)
        {
            out->status = RegistrationPollStatus::Expired;
        }
        else
        {
            out->status = RegistrationPollStatus::Failed;
        }
        if (out->status == RegistrationPollStatus::AccessDenied)
        {
            copy_text(out->error, sizeof(out->error),
                      "你已拒绝创建飞书机器人");
        }
        else if (out->status == RegistrationPollStatus::Expired)
        {
            copy_text(out->error, sizeof(out->error),
                      "二维码已过期，请重新生成");
        }
        else if (description[0] != '\0')
        {
            copy_text(out->error, sizeof(out->error), description);
        }
        else if (out->status == RegistrationPollStatus::Failed)
        {
            copy_text(out->error, sizeof(out->error), error);
        }
        cJSON_Delete(root);
        return ESP_OK;
    }

    const char* app_id = json_string(root, "client_id");
    const char* app_secret = json_string(root, "client_secret");
    const cJSON* user_info_item =
        cJSON_GetObjectItemCaseSensitive(root, "user_info");
    if (app_id == nullptr || app_secret == nullptr ||
        !cJSON_IsObject(user_info_item))
    {
        copy_text(out->error, sizeof(out->error), "飞书注册响应不完整");
        cJSON_Delete(root);
        return ESP_OK;
    }
    const char* open_id = json_string(user_info_item, "open_id");
    if (open_id == nullptr || open_id[0] == '\0')
    {
        copy_text(out->error, sizeof(out->error), "飞书注册响应缺少 open_id");
        cJSON_Delete(root);
        return ESP_OK;
    }
    if (std::strlen(app_id) >= sizeof(out->app_id) ||
        std::strlen(app_secret) >= sizeof(out->app_secret) ||
        std::strlen(open_id) >= sizeof(out->open_id))
    {
        copy_text(out->error, sizeof(out->error), "飞书凭据字段过长");
        cJSON_Delete(root);
        return ESP_OK;
    }
    copy_text(out->app_id, sizeof(out->app_id), app_id);
    copy_text(out->app_secret, sizeof(out->app_secret), app_secret);
    copy_text(out->open_id, sizeof(out->open_id), open_id);
    copy_text(out->tenant_brand, sizeof(out->tenant_brand),
              json_string(user_info_item, "tenant_brand"));
    if (out->tenant_brand[0] != '\0' &&
        std::strcmp(out->tenant_brand, "feishu") != 0)
    {
        copy_text(out->error, sizeof(out->error),
                  "仅支持飞书国内版工作区");
        cJSON_Delete(root);
        return ESP_OK;
    }
    out->status = RegistrationPollStatus::Authorized;
    cJSON_Delete(root);
    return ESP_OK;
}

}  // namespace feishu
}  // namespace xcore
