#include "portal/portal.h"

#include <atomic>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <strings.h>

#include "cJSON.h"
#if CJSON_NESTING_LIMIT > 32
#error "CJSON_NESTING_LIMIT must be <= 32 to fit the 8 KB httpd task stack"
#endif
#include "board/info.h"
#include "devices/store.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "feishu/service.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"
#include "wifi/wifi.h"
#include "wol/wol.h"

extern const char home_html_start[] asm("_binary_home_html_start");
extern const char home_html_end[] asm("_binary_home_html_end");
extern const char wifi_html_start[] asm("_binary_wifi_html_start");
extern const char wifi_html_end[] asm("_binary_wifi_html_end");
extern const char feishu_html_start[] asm("_binary_feishu_html_start");
extern const char feishu_html_end[] asm("_binary_feishu_html_end");
extern const char portal_css_start[] asm("_binary_portal_css_start");
extern const char portal_css_end[] asm("_binary_portal_css_end");
extern const char portal_js_start[] asm("_binary_portal_js_start");
extern const char portal_js_end[] asm("_binary_portal_js_end");
extern const char qrcode_js_start[] asm("_binary_qrcode_js_start");
extern const char qrcode_js_end[] asm("_binary_qrcode_js_end");
extern const char botlink_js_start[] asm("_binary_botlink_js_start");
extern const char botlink_js_end[] asm("_binary_botlink_js_end");

