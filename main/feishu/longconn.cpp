#include "feishu/longconn.h"

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "esp_transport.h"
#include "esp_transport_ssl.h"
#include "esp_transport_ws.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

namespace xcore {
namespace feishu {
namespace longconn {
namespace {

constexpr const char* kTag = "feishu_ws";
constexpr size_t kQueueDepth = 4;
constexpr size_t kMaxFragmentSum = 8;
constexpr size_t kFragmentSlots = 4;
constexpr int64_t kFragmentTtlMs = 5000;
constexpr int kSendTimeoutMs = 1000;
constexpr size_t kHostCap = 256;
constexpr int kConnectTimeoutMs = 10000;
constexpr int kPollTimeoutMs = 1000;
constexpr int kReadTimeoutMs = 1000;

struct Fragment {
    bool active;
    char message_id[64];
    int sum;
    int next_seq;
    size_t length;
    int64_t started_ms;
    uint8_t* data;
};

struct Context {
    esp_transport_handle_t ssl;
    esp_transport_handle_t transport;
    TaskHandle_t task;
    SemaphoreHandle_t mutex;
    SemaphoreHandle_t io_mutex;
    SemaphoreHandle_t task_done;
    QueueHandle_t queue;
    EventGroupHandle_t events;
    EventBits_t event_bit;
    char host[kHostCap];
    char path[kWsUrlCap];
    int port;
    int service_id;
    WsClientConfig client_config;
    int64_t last_pong_ms;
    int64_t last_error_ms;
    char last_error[160];
    uint8_t* ws_buffer;
    bool ws_active;
    int ws_expected;
    int ws_received;
    bool session_active;
    bool connected;
    volatile bool stop_requested;
    Fragment fragments[kFragmentSlots];
};

static Context s_ctx = {};

static int64_t mono_ms()
{
    return esp_timer_get_time() / 1000;
}

static void set_error_locked(const char* text)
{
    const int64_t now = mono_ms();
    // Avoid waking the service task for every repeated socket error.
    if (s_ctx.last_error[0] != '\0' && s_ctx.last_error_ms != 0 &&
        now - s_ctx.last_error_ms < 1000)
    {
        return;
    }
    std::snprintf(s_ctx.last_error, sizeof(s_ctx.last_error), "%s",
                  text != nullptr ? text : "长连接错误");
    s_ctx.last_error_ms = now;
}

static void notify()
{
    if (s_ctx.events != nullptr)
    {
        xEventGroupSetBits(s_ctx.events, s_ctx.event_bit);
    }
}

static void clear_error()
{
    if (s_ctx.mutex == nullptr)
    {
        return;
    }
    xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
    s_ctx.last_error[0] = '\0';
    s_ctx.last_error_ms = 0;
    xSemaphoreGive(s_ctx.mutex);
}

static void set_error(const char* text)
{
    if (s_ctx.mutex == nullptr)
    {
        return;
    }
    xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
    set_error_locked(text);
    xSemaphoreGive(s_ctx.mutex);
    notify();
}

static bool session_active()
{
    bool value = false;
    if (s_ctx.mutex != nullptr)
    {
        xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
        value = s_ctx.session_active;
        xSemaphoreGive(s_ctx.mutex);
    }
    return value;
}

static bool connection_is_connected()
{
    bool value = false;
    if (s_ctx.mutex != nullptr)
    {
        xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
        value = s_ctx.session_active && s_ctx.connected;
        xSemaphoreGive(s_ctx.mutex);
    }
    return value;
}

static void mark_disconnected(const char* text)
{
    if (s_ctx.mutex == nullptr)
    {
        return;
    }
    xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
    s_ctx.connected = false;
    set_error_locked(text);
    xSemaphoreGive(s_ctx.mutex);
    notify();
}

static void free_fragments()
{
    for (size_t i = 0; i < kFragmentSlots; ++i)
    {
        if (s_ctx.fragments[i].data != nullptr)
        {
            std::free(s_ctx.fragments[i].data);
        }
        std::memset(&s_ctx.fragments[i], 0, sizeof(s_ctx.fragments[i]));
    }
}

static void reset_ws_receive()
{
    s_ctx.ws_active = false;
    s_ctx.ws_expected = 0;
    s_ctx.ws_received = 0;
}

static void drain_queue()
{
    if (s_ctx.queue == nullptr)
    {
        return;
    }
    Event event = {};
    while (xQueueReceive(s_ctx.queue, &event, 0) == pdTRUE)
    {
        std::free(event.frame);
    }
}

static bool ensure_context()
{
    if (s_ctx.mutex == nullptr)
    {
        s_ctx.mutex = xSemaphoreCreateMutex();
        if (s_ctx.mutex == nullptr)
        {
            return false;
        }
    }
    if (s_ctx.queue == nullptr)
    {
        s_ctx.queue = xQueueCreate(kQueueDepth, sizeof(Event));
        if (s_ctx.queue == nullptr)
        {
            return false;
        }
    }
    if (s_ctx.ws_buffer == nullptr)
    {
        s_ctx.ws_buffer = static_cast<uint8_t*>(
            std::malloc(pbbp2::kMaxEncodedFrame));
        if (s_ctx.ws_buffer == nullptr)
        {
            return false;
        }
    }
    if (s_ctx.io_mutex == nullptr)
    {
        s_ctx.io_mutex = xSemaphoreCreateMutex();
        if (s_ctx.io_mutex == nullptr)
        {
            return false;
        }
    }
    if (s_ctx.task_done == nullptr)
    {
        s_ctx.task_done = xSemaphoreCreateBinary();
        if (s_ctx.task_done == nullptr)
        {
            return false;
        }
    }
    return true;
}

static bool parse_small_int(const char* text, int* out)
{
    if (text == nullptr || out == nullptr || text[0] == '\0')
    {
        return false;
    }
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (end == text || end == nullptr || *end != '\0' || value < 0 ||
        value > 1000000L)
    {
        return false;
    }
    *out = static_cast<int>(value);
    return true;
}

static void purge_expired_fragments(int64_t now)
{
    for (size_t i = 0; i < kFragmentSlots; ++i)
    {
        Fragment& fragment = s_ctx.fragments[i];
        if (fragment.active && now - fragment.started_ms > kFragmentTtlMs)
        {
            if (fragment.data != nullptr)
            {
                std::free(fragment.data);
            }
            std::memset(&fragment, 0, sizeof(fragment));
        }
    }
}

static Fragment* find_fragment(const char* message_id, int64_t now)
{
    purge_expired_fragments(now);
    Fragment* empty = nullptr;
    for (size_t i = 0; i < kFragmentSlots; ++i)
    {
        Fragment& fragment = s_ctx.fragments[i];
        if (!fragment.active)
        {
            if (empty == nullptr)
            {
                empty = &fragment;
            }
            continue;
        }
        if (std::strcmp(fragment.message_id, message_id) == 0)
        {
            return &fragment;
        }
    }
    if (empty == nullptr)
    {
        return nullptr;
    }
    empty->active = true;
    empty->sum = 0;
    empty->next_seq = 0;
    empty->length = 0;
    empty->started_ms = now;
    std::snprintf(empty->message_id, sizeof(empty->message_id), "%s",
                  message_id);
    empty->data = static_cast<uint8_t*>(std::malloc(pbbp2::kMaxPayload));
    if (empty->data == nullptr)
    {
        std::memset(empty, 0, sizeof(*empty));
        return nullptr;
    }
    return empty;
}

static void release_fragment(Fragment* fragment)
{
    if (fragment == nullptr)
    {
        return;
    }
    if (fragment->data != nullptr)
    {
        std::free(fragment->data);
    }
    std::memset(fragment, 0, sizeof(*fragment));
}

static void enqueue_frame(pbbp2::Frame* frame)
{
    Event event = {};
    event.frame = frame;
    event.received_ms = mono_ms();
    if (s_ctx.queue == nullptr ||
        xQueueSend(s_ctx.queue, &event, 0) != pdTRUE)
    {
        ESP_LOGW(kTag, "事件队列已满，丢弃事件");
        std::free(frame);
        return;
    }
    notify();
}

static void handle_data_frame(pbbp2::Frame* frame)
{
    const char* type = pbbp2::find_header(*frame, "type");
    if (type == nullptr || std::strcmp(type, "event") != 0)
    {
        std::free(frame);
        return;
    }
    const char* message_id = pbbp2::find_header(*frame, "message_id");
    int sum = 1;
    int seq = 0;
    if (message_id != nullptr)
    {
        const char* sum_text = pbbp2::find_header(*frame, "sum");
        const char* seq_text = pbbp2::find_header(*frame, "seq");
        if (sum_text != nullptr && !parse_small_int(sum_text, &sum))
        {
            std::free(frame);
            return;
        }
        if (seq_text != nullptr && !parse_small_int(seq_text, &seq))
        {
            std::free(frame);
            return;
        }
    }
    if (message_id == nullptr || sum <= 1)
    {
        enqueue_frame(frame);
        return;
    }
    if (sum > static_cast<int>(kMaxFragmentSum) || seq < 0 || seq >= sum)
    {
        std::free(frame);
        return;
    }
    Fragment* fragment = find_fragment(message_id, mono_ms());
    if (fragment == nullptr ||
        (fragment->sum != 0 && fragment->sum != sum) ||
        seq != fragment->next_seq)
    {
        if (fragment != nullptr)
        {
            release_fragment(fragment);
        }
        std::free(frame);
        return;
    }
    if (fragment->sum == 0)
    {
        fragment->sum = sum;
    }
    if (frame->payload_len > pbbp2::kMaxPayload - fragment->length)
    {
        release_fragment(fragment);
        std::free(frame);
        return;
    }
    std::memcpy(fragment->data + fragment->length, frame->payload,
                frame->payload_len);
    fragment->length += frame->payload_len;
    ++fragment->next_seq;
    if (fragment->next_seq == sum)
    {
        std::memcpy(frame->payload, fragment->data, fragment->length);
        frame->payload_len = fragment->length;
        release_fragment(fragment);
        enqueue_frame(frame);
        return;
    }
    std::free(frame);
}

static void handle_control_frame(const pbbp2::Frame& frame)
{
    const char* type = pbbp2::find_header(frame, "type");
    if (type == nullptr || std::strcmp(type, "pong") != 0)
    {
        return;
    }
    const int64_t now = mono_ms();
    xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
    s_ctx.last_pong_ms = now;
    if (frame.payload_len != 0)
    {
        char payload[192];
        if (frame.payload_len < sizeof(payload))
        {
            std::memcpy(payload, frame.payload, frame.payload_len);
            payload[frame.payload_len] = '\0';
            cJSON* root = cJSON_Parse(payload);
            apply_ws_client_config(root, &s_ctx.client_config, false);
            cJSON_Delete(root);
        }
    }
    xSemaphoreGive(s_ctx.mutex);
    notify();
}

static void handle_frame(const uint8_t* data, size_t length)
{
    pbbp2::Frame* frame =
        static_cast<pbbp2::Frame*>(std::malloc(sizeof(pbbp2::Frame)));
    if (frame == nullptr)
    {
        return;
    }
    if (pbbp2::decode(data, length, frame) != ESP_OK)
    {
        std::free(frame);
        return;
    }
    if (frame->method == pbbp2::kMethodControl)
    {
        handle_control_frame(*frame);
        std::free(frame);
    }
    else if (frame->method == pbbp2::kMethodData)
    {
        handle_data_frame(frame);
    }
    else
    {
        std::free(frame);
    }
}

static bool parse_ws_url(const char* url, char* host, size_t host_cap,
                         int* port, char* path, size_t path_cap)
{
    constexpr size_t kSchemeLen = 6;
    if (url == nullptr || host == nullptr || port == nullptr ||
        path == nullptr || std::strncmp(url, "wss://", kSchemeLen) != 0)
    {
        return false;
    }
    for (const unsigned char* p =
             reinterpret_cast<const unsigned char*>(url);
         *p != '\0'; ++p)
    {
        if (*p < 0x20 || *p == 0x7f || *p == '#' || *p == '\\')
        {
            return false;
        }
    }

    const char* authority = url + kSchemeLen;
    if (authority[0] == '\0' || authority[0] == '/' ||
        authority[0] == '?')
    {
        return false;
    }

    const char* slash = std::strchr(authority, '/');
    const char* authority_end =
        slash != nullptr ? slash : authority + std::strlen(authority);
    const char* colon = nullptr;
    for (const char* cursor = authority; cursor < authority_end; ++cursor)
    {
        if (*cursor == '@')
        {
            return false;
        }
        if (*cursor == ':')
        {
            if (colon != nullptr)
            {
                return false;
            }
            colon = cursor;
        }
    }

    const char* host_end = colon != nullptr ? colon : authority_end;
    const size_t host_len = static_cast<size_t>(host_end - authority);
    if (host_len == 0 || host_len >= host_cap)
    {
        return false;
    }
    std::memcpy(host, authority, host_len);
    host[host_len] = '\0';

    int parsed_port = 443;
    if (colon != nullptr)
    {
        if (colon + 1 >= authority_end)
        {
            return false;
        }
        const size_t port_len =
            static_cast<size_t>(authority_end - (colon + 1));
        if (port_len >= 8)
        {
            return false;
        }
        char port_text[8] = {};
        std::memcpy(port_text, colon + 1, port_len);
        char* end = nullptr;
        const long value = std::strtol(port_text, &end, 10);
        if (end == port_text || end == nullptr || *end != '\0' ||
            value <= 0 || value > 65535)
        {
            return false;
        }
        parsed_port = static_cast<int>(value);
    }

    const char* path_text = slash != nullptr ? slash : "/";
    const size_t path_len = std::strlen(path_text);
    if (path_len == 0 || path_len >= path_cap)
    {
        return false;
    }
    std::memcpy(path, path_text, path_len + 1);
    *port = parsed_port;
    return true;
}

static void report_connect_failure(esp_transport_handle_t transport)
{
    char message[96] = "长连接建立失败";
    if (transport != nullptr)
    {
        const int status =
            esp_transport_ws_get_upgrade_request_status(transport);
        esp_tls_error_handle_t error =
            esp_transport_get_error_handle(transport);
        if (status > 0)
        {
            std::snprintf(message, sizeof(message),
                          "长连接握手失败（HTTP %d）", status);
        }
        else if (error != nullptr && error->last_error != ESP_OK)
        {
            std::snprintf(message, sizeof(message), "长连接 TLS 错误 %d",
                          static_cast<int>(error->last_error));
        }
    }
    mark_disconnected(message);
}

static void report_transport_failure(esp_transport_handle_t transport,
                                     const char* fallback)
{
    char message[96];
    std::snprintf(message, sizeof(message), "%s",
                  fallback != nullptr ? fallback : "长连接错误");
    esp_tls_error_handle_t error =
        transport != nullptr ? esp_transport_get_error_handle(transport)
                             : nullptr;
    if (error != nullptr && error->last_error != ESP_OK)
    {
        std::snprintf(message, sizeof(message), "长连接 TLS 错误 %d",
                      static_cast<int>(error->last_error));
    }
    mark_disconnected(message);
}

static void ws_task(void* arg)
{
    (void)arg;
    esp_transport_handle_t transport = s_ctx.transport;
    if (transport == nullptr || s_ctx.stop_requested)
    {
        xSemaphoreGive(s_ctx.task_done);
        vTaskDelete(nullptr);
        return;
    }

    const int connect_result = esp_transport_connect(
        transport, s_ctx.host, s_ctx.port, kConnectTimeoutMs);
    if (s_ctx.stop_requested)
    {
        xSemaphoreGive(s_ctx.task_done);
        vTaskDelete(nullptr);
        return;
    }
    if (connect_result != 0)
    {
        report_connect_failure(transport);
        xSemaphoreGive(s_ctx.task_done);
        vTaskDelete(nullptr);
        return;
    }

    clear_error();
    xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
    s_ctx.last_pong_ms = mono_ms();
    s_ctx.connected = true;
    xSemaphoreGive(s_ctx.mutex);
    notify();

    while (!s_ctx.stop_requested)
    {
        const int ready = esp_transport_poll_read(transport, kPollTimeoutMs);
        if (s_ctx.stop_requested)
        {
            break;
        }
        if (ready < 0)
        {
            report_transport_failure(transport, "长连接已断开");
            break;
        }
        if (ready == 0)
        {
            continue;
        }

        xSemaphoreTake(s_ctx.io_mutex, portMAX_DELAY);
        int max_read =
            static_cast<int>(pbbp2::kMaxEncodedFrame) - s_ctx.ws_received;
        if (s_ctx.ws_active)
        {
            const int remaining = s_ctx.ws_expected - s_ctx.ws_received;
            if (remaining < max_read)
            {
                max_read = remaining;
            }
        }
        if (max_read > CONFIG_XCORE_FEISHU_WS_BUFFER_BYTES)
        {
            max_read = CONFIG_XCORE_FEISHU_WS_BUFFER_BYTES;
        }
        int rlen = -1;
        if (max_read > 0)
        {
            rlen = esp_transport_read(
                transport,
                reinterpret_cast<char*>(s_ctx.ws_buffer) +
                    s_ctx.ws_received,
                max_read, kReadTimeoutMs);
        }
        xSemaphoreGive(s_ctx.io_mutex);

        if (s_ctx.stop_requested)
        {
            break;
        }
        if (rlen < 0)
        {
            report_transport_failure(transport, "长连接已断开");
            break;
        }
        if (rlen == 0)
        {
            continue;
        }

        if (!s_ctx.ws_active)
        {
            const int opcode =
                static_cast<int>(esp_transport_ws_get_read_opcode(transport));
            if (opcode != 0x02 && opcode != 0x00)
            {
                mark_disconnected("长连接收到非二进制帧");
                break;
            }
            const int expected =
                esp_transport_ws_get_read_payload_len(transport);
            if (expected <= 0 ||
                expected > static_cast<int>(pbbp2::kMaxEncodedFrame))
            {
                mark_disconnected("长连接帧长度无效");
                break;
            }
            s_ctx.ws_active = true;
            s_ctx.ws_expected = expected;
            s_ctx.ws_received = 0;
        }
        s_ctx.ws_received += rlen;
        if (s_ctx.ws_received > s_ctx.ws_expected)
        {
            mark_disconnected("长连接帧长度无效");
            break;
        }
        if (s_ctx.ws_received == s_ctx.ws_expected)
        {
            handle_frame(s_ctx.ws_buffer,
                         static_cast<size_t>(s_ctx.ws_expected));
            reset_ws_receive();
        }
    }

    xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
    s_ctx.connected = false;
    xSemaphoreGive(s_ctx.mutex);
    notify();
    xSemaphoreGive(s_ctx.task_done);
    vTaskDelete(nullptr);
}

static bool send_bytes(const char* data, size_t length)
{
    if (data == nullptr || length == 0 ||
        length > static_cast<size_t>(INT_MAX) ||
        s_ctx.io_mutex == nullptr)
    {
        return false;
    }
    if (xSemaphoreTake(s_ctx.io_mutex,
                       pdMS_TO_TICKS(kSendTimeoutMs)) != pdTRUE)
    {
        return false;
    }

    bool connected = false;
    esp_transport_handle_t transport = nullptr;
    if (s_ctx.mutex != nullptr)
    {
        xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
        connected = s_ctx.connected;
        transport = s_ctx.transport;
        xSemaphoreGive(s_ctx.mutex);
    }
    const bool ok =
        connected && transport != nullptr &&
        esp_transport_ws_send_raw(
            transport,
            static_cast<ws_transport_opcodes_t>(
                WS_TRANSPORT_OPCODES_BINARY | WS_TRANSPORT_OPCODES_FIN),
            data, static_cast<int>(length), kSendTimeoutMs) ==
            static_cast<int>(length);
    xSemaphoreGive(s_ctx.io_mutex);
    if (!ok && connected)
    {
        mark_disconnected("长连接已断开");
    }
    return ok;
}

static esp_err_t send_frame(const pbbp2::Frame& frame)
{
    uint8_t* encoded =
        static_cast<uint8_t*>(std::malloc(pbbp2::kMaxEncodedFrame));
    if (encoded == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }
    size_t length = 0;
    esp_err_t err =
        pbbp2::encode(frame, encoded, pbbp2::kMaxEncodedFrame, &length);
    if (err == ESP_OK &&
        !send_bytes(reinterpret_cast<const char*>(encoded), length))
    {
        err = ESP_FAIL;
    }
    std::free(encoded);
    return err;
}

}  // namespace

esp_err_t start(const char* url, int service_id, const WsClientConfig& config,
                EventGroupHandle_t events, EventBits_t event_bit)
{
    if (url == nullptr || events == nullptr || event_bit == 0 ||
        std::strlen(url) >= kWsUrlCap)
    {
        return ESP_ERR_INVALID_ARG;
    }
    char host[kHostCap] = {};
    char path[kWsUrlCap] = {};
    int port = 0;
    if (!parse_ws_url(url, host, sizeof(host), &port, path, sizeof(path)))
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (session_active())
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ensure_context())
    {
        return ESP_ERR_NO_MEM;
    }
    esp_transport_handle_t ssl = esp_transport_ssl_init();
    if (ssl == nullptr)
    {
        set_error("初始化长连接失败");
        return ESP_FAIL;
    }
    esp_transport_ssl_crt_bundle_attach(ssl, esp_crt_bundle_attach);
    esp_transport_handle_t transport = esp_transport_ws_init(ssl);
    if (transport == nullptr)
    {
        esp_transport_destroy(ssl);
        set_error("初始化长连接失败");
        return ESP_FAIL;
    }
    esp_transport_ws_config_t ws_config = {};
    ws_config.ws_path = path;
    ws_config.propagate_control_frames = false;
    if (esp_transport_ws_set_config(transport, &ws_config) != ESP_OK)
    {
        esp_transport_destroy(transport);
        esp_transport_destroy(ssl);
        set_error("初始化长连接失败");
        return ESP_FAIL;
    }

    xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
    std::snprintf(s_ctx.host, sizeof(s_ctx.host), "%s", host);
    std::snprintf(s_ctx.path, sizeof(s_ctx.path), "%s", path);
    s_ctx.port = port;
    s_ctx.service_id = service_id;
    s_ctx.client_config = config;
    s_ctx.events = events;
    s_ctx.event_bit = event_bit;
    s_ctx.last_pong_ms = mono_ms();
    s_ctx.last_error[0] = '\0';
    s_ctx.last_error_ms = 0;
    s_ctx.connected = false;
    s_ctx.session_active = true;
    s_ctx.stop_requested = false;
    s_ctx.ssl = ssl;
    s_ctx.transport = transport;
    s_ctx.task = nullptr;
    xSemaphoreGive(s_ctx.mutex);

    reset_ws_receive();
    free_fragments();
    drain_queue();
    while (xSemaphoreTake(s_ctx.task_done, 0) == pdTRUE)
    {
    }

    if (xTaskCreate(ws_task, "feishu_ws", CONFIG_XCORE_FEISHU_WS_TASK_STACK,
                    nullptr, 3, &s_ctx.task) != pdPASS)
    {
        s_ctx.task = nullptr;
        xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
        s_ctx.session_active = false;
        s_ctx.ssl = nullptr;
        s_ctx.transport = nullptr;
        xSemaphoreGive(s_ctx.mutex);
        esp_transport_destroy(transport);
        esp_transport_destroy(ssl);
        set_error("启动长连接失败");
        return ESP_FAIL;
    }
    return ESP_OK;
}

void stop()
{
    if (s_ctx.mutex == nullptr)
    {
        return;
    }
    bool was_connected = false;
    xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
    was_connected = s_ctx.session_active && s_ctx.connected;
    if (s_ctx.session_active)
    {
        s_ctx.stop_requested = true;
    }
    xSemaphoreGive(s_ctx.mutex);

    if (s_ctx.task != nullptr)
    {
        xSemaphoreTake(s_ctx.task_done, portMAX_DELAY);
        s_ctx.task = nullptr;
    }

    if (s_ctx.io_mutex != nullptr)
    {
        xSemaphoreTake(s_ctx.io_mutex, portMAX_DELAY);
    }
    esp_transport_handle_t transport = nullptr;
    esp_transport_handle_t ssl = nullptr;
    xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
    transport = s_ctx.transport;
    ssl = s_ctx.ssl;
    s_ctx.transport = nullptr;
    s_ctx.ssl = nullptr;
    s_ctx.connected = false;
    s_ctx.session_active = false;
    s_ctx.stop_requested = false;
    xSemaphoreGive(s_ctx.mutex);

    if (transport != nullptr)
    {
        if (was_connected)
        {
            esp_transport_ws_send_raw(
                transport,
                static_cast<ws_transport_opcodes_t>(
                    WS_TRANSPORT_OPCODES_CLOSE | WS_TRANSPORT_OPCODES_FIN),
                nullptr, 0, kSendTimeoutMs);
        }
        esp_transport_close(transport);
        esp_transport_destroy(transport);
    }
    if (ssl != nullptr)
    {
        esp_transport_destroy(ssl);
    }
    if (s_ctx.io_mutex != nullptr)
    {
        xSemaphoreGive(s_ctx.io_mutex);
    }
    drain_queue();
    reset_ws_receive();
    free_fragments();
}

bool active()
{
    return session_active();
}

bool is_connected()
{
    return connection_is_connected();
}

bool take_event(Event* out)
{
    if (out == nullptr || s_ctx.queue == nullptr)
    {
        return false;
    }
    return xQueueReceive(s_ctx.queue, out, 0) == pdTRUE;
}

void release_event(Event* event)
{
    if (event != nullptr)
    {
        std::free(event->frame);
        event->frame = nullptr;
        event->received_ms = 0;
    }
}

esp_err_t send_ping()
{
    if (!session_active())
    {
        return ESP_ERR_INVALID_STATE;
    }
    pbbp2::Frame* frame =
        static_cast<pbbp2::Frame*>(std::malloc(sizeof(pbbp2::Frame)));
    if (frame == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }
    pbbp2::build_ping(s_ctx.service_id, frame);
    const esp_err_t err = send_frame(*frame);
    std::free(frame);
    return err;
}

esp_err_t send_ack(pbbp2::Frame* frame, int code, uint32_t biz_rt_ms)
{
    if (!session_active() || frame == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (!pbbp2::set_response(frame, code, biz_rt_ms))
    {
        return ESP_ERR_INVALID_SIZE;
    }
    return send_frame(*frame);
}

WsClientConfig config()
{
    WsClientConfig result = {};
    if (s_ctx.mutex != nullptr)
    {
        xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
        result = s_ctx.client_config;
        xSemaphoreGive(s_ctx.mutex);
    }
    return result;
}

int64_t last_pong_mono_ms()
{
    if (s_ctx.mutex == nullptr)
    {
        return 0;
    }
    xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
    const int64_t value = s_ctx.last_pong_ms;
    xSemaphoreGive(s_ctx.mutex);
    return value;
}

void get_last_error(char* out, size_t cap)
{
    if (out == nullptr || cap == 0)
    {
        return;
    }
    out[0] = '\0';
    if (s_ctx.mutex == nullptr)
    {
        return;
    }
    xSemaphoreTake(s_ctx.mutex, portMAX_DELAY);
    std::snprintf(out, cap, "%s", s_ctx.last_error);
    xSemaphoreGive(s_ctx.mutex);
}

}  // namespace longconn
}  // namespace feishu
}  // namespace xcore
