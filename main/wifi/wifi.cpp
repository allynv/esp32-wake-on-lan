#include "wifi/wifi.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wifi_ap_get_sta_list.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "sdkconfig.h"

namespace xcore {
namespace wifi {
namespace {

constexpr const char* kTag = "wifi";
constexpr size_t kMaxSsid = 32;
constexpr size_t kMaxPass = 64;
constexpr int kConnectMs = 20000;
constexpr int kDownWaitMs = 1000;
constexpr uint16_t kScanMax = 20;
constexpr uint32_t kGotIpBit = 1u << 0;
constexpr uint32_t kFailedBit = 1u << 1;

static EventGroupHandle_t s_bits;
static esp_netif_t* s_sta_netif;
static esp_netif_t* s_ap_netif;
static portMUX_TYPE s_info_lock = portMUX_INITIALIZER_UNLOCKED;
static NetInfo s_info = {};
static std::atomic<bool> s_connected{false};
static std::atomic<bool> s_started{false};
static std::atomic<bool> s_has_credentials{false};
static std::atomic<bool> s_trial{false};
static std::atomic<bool> s_setup_ap{false};

static void set_info_connected(bool connected)
{
    taskENTER_CRITICAL(&s_info_lock);
    s_info.connected = connected;
    taskEXIT_CRITICAL(&s_info_lock);
    s_connected.store(connected);
}

static void set_info_ssid(const uint8_t* ssid)
{
    char value[kMaxSsid + 1] = {};
    if (ssid != nullptr)
    {
        size_t length = 0;
        while (length < kMaxSsid && ssid[length] != 0)
        {
            ++length;
        }
        std::memcpy(value, ssid, length);
        value[length] = '\0';
    }
    taskENTER_CRITICAL(&s_info_lock);
    std::memcpy(s_info.ssid, value, sizeof(s_info.ssid));
    taskEXIT_CRITICAL(&s_info_lock);
}

static esp_err_t validate_setup_ap_config()
{
    const char* ssid = CONFIG_XCORE_WIFI_AP_SSID;
    const char* pass = CONFIG_XCORE_WIFI_AP_PASSWORD;
    const size_t ssid_len = std::strlen(ssid);
    const size_t pass_len = std::strlen(pass);

    if (ssid_len == 0 || ssid_len > kMaxSsid)
    {
        ESP_LOGE(kTag, "设置热点 SSID 必须为 1-32 字节");
        return ESP_ERR_INVALID_ARG;
    }
    if (pass_len < 8 || pass_len > kMaxPass - 1)
    {
        ESP_LOGE(kTag, "设置热点口令必须为 8-63 个可打印 ASCII 字符");
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < pass_len; ++i)
    {
        const unsigned char c = static_cast<unsigned char>(pass[i]);
        if (c < 0x20 || c > 0x7e)
        {
            ESP_LOGE(kTag, "设置热点口令包含不可打印字符");
            return ESP_ERR_INVALID_ARG;
        }
    }
    if (std::strcmp(pass, "sep32.1216") == 0)
    {
        ESP_LOGE(kTag, "禁止使用仓库旧的默认设置热点口令");
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static esp_err_t configure_ap(uint8_t channel)
{
    const esp_err_t err = validate_setup_ap_config();
    if (err != ESP_OK)
    {
        return err;
    }
    wifi_config_t cfg = {};
    const char* ssid = CONFIG_XCORE_WIFI_AP_SSID;
    const char* pass = CONFIG_XCORE_WIFI_AP_PASSWORD;
    const size_t ssid_len = std::strlen(ssid);
    const size_t pass_len = std::strlen(pass);
    std::memcpy(cfg.ap.ssid, ssid, ssid_len);
    cfg.ap.ssid_len = static_cast<uint8_t>(ssid_len);
    cfg.ap.channel = channel;
    cfg.ap.max_connection = 1;
    cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    std::memcpy(cfg.ap.password, pass, pass_len);
    return esp_wifi_set_config(WIFI_IF_AP, &cfg);
}

static void on_disconnected(void*, esp_event_base_t, int32_t, void*)
{
    set_info_connected(false);
    if (s_bits != nullptr)
    {
        xEventGroupSetBits(s_bits, kFailedBit);
    }

    if (s_trial.load())
    {
        return;
    }
    if (s_has_credentials.load())
    {
        esp_wifi_connect();
    }
}

static void on_got_ip(void*, esp_event_base_t, int32_t, void* data)
{
    const auto* event = static_cast<ip_event_got_ip_t*>(data);
    taskENTER_CRITICAL(&s_info_lock);
    s_info.ip = event->ip_info.ip.addr;
    s_info.netmask = event->ip_info.netmask.addr;
    s_info.gateway = event->ip_info.gw.addr;
    s_info.connected = true;
    taskEXIT_CRITICAL(&s_info_lock);
    s_connected.store(true);
    if (s_bits != nullptr)
    {
        xEventGroupSetBits(s_bits, kGotIpBit);
    }
    ESP_LOGI(kTag, "STA 已连接，IP: " IPSTR,
             IP2STR(&event->ip_info.ip));
}

}  // namespace

esp_err_t start()
{
    if (s_started.load())
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        return err;
    }

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (s_sta_netif == nullptr || s_ap_netif == nullptr)
    {
        return ESP_FAIL;
    }

    esp_netif_dhcps_stop(s_ap_netif);
    esp_netif_ip_info_t ap_ip = {};
    ap_ip.ip.addr = ESP_IP4TOADDR(192, 168, 2, 1);
    ap_ip.gw = ap_ip.ip;
    ap_ip.netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0);
    err = esp_netif_set_ip_info(s_ap_netif, &ap_ip);
    if (err != ESP_OK)
    {
        return err;
    }
    err = esp_netif_dhcps_start(s_ap_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED)
    {
        return err;
    }
    esp_netif_set_hostname(s_sta_netif, CONFIG_XCORE_WIFI_AP_SSID);