namespace xcore {
namespace portal {
namespace {

constexpr const char* kTag = "portal";
constexpr uint32_t kSetupNetworkHost = (192u << 24) | (168u << 16) | (2u << 8);
constexpr uint32_t kSetupAddressHost = kSetupNetworkHost | 1u;
constexpr size_t kJsonBodyMax = 1024;
constexpr size_t kHeaderValueCap = 64;
constexpr int64_t kRequestBodyDeadlineUs = 10 * 1000 * 1000;
constexpr const char* kPortalHost = "192.168.2.1";
constexpr const char* kPortalHostWithPort = "192.168.2.1:80";
constexpr const char* kPortalOrigin = "http://192.168.2.1";
constexpr const char* kPortalOriginWithPort = "http://192.168.2.1:80";
constexpr const char* kApiHeaderName = "X-XCore-Portal";
constexpr const char* kApiHeaderValue = "1";

static httpd_handle_t s_http;
static std::atomic<bool> s_active{false};
static std::atomic<uint32_t> s_last_activity_ms{0};
static bool s_started;

static size_t page_length(const char* start, const char* end)
{
    return static_cast<size_t>(end - start - 1);
}

static uint32_t now_ms32()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

static void note_activity()
{
    s_last_activity_ms.store(now_ms32(), std::memory_order_relaxed);
}

static void set_security_headers(httpd_req_t* req)
{
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(req, "Referrer-Policy", "no-referrer");
    httpd_resp_set_hdr(
        req, "Content-Security-Policy",
        "default-src 'self'; script-src 'self' 'unsafe-inline'; "
        "style-src 'self' 'unsafe-inline'; img-src 'self' data:; "
        "connect-src 'self'; base-uri 'none'; form-action 'self'; "
        "frame-ancestors 'none'");
}

static esp_err_t send_json_literal(httpd_req_t* req, const char* status,
                                   const char* body)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    set_security_headers(req);
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t send_root_json(httpd_req_t* req, const char* status,
                                cJSON* root)
{
    if (root == nullptr)
    {
        return send_json_literal(
            req, "500 Internal Server Error",
            "{\"ok\":false,\"error\":\"内存不足\"}");
    }
    char* text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (text == nullptr)
    {
        return send_json_literal(
            req, "500 Internal Server Error",
            "{\"ok\":false,\"error\":\"内存不足\"}");
    }
    const esp_err_t err = send_json_literal(req, status, text);
    cJSON_free(text);
    return err;
}

static esp_err_t send_error_json(httpd_req_t* req, const char* status,
                                 const char* message)
{
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr)
    {
        return send_json_literal(req, status,
                                 "{\"ok\":false,\"error\":\"内存不足\"}");
    }
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", message);
    return send_root_json(req, status, root);
}

static esp_err_t send_ok_json(httpd_req_t* req)
{
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr)
    {
        return send_json_literal(
            req, "500 Internal Server Error",
            "{\"ok\":false,\"error\":\"内存不足\"}");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    return send_root_json(req, "200 OK", root);
}

static esp_err_t read_body(httpd_req_t* req, char* buffer, size_t capacity)
{
    if (req->content_len == 0)
    {
        buffer[0] = '\0';
        return ESP_OK;
    }
    if (req->content_len >= capacity)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    const int64_t started_us = esp_timer_get_time();
    size_t got = 0;
    while (got < req->content_len)
    {
        if (esp_timer_get_time() - started_us > kRequestBodyDeadlineUs)
        {
            return ESP_ERR_TIMEOUT;
        }
        const int received =
            httpd_req_recv(req, buffer + got, req->content_len - got);
        if (received == HTTPD_SOCK_ERR_TIMEOUT)
        {
            if (esp_timer_get_time() - started_us > kRequestBodyDeadlineUs)
            {
                return ESP_ERR_TIMEOUT;
            }
            continue;
        }
        if (received <= 0)
        {
            return ESP_FAIL;
        }
        got += static_cast<size_t>(received);
    }
    buffer[got] = '\0';
    return ESP_OK;
}

static bool header_value(httpd_req_t* req, const char* name, char* out,
                         size_t capacity)
{
    const size_t length = httpd_req_get_hdr_value_len(req, name);
    if (length == 0 || length >= capacity)
    {
        return false;
    }
    return httpd_req_get_hdr_value_str(req, name, out, capacity) == ESP_OK;
}

static bool portal_host_ok(httpd_req_t* req)
{
    char host[kHeaderValueCap];
    if (!header_value(req, "Host", host, sizeof(host)))
    {
        return false;
    }
    return strcasecmp(host, kPortalHost) == 0 ||
           strcasecmp(host, kPortalHostWithPort) == 0;
}

static bool portal_origin_ok(httpd_req_t* req)
{
    const size_t length = httpd_req_get_hdr_value_len(req, "Origin");
    if (length == 0)
    {
        return true;
    }
    char origin[kHeaderValueCap];
    if (length >= sizeof(origin) ||
        httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) !=
            ESP_OK)
    {
        return false;
    }
    return strcasecmp(origin, kPortalOrigin) == 0 ||
           strcasecmp(origin, kPortalOriginWithPort) == 0;
}

static bool portal_fetch_site_ok(httpd_req_t* req)
{
    const size_t length = httpd_req_get_hdr_value_len(req, "Sec-Fetch-Site");
    if (length == 0)
    {
        return true;
    }
    char value[kHeaderValueCap];
    if (length >= sizeof(value) ||
        httpd_req_get_hdr_value_str(req, "Sec-Fetch-Site", value,
                                    sizeof(value)) != ESP_OK)
    {
        return false;
    }
    return strcasecmp(value, "same-origin") == 0;
}

static bool portal_api_header_ok(httpd_req_t* req)
{
    char value[8];
    if (!header_value(req, kApiHeaderName, value, sizeof(value)))
    {
        return false;
    }
    return std::strcmp(value, kApiHeaderValue) == 0;
}

static bool json_content_type_ok(httpd_req_t* req)
{
    char value[kHeaderValueCap];
    if (!header_value(req, "Content-Type", value, sizeof(value)))
    {
        return false;
    }
    const char* expected = "application/json";
    const size_t length = std::strlen(expected);
    if (strncasecmp(value, expected, length) != 0)
    {
        return false;
    }
    const char suffix = value[length];
    return suffix == '\0' || suffix == ';' || suffix == ' ' || suffix == '\t';
}

static bool parse_json_body(httpd_req_t* req, cJSON** out)
{
    *out = nullptr;
    if (!json_content_type_ok(req))
    {
        send_error_json(req, "415 Unsupported Media Type", "请求类型无效");
        return false;
    }
    if (req->content_len >= kJsonBodyMax)
    {
        send_error_json(req, "413 Payload Too Large", "请求内容过大");
        return false;
    }
    char body[kJsonBodyMax];
    const esp_err_t read_err = read_body(req, body, sizeof(body));
    if (read_err == ESP_ERR_TIMEOUT)
    {
        send_error_json(req, "408 Request Timeout", "读取请求内容超时");
        return false;
    }
    if (read_err != ESP_OK)
    {
        send_error_json(req, "400 Bad Request", "请求无效");
        return false;
    }
    *out = cJSON_Parse(body);
    if (*out == nullptr)
    {
        send_error_json(req, "400 Bad Request", "请求不是有效 JSON");
        return false;
    }
    return true;
}

static bool sockaddr_to_ipv4(const struct sockaddr_storage& address,
                             uint32_t* host_order)
{
    if (host_order == nullptr)
    {
        return false;
    }
    if (address.ss_family == AF_INET)
    {
        const auto* ipv4 =
            reinterpret_cast<const struct sockaddr_in*>(&address);
        *host_order = ntohl(ipv4->sin_addr.s_addr);
        return true;
    }
    if (address.ss_family == AF_INET6)
    {
        const auto* ipv6 =
            reinterpret_cast<const struct sockaddr_in6*>(&address);
        const uint8_t* bytes = ipv6->sin6_addr.s6_addr;
        for (int i = 0; i < 10; ++i)
        {
            if (bytes[i] != 0)
            {
                return false;
            }
        }
        if (bytes[10] != 0xff || bytes[11] != 0xff)
        {
            return false;
        }
        *host_order = (static_cast<uint32_t>(bytes[12]) << 24) |
                      (static_cast<uint32_t>(bytes[13]) << 16) |
                      (static_cast<uint32_t>(bytes[14]) << 8) |
                      static_cast<uint32_t>(bytes[15]);
        return true;
    }
    return false;
}

static void sockaddr_text(const struct sockaddr_storage& address, char* out,
                          size_t capacity)
{
    if (out == nullptr || capacity == 0)
    {
        return;
    }
    if (capacity == 1)
    {
        out[0] = '\0';
        return;
    }
    out[0] = '?';
    out[1] = '\0';
    if (address.ss_family == AF_INET)
    {
        const auto* ipv4 =
            reinterpret_cast<const struct sockaddr_in*>(&address);
        inet_ntop(AF_INET, &ipv4->sin_addr, out, capacity);
    }
    else if (address.ss_family == AF_INET6)
    {
        const auto* ipv6 =
            reinterpret_cast<const struct sockaddr_in6*>(&address);
        inet_ntop(AF_INET6, &ipv6->sin6_addr, out, capacity);
    }
}

static bool require_setup(httpd_req_t* req)
{
    if (!s_active.load() || !wifi::setup_ap_active())
    {
        send_error_json(req, "403 Forbidden", "设置模式未开启");
        return false;
    }

    const int fd = httpd_req_to_sockfd(req);
    if (fd < 0)
    {
        send_error_json(req, "403 Forbidden", "无法校验请求来源");
        return false;
    }

    struct sockaddr_storage peer = {};
    socklen_t peer_length = sizeof(peer);
    const bool have_peer =
        getpeername(fd, reinterpret_cast<struct sockaddr*>(&peer),
                    &peer_length) == 0;
    struct sockaddr_storage local = {};
    socklen_t local_length = sizeof(local);
    const bool have_local =
        getsockname(fd, reinterpret_cast<struct sockaddr*>(&local),
                    &local_length) == 0;

    uint32_t peer_address = 0;
    const bool peer_is_ipv4 =
        have_peer && sockaddr_to_ipv4(peer, &peer_address);
    uint32_t local_address = 0;
    const bool local_is_ipv4 =
        have_local && sockaddr_to_ipv4(local, &local_address);
    const bool to_setup_ap =
        local_is_ipv4 && local_address == kSetupAddressHost;
    const bool from_setup_client =
        peer_is_ipv4 && wifi::setup_ap_client_has_ip(peer_address);
    if (!from_setup_client || !to_setup_ap)
    {
        char peer_text[48] = "?";
        char local_text[48] = "?";
        if (have_peer)
        {
            sockaddr_text(peer, peer_text, sizeof(peer_text));
        }
        if (have_local)
        {
            sockaddr_text(local, local_text, sizeof(local_text));
        }
        ESP_LOGW(kTag, "拒绝配置请求: peer=%s local=%s", peer_text,
                 local_text);
        send_error_json(req, "403 Forbidden",
                        "请通过设置热点地址访问配置页");
        return false;
    }
    if (!portal_host_ok(req))
    {
        ESP_LOGW(kTag, "拒绝配置请求: Host 无效");
        send_error_json(req, "403 Forbidden", "请求来源无效");
        return false;
    }
    note_activity();
    return true;
}

static bool require_api(httpd_req_t* req)
{
    if (!require_setup(req))
    {
        return false;
    }
    if (!portal_api_header_ok(req))
    {
        send_error_json(req, "403 Forbidden", "请求头无效");
        return false;
    }
    if (!portal_origin_ok(req) || !portal_fetch_site_ok(req))
    {
        send_error_json(req, "403 Forbidden", "请求来源无效");
        return false;
    }
    return true;
}

static bool require_api_post(httpd_req_t* req)
{
    if (!require_api(req))
    {
        return false;
    }
    if (!json_content_type_ok(req))
    {
        send_error_json(req, "415 Unsupported Media Type", "请求类型无效");
        return false;
    }
    return true;
}

static bool copy_device_name(const char* source, char out[devices::kNameMax + 1])
{
    if (source == nullptr || out == nullptr)
    {
        return false;
    }
    while (*source != '\0' &&
           (*source == ' ' || *source == '\t' || *source == '\r' ||
            *source == '\n'))
    {
        ++source;
    }
    const char* end = source + std::strlen(source);
    while (end > source &&
           (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' ||
            end[-1] == '\n'))
    {
        --end;
    }
    const size_t length = static_cast<size_t>(end - source);
    if (length == 0 || length > devices::kNameMax)
    {
        return false;
    }
    for (size_t i = 0; i < length; ++i)
    {
        const unsigned char c = static_cast<unsigned char>(source[i]);
        if (c < 0x20 || c == 0x7f)
        {
            return false;
        }
    }
    std::memcpy(out, source, length);
    out[length] = '\0';
    return true;
}

static bool json_integer(const cJSON* object, const char* key, long* out)
{
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(item))
    {
        return false;
    }
    const double value = item->valuedouble;
    if (!std::isfinite(value) || value != std::floor(value) ||
        value < -2147483648.0 || value > 2147483647.0)
    {
        return false;
    }
    *out = static_cast<long>(value);
    return true;
}

