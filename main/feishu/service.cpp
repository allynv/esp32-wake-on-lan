#include "feishu/service.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"

#include "devices/store.h"
#include "feishu/api.h"
#include "feishu/cmd.h"
#include "feishu/json.h"
#include "feishu/longconn.h"
#include "feishu/pbbp2.h"
#include "wifi/wifi.h"
#include "wol/wol.h"

namespace xcore {
namespace feishu {
namespace {

constexpr const char* kTag = "feishu";
constexpr const char* kNamespace = "xcore_feishu";
constexpr const char* kConfigKey = "cfg";
constexpr const char* kRuntimeKey = "rt";
constexpr uint32_t kConfigMagic = 0x31434658u;   // "XFC1"
constexpr uint32_t kRuntimeMagic = 0x31545258u;  // "XRT1"
constexpr uint16_t kVersion = 1;

constexpr size_t kAppIdCap = 64;
constexpr size_t kSecretCap = 128;
constexpr size_t kMobileCap = 32;
constexpr size_t kOpenIdCap = 128;
constexpr size_t kChatIdCap = 128;
constexpr size_t kMessageIdCap = 64;
constexpr size_t kRecentMax = 16;
constexpr size_t kRegistrationUrlCap = 512;
constexpr size_t kRegistrationDeviceCodeCap = 1024;
constexpr size_t kRegistrationUserCodeCap = 32;
constexpr size_t kRegistrationErrorCap = 160;
constexpr uint64_t kCatchupSeconds = 600;
constexpr uint32_t kConfigEventBit = 1u << 0;
constexpr uint32_t kWsEventBit = 1u << 1;
constexpr uint32_t kTaskStack = 20 * 1024;
constexpr int kTaskPriority = 3;
constexpr int kMaxFeishuPages = 8;
constexpr uint32_t kRetryBaseMs = 10 * 1000;
constexpr int64_t kActionableNotifyIntervalMs = 10 * 60 * 1000;

constexpr const char* kWelcome =
    "🔗 飞书远程唤醒已连接\n"
    "发送 /wake 序号 唤醒电脑，/list 查看设备，/help 查看帮助";
constexpr const char* kHelpText =
    "可用指令：\n"
    "/wake 1 — 唤醒 1 号设备\n"
    "/list — 查看设备列表\n"
    "/help — 显示本帮助";
constexpr const char* kWakeUsage =
    "用法：/wake 序号（先发送 /list 查看序号）";
constexpr const char* kNoDevices =
    "还没有设备，请在管理首页添加设备。";

struct Config {
    bool enabled;
    char app_id[kAppIdCap];
    char app_secret[kSecretCap];
    char mobile[kMobileCap];
    char open_id[kOpenIdCap];
    char chat_id[kChatIdCap];
};

struct Runtime {
    uint64_t cursor_sec;
    uint8_t recent_count;
    char recent_ids[kRecentMax][kMessageIdCap];
};

enum class RegistrationState {
    Idle,
    Starting,
    Waiting,
    Authorized,
    Error,
    Expired,
};

struct __attribute__((packed)) ConfigBlob {
    uint32_t magic;
    uint16_t version;
    uint8_t enabled;
    uint8_t reserved;
    char app_id[kAppIdCap];
    char app_secret[kSecretCap];
    char mobile[kMobileCap];
    char open_id[kOpenIdCap];
    char chat_id[kChatIdCap];
};

struct __attribute__((packed)) RuntimeBlob {
    uint32_t magic;
    uint16_t version;
    uint8_t recent_count;
    uint8_t reserved;
    uint64_t cursor_sec;
    char recent_ids[kRecentMax][kMessageIdCap];
};

static_assert(sizeof(ConfigBlob) == 8 + kAppIdCap + kSecretCap + kMobileCap +
                                             kOpenIdCap + kChatIdCap,
              "unexpected config blob layout");
static_assert(sizeof(RuntimeBlob) == 8 + 8 + kRecentMax * kMessageIdCap,
              "unexpected runtime blob layout");

static SemaphoreHandle_t s_mutex;
static EventGroupHandle_t s_events;
static Config s_cfg;
static Runtime s_rt;
static Status s_status;
static uint32_t s_generation = 1;
static bool s_started;
static RegistrationState s_registration_state = RegistrationState::Idle;
static char s_registration_device_code[kRegistrationDeviceCodeCap];
static char s_registration_url[kRegistrationUrlCap];
static char s_registration_user_code[kRegistrationUserCodeCap];
static char s_registration_error[kRegistrationErrorCap];
static uint32_t s_registration_interval = 5;
static int64_t s_registration_poll_at_ms = 0;
static int64_t s_registration_expires_at_ms = 0;

static void lock()
{
    if (s_mutex != nullptr)
    {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
    }
}

static void unlock()
{
    if (s_mutex != nullptr)
    {
        xSemaphoreGive(s_mutex);
    }
}

class LockGuard {
public:
    LockGuard() { lock(); }
    ~LockGuard() { unlock(); }