    s_bits = xEventGroupCreate();
    if (s_bits == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init);
    if (err != ESP_OK)
    {
        return err;
    }
    err = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                     on_disconnected, nullptr);
    if (err != ESP_OK)
    {
        return err;
    }
    err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                     on_got_ip, nullptr);
    if (err != ESP_OK)
    {
        return err;
    }
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK)
    {
        return err;
    }
    err = esp_wifi_start();
    if (err != ESP_OK)
    {
        return err;
    }
    esp_wifi_set_max_tx_power(CONFIG_XCORE_WIFI_TX_POWER_DBM * 4);
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);

    wifi_config_t cfg = {};
    const bool saved = esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK &&
                       cfg.sta.ssid[0] != 0;
    s_has_credentials.store(saved);
    set_info_ssid(saved ? cfg.sta.ssid : nullptr);
    s_started.store(true);

    if (saved)
    {
        err = esp_wifi_connect();
        if (err != ESP_OK)
        {
            ESP_LOGW(kTag, "启动时连接 WiFi 失败: %s", esp_err_to_name(err));
        }
    }
    return ESP_OK;
}

bool has_credentials()
{
    return s_started.load() && s_has_credentials.load();
}

bool is_connected()
{
    return s_connected.load();
}

NetInfo netinfo()
{
    NetInfo info = {};
    taskENTER_CRITICAL(&s_info_lock);
    info = s_info;
    taskEXIT_CRITICAL(&s_info_lock);
    if (info.connected)
    {
        wifi_ap_record_t ap = {};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
        {
            info.rssi = ap.rssi;
            info.channel = ap.primary;
        }
    }
    return info;
}

size_t setup_ap_client_count()
{
    if (!s_setup_ap.load())
    {
        return 0;
    }
    wifi_sta_list_t list = {};
    if (esp_wifi_ap_get_sta_list(&list) != ESP_OK)
    {
        return 0;
    }
    return list.num;
}

bool setup_ap_client_has_ip(uint32_t peer_ip_host_order)
{
    if (!s_setup_ap.load())
    {
        return false;
    }
    wifi_sta_list_t stations = {};
    if (esp_wifi_ap_get_sta_list(&stations) != ESP_OK)
    {
        return false;
    }
    wifi_sta_mac_ip_list_t with_ip = {};
    if (esp_wifi_ap_get_sta_list_with_ip(&stations, &with_ip) != ESP_OK)
    {
        return false;
    }
    const int count =
        std::min(with_ip.num,
                 static_cast<int>(sizeof(with_ip.sta) /
                                  sizeof(with_ip.sta[0])));
    for (int i = 0; i < count; ++i)
    {
        if (ntohl(with_ip.sta[i].ip.addr) == peer_ip_host_order)
        {
            return true;
        }
    }
    return false;
}