static bool valid_device_id(long id, size_t count)
{
    return id >= 1 && static_cast<size_t>(id) <= count;
}

static void format_ip(uint32_t address, char* out, size_t capacity)
{
    out[0] = '\0';
    if (address == 0)
    {
        return;
    }
    struct in_addr value = {};
    value.s_addr = address;
    inet_ntop(AF_INET, &value, out, capacity);
}

static void hex_encode(const uint8_t* bytes, size_t length, char* out)
{
    static const char* kHex = "0123456789abcdef";
    for (size_t i = 0; i < length; ++i)
    {
        out[i * 2] = kHex[bytes[i] >> 4];
        out[i * 2 + 1] = kHex[bytes[i] & 0x0f];
    }
    out[length * 2] = '\0';
}

struct Asset
{
    const char* uri;
    const char* start;
    const char* end;
    const char* content_type;
};

static const Asset kAssets[] = {
    {"/", home_html_start, home_html_end, "text/html; charset=utf-8"},
    {"/wifi", wifi_html_start, wifi_html_end, "text/html; charset=utf-8"},
    {"/feishu", feishu_html_start, feishu_html_end,
     "text/html; charset=utf-8"},
    {"/portal.css", portal_css_start, portal_css_end,
     "text/css; charset=utf-8"},
    {"/portal.js", portal_js_start, portal_js_end,
     "application/javascript; charset=utf-8"},
    {"/qrcode.js", qrcode_js_start, qrcode_js_end,
     "application/javascript; charset=utf-8"},
    {"/botlink.js", botlink_js_start, botlink_js_end,
     "application/javascript; charset=utf-8"},
};