    LockGuard(const LockGuard&) = delete;
    LockGuard& operator=(const LockGuard&) = delete;
};

static bool ascii_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == '\f' || c == '\v';
}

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

static bool field_has_nul(const char* text, size_t cap)
{
    return strnlen(text, cap) < cap;
}

static bool trim_copy(const char* src, char* dst, size_t cap)
{
    if (dst == nullptr || cap == 0)
    {
        return false;
    }
    if (src == nullptr)
    {
        dst[0] = '\0';
        return true;
    }
    while (*src != '\0' && ascii_space(*src))
    {
        ++src;
    }
    const char* end = src + std::strlen(src);
    while (end > src && ascii_space(end[-1]))
    {
        --end;
    }
    const size_t length = static_cast<size_t>(end - src);
    if (length >= cap)
    {
        return false;
    }
    std::memcpy(dst, src, length);
    dst[length] = '\0';
    return true;
}

static bool configured(const Config& cfg)
{
    return cfg.app_id[0] != '\0' && cfg.app_secret[0] != '\0' &&
           (cfg.mobile[0] != '\0' || cfg.open_id[0] != '\0');
}

static bool bound(const Config& cfg)
{
    return cfg.open_id[0] != '\0' && cfg.chat_id[0] != '\0';
}

static uint64_t now_sec()
{
    const std::time_t now = std::time(nullptr);
    return now > 0 ? static_cast<uint64_t>(now) : 0;
}

static bool time_valid()
{
    const std::time_t now = std::time(nullptr);
    return now >= 1700000000;
}

static int64_t mono_ms()
{
    return esp_timer_get_time() / 1000;
}

static const char* state_for_config(const Config& cfg)
{
    if (!cfg.enabled)
    {
        return "disabled";
    }
    if (!configured(cfg))
    {
        return "incomplete";
    }
    return bound(cfg) ? "connecting" : "binding";
}

static const char* registration_state_name(RegistrationState state)
{
    static const char* const kNames[] = {
        "idle", "starting", "waiting", "authorized", "error", "expired"};
    const size_t index = static_cast<size_t>(state);
    return index < sizeof(kNames) / sizeof(kNames[0]) ? kNames[index]
                                                       : "idle";
}

static void clear_registration_session_locked()
{
    s_registration_device_code[0] = '\0';
    s_registration_url[0] = '\0';
    s_registration_user_code[0] = '\0';
    s_registration_poll_at_ms = 0;
    s_registration_expires_at_ms = 0;
}

static void start_registration_locked()
{
    s_registration_state = RegistrationState::Starting;
    clear_registration_session_locked();
    s_registration_error[0] = '\0';
}

static void set_registration_state_locked(RegistrationState state,
                                          const char* error)
{
    s_registration_state = state;
    clear_registration_session_locked();
    copy_text(s_registration_error, sizeof(s_registration_error), error);
}

static void notify_config_locked()
{
    if (s_events != nullptr)
    {
        xEventGroupSetBits(s_events, kConfigEventBit);
    }
}

static void set_status_locked(const char* state, const char* error)
{
    copy_text(s_status.state, sizeof(s_status.state), state);
    if (error != nullptr && error[0] != '\0')
    {
        copy_text(s_status.last_error, sizeof(s_status.last_error), error);
        s_status.last_error_sec = now_sec();
    }
    else
    {
        s_status.last_error[0] = '\0';
        s_status.last_error_sec = 0;
    }
}

static void set_state_if_current(uint32_t generation, const char* state,
                                 const char* error)
{
    LockGuard guard;
    if (s_generation == generation)
    {
        set_status_locked(state, error);
    }
}

static bool still_current(uint32_t generation)
{
    LockGuard guard;
    return s_generation == generation;
}

static void format_api_error(const ApiError& error, char* out, size_t cap)
{
    if (error.code > 0)
    {
        if (error.log_id[0] != '\0')
        {
            std::snprintf(out, cap, "飞书 code=%d %s（log_id=%s）", error.code,
                          error.message, error.log_id);
        }
        else
        {
            std::snprintf(out, cap, "飞书 code=%d %s", error.code,
                          error.message);
        }
    }
    else
    {
        std::snprintf(out, cap, "%s",
                      error.message[0] != '\0' ? error.message : "请求失败");
    }
}

static bool is_token_error(int code)
{
    return code == 99991661 || code == 99991663;
}

static bool is_actionable(int code)
{
    switch (code)
    {
    case 99991661:
    case 99991663:
    case 99991664:
    case 99991668:
    case 99991672:
    case 230002:
    case 230006:
    case 230013:
    case 230027:
    case 230034:
    case 230053:
    case 232025:
    case 232034:
        return true;
    default:
        return false;
    }
}

static bool is_transient(const ApiError& error)
{
    if (error.transport)
    {
        return true;
    }
    if (error.http_status == 429 || error.http_status >= 500)
    {
        return true;
    }
    return error.code == 2200;
}

static esp_err_t write_blob(const char* key, const void* data, size_t size)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK)
    {
        return err;
    }
    err = nvs_set_blob(handle, key, data, size);
    if (err == ESP_OK)
    {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static bool read_blob(const char* key, void* data, size_t size)
{
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READONLY, &handle) != ESP_OK)
    {
        return false;
    }
    size_t length = size;
    const esp_err_t err = nvs_get_blob(handle, key, data, &length);
    nvs_close(handle);
    return err == ESP_OK && length == size;
}