esp_err_t scan(wifi_ap_record_t* out, size_t max, size_t* count)
{
    if (out == nullptr || count == nullptr || !s_started.load())
    {
        return ESP_ERR_INVALID_ARG;
    }
    *count = 0;
    if (max == 0)
    {
        return ESP_OK;
    }
    const uint16_t limit =
        static_cast<uint16_t>(std::min(max, static_cast<size_t>(kScanMax)));

    wifi_scan_config_t cfg = {};
    cfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    cfg.scan_time.active.min = 120;
    cfg.scan_time.active.max = 150;
    cfg.max_scan_ap_num = limit;

    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 3; ++i)
    {
        err = esp_wifi_scan_start(&cfg, true);
        if (err == ESP_OK)
        {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (err != ESP_OK)
    {
        ESP_LOGW(kTag, "扫描失败: %s", esp_err_to_name(err));
        esp_wifi_clear_ap_list();
        return err;
    }

    uint16_t n = 0;
    err = esp_wifi_scan_get_ap_num(&n);
    if (err != ESP_OK || n == 0)
    {
        esp_wifi_clear_ap_list();
        return err == ESP_OK ? ESP_OK : err;
    }
    if (n > limit)
    {
        n = limit;
    }
    err = esp_wifi_scan_get_ap_records(&n, out);
    if (err != ESP_OK)
    {
        esp_wifi_clear_ap_list();
        return err;
    }
    std::sort(out, out + n, [](const wifi_ap_record_t& a,
                               const wifi_ap_record_t& b) {
        return a.rssi > b.rssi;
    });
    *count = n;
    return ESP_OK;
}

esp_err_t provision(const char* ssid, const char* password)
{
    if (!s_started.load() || ssid == nullptr || password == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t ssid_len = std::strlen(ssid);
    const size_t pass_len = std::strlen(password);
    if (ssid_len == 0 || ssid_len > kMaxSsid || pass_len > kMaxPass)
    {
        return ESP_ERR_INVALID_ARG;
    }

    wifi_config_t old_cfg = {};
    const bool had_old = esp_wifi_get_config(WIFI_IF_STA, &old_cfg) == ESP_OK &&
                         old_cfg.sta.ssid[0] != 0;

    wifi_config_t cfg = {};
    std::memcpy(cfg.sta.ssid, ssid, ssid_len);
    std::memcpy(cfg.sta.password, password, pass_len);
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    cfg.sta.threshold.rssi = -127;
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    cfg.sta.pmf_cfg.capable = true;

    s_trial.store(true);
    // A previous STA connection (or an auto-reconnect attempt) may still be
    // active while the setup AP is open. Cancel it before applying the next
    // credentials, otherwise its disconnect event would be mistaken for the
    // new connection failing. The event handler is suppressed by s_trial.
    esp_wifi_disconnect();
    xEventGroupWaitBits(s_bits, kFailedBit, pdFALSE, pdFALSE,
                        pdMS_TO_TICKS(kDownWaitMs));
    xEventGroupClearBits(s_bits, kGotIpBit | kFailedBit);
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK)
    {
        wifi_config_t restore = {};
        if (had_old)
        {
            restore = old_cfg;
        }
        const esp_err_t restore_err = esp_wifi_set_config(WIFI_IF_STA, &restore);
        if (restore_err != ESP_OK)
        {
            ESP_LOGW(kTag, "恢复原 WiFi 配置失败: %s",
                     esp_err_to_name(restore_err));
        }
        s_has_credentials.store(had_old);
        s_trial.store(false);
        if (had_old)
        {
            esp_wifi_connect();
        }
        return err;
    }

    err = esp_wifi_connect();
    EventBits_t bits = 0;
    if (err == ESP_OK)
    {
        bits = xEventGroupWaitBits(s_bits, kGotIpBit | kFailedBit, pdFALSE,
                                   pdFALSE, pdMS_TO_TICKS(kConnectMs));
    }
    if ((bits & kGotIpBit) != 0)
    {
        set_info_ssid(cfg.sta.ssid);
        s_trial.store(false);
        s_has_credentials.store(true);
        return ESP_OK;
    }

    esp_wifi_disconnect();
    xEventGroupWaitBits(s_bits, kFailedBit, pdFALSE, pdFALSE,
                        pdMS_TO_TICKS(kDownWaitMs));

    wifi_config_t restore = {};
    if (had_old)
    {
        restore = old_cfg;
    }
    const esp_err_t restore_err = esp_wifi_set_config(WIFI_IF_STA, &restore);
    if (restore_err != ESP_OK)
    {
        ESP_LOGW(kTag, "恢复原 WiFi 配置失败: %s", esp_err_to_name(restore_err));
    }
    s_has_credentials.store(had_old);
    set_info_ssid(had_old ? old_cfg.sta.ssid : nullptr);
    s_trial.store(false);
    if (had_old)
    {
        esp_wifi_connect();
    }
    return ESP_FAIL;
}

esp_err_t open_setup_ap()
{
    if (!s_started.load())
    {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t config_err = validate_setup_ap_config();
    if (config_err != ESP_OK)
    {
        return config_err;
    }
    bool expected = false;
    if (!s_setup_ap.compare_exchange_strong(expected, true))
    {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t channel = 1;
    if (s_connected.load())
    {
        uint8_t primary = 1;
        wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
        if (esp_wifi_get_channel(&primary, &second) == ESP_OK)
        {
            channel = primary;
        }
    }

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err == ESP_OK)
    {
        err = configure_ap(channel);
    }
    if (err != ESP_OK)
    {
        esp_wifi_set_mode(WIFI_MODE_STA);
        s_setup_ap.store(false);
        return err;
    }
    if (s_has_credentials.load() && !s_connected.load())
    {
        esp_wifi_connect();
    }
    return ESP_OK;
}

esp_err_t close_setup_ap()
{
    bool expected = true;
    if (!s_setup_ap.compare_exchange_strong(expected, false))
    {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK)
    {
        ESP_LOGW(kTag, "关闭设置热点失败: %s", esp_err_to_name(err));
        return err;
    }
    if (s_has_credentials.load() && !s_connected.load())
    {
        esp_wifi_connect();
    }
    return ESP_OK;
}

bool setup_ap_active()
{
    return s_setup_ap.load();
}

}  // namespace wifi
}  // namespace xcore