static esp_err_t asset_get(httpd_req_t* req)
{
    if (!require_setup(req))
    {
        return ESP_OK;
    }
    for (const Asset& asset : kAssets)
    {
        if (std::strcmp(req->uri, asset.uri) == 0)
        {
            httpd_resp_set_type(req, asset.content_type);
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            set_security_headers(req);
            return httpd_resp_send(req, asset.start,
                                   page_length(asset.start, asset.end));
        }
    }
    return send_error_json(req, "404 Not Found", "页面不存在");
}

static esp_err_t state_get(httpd_req_t* req)
{
    if (!require_api(req))
    {
        return ESP_OK;
    }
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr)
    {
        return send_json_literal(
            req, "500 Internal Server Error",
            "{\"ok\":false,\"error\":\"内存不足\"}");
    }
    cJSON_AddBoolToObject(root, "ok", true);

    const wifi::NetInfo net = wifi::netinfo();
    cJSON* wifi_item = cJSON_AddObjectToObject(root, "wifi");
    if (wifi_item != nullptr)
    {
        cJSON_AddBoolToObject(wifi_item, "connected", net.connected);
        char ip[16];
        format_ip(net.ip, ip, sizeof(ip));
        cJSON_AddStringToObject(wifi_item, "ip", ip);
        size_t ssid_length = 0;
        while (ssid_length < 32 && net.ssid[ssid_length] != '\0')
        {
            ++ssid_length;
        }
        char ssid_hex[65];
        hex_encode(reinterpret_cast<const uint8_t*>(net.ssid), ssid_length,
                   ssid_hex);
        cJSON_AddStringToObject(wifi_item, "ssid_hex", ssid_hex);
    }

    const feishu::Status fs = feishu::status();
    cJSON* feishu_item = cJSON_AddObjectToObject(root, "feishu");
    if (feishu_item != nullptr)
    {
        cJSON_AddBoolToObject(feishu_item, "enabled", fs.enabled);
        cJSON_AddBoolToObject(feishu_item, "configured", fs.configured);
        cJSON_AddBoolToObject(feishu_item, "bound", fs.bound);
        cJSON_AddBoolToObject(feishu_item, "has_secret", fs.has_secret);
        cJSON_AddStringToObject(feishu_item, "app_id", fs.app_id);
        cJSON_AddStringToObject(feishu_item, "mobile", fs.mobile);
        cJSON_AddStringToObject(feishu_item, "state", fs.state);
        cJSON_AddStringToObject(feishu_item, "last_error",
                                fs.last_error);
        cJSON_AddNumberToObject(feishu_item, "last_error_sec",
                                static_cast<double>(fs.last_error_sec));
        cJSON_AddNumberToObject(feishu_item, "last_check",
                                static_cast<double>(fs.last_check));
        cJSON_AddNumberToObject(feishu_item, "last_wake",
                                static_cast<double>(fs.last_wake));
    }
    const feishu::RegistrationInfo registration = feishu::registration_info();
    cJSON* registration_item = cJSON_AddObjectToObject(root, "registration");
    if (registration_item != nullptr)
    {
        cJSON_AddStringToObject(registration_item, "state",
                                registration.state);
        cJSON_AddStringToObject(registration_item, "url", registration.url);
        cJSON_AddStringToObject(registration_item, "user_code",
                                registration.user_code);
        cJSON_AddStringToObject(registration_item, "error",
                                registration.error);
        cJSON_AddNumberToObject(registration_item, "interval",
                                registration.interval);
        cJSON_AddNumberToObject(registration_item, "expires_in",
                                registration.expires_in);
    }
    cJSON_AddNumberToObject(root, "device_count",
                            static_cast<double>(devices::count()));
    return send_root_json(req, "200 OK", root);
}