static esp_err_t persist_config(const Config& cfg)
{
    ConfigBlob blob = {};
    blob.magic = kConfigMagic;
    blob.version = kVersion;
    blob.enabled = cfg.enabled ? 1 : 0;
    std::memcpy(blob.app_id, cfg.app_id, sizeof(blob.app_id));
    std::memcpy(blob.app_secret, cfg.app_secret, sizeof(blob.app_secret));
    std::memcpy(blob.mobile, cfg.mobile, sizeof(blob.mobile));
    std::memcpy(blob.open_id, cfg.open_id, sizeof(blob.open_id));
    std::memcpy(blob.chat_id, cfg.chat_id, sizeof(blob.chat_id));

    const esp_err_t err = write_blob(kConfigKey, &blob, sizeof(blob));
    if (err != ESP_OK)
    {
        ESP_LOGE(kTag, "保存飞书配置失败: %s", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t persist_runtime(const Runtime& runtime)
{
    RuntimeBlob blob = {};
    blob.magic = kRuntimeMagic;
    blob.version = kVersion;
    blob.recent_count = runtime.recent_count;
    blob.cursor_sec = runtime.cursor_sec;
    std::memcpy(blob.recent_ids, runtime.recent_ids,
                sizeof(blob.recent_ids));

    const esp_err_t err = write_blob(kRuntimeKey, &blob, sizeof(blob));
    if (err != ESP_OK)
    {
        ESP_LOGE(kTag, "保存飞书游标失败: %s", esp_err_to_name(err));
    }
    return err;
}

// Caller must hold s_mutex.
static esp_err_t persist_config_runtime(const Config& cfg,
                                        const Runtime& runtime,
                                        bool write_runtime)
{
    const Config old_cfg = s_cfg;
    esp_err_t err = persist_config(cfg);
    if (err == ESP_OK && write_runtime)
    {
        err = persist_runtime(runtime);
        if (err != ESP_OK)
        {
            persist_config(old_cfg);
        }
    }
    return err;
}

static bool load_config(Config* out)
{
    if (out == nullptr)
    {
        return false;
    }
    ConfigBlob blob = {};
    if (!read_blob(kConfigKey, &blob, sizeof(blob)) ||
        blob.magic != kConfigMagic || blob.version != kVersion ||
        blob.enabled > 1 ||
        !field_has_nul(blob.app_id, sizeof(blob.app_id)) ||
        !field_has_nul(blob.app_secret, sizeof(blob.app_secret)) ||
        !field_has_nul(blob.mobile, sizeof(blob.mobile)) ||
        !field_has_nul(blob.open_id, sizeof(blob.open_id)) ||
        !field_has_nul(blob.chat_id, sizeof(blob.chat_id)))
    {
        return false;
    }
    Config cfg = {};
    cfg.enabled = blob.enabled != 0;
    std::memcpy(cfg.app_id, blob.app_id, sizeof(cfg.app_id));
    std::memcpy(cfg.app_secret, blob.app_secret, sizeof(cfg.app_secret));
    std::memcpy(cfg.mobile, blob.mobile, sizeof(cfg.mobile));
    std::memcpy(cfg.open_id, blob.open_id, sizeof(cfg.open_id));
    std::memcpy(cfg.chat_id, blob.chat_id, sizeof(cfg.chat_id));
    *out = cfg;
    return true;
}

static bool load_runtime(Runtime* out)
{
    if (out == nullptr)
    {
        return false;
    }
    RuntimeBlob blob = {};
    if (!read_blob(kRuntimeKey, &blob, sizeof(blob)) ||
        blob.magic != kRuntimeMagic || blob.version != kVersion ||
        blob.recent_count > kRecentMax)
    {
        return false;
    }
    Runtime runtime = {};
    runtime.cursor_sec = blob.cursor_sec;
    runtime.recent_count = blob.recent_count;
    for (size_t i = 0; i < blob.recent_count; ++i)
    {
        if (!field_has_nul(blob.recent_ids[i], sizeof(blob.recent_ids[i])))
        {
            return false;
        }
        std::memcpy(runtime.recent_ids[i], blob.recent_ids[i],
                    sizeof(runtime.recent_ids[i]));
    }
    *out = runtime;
    return true;
}

static bool ensure_token(const Config& cfg, Token* token, ApiError* err)
{
    const uint64_t now_ms = static_cast<uint64_t>(mono_ms());
    if (token->value[0] != '\0' && now_ms < token->expire_at_mono_ms)
    {
        return true;
    }
    Token fresh = {};
    if (fetch_token(cfg.app_id, cfg.app_secret, &fresh, err) != ESP_OK)
    {
        token->value[0] = '\0';
        return false;
    }
    *token = fresh;
    return true;
}

template <typename Call>
static bool token_call(const Config& cfg, Token* token, ApiError* err,
                       bool retry_transient, Call&& call)
{
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        if (!ensure_token(cfg, token, err))
        {
            return false;
        }
        if (call(token->value, err) == ESP_OK)
        {
            return true;
        }
        if (is_token_error(err->code))
        {
            token->value[0] = '\0';
            continue;
        }
        if (retry_transient && is_transient(*err) && attempt == 0)
        {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        return false;
    }
    return false;
}

static bool has_recent(const Runtime& runtime, const char* message_id)
{
    if (message_id == nullptr)
    {
        return false;
    }
    for (size_t i = 0; i < runtime.recent_count; ++i)
    {
        if (std::strcmp(runtime.recent_ids[i], message_id) == 0)
        {
            return true;
        }
    }
    return false;
}

static void add_recent(Runtime* runtime, const char* message_id)
{
    if (runtime == nullptr || message_id == nullptr || message_id[0] == '\0' ||
        has_recent(*runtime, message_id))
    {
        return;
    }
    if (runtime->recent_count < kRecentMax)
    {
        copy_text(runtime->recent_ids[runtime->recent_count],
                  sizeof(runtime->recent_ids[0]), message_id);
        ++runtime->recent_count;
        return;
    }
    std::memmove(runtime->recent_ids[0], runtime->recent_ids[1],
                 (kRecentMax - 1) * sizeof(runtime->recent_ids[0]));
    copy_text(runtime->recent_ids[kRecentMax - 1],
              sizeof(runtime->recent_ids[0]), message_id);
}

static uint32_t backoff_ms(int failures)
{
    const uint32_t base = kRetryBaseMs;
    int shift = failures > 1 ? failures - 1 : 0;
    if (shift > 4)
    {
        shift = 4;
    }
    uint32_t value = base << shift;
    if (value > 120000u)
    {
        value = 120000u;
    }
    return value;
}

static void wait_for_event(uint32_t ms)
{
    if (s_events != nullptr)
    {
        xEventGroupWaitBits(s_events, kConfigEventBit, pdTRUE, pdFALSE,
                            pdMS_TO_TICKS(ms));
    }
    else
    {
        vTaskDelay(pdMS_TO_TICKS(ms));
    }
}

static bool ensure_sntp_started(bool* started)
{
    if (started == nullptr)
    {
        return false;
    }
    if (*started)
    {
        return true;
    }
    esp_sntp_config_t sntp_config =
        ESP_NETIF_SNTP_DEFAULT_CONFIG(CONFIG_XCORE_FEISHU_SNTP_SERVER);
    const esp_err_t sntp_err = esp_netif_sntp_init(&sntp_config);
    if (sntp_err == ESP_OK || sntp_err == ESP_ERR_INVALID_STATE)
    {
        *started = true;
        return true;
    }
    ESP_LOGW(kTag, "启动 SNTP 失败: %s", esp_err_to_name(sntp_err));
    return false;
}

static void append_reply(char* buffer, size_t capacity, size_t* used,
                         const char* format, ...)
{
    if (buffer == nullptr || used == nullptr || format == nullptr ||
        *used >= capacity)
    {
        return;
    }
    va_list args;
    va_start(args, format);
    const int written =
        std::vsnprintf(buffer + *used, capacity - *used, format, args);
    va_end(args);
    if (written < 0)
    {
        return;
    }
    *used += static_cast<size_t>(written);
    if (*used >= capacity)
    {
        *used = capacity - 1;
    }
}

static void record_wake(uint32_t generation)
{
    LockGuard guard;
    if (s_generation == generation)
    {
        s_status.last_wake = now_sec();
    }
}

static bool handle_command(const Config& cfg, const Command& command,
                           uint32_t generation, Token* token, ApiError* err)
{
    char reply[1536];
    reply[0] = '\0';
    size_t used = 0;

    const bool needs_devices = command.type == CommandType::List ||
                               command.type == CommandType::Wake;
    devices::Device list[devices::kMaxDevices];
    size_t count = 0;
    if (needs_devices)
    {
        count = devices::snapshot(list);
    }

    if (command.type == CommandType::Help)
    {
        append_reply(reply, sizeof(reply), &used, "%s", kHelpText);
    }
    else if (command.type == CommandType::Usage)
    {
        append_reply(reply, sizeof(reply), &used, "%s", kWakeUsage);
    }
    else if (needs_devices && count == 0)
    {
        append_reply(reply, sizeof(reply), &used, "%s", kNoDevices);
    }
    else if (command.type == CommandType::List)
    {
        append_reply(reply, sizeof(reply), &used, "📋 设备列表：\n");
        for (size_t i = 0; i < count; ++i)
        {
            char mac[18];
            wol::format_mac(list[i].mac, mac);
            append_reply(reply, sizeof(reply), &used,
                         "%u. %s  %s  :%u\n",
                         static_cast<unsigned>(i + 1), list[i].name, mac,
                         static_cast<unsigned>(list[i].port));
        }
    }
    else if (command.type == CommandType::Wake)
    {
        if (command.index < 1 ||
            static_cast<size_t>(command.index) > count)
        {
            append_reply(reply, sizeof(reply), &used,
                         "序号无效：当前共有 %u 台设备，请发送 /list 查看。",
                         static_cast<unsigned>(count));
        }
        else
        {
            const devices::Device& device =
                list[static_cast<size_t>(command.index - 1)];
            const wol::Result result = wol::send(device);
            if (result.error == nullptr)
            {
                append_reply(reply, sizeof(reply), &used,
                             "✅ 已发送 %u 个魔术包 → %s\n目标 %s:%u",
                             static_cast<unsigned>(result.packets),
                             device.name, result.target,
                             static_cast<unsigned>(device.port));
                record_wake(generation);
            }
            else
            {
                append_reply(reply, sizeof(reply), &used,
                             "⚠️ 唤醒失败：%s\n（目标：%s）", result.error,
                             device.name);
            }
        }
    }
    else
    {
        return true;
    }

    if (!still_current(generation))
    {
        return true;
    }
    return token_call(cfg, token, err, false,
                      [&](const char* token_value, ApiError* api_error) {
                          return send_text_to_chat(
                              token_value, cfg.chat_id, reply, api_error);
                      });
}

static bool align_cursor(uint32_t generation)
{
    LockGuard guard;
    if (s_generation != generation)
    {
        return false;
    }
    const uint64_t now = now_sec();
    bool changed = false;
    if (s_rt.cursor_sec == 0)
    {
        s_rt.cursor_sec = now;
        changed = true;
    }
    else if (now > s_rt.cursor_sec &&
             now - s_rt.cursor_sec > kCatchupSeconds)
    {
        ESP_LOGI(kTag, "跳过超过 10 分钟的历史指令");
        s_rt.cursor_sec = now - kCatchupSeconds;
        changed = true;
    }
    else if (s_rt.cursor_sec > now + 60)
    {
        s_rt.cursor_sec = now;
        changed = true;
    }
    if (changed)
    {
        persist_runtime(s_rt);
    }
    return true;
}

static bool commit_runtime(uint32_t generation, const Runtime& runtime)
{
    LockGuard guard;
    if (s_generation != generation)
    {
        return false;
    }
    s_rt = runtime;
    persist_runtime(s_rt);
    return true;
}

static bool commit_binding(uint32_t generation, const char* open_id,
                           const char* chat_id)
{
    LockGuard guard;
    if (s_generation != generation)
    {
        return false;
    }

    Config cfg = s_cfg;
    copy_text(cfg.open_id, sizeof(cfg.open_id), open_id);
    copy_text(cfg.chat_id, sizeof(cfg.chat_id), chat_id);

    Runtime runtime = {};
    runtime.cursor_sec = now_sec();

    if (persist_config_runtime(cfg, runtime, true) != ESP_OK)
    {
        return false;
    }

    s_cfg = cfg;
    s_rt = runtime;
    s_status.last_check = now_sec();
    set_status_locked("connecting", nullptr);
    return true;
}

static esp_err_t apply_registration_credentials(uint32_t expected_generation,
                                                const char* app_id,
                                                const char* app_secret,
                                                const char* open_id)
{
    LockGuard guard;
    if (s_generation != expected_generation ||
        s_registration_state != RegistrationState::Waiting ||
        s_cfg.app_id[0] != '\0' || app_id == nullptr ||
        app_secret == nullptr || open_id == nullptr ||
        app_id[0] == '\0' || app_secret[0] == '\0' || open_id[0] == '\0')
    {
        return ESP_ERR_INVALID_STATE;
    }

    Config cfg = s_cfg;
    cfg.enabled = true;
    copy_text(cfg.app_id, sizeof(cfg.app_id), app_id);
    copy_text(cfg.app_secret, sizeof(cfg.app_secret), app_secret);
    cfg.mobile[0] = '\0';
    copy_text(cfg.open_id, sizeof(cfg.open_id), open_id);
    cfg.chat_id[0] = '\0';
    Runtime runtime = {};

    if (persist_config_runtime(cfg, runtime, true) != ESP_OK)
    {
        return ESP_FAIL;
    }

    s_cfg = cfg;
    s_rt = runtime;
    ++s_generation;
    set_status_locked("binding", nullptr);

    set_registration_state_locked(RegistrationState::Authorized, "");
    notify_config_locked();
    return ESP_OK;
}

static void maybe_notify_actionable(const Config& cfg, const ApiError& error,
                                    uint32_t generation, Token* token,
                                    int* last_code, int64_t* last_ms)
{
    if (!is_actionable(error.code) || cfg.chat_id[0] == '\0' || !bound(cfg))
    {
        return;
    }
    const int64_t now = mono_ms();
    if (error.code == *last_code &&
        now - *last_ms < kActionableNotifyIntervalMs)
    {
        return;
    }
    *last_code = error.code;
    *last_ms = now;
    if (!still_current(generation))
    {
        return;
    }

    char detail[160];
    format_api_error(error, detail, sizeof(detail));
    char text[256];
    std::snprintf(text, sizeof(text),
                  "⚠️ 飞书接口错误：%s\n请检查飞书应用权限、发布状态和可用范围。",
                  detail);

    ApiError notify_error = {};
    const bool sent = token_call(
        cfg, token, &notify_error, false,
        [&](const char* token_value, ApiError* api_error) {
            return send_text_to_chat(token_value, cfg.chat_id, text,
                                     api_error);
        });
    if (!sent)
    {
        char notify_text[160];
        format_api_error(notify_error, notify_text, sizeof(notify_text));
        ESP_LOGW(kTag, "发送飞书错误提示失败: %s", notify_text);
    }
}

static EventBits_t wait_for_any_event(uint32_t ms)
{
    if (s_events != nullptr)
    {
        return xEventGroupWaitBits(
            s_events, kConfigEventBit | kWsEventBit, pdTRUE, pdFALSE,
            pdMS_TO_TICKS(ms));
    }
    vTaskDelay(pdMS_TO_TICKS(ms));
    return 0;
}

static void touch_activity(uint32_t generation)
{
    LockGuard guard;
    if (s_generation == generation)
    {
        s_status.last_check = now_sec();
    }
}

struct IncomingEvent {
    char event_type[64];
    char message_id[64];
    char chat_id[128];
    char chat_type[16];
    char sender_type[16];
    char sender_open_id[128];
    char message_type[24];
    uint64_t create_time_ms;
    char text[512];
};

static bool parse_event_payload(const uint8_t* payload, size_t length,
                                IncomingEvent* out)
{
    if (payload == nullptr || length == 0 || out == nullptr)
    {
        return false;
    }
    std::memset(out, 0, sizeof(*out));
    cJSON* root = cJSON_ParseWithLength(
        reinterpret_cast<const char*>(payload), length);
    if (root == nullptr)
    {
        return false;
    }

    const cJSON* event = cJSON_GetObjectItemCaseSensitive(root, "event");
    const char* event_type =
        json_string(cJSON_GetObjectItemCaseSensitive(root, "header"),
                    "event_type");
    bool ok = event_type != nullptr;
    if (ok)
    {
        copy_text(out->event_type, sizeof(out->event_type), event_type);
        ok = out->event_type[0] != '\0';
    }
    if (!ok ||
        std::strcmp(out->event_type, "im.message.receive_v1") != 0)
    {
        cJSON_Delete(root);
        return ok;
    }
    if (!cJSON_IsObject(event))
    {
        cJSON_Delete(root);
        return false;
    }

    const cJSON* sender = cJSON_GetObjectItemCaseSensitive(event, "sender");
    const cJSON* sender_id =
        cJSON_IsObject(sender)
            ? cJSON_GetObjectItemCaseSensitive(sender, "sender_id")
            : nullptr;
    copy_text(out->sender_type, sizeof(out->sender_type),
              json_string(sender, "sender_type"));
    copy_text(out->sender_open_id, sizeof(out->sender_open_id),
              json_string(sender_id, "open_id"));

    const cJSON* message = cJSON_GetObjectItemCaseSensitive(event, "message");
    if (!cJSON_IsObject(message))
    {
        cJSON_Delete(root);
        return false;
    }
    const char* message_id = json_string(message, "message_id");
    const char* chat_id = json_string(message, "chat_id");
    const cJSON* create_time =
        cJSON_GetObjectItemCaseSensitive(message, "create_time");
    if (message_id == nullptr || message_id[0] == '\0' ||
        chat_id == nullptr || chat_id[0] == '\0')
    {
        cJSON_Delete(root);
        return false;
    }
    copy_text(out->message_id, sizeof(out->message_id), message_id);
    copy_text(out->chat_id, sizeof(out->chat_id), chat_id);
    copy_text(out->chat_type, sizeof(out->chat_type),
              json_string(message, "chat_type"));
    copy_text(out->message_type, sizeof(out->message_type),
              json_string(message, "message_type"));
    if (cJSON_IsString(create_time) && create_time->valuestring != nullptr)
    {
        char* end = nullptr;
        const unsigned long long value =
            std::strtoull(create_time->valuestring, &end, 10);
        if (end != create_time->valuestring)
        {
            out->create_time_ms = static_cast<uint64_t>(value);
        }
    }
    else if (cJSON_IsNumber(create_time) && create_time->valuedouble > 0)
    {
        out->create_time_ms =
            static_cast<uint64_t>(create_time->valuedouble);
    }
    const char* content = json_string(message, "content");
    if (std::strcmp(out->message_type, "text") == 0 && content != nullptr)
    {
        cJSON* content_root = cJSON_Parse(content);
        copy_text(out->text, sizeof(out->text),
                  json_string(content_root, "text"));
        cJSON_Delete(content_root);
    }
    cJSON_Delete(root);
    return true;
}

static void ack_ws_event(longconn::Event* event, int code)
{
    if (event == nullptr)
    {
        return;
    }
    int64_t elapsed = mono_ms() - event->received_ms;
    if (elapsed < 0)
    {
        elapsed = 0;
    }
    if (elapsed > 0x7fffffffLL)
    {
        elapsed = 0x7fffffffLL;
    }
    if (longconn::send_ack(event->frame, code,
                           static_cast<uint32_t>(elapsed)) != ESP_OK)
    {
        ESP_LOGW(kTag, "发送长连接 ACK 失败");
    }
    longconn::release_event(event);
}

static void process_live_event(const Config& cfg, uint32_t generation,
                               Token* token, longconn::Event* event)
{
    IncomingEvent incoming = {};
    if (!parse_event_payload(event->frame->payload, event->frame->payload_len,
                             &incoming))
    {
        ESP_LOGW(kTag, "长连接事件解析失败");
        ack_ws_event(event, 500);
        return;
    }
    if (std::strcmp(incoming.event_type, "im.message.receive_v1") != 0)
    {
        ack_ws_event(event, 200);
        return;
    }
    if (std::strcmp(incoming.chat_type, "p2p") != 0 ||
        std::strcmp(incoming.chat_id, cfg.chat_id) != 0)
    {
        ack_ws_event(event, 200);
        return;
    }

    bool seen = false;
    {
        LockGuard guard;
        if (s_generation != generation)
        {
            longconn::release_event(event);
            return;
        }
        seen = has_recent(s_rt, incoming.message_id);
    }
    if (seen)
    {
        ack_ws_event(event, 200);
        return;
    }

    const bool is_text_from_bound_user =
        std::strcmp(incoming.sender_type, "user") == 0 &&
        std::strcmp(incoming.sender_open_id, cfg.open_id) == 0 &&
        std::strcmp(incoming.message_type, "text") == 0 &&
        incoming.text[0] != '\0';
    if (is_text_from_bound_user)
    {
        const Command command = parse_command(incoming.text);
        if (command.type != CommandType::Ignore)
        {
            ApiError command_error = {};
            if (!handle_command(cfg, command, generation, token,
                                &command_error) &&
                still_current(generation))
            {
                char text[160];
                format_api_error(command_error, text, sizeof(text));
                ESP_LOGW(kTag, "回复飞书指令失败: %s", text);
                set_state_if_current(generation, "connected", text);
            }
        }
    }

    {
        LockGuard guard;
        if (s_generation != generation)
        {
            longconn::release_event(event);
            return;
        }
        Runtime runtime = s_rt;
        add_recent(&runtime, incoming.message_id);
        const uint64_t message_sec = incoming.create_time_ms / 1000;
        if (message_sec > runtime.cursor_sec)
        {
            runtime.cursor_sec = message_sec;
        }
        s_rt = runtime;
        persist_runtime(s_rt);
    }
    touch_activity(generation);
    ack_ws_event(event, 200);
}

static void run_catchup(const Config& cfg, uint32_t generation, Token* token,
                        int* last_notify_code, int64_t* last_notify_ms)
{
    if (!align_cursor(generation))
    {
        return;
    }
    uint64_t start_sec = 0;
    {
        LockGuard guard;
        if (s_generation != generation)
        {
            return;
        }
        start_sec = s_rt.cursor_sec;
    }
    uint64_t end_sec = now_sec();
    if (end_sec <= start_sec)
    {
        end_sec = start_sec + 1;
    }
    uint64_t max_sec = start_sec;
    char page_token[256] = {};

    for (int page = 0; page < kMaxFeishuPages; ++page)
    {
        Message messages[3] = {};
        size_t count = 0;
        bool has_more = false;
        char next_token[256] = {};
        ApiError list_error = {};
        const bool listed = token_call(
            cfg, token, &list_error, true,
            [&](const char* token_value, ApiError* api_error) {
                return list_messages(
                    token_value, cfg.chat_id, start_sec, end_sec,
                    page_token[0] != '\0' ? page_token : nullptr, messages, 3,
                    &count, &has_more, next_token, api_error);
            });
        if (!listed)
        {
            if (!still_current(generation))
            {
                return;
            }
            char text[160];
            format_api_error(list_error, text, sizeof(text));
            ESP_LOGW(kTag, "补拉历史指令失败: %s", text);
            set_state_if_current(generation, "connected", text);
            maybe_notify_actionable(cfg, list_error, generation, token,
                                    last_notify_code, last_notify_ms);
            return;
        }
        if (!still_current(generation))
        {
            return;
        }

        Runtime runtime;
        {
            LockGuard guard;
            runtime = s_rt;
        }
        bool dirty = false;
        for (size_t i = 0; i < count; ++i)
        {
            const Message& message = messages[i];
            const uint64_t message_sec = message.create_time_ms / 1000;
            if (message_sec < start_sec || message_sec > end_sec ||
                message.message_id[0] == '\0')
            {
                continue;
            }
            if (message_sec > max_sec)
            {
                max_sec = message_sec;
            }
            if (has_recent(runtime, message.message_id))
            {
                continue;
            }
            add_recent(&runtime, message.message_id);
            dirty = true;
            if (message.deleted ||
                std::strcmp(message.msg_type, "text") != 0 ||
                std::strcmp(message.sender_type, "user") != 0 ||
                std::strcmp(message.sender_id_type, "open_id") != 0 ||
                std::strcmp(message.sender_id, cfg.open_id) != 0 ||
                message.text[0] == '\0')
            {
                continue;
            }
            if (!still_current(generation))
            {
                return;
            }
            const Command command = parse_command(message.text);
            if (command.type == CommandType::Ignore)
            {
                continue;
            }
            ApiError command_error = {};
            if (!handle_command(cfg, command, generation, token,
                                &command_error) &&
                still_current(generation))
            {
                char text[160];
                format_api_error(command_error, text, sizeof(text));
                ESP_LOGW(kTag, "回复历史指令失败: %s", text);
            }
        }
        if (max_sec > runtime.cursor_sec)
        {
            runtime.cursor_sec = max_sec;
            dirty = true;
        }
        if (dirty && !commit_runtime(generation, runtime))
        {
            return;
        }
        if (!has_more || next_token[0] == '\0')
        {
            break;
        }
        copy_text(page_token, sizeof(page_token), next_token);
    }
    touch_activity(generation);
}

static void feishu_task(void*)
{
    Token token = {};
    bool sntp_started = false;
    uint32_t seen_generation = 0;
    int failures = 0;
    int last_notify_code = 0;
    int64_t last_notify_ms = 0;
    WsClientConfig ws_config = {};
    bool ws_was_connected = false;
    bool ws_fatal = false;
    int reconnect_attempts = 0;
    int64_t next_connect_ms = 0;
    int64_t next_ping_ms = 0;
    int64_t last_pong_seen = 0;
    int64_t connect_deadline_ms = 0;

    auto stop_session = [&]() {
        if (longconn::active())
        {
            longconn::stop();
        }
        ws_was_connected = false;
        next_ping_ms = 0;
        last_pong_seen = 0;
        connect_deadline_ms = 0;
    };
    auto reset_backoff = [&]() {
        reconnect_attempts = 0;
        next_connect_ms = 0;
    };
    auto schedule_reconnect = [&](const WsClientConfig& config) -> bool {
        if (config.reconnect_count >= 0 &&
            reconnect_attempts >= config.reconnect_count)
        {
            return false;
        }
        int delay_ms = 0;
        if (reconnect_attempts == 0)
        {
            const int nonce_ms = config.reconnect_nonce_sec * 1000;
            delay_ms =
                nonce_ms > 0
                    ? static_cast<int>(
                          esp_random() %
                          (static_cast<uint32_t>(nonce_ms) + 1))
                    : 0;
        }
        else
        {
            delay_ms = config.reconnect_interval_sec * 1000;
        }
        ++reconnect_attempts;
        next_connect_ms = mono_ms() + delay_ms;
        return true;
    };
    auto ws_fail = [&](uint32_t generation, const char* reason) {
        ws_config = longconn::config();
        stop_session();
        if (schedule_reconnect(ws_config))
        {
            set_state_if_current(generation, "connecting", reason);
        }
        else
        {
            set_state_if_current(generation, "error",
                                 "飞书长连接重连次数已用尽");
            ws_fatal = true;
        }
    };

    for (;;)
    {
        Config cfg;
        uint32_t generation;
        RegistrationState registration_state;
        {
            LockGuard guard;
            cfg = s_cfg;
            generation = s_generation;
            registration_state = s_registration_state;
        }
        if (seen_generation != generation)
        {
            stop_session();
            token.value[0] = '\0';
            seen_generation = generation;
            failures = 0;
            ws_config = {};
            ws_fatal = false;
            reconnect_attempts = 0;
            next_connect_ms = 0;
        }

        bool registration_active =
            registration_state == RegistrationState::Starting ||
            registration_state == RegistrationState::Waiting;
        if (registration_active && cfg.app_id[0] != '\0')
        {
            LockGuard guard;
            set_registration_state_locked(RegistrationState::Idle, "");
            registration_active = false;
        }

        if (registration_active)
        {
            stop_session();
            reset_backoff();
            if (!wifi::is_connected())
            {
                wait_for_event(1000);
                continue;
            }
            if (!ensure_sntp_started(&sntp_started) || !time_valid())
            {
                wait_for_event(1000);
                continue;
            }

            if (registration_state == RegistrationState::Starting)
            {
                RegistrationStart start = {};
                ApiError registration_error = {};
                if (registration_begin(&start, &registration_error) != ESP_OK)
                {
                    char text[160];
                    format_api_error(registration_error, text, sizeof(text));
                    {
                        LockGuard guard;
                        if (s_generation == generation &&
                            s_registration_state ==
                                RegistrationState::Starting)
                        {
                            set_registration_state_locked(
                                RegistrationState::Error, text);
                        }
                    }
                    ESP_LOGW(kTag, "飞书二维码生成失败: %s", text);
                    wait_for_event(1000);
                    continue;
                }

                uint32_t interval = start.interval > 0 ? start.interval : 5;
                if (interval > 60)
                {
                    interval = 60;
                }
                bool accepted = false;
                {
                    LockGuard guard;
                    if (s_generation == generation &&
                        s_registration_state == RegistrationState::Starting)
                    {
                        if (s_cfg.app_id[0] == '\0')
                        {
                            s_registration_state =
                                RegistrationState::Waiting;
                            copy_text(s_registration_device_code,
                                      sizeof(s_registration_device_code),
                                      start.device_code);
                            copy_text(s_registration_url,
                                      sizeof(s_registration_url),
                                      start.verification_uri_complete);
                            copy_text(s_registration_user_code,
                                      sizeof(s_registration_user_code),
                                      start.user_code);
                            s_registration_interval = interval;
                            s_registration_poll_at_ms =
                                mono_ms() +
                                static_cast<int64_t>(interval) * 1000;
                            s_registration_expires_at_ms =
                                mono_ms() +
                                static_cast<int64_t>(start.expires_in) * 1000;
                            s_registration_error[0] = '\0';
                            accepted = true;
                        }
                        else
                        {
                            set_registration_state_locked(
                                RegistrationState::Idle, "");
                        }
                    }
                }
                if (accepted)
                {
                    ESP_LOGI(kTag, "飞书二维码已生成");
                }
                wait_for_event(500);
                continue;
            }

            char device_code[kRegistrationDeviceCodeCap] = {};
            RegistrationState current_state;
            int64_t poll_at_ms;
            int64_t expires_at_ms;
            uint32_t interval;
            {
                LockGuard guard;
                current_state = s_registration_state;
                poll_at_ms = s_registration_poll_at_ms;
                expires_at_ms = s_registration_expires_at_ms;
                interval = s_registration_interval;
                copy_text(device_code, sizeof(device_code),
                          s_registration_device_code);
            }
            if (current_state != RegistrationState::Waiting)
            {
                wait_for_event(500);
                continue;
            }

            const int64_t now = mono_ms();
            if (now >= expires_at_ms)
            {
                {
                    LockGuard guard;
                    if (s_generation == generation &&
                        s_registration_state == RegistrationState::Waiting)
                    {
                        set_registration_state_locked(RegistrationState::Expired,
                                                      "二维码已过期，请重新生成");
                        ESP_LOGI(kTag, "飞书二维码已过期");
                    }
                }
                wait_for_event(1000);
                continue;
            }
            if (now < poll_at_ms)
            {
                wait_for_event(1000);
                continue;
            }

            RegistrationPoll poll = {};
            ApiError poll_error = {};
            if (registration_poll(device_code, &poll, &poll_error) != ESP_OK)
            {
                char text[160];
                format_api_error(poll_error, text, sizeof(text));
                {
                    LockGuard guard;
                    if (s_generation == generation &&
                        s_registration_state == RegistrationState::Waiting)
                    {
                        copy_text(s_registration_error,
                                  sizeof(s_registration_error), text);
                        s_registration_poll_at_ms =
                            mono_ms() + static_cast<int64_t>(interval) * 1000;
                    }
                }
                ESP_LOGW(kTag, "飞书二维码状态查询失败: %s", text);
                wait_for_event(1000);
                continue;
            }

            if (poll.status == RegistrationPollStatus::Authorized)
            {
                if (!still_current(generation))
                {
                    wait_for_event(500);
                    continue;
                }
                const esp_err_t applied = apply_registration_credentials(
                    generation, poll.app_id, poll.app_secret, poll.open_id);
                if (applied == ESP_OK)
                {
                    ESP_LOGI(kTag, "飞书机器人创建成功，开始绑定");
                    failures = 0;
                }
                else if (applied != ESP_ERR_INVALID_STATE)
                {
                    if (still_current(generation))
                    {
                        LockGuard guard;
                        if (s_generation == generation &&
                            s_registration_state ==
                                RegistrationState::Waiting)
                        {
                            set_registration_state_locked(
                                RegistrationState::Error, "保存飞书凭据失败");
                        }
                    }
                }
                wait_for_event(500);
                continue;
            }

            {
                LockGuard guard;
                if (s_generation == generation &&
                    s_registration_state == RegistrationState::Waiting)
                {
                    if (poll.status == RegistrationPollStatus::Pending)
                    {
                        s_registration_error[0] = '\0';
                        s_registration_poll_at_ms =
                            mono_ms() + static_cast<int64_t>(interval) * 1000;
                    }
                    else if (poll.status == RegistrationPollStatus::SlowDown)
                    {
                        uint32_t slower =
                            interval + 5 > 60 ? 60 : interval + 5;
                        s_registration_interval = slower;
                        s_registration_error[0] = '\0';
                        s_registration_poll_at_ms =
                            mono_ms() + static_cast<int64_t>(slower) * 1000;
                    }
                    else
                    {
                        set_registration_state_locked(
                            poll.status == RegistrationPollStatus::Expired
                                ? RegistrationState::Expired
                                : RegistrationState::Error,
                            poll.error[0] != '\0' ? poll.error
                                                   : "飞书授权失败");
                        ESP_LOGW(kTag, "飞书授权结束: %s",
                                 s_registration_error);
                    }
                }
            }
            wait_for_event(500);
            continue;
        }

        const char* wait_state = nullptr;
        if (!cfg.enabled)
        {
            wait_state = "disabled";
        }
        else if (!configured(cfg))
        {
            wait_state = "incomplete";
        }
        else if (!wifi::is_connected())
        {
            wait_state = "waiting_wifi";
        }
        else if (!ensure_sntp_started(&sntp_started) || !time_valid())
        {
            wait_state = "waiting_time";
        }
        if (wait_state != nullptr)
        {
            stop_session();
            reset_backoff();
            set_state_if_current(generation, wait_state, nullptr);
            wait_for_event(1000);
            continue;
        }

        if (!bound(cfg))
        {
            stop_session();
            reset_backoff();
            set_state_if_current(generation, "binding", nullptr);
            char open_id[kOpenIdCap] = {};
            char chat_id[kChatIdCap] = {};
            copy_text(open_id, sizeof(open_id), cfg.open_id);
            ApiError api_error = {};
            bool ok = true;
            if (open_id[0] == '\0')
            {
                ok = token_call(
                    cfg, &token, &api_error, false,
                    [&](const char* token_value, ApiError* call_error) {
                        return resolve_open_id(token_value, cfg.mobile, open_id,
                                               call_error);
                    });
            }
            if (ok)
            {
                ok = token_call(
                    cfg, &token, &api_error, false,
                    [&](const char* token_value, ApiError* call_error) {
                        return send_text_to_open_id(
                            token_value, open_id, kWelcome, chat_id,
                            call_error);
                    });
            }
            if (!ok)
            {
                if (!still_current(generation))
                {
                    continue;
                }
                char text[160];
                format_api_error(api_error, text, sizeof(text));
                ESP_LOGW(kTag, "飞书绑定失败: %s", text);
                set_state_if_current(generation, "error", text);
                ++failures;
                wait_for_event(backoff_ms(failures));
                continue;
            }
            if (!still_current(generation))
            {
                continue;
            }
            if (!commit_binding(generation, open_id, chat_id))
            {
                if (still_current(generation))
                {
                    ESP_LOGW(kTag, "保存飞书绑定失败");
                    set_state_if_current(generation, "error",
                                         "保存飞书绑定失败");
                    ++failures;
                    wait_for_event(backoff_ms(failures));
                }
                continue;
            }
            ESP_LOGI(kTag, "飞书绑定成功");
            failures = 0;
            continue;
        }

        if (ws_fatal)
        {
            wait_for_any_event(1000);
            continue;
        }

        if (longconn::active())
        {
            if (!longconn::is_connected())
            {
                char ws_error[160] = {};
                longconn::get_last_error(ws_error, sizeof(ws_error));
                if (ws_was_connected || ws_error[0] != '\0' ||
                    (connect_deadline_ms > 0 &&
                     mono_ms() >= connect_deadline_ms))
                {
                    if (ws_error[0] == '\0')
                    {
                        if (connect_deadline_ms > 0 &&
                            mono_ms() >= connect_deadline_ms)
                        {
                            copy_text(ws_error, sizeof(ws_error),
                                      "长连接建立超时");
                        }
                        else
                        {
                            copy_text(ws_error, sizeof(ws_error),
                                      "长连接已断开");
                        }
                    }
                    ESP_LOGW(kTag, "飞书长连接中断: %s", ws_error);
                    ws_fail(generation, ws_error);
                    wait_for_any_event(50);
                    continue;
                }
                wait_for_any_event(1000);
                continue;
            }

            const int64_t now = mono_ms();
            ws_config = longconn::config();
            if (!ws_was_connected)
            {
                ws_was_connected = true;
                reconnect_attempts = 0;
                next_connect_ms = 0;
                ws_fatal = false;
                connect_deadline_ms = 0;
                last_pong_seen = longconn::last_pong_mono_ms();
                next_ping_ms =
                    now +
                    static_cast<int64_t>(ws_config.ping_interval_sec) * 1000;
                set_state_if_current(generation, "connected", nullptr);
                touch_activity(generation);
                ESP_LOGI(kTag, "飞书长连接已连接");
                // Catch up on commands sent while disconnected. Live events
                // arriving during this bounded operation stay queued.
                run_catchup(cfg, generation, &token, &last_notify_code,
                            &last_notify_ms);
                if (!still_current(generation))
                {
                    continue;
                }
            }

            const int64_t pong_at = longconn::last_pong_mono_ms();
            if (pong_at > 0 && pong_at != last_pong_seen)
            {
                last_pong_seen = pong_at;
                touch_activity(generation);
            }
            const int64_t pong_deadline =
                (pong_at > 0 ? pong_at : now) +
                static_cast<int64_t>(ws_config.ping_interval_sec) * 2 * 1000;
            if (now >= pong_deadline)
            {
                ESP_LOGW(kTag, "飞书长连接心跳超时");
                ws_fail(generation, "长连接心跳超时");
                wait_for_any_event(50);
                continue;
            }
            if (next_ping_ms == 0)
            {
                next_ping_ms =
                    now +
                    static_cast<int64_t>(ws_config.ping_interval_sec) * 1000;
            }
            if (now >= next_ping_ms)
            {
                if (longconn::send_ping() != ESP_OK)
                {
                    ESP_LOGW(kTag, "发送长连接心跳失败");
                    ws_fail(generation, "发送长连接心跳失败");
                    wait_for_any_event(50);
                    continue;
                }
                next_ping_ms =
                    now +
                    static_cast<int64_t>(ws_config.ping_interval_sec) * 1000;
            }

            longconn::Event event = {};
            while (longconn::take_event(&event))
            {
                process_live_event(cfg, generation, &token, &event);
                if (!still_current(generation))
                {
                    break;
                }
            }
            if (!still_current(generation))
            {
                continue;
            }

            int64_t due = now + 1000;
            if (next_ping_ms < due)
            {
                due = next_ping_ms;
            }
            if (pong_deadline < due)
            {
                due = pong_deadline;
            }
            int64_t wait_ms = due - mono_ms();
            if (wait_ms < 1)
            {
                wait_ms = 1;
            }
            if (wait_ms > 1000)
            {
                wait_ms = 1000;
            }
            wait_for_any_event(static_cast<uint32_t>(wait_ms));
            continue;
        }

        int64_t now = mono_ms();
        if (next_connect_ms > now)
        {
            int64_t wait_ms = next_connect_ms - now;
            if (wait_ms > 1000)
            {
                wait_ms = 1000;
            }
            if (wait_ms < 1)
            {
                wait_ms = 1;
            }
            wait_for_any_event(static_cast<uint32_t>(wait_ms));
            continue;
        }

        WsEndpoint endpoint = {};
        ApiError endpoint_error = {};
        if (fetch_ws_endpoint(cfg.app_id, cfg.app_secret, &endpoint,
                              &endpoint_error) != ESP_OK)
        {
            if (!still_current(generation))
            {
                continue;
            }
            char text[160];
            format_api_error(endpoint_error, text, sizeof(text));
            ESP_LOGW(kTag, "获取飞书长连接端点失败: %s", text);
            if (endpoint_error.code == 514 || endpoint_error.code == 403)
            {
                set_state_if_current(generation, "error", text);
                ws_fatal = true;
                wait_for_any_event(1000);
                continue;
            }
            ws_fail(generation, text);
            wait_for_any_event(50);
            continue;
        }
        if (!still_current(generation))
        {
            continue;
        }
        ws_config = endpoint.config;
        set_state_if_current(generation, "connecting", nullptr);
        const esp_err_t start_err =
            longconn::start(endpoint.url, endpoint.service_id, ws_config,
                            s_events, kWsEventBit);
        if (start_err != ESP_OK)
        {
            ESP_LOGW(kTag, "启动飞书长连接失败: %s",
                     esp_err_to_name(start_err));
            ws_fail(generation, "启动飞书长连接失败");
            wait_for_any_event(50);
            continue;
        }
        ws_was_connected = false;
        last_pong_seen = 0;
        next_ping_ms = 0;
        connect_deadline_ms = mono_ms() + 30000;
        wait_for_any_event(1000);
        continue;
    }
}

}  // namespace

esp_err_t init()
{
    if (s_mutex != nullptr)
    {
        return ESP_OK;
    }
#if CONFIG_XCORE_FEISHU_PROTOCOL_SELFTEST
    if (!pbbp2::self_test())
    {
        ESP_LOGE(kTag, "pbbp2 协议自检失败");
    }
#endif
    s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }
    s_events = xEventGroupCreate();
    if (s_events == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }

    Config cfg = {};
    Runtime runtime = {};
    if (!load_config(&cfg))
    {
        ESP_LOGI(kTag, "没有已保存的飞书配置");
    }
    if (!load_runtime(&runtime))
    {
        ESP_LOGI(kTag, "没有已保存的飞书游标");
    }

    LockGuard guard;
    s_cfg = cfg;
    s_rt = runtime;
    s_status = {};
    set_status_locked(state_for_config(cfg), nullptr);
    s_generation = 1;
    s_registration_state = RegistrationState::Idle;
    clear_registration_session_locked();
    s_registration_error[0] = '\0';
    s_registration_interval = 5;
    return ESP_OK;
}

esp_err_t start()
{
    if (s_started)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_mutex == nullptr || s_events == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (xTaskCreate(feishu_task, "feishu", kTaskStack, nullptr, kTaskPriority,
                    nullptr) != pdPASS)
    {
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    return ESP_OK;
}

Status status()
{
    Status result = {};
    LockGuard guard;
    result.enabled = s_cfg.enabled;
    result.configured = configured(s_cfg);
    result.bound = bound(s_cfg);
    result.has_secret = s_cfg.app_secret[0] != '\0';
    copy_text(result.state, sizeof(result.state), s_status.state);
    copy_text(result.last_error, sizeof(result.last_error),
              s_status.last_error);
    result.last_error_sec = s_status.last_error_sec;
    copy_text(result.app_id, sizeof(result.app_id), s_cfg.app_id);
    copy_text(result.mobile, sizeof(result.mobile), s_cfg.mobile);
    result.last_check = s_status.last_check;
    result.last_wake = s_status.last_wake;
    return result;
}

RegistrationInfo registration_info()
{
    RegistrationInfo result = {};
    LockGuard guard;
    copy_text(result.state, sizeof(result.state),
              registration_state_name(s_registration_state));
    copy_text(result.url, sizeof(result.url), s_registration_url);
    copy_text(result.user_code, sizeof(result.user_code),
              s_registration_user_code);
    copy_text(result.error, sizeof(result.error), s_registration_error);
    result.interval = static_cast<int>(s_registration_interval);
    if (s_registration_state == RegistrationState::Waiting)
    {
        const int64_t now = mono_ms();
        if (s_registration_expires_at_ms > now)
        {
            result.expires_in = static_cast<int>(
                (s_registration_expires_at_ms - now + 999) / 1000);
        }
    }
    return result;
}

esp_err_t request_registration_start()
{
    LockGuard guard;
    if (s_cfg.app_id[0] != '\0')
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_registration_state == RegistrationState::Starting ||
        s_registration_state == RegistrationState::Waiting)
    {
        return ESP_OK;
    }

    start_registration_locked();
    notify_config_locked();
    return ESP_OK;
}

esp_err_t request_registration_rebind()
{
    LockGuard guard;
    const Config cleared_cfg = {};
    const Runtime cleared_rt = {};

    const esp_err_t err = persist_config_runtime(cleared_cfg, cleared_rt, true);
    if (err != ESP_OK)
    {
        return err;
    }

    s_cfg = cleared_cfg;
    s_rt = cleared_rt;
    ++s_generation;
    s_status = {};
    set_status_locked("disabled", nullptr);

    start_registration_locked();
    s_registration_interval = 5;
    notify_config_locked();
    return ESP_OK;
}

esp_err_t save_config(bool enabled, const char* app_id,
                      const char* app_secret_or_empty, const char* mobile)
{
    char new_app_id[kAppIdCap] = {};
    char new_secret_input[kSecretCap] = {};
    char new_mobile[kMobileCap] = {};
    if (!trim_copy(app_id, new_app_id, sizeof(new_app_id)) ||
        !trim_copy(app_secret_or_empty, new_secret_input,
                   sizeof(new_secret_input)) ||
        !trim_copy(mobile, new_mobile, sizeof(new_mobile)))
    {
        return ESP_ERR_INVALID_ARG;
    }
    const bool secret_given = new_secret_input[0] != '\0';

    LockGuard guard;
    const Config old_cfg = s_cfg;
    const Runtime old_rt = s_rt;

    Config new_cfg = old_cfg;
    new_cfg.enabled = enabled;
    copy_text(new_cfg.app_id, sizeof(new_cfg.app_id), new_app_id);
    copy_text(new_cfg.mobile, sizeof(new_cfg.mobile), new_mobile);
    if (secret_given)
    {
        copy_text(new_cfg.app_secret, sizeof(new_cfg.app_secret),
                  new_secret_input);
    }

    if (std::strcmp(new_cfg.app_id, old_cfg.app_id) != 0 && !secret_given)
    {
        return ESP_ERR_INVALID_STATE;
    }

    const bool credentials_changed =
        std::strcmp(new_cfg.app_id, old_cfg.app_id) != 0 ||
        std::strcmp(new_cfg.app_secret, old_cfg.app_secret) != 0 ||
        std::strcmp(new_cfg.mobile, old_cfg.mobile) != 0;
    const bool enabled_changed = new_cfg.enabled != old_cfg.enabled;
    if (!credentials_changed && !enabled_changed)
    {
        return ESP_OK;
    }

    Runtime new_rt = old_rt;
    if (credentials_changed)
    {
        new_cfg.open_id[0] = '\0';
        new_cfg.chat_id[0] = '\0';
        new_rt = {};
    }
    if (new_cfg.enabled && !configured(new_cfg))
    {
        return ESP_ERR_INVALID_ARG;
    }

    const esp_err_t err =
        persist_config_runtime(new_cfg, new_rt, credentials_changed);
    if (err != ESP_OK)
    {
        return err;
    }

    s_cfg = new_cfg;
    if (credentials_changed)
    {
        s_rt = new_rt;
    }
    ++s_generation;
    set_status_locked(state_for_config(new_cfg), nullptr);
    notify_config_locked();
    return ESP_OK;
}

esp_err_t request_reconnect()
{
    LockGuard guard;
    if (!configured(s_cfg))
    {
        return ESP_ERR_INVALID_STATE;
    }

    Config new_cfg = s_cfg;
    new_cfg.chat_id[0] = '\0';
    Runtime new_rt = {};

    const esp_err_t err = persist_config_runtime(new_cfg, new_rt, true);
    if (err != ESP_OK)
    {
        return err;
    }

    s_cfg = new_cfg;
    s_rt = new_rt;
    ++s_generation;
    set_status_locked(s_cfg.enabled ? "binding" : "disabled", nullptr);
    notify_config_locked();
    return ESP_OK;
}

}  // namespace feishu
}  // namespace xcore