static esp_err_t board_get(httpd_req_t* req)
{
    if (!require_api(req))
    {
        return ESP_OK;
    }

    cJSON* root = cJSON_CreateObject();
    if (root == nullptr)
    {
        return send_json_literal(
            req, "500 Internal Server Error",
            "{\"ok\":false,\"error\":\"内存不足\"}");
    }
    cJSON_AddBoolToObject(root, "ok", true);

    cJSON* board = board_info::json();
    if (board == nullptr)
    {
        cJSON_Delete(root);
        return send_json_literal(
            req, "500 Internal Server Error",
            "{\"ok\":false,\"error\":\"内存不足\"}");
    }
    if (!cJSON_AddItemToObject(root, "board", board))
    {
        cJSON_Delete(board);
        cJSON_Delete(root);
        return send_json_literal(
            req, "500 Internal Server Error",
            "{\"ok\":false,\"error\":\"内存不足\"}");
    }
    return send_root_json(req, "200 OK", root);
}

static esp_err_t timezone_post(httpd_req_t* req)
{
    if (!require_api_post(req))
    {
        return ESP_OK;
    }
    cJSON* root = nullptr;
    if (!parse_json_body(req, &root))
    {
        return ESP_OK;
    }
    long offset_minutes = 0;
    if (!json_integer(root, "offset_minutes", &offset_minutes) ||
        !board_info::is_valid_timezone_offset(
            static_cast<int>(offset_minutes)))
    {
        cJSON_Delete(root);
        return send_error_json(
            req, "200 OK",
            "时区偏移无效：允许 UTC-12:00 到 UTC+14:00，30 分钟步进");
    }
    cJSON_Delete(root);

    const esp_err_t err =
        board_info::set_timezone_offset(static_cast<int>(offset_minutes));
    if (err != ESP_OK)
    {
        return send_error_json(req, "200 OK", "保存时区失败");
    }
    return send_ok_json(req);
}

static esp_err_t scan_get(httpd_req_t* req)
{
    if (!require_api(req))
    {
        return ESP_OK;
    }
    const wifi::NetInfo current = wifi::netinfo();
    size_t current_ssid_length = 0;
    if (current.connected)
    {
        while (current_ssid_length < 32 &&
               current.ssid[current_ssid_length] != '\0')
        {
            ++current_ssid_length;
        }
    }
    const bool exclude_current =
        current.connected && current_ssid_length > 0;

    wifi_ap_record_t records[20];
    size_t count = 0;
    const esp_err_t err = wifi::scan(records, 20, &count);
    if (err != ESP_OK)
    {
        return send_error_json(req, "500 Internal Server Error", "扫描失败");
    }
    cJSON* array = cJSON_CreateArray();
    if (array == nullptr)
    {
        return send_json_literal(
            req, "500 Internal Server Error",
            "{\"ok\":false,\"error\":\"内存不足\"}");
    }
    for (size_t i = 0; i < count; ++i)
    {
        const uint8_t* ssid = records[i].ssid;
        size_t ssid_length = 0;
        while (ssid_length < 32 && ssid[ssid_length] != 0)
        {
            ++ssid_length;
        }
        if (exclude_current && ssid_length == current_ssid_length &&
            std::memcmp(ssid, current.ssid, current_ssid_length) == 0)
        {
            continue;
        }
        char hex[65];
        hex_encode(ssid, ssid_length, hex);
        cJSON_AddItemToArray(array, cJSON_CreateString(hex));
    }
    return send_root_json(req, "200 OK", array);
}

static esp_err_t connect_post(httpd_req_t* req)
{
    if (!require_api_post(req))
    {
        return ESP_OK;
    }
    cJSON* root = nullptr;
    if (!parse_json_body(req, &root))
    {
        return ESP_OK;
    }
    const cJSON* ssid_item = cJSON_GetObjectItemCaseSensitive(root, "ssid");
    const cJSON* password_item =
        cJSON_GetObjectItemCaseSensitive(root, "password");
    const char* ssid =
        cJSON_IsString(ssid_item) ? ssid_item->valuestring : nullptr;
    const char* password = "";
    if (password_item != nullptr)
    {
        if (!cJSON_IsString(password_item) ||
            password_item->valuestring == nullptr)
        {
            cJSON_Delete(root);
            return send_error_json(req, "200 OK",
                                   "WiFi 名称或密码格式不正确");
        }
        password = password_item->valuestring;
    }
    const size_t ssid_length = ssid != nullptr ? std::strlen(ssid) : 0;
    const size_t password_length = std::strlen(password);
    if (ssid_length == 0 || ssid_length > 32 || password_length > 64)
    {
        cJSON_Delete(root);
        return send_error_json(req, "200 OK", "WiFi 名称或密码格式不正确");
    }

    const esp_err_t err = wifi::provision(ssid, password);
    cJSON_Delete(root);
    if (err == ESP_OK)
    {
        char ip[16];
        format_ip(wifi::netinfo().ip, ip, sizeof(ip));
        cJSON* result = cJSON_CreateObject();
        if (result == nullptr)
        {
            return send_json_literal(
                req, "500 Internal Server Error",
                "{\"ok\":false,\"error\":\"内存不足\"}");
        }
        cJSON_AddBoolToObject(result, "ok", true);
        cJSON_AddStringToObject(result, "ip", ip);
        const esp_err_t sent = send_root_json(req, "200 OK", result);
        vTaskDelay(pdMS_TO_TICKS(5000));
        const esp_err_t closed = xcore::portal::close();
        if (closed != ESP_OK)
        {
            ESP_LOGW(kTag, "关闭设置模式失败: %s", esp_err_to_name(closed));
        }
        return sent;
    }
    return send_error_json(
        req, "200 OK",
        "连接失败，请检查 WiFi 名称、密码和信号后重试。");
}

static cJSON* devices_to_json()
{
    devices::Device list[devices::kMaxDevices];
    const size_t count = devices::snapshot(list);
    cJSON* root = cJSON_CreateObject();
    cJSON* items = cJSON_CreateArray();
    if (root == nullptr || items == nullptr)
    {
        cJSON_Delete(root);
        cJSON_Delete(items);
        return nullptr;
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddItemToObject(root, "items", items);
    for (size_t i = 0; i < count; ++i)
    {
        cJSON* item = cJSON_CreateObject();
        if (item == nullptr)
        {
            cJSON_Delete(root);
            return nullptr;
        }
        char mac[18];
        wol::format_mac(list[i].mac, mac);
        cJSON_AddNumberToObject(item, "id", static_cast<double>(i + 1));
        cJSON_AddStringToObject(item, "name", list[i].name);
        cJSON_AddStringToObject(item, "mac", mac);
        cJSON_AddNumberToObject(item, "port", list[i].port);
        cJSON_AddItemToArray(items, item);
    }
    return root;
}

static esp_err_t devices_get(httpd_req_t* req)
{
    if (!require_api(req))
    {
        return ESP_OK;
    }
    cJSON* root = devices_to_json();
    if (root == nullptr)
    {
        return send_json_literal(
            req, "500 Internal Server Error",
            "{\"ok\":false,\"error\":\"内存不足\"}");
    }
    return send_root_json(req, "200 OK", root);
}

static esp_err_t devices_post(httpd_req_t* req)
{
    if (!require_api_post(req))
    {
        return ESP_OK;
    }
    cJSON* root = nullptr;
    if (!parse_json_body(req, &root))
    {
        return ESP_OK;
    }

    const cJSON* name_item = cJSON_GetObjectItemCaseSensitive(root, "name");
    const cJSON* mac_item = cJSON_GetObjectItemCaseSensitive(root, "mac");
    const cJSON* id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
    const cJSON* port_item = cJSON_GetObjectItemCaseSensitive(root, "port");

    char name[devices::kNameMax + 1] = {};
    uint8_t mac[6];
    const bool ok_name =
        cJSON_IsString(name_item) && name_item->valuestring != nullptr &&
        copy_device_name(name_item->valuestring, name);
    const bool ok_mac =
        cJSON_IsString(mac_item) && mac_item->valuestring != nullptr &&
        wol::parse_mac(mac_item->valuestring, mac) == ESP_OK;
    if (!ok_name)
    {
        cJSON_Delete(root);
        return send_error_json(req, "200 OK",
                               "设备名称需为 1–32 字节，且不能包含控制字符");
    }
    if (!ok_mac)
    {
        cJSON_Delete(root);
        return send_error_json(req, "200 OK", "MAC 地址格式不正确");
    }

    long port = 0;
    bool has_port = false;
    if (port_item != nullptr)
    {
        if (!json_integer(root, "port", &port) || port < 1 || port > 65535)
        {
            cJSON_Delete(root);
            return send_error_json(req, "200 OK", "端口需在 1–65535 之间");
        }
        has_port = true;
    }

    const size_t count = devices::count();
    long id = 0;
    bool has_id = false;
    if (id_item != nullptr)
    {
        if (!json_integer(root, "id", &id) || !valid_device_id(id, count))
        {
            cJSON_Delete(root);
            return send_error_json(req, "200 OK", "设备序号不存在");
        }
        has_id = true;
    }

    devices::Device device = {};
    std::memcpy(device.name, name, sizeof(device.name));
    std::memcpy(device.mac, mac, sizeof(device.mac));
    if (has_port)
    {
        device.port = static_cast<uint16_t>(port);
    }
    else if (has_id)
    {
        devices::Device list[devices::kMaxDevices];
        devices::snapshot(list);
        device.port = list[static_cast<size_t>(id - 1)].port;
    }
    else
    {
        device.port = 9;
    }

    esp_err_t err = ESP_FAIL;
    if (has_id)
    {
        err = devices::update(static_cast<size_t>(id - 1), device);
    }
    else
    {
        err = devices::add(device);
        if (err == ESP_OK)
        {
            id = static_cast<long>(devices::count());
        }
    }
    cJSON_Delete(root);
    if (err != ESP_OK)
    {
        if (err == ESP_ERR_INVALID_STATE)
        {
            return send_error_json(req, "200 OK",
                                   "最多只能添加 16 台设备");
        }
        return send_error_json(req, "200 OK", "保存设备失败");
    }

    cJSON* result = cJSON_CreateObject();
    if (result == nullptr)
    {
        return send_json_literal(
            req, "500 Internal Server Error",
            "{\"ok\":false,\"error\":\"内存不足\"}");
    }
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddNumberToObject(result, "id", static_cast<double>(id));
    return send_root_json(req, "200 OK", result);
}

static esp_err_t devices_delete_post(httpd_req_t* req)
{
    if (!require_api_post(req))
    {
        return ESP_OK;
    }
    cJSON* root = nullptr;
    if (!parse_json_body(req, &root))
    {
        return ESP_OK;
    }
    long id = 0;
    if (!json_integer(root, "id", &id) ||
        !valid_device_id(id, devices::count()))
    {
        cJSON_Delete(root);
        return send_error_json(req, "200 OK", "设备序号不存在");
    }
    const esp_err_t err =
        devices::remove(static_cast<size_t>(id - 1));
    cJSON_Delete(root);
    if (err != ESP_OK)
    {
        return send_error_json(req, "200 OK", "删除设备失败");
    }
    return send_ok_json(req);
}

static esp_err_t wake_post(httpd_req_t* req)
{
    if (!require_api_post(req))
    {
        return ESP_OK;
    }
    cJSON* root = nullptr;
    if (!parse_json_body(req, &root))
    {
        return ESP_OK;
    }
    devices::Device list[devices::kMaxDevices];
    const size_t count = devices::snapshot(list);
    long id = 0;
    if (!json_integer(root, "id", &id) || !valid_device_id(id, count))
    {
        cJSON_Delete(root);
        return send_error_json(req, "200 OK", "设备序号不存在");
    }
    const devices::Device& device = list[static_cast<size_t>(id - 1)];
    const wol::Result result = wol::send(device);
    cJSON_Delete(root);

    cJSON* response = cJSON_CreateObject();
    if (response == nullptr)
    {
        return send_json_literal(
            req, "500 Internal Server Error",
            "{\"ok\":false,\"error\":\"内存不足\"}");
    }
    const bool ok = result.error == nullptr;
    cJSON_AddBoolToObject(response, "ok", ok);
    if (ok)
    {
        cJSON_AddNumberToObject(response, "packets", result.packets);
        cJSON_AddStringToObject(response, "target", result.target);
        cJSON_AddNumberToObject(response, "port", device.port);
    }
    else
    {
        cJSON_AddStringToObject(response, "error", result.error);
    }
    return send_root_json(req, "200 OK", response);
}

static esp_err_t feishu_post(httpd_req_t* req)
{
    if (!require_api_post(req))
    {
        return ESP_OK;
    }
    cJSON* root = nullptr;
    if (!parse_json_body(req, &root))
    {
        return ESP_OK;
    }

    const cJSON* enabled_item =
        cJSON_GetObjectItemCaseSensitive(root, "enabled");
    const cJSON* app_id_item =
        cJSON_GetObjectItemCaseSensitive(root, "app_id");
    const cJSON* mobile_item =
        cJSON_GetObjectItemCaseSensitive(root, "mobile");
    const cJSON* secret_item =
        cJSON_GetObjectItemCaseSensitive(root, "app_secret");
    if (!cJSON_IsBool(enabled_item) || !cJSON_IsString(app_id_item) ||
        app_id_item->valuestring == nullptr || !cJSON_IsString(mobile_item) ||
        mobile_item->valuestring == nullptr ||
        (secret_item != nullptr &&
         (!cJSON_IsString(secret_item) ||
          secret_item->valuestring == nullptr)))
    {
        cJSON_Delete(root);
        return send_error_json(req, "200 OK", "飞书配置格式不正确");
    }
    const char* secret =
        secret_item != nullptr ? secret_item->valuestring : "";
    const esp_err_t err = feishu::save_config(
        cJSON_IsTrue(enabled_item), app_id_item->valuestring, secret,
        mobile_item->valuestring);
    cJSON_Delete(root);
    if (err != ESP_OK)
    {
        if (err == ESP_ERR_INVALID_ARG)
        {
            return send_error_json(req, "200 OK",
                                   "飞书配置不完整或字段过长");
        }
        if (err == ESP_ERR_INVALID_STATE)
        {
            return send_error_json(
                req, "200 OK", "修改 App ID 时必须重新填写 App Secret");
        }
        return send_error_json(req, "200 OK", "保存飞书配置失败");
    }
    return send_ok_json(req);
}

static esp_err_t feishu_reconnect_post(httpd_req_t* req)
{
    if (!require_api_post(req))
    {
        return ESP_OK;
    }
    const esp_err_t err = feishu::request_reconnect();
    if (err != ESP_OK)
    {
        if (err == ESP_ERR_INVALID_STATE)
        {
            return send_error_json(req, "200 OK", "飞书配置不完整");
        }
        return send_error_json(req, "200 OK", "重发欢迎消息失败");
    }
    return send_ok_json(req);
}

static esp_err_t feishu_register_start_post(httpd_req_t* req)
{
    if (!require_api_post(req))
    {
        return ESP_OK;
    }
    const esp_err_t err = feishu::request_registration_start();
    if (err != ESP_OK)
    {
        if (err == ESP_ERR_INVALID_STATE)
        {
            return send_error_json(req, "200 OK",
                                   "已有飞书配置，不能通过二维码重新创建");
        }
        return send_error_json(req, "200 OK", "生成飞书二维码失败");
    }
    return send_ok_json(req);
}

static esp_err_t feishu_rebind_post(httpd_req_t* req)
{
    if (!require_api_post(req))
    {
        return ESP_OK;
    }
    const esp_err_t err = feishu::request_registration_rebind();
    if (err != ESP_OK)
    {
        return send_error_json(req, "200 OK", "清除飞书配置失败，请重试");
    }
    return send_ok_json(req);
}

static esp_err_t setup_close_post(httpd_req_t* req)
{
    if (!require_api_post(req))
    {
        return ESP_OK;
    }
    const esp_err_t sent = send_ok_json(req);
    vTaskDelay(pdMS_TO_TICKS(500));
    const esp_err_t closed = xcore::portal::close();
    if (closed != ESP_OK)
    {
        ESP_LOGW(kTag, "退出设置模式失败: %s", esp_err_to_name(closed));
    }
    return sent;
}

static esp_err_t add_route(const char* uri, httpd_method_t method,
                           esp_err_t (*handler)(httpd_req_t*))
{
    httpd_uri_t route = {};
    route.uri = uri;
    route.method = method;
    route.handler = handler;
    return httpd_register_uri_handler(s_http, &route);
}

}  // namespace

esp_err_t start()
{
    if (s_started)
    {
        return ESP_ERR_INVALID_STATE;
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.lru_purge_enable = true;
    config.max_uri_handlers = 24;
    if (httpd_start(&s_http, &config) != ESP_OK)
    {
        s_http = nullptr;
        return ESP_FAIL;
    }

    bool ok = true;
    for (const Asset& asset : kAssets)
    {
        ok = add_route(asset.uri, HTTP_GET, asset_get) == ESP_OK && ok;
    }
    ok = add_route("/api/state", HTTP_GET, state_get) == ESP_OK && ok;
    ok = add_route("/api/board", HTTP_GET, board_get) == ESP_OK && ok;
    ok = add_route("/api/timezone", HTTP_POST, timezone_post) == ESP_OK && ok;
    ok = add_route("/api/scan", HTTP_GET, scan_get) == ESP_OK && ok;
    ok = add_route("/api/connect", HTTP_POST, connect_post) == ESP_OK && ok;
    ok = add_route("/api/devices", HTTP_GET, devices_get) == ESP_OK && ok;
    ok = add_route("/api/devices", HTTP_POST, devices_post) == ESP_OK && ok;
    ok = add_route("/api/devices/delete", HTTP_POST, devices_delete_post) ==
             ESP_OK &&
         ok;
    ok = add_route("/api/wake", HTTP_POST, wake_post) == ESP_OK && ok;
    ok = add_route("/api/feishu", HTTP_POST, feishu_post) == ESP_OK && ok;
    ok = add_route("/api/feishu/reconnect", HTTP_POST,
                   feishu_reconnect_post) == ESP_OK &&
         ok;
    ok = add_route("/api/feishu/register/start", HTTP_POST,
                   feishu_register_start_post) == ESP_OK &&
         ok;
    ok = add_route("/api/feishu/rebind", HTTP_POST, feishu_rebind_post) ==
             ESP_OK &&
         ok;
    ok = add_route("/api/setup/close", HTTP_POST, setup_close_post) == ESP_OK &&
         ok;
    if (!ok)
    {
        httpd_stop(s_http);
        s_http = nullptr;
        return ESP_FAIL;
    }
    s_started = true;
    return ESP_OK;
}

esp_err_t open()
{
    if (!s_started)
    {
        return ESP_ERR_INVALID_STATE;
    }
    bool expected = false;
    if (!s_active.compare_exchange_strong(expected, true))
    {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = wifi::open_setup_ap();
    if (err != ESP_OK)
    {
        s_active.store(false);
        return err;
    }
    s_last_activity_ms.store(now_ms32(), std::memory_order_relaxed);
    return ESP_OK;
}

esp_err_t close()
{
    bool expected = true;
    if (!s_active.compare_exchange_strong(expected, false))
    {
        return ESP_ERR_INVALID_STATE;
    }
    return wifi::close_setup_ap();
}

bool active()
{
    return s_active.load();
}

void tick(uint32_t now_ms)
{
    if (!s_active.load())
    {
        return;
    }
    const uint32_t timeout_ms =
        static_cast<uint32_t>(CONFIG_XCORE_SETUP_IDLE_TIMEOUT_SEC) * 1000u;
    const uint32_t last = s_last_activity_ms.load(std::memory_order_relaxed);
    // A request or open() may record activity after the caller sampled now_ms.
    // Treat that as a stale sample instead of letting the unsigned difference
    // wrap into an apparent timeout.
    const int32_t elapsed_ms = static_cast<int32_t>(now_ms - last);
    if (elapsed_ms < 0 || timeout_ms == 0 ||
        static_cast<uint32_t>(elapsed_ms) < timeout_ms)
    {
        return;
    }
    ESP_LOGI(kTag, "设置模式空闲超时，关闭设置热点");
    const esp_err_t err = close();
    if (err != ESP_OK)
    {
        ESP_LOGW(kTag, "空闲关闭设置模式失败: %s", esp_err_to_name(err));
    }
}

}  // namespace portal
}  // namespace xcore
