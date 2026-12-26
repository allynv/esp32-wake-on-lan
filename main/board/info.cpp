#include "board/info.h"

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>

#include "cJSON.h"
#include "driver/temperature_sensor.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "wifi/wifi.h"

#if CONFIG_SPIRAM
#include "esp_psram.h"
#endif

namespace xcore {
namespace board_info {
namespace {

constexpr const char* kTag = "board_info";
constexpr const char* kBootNamespace = "xcore_diag";
constexpr const char* kBootKey = "boot";
constexpr uint32_t kBootMagic = 0x31544258u;  // "XBT1"
constexpr uint16_t kBootVersion = 1;
constexpr std::time_t kMinValidEpoch = 1700000000;
constexpr const char* kTimeNamespace = "xcore_time";
constexpr const char* kTimezoneKey = "tz_offset";
constexpr int kDefaultTimezoneOffset = 480;
constexpr int kMinTimezoneOffset = -12 * 60;
constexpr int kMaxTimezoneOffset = 14 * 60;
constexpr int kTimezoneStep = 30;
constexpr size_t kResetReasonCount = 16;
constexpr uint32_t kUnknownStack = 0xFFFFFFFFu;

constexpr const char* kResetReasonNames[kResetReasonCount] = {
    "未知",      "上电",      "外部复位", "软件复位", "异常复位", "中断看门狗",
    "任务看门狗", "其他看门狗", "深睡唤醒", "Brownout", "SDIO", "USB",
    "JTAG",      "eFuse",    "电源抖动", "CPU 锁死",
};

static_assert(ESP_RST_UNKNOWN == 0 &&
                  ESP_RST_CPU_LOCKUP + 1 == static_cast<int>(kResetReasonCount),
              "复位原因枚举顺序必须与标签表一致");

struct BootStatsBlob {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    uint32_t boot_count;
    uint32_t counts[kResetReasonCount];
};

static BootStatsBlob s_boot;
static std::atomic<int> s_timezone_offset{kDefaultTimezoneOffset};
static std::atomic<uint32_t> s_main_stack_free{kUnknownStack};
static temperature_sensor_handle_t s_temp;

static const char* reset_reason_name(int reason)
{
    if (reason < 0 || reason >= static_cast<int>(kResetReasonCount))
    {
        return kResetReasonNames[0];
    }
    return kResetReasonNames[reason];
}

static const char* chip_model_name(esp_chip_model_t model)
{
    static constexpr struct {
        esp_chip_model_t model;
        const char* name;
    } kChips[] = {
        {CHIP_ESP32, "ESP32"},      {CHIP_ESP32S2, "ESP32-S2"},
        {CHIP_ESP32S3, "ESP32-S3"}, {CHIP_ESP32C3, "ESP32-C3"},
        {CHIP_ESP32C6, "ESP32-C6"}, {CHIP_ESP32H2, "ESP32-H2"},
        {CHIP_ESP32P4, "ESP32-P4"}, {CHIP_ESP32C2, "ESP32-C2"},
    };
    for (const auto& chip : kChips)
    {
        if (chip.model == model)
        {
            return chip.name;
        }
    }
    return "ESP32";
}

static int load_timezone_offset()
{
    int32_t value = kDefaultTimezoneOffset;
    nvs_handle_t handle = 0;
    if (nvs_open(kTimeNamespace, NVS_READONLY, &handle) == ESP_OK)
    {
        if (nvs_get_i32(handle, kTimezoneKey, &value) != ESP_OK ||
            !is_valid_timezone_offset(value))
        {
            value = kDefaultTimezoneOffset;
        }
        nvs_close(handle);
    }
    return value;
}

static void update_boot_stats()
{
    BootStatsBlob stats = {};
    nvs_handle_t handle = 0;
    const bool opened =
        nvs_open(kBootNamespace, NVS_READWRITE, &handle) == ESP_OK;
    if (opened)
    {
        size_t length = sizeof(stats);
        if (nvs_get_blob(handle, kBootKey, &stats, &length) != ESP_OK ||
            length != sizeof(stats) || stats.magic != kBootMagic ||
            stats.version != kBootVersion)
        {
            stats = {};
        }
    }
    else
    {
        ESP_LOGW(kTag, "打开启动统计 NVS 失败");
    }

    const int reason = static_cast<int>(esp_reset_reason());
    const int reason_index =
        reason >= 0 && reason < static_cast<int>(kResetReasonCount) ? reason
                                                                   : 0;
    ++stats.boot_count;
    ++stats.counts[reason_index];
    stats.magic = kBootMagic;
    stats.version = kBootVersion;
    stats.reserved = 0;

    if (opened)
    {
        esp_err_t err = nvs_set_blob(handle, kBootKey, &stats, sizeof(stats));
        if (err == ESP_OK)
        {
            err = nvs_commit(handle);
        }
        if (err != ESP_OK)
        {
            ESP_LOGW(kTag, "保存启动统计失败: %s", esp_err_to_name(err));
        }
        nvs_close(handle);
    }
    s_boot = stats;
}

static void init_temperature()
{
    temperature_sensor_config_t config =
        TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    if (temperature_sensor_install(&config, &s_temp) != ESP_OK)
    {
        ESP_LOGW(kTag, "安装温度传感器失败");
        s_temp = nullptr;
        return;
    }
    if (temperature_sensor_enable(s_temp) != ESP_OK)
    {
        ESP_LOGW(kTag, "启用温度传感器失败");
        temperature_sensor_uninstall(s_temp);
        s_temp = nullptr;
    }
}

static void add_mac(cJSON* hardware, const char* key, wifi_interface_t iface)
{
    uint8_t mac[6] = {};
    char text[18] = {};
    if (esp_wifi_get_mac(iface, mac) == ESP_OK)
    {
        std::snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X",
                      mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
    cJSON_AddStringToObject(hardware, key, text);
}

static void format_ipv4(uint32_t address, char* out, size_t capacity)
{
    out[0] = '\0';
    if (address == 0)
    {
        return;
    }
    esp_ip4_addr_t ip = {};
    ip.addr = address;
    esp_ip4addr_ntoa(&ip, out, static_cast<int>(capacity));
}

static void format_ssid_hex(const char* ssid, char* out)
{
    static constexpr char kHex[] = "0123456789abcdef";
    const auto* bytes = reinterpret_cast<const uint8_t*>(ssid);
    size_t length = 0;
    while (length < 32 && ssid[length] != '\0')
    {
        ++length;
    }
    for (size_t i = 0; i < length; ++i)
    {
        out[i * 2] = kHex[bytes[i] >> 4];
        out[i * 2 + 1] = kHex[bytes[i] & 0x0f];
    }
    out[length * 2] = '\0';
}

static void fill_hardware(cJSON* hardware)
{
    esp_chip_info_t chip = {};
    esp_chip_info(&chip);
    cJSON_AddStringToObject(hardware, "chip", chip_model_name(chip.model));

    char revision[16] = {};
    std::snprintf(revision, sizeof(revision), "v%u.%u",
                  static_cast<unsigned>(chip.revision / 100),
                  static_cast<unsigned>(chip.revision % 100));
    cJSON_AddStringToObject(hardware, "revision", revision);
    cJSON_AddNumberToObject(hardware, "cores", chip.cores);
    cJSON_AddNumberToObject(hardware, "cpu_mhz",
                            CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);

    uint32_t flash_bytes = 0;
    esp_flash_get_physical_size(nullptr, &flash_bytes);
    cJSON_AddNumberToObject(hardware, "flash_bytes", flash_bytes);

    const bool psram_present = (chip.features & CHIP_FEATURE_EMB_PSRAM) != 0;
    bool psram_enabled = false;
    uint32_t psram_bytes = 0;
#if CONFIG_SPIRAM
    if (esp_psram_is_initialized())
    {
        psram_enabled = true;
        psram_bytes = static_cast<uint32_t>(esp_psram_get_size());
    }
#endif
    cJSON_AddBoolToObject(hardware, "psram_present", psram_present);
    cJSON_AddBoolToObject(hardware, "psram_enabled", psram_enabled);
    cJSON_AddNumberToObject(hardware, "psram_bytes", psram_bytes);

    add_mac(hardware, "sta_mac", WIFI_IF_STA);
    add_mac(hardware, "ap_mac", WIFI_IF_AP);
}

static void fill_firmware(cJSON* firmware)
{
    const esp_app_desc_t* app = esp_app_get_description();
    cJSON_AddStringToObject(firmware, "project", app->project_name);
    cJSON_AddStringToObject(firmware, "version", app->version);
    cJSON_AddStringToObject(firmware, "build_date", app->date);
    cJSON_AddStringToObject(firmware, "build_time", app->time);
    cJSON_AddStringToObject(firmware, "idf_version", app->idf_ver);

    uint32_t partition_bytes = 0;
    uint32_t image_bytes = 0;
    uint32_t free_bytes = 0;
    const esp_partition_t* partition =
        esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                 ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);
    if (partition != nullptr)
    {
        partition_bytes = partition->size;
        esp_partition_pos_t pos = {};
        pos.offset = partition->address;
        pos.size = partition->size;
        esp_image_metadata_t metadata = {};
        if (esp_image_get_metadata(&pos, &metadata) == ESP_OK &&
            metadata.image_len <= partition->size)
        {
            image_bytes = metadata.image_len;
            free_bytes = partition->size - metadata.image_len;
        }
    }
    cJSON_AddNumberToObject(firmware, "app_partition_bytes", partition_bytes);
    cJSON_AddNumberToObject(firmware, "app_image_bytes", image_bytes);
    cJSON_AddNumberToObject(firmware, "app_free_bytes", free_bytes);
    cJSON_AddNumberToObject(firmware, "uptime_s",
                            static_cast<uint64_t>(esp_timer_get_time()) /
                                1000000ULL);
    cJSON_AddStringToObject(firmware, "reset_reason",
                            reset_reason_name(static_cast<int>(esp_reset_reason())));
}

static bool fill_memory(cJSON* memory)
{
    cJSON_AddNumberToObject(memory, "free_heap", esp_get_free_heap_size());
    cJSON_AddNumberToObject(memory, "min_free_heap",
                            esp_get_minimum_free_heap_size());
    cJSON_AddNumberToObject(memory, "largest_free_block",
                            heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    nvs_stats_t stats = {};
    nvs_get_stats(nullptr, &stats);
    cJSON* nvs = cJSON_AddObjectToObject(memory, "nvs");
    if (nvs == nullptr)
    {
        return false;
    }
    cJSON_AddNumberToObject(nvs, "used_entries", stats.used_entries);
    cJSON_AddNumberToObject(nvs, "free_entries", stats.free_entries);
    cJSON_AddNumberToObject(nvs, "total_entries", stats.total_entries);
    cJSON_AddNumberToObject(nvs, "namespaces", stats.namespace_count);
    return true;
}

static void fill_network(cJSON* network)
{
    const wifi::NetInfo net = wifi::netinfo();
    cJSON_AddBoolToObject(network, "connected", net.connected);

    char ssid_hex[65] = {};
    format_ssid_hex(net.ssid, ssid_hex);
    cJSON_AddStringToObject(network, "ssid_hex", ssid_hex);

    char ip[16] = {};
    format_ipv4(net.ip, ip, sizeof(ip));
    cJSON_AddStringToObject(network, "ip", ip);

    char gateway[16] = {};
    format_ipv4(net.gateway, gateway, sizeof(gateway));
    cJSON_AddStringToObject(network, "gateway", gateway);

    cJSON_AddNumberToObject(network, "rssi", net.rssi);
    cJSON_AddNumberToObject(network, "channel", net.channel);
    cJSON_AddNumberToObject(network, "ap_clients",
                            wifi::setup_ap_client_count());
}

static void fill_time(cJSON* time_item)
{
    const std::time_t now = std::time(nullptr);
    const bool synced = now >= kMinValidEpoch;
    cJSON_AddBoolToObject(time_item, "synced", synced);
    cJSON_AddNumberToObject(
        time_item, "epoch", synced ? static_cast<uint64_t>(now) : 0ULL);

    const int offset = s_timezone_offset.load();
    cJSON_AddNumberToObject(time_item, "offset_minutes", offset);

    char local_time[24] = {};
    if (synced)
    {
        const std::time_t local_epoch =
            now + static_cast<std::time_t>(offset) * 60;
        struct tm local = {};
        if (gmtime_r(&local_epoch, &local) != nullptr)
        {
            std::strftime(local_time, sizeof(local_time),
                          "%Y-%m-%d %H:%M:%S", &local);
        }
    }
    cJSON_AddStringToObject(time_item, "local_time", local_time);
    cJSON_AddStringToObject(time_item, "sntp_server",
                            CONFIG_XCORE_FEISHU_SNTP_SERVER);
}

static void fill_temperature(cJSON* temperature)
{
    float celsius = 0.0f;
    const bool valid =
        s_temp != nullptr &&
        temperature_sensor_get_celsius(s_temp, &celsius) == ESP_OK &&
        std::isfinite(celsius);
    cJSON_AddBoolToObject(temperature, "valid", valid);
    if (valid)
    {
        cJSON_AddNumberToObject(temperature, "celsius", celsius);
    }
    else
    {
        cJSON_AddNullToObject(temperature, "celsius");
    }
}

static bool fill_diagnostics(cJSON* reset_counts, cJSON* tasks)
{
    for (size_t i = 0; i < kResetReasonCount; ++i)
    {
        if (s_boot.counts[i] == 0)
        {
            continue;
        }
        cJSON* item = cJSON_CreateObject();
        if (item == nullptr)
        {
            return false;
        }
        cJSON_AddStringToObject(item, "reason", kResetReasonNames[i]);
        cJSON_AddNumberToObject(item, "count", s_boot.counts[i]);
        if (!cJSON_AddItemToArray(reset_counts, item))
        {
            cJSON_Delete(item);
            return false;
        }
    }

    static constexpr const char* kTaskNames[] = {
        "main", "httpd", "feishu", "feishu_ws", "app_button"};
    for (size_t i = 0; i < sizeof(kTaskNames) / sizeof(kTaskNames[0]); ++i)
    {
        TaskHandle_t handle = xTaskGetHandle(kTaskNames[i]);
        uint32_t free_stack = kUnknownStack;
        if (handle != nullptr)
        {
            free_stack =
                static_cast<uint32_t>(uxTaskGetStackHighWaterMark(handle));
        }
        else if (i == 0)
        {
            free_stack = s_main_stack_free.load();
        }
        if (free_stack == kUnknownStack)
        {
            continue;
        }

        cJSON* item = cJSON_CreateObject();
        if (item == nullptr)
        {
            return false;
        }
        cJSON_AddStringToObject(item, "name", kTaskNames[i]);
        cJSON_AddNumberToObject(item, "free_stack_bytes", free_stack);
        if (!cJSON_AddItemToArray(tasks, item))
        {
            cJSON_Delete(item);
            return false;
        }
    }
    return true;
}

}  // namespace

void init()
{
    s_timezone_offset = load_timezone_offset();
    update_boot_stats();
    init_temperature();
}

bool is_valid_timezone_offset(int offset_minutes)
{
    return offset_minutes >= kMinTimezoneOffset &&
           offset_minutes <= kMaxTimezoneOffset &&
           offset_minutes % kTimezoneStep == 0;
}

void record_current_task_stack()
{
    s_main_stack_free =
        static_cast<uint32_t>(uxTaskGetStackHighWaterMark(nullptr));
}

esp_err_t set_timezone_offset(int offset_minutes)
{
    if (!is_valid_timezone_offset(offset_minutes))
    {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kTimeNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK)
    {
        return err;
    }
    err = nvs_set_i32(handle, kTimezoneKey, offset_minutes);
    if (err == ESP_OK)
    {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK)
    {
        ESP_LOGW(kTag, "保存时区失败: %s", esp_err_to_name(err));
        return err;
    }
    s_timezone_offset = offset_minutes;
    return ESP_OK;
}

cJSON* json()
{
    cJSON* board = cJSON_CreateObject();
    if (board == nullptr)
    {
        return nullptr;
    }

    cJSON* hardware = cJSON_AddObjectToObject(board, "hardware");
    cJSON* firmware = cJSON_AddObjectToObject(board, "firmware");
    cJSON* memory = cJSON_AddObjectToObject(board, "memory");
    cJSON* network = cJSON_AddObjectToObject(board, "network");
    cJSON* time_item = cJSON_AddObjectToObject(board, "time");
    cJSON* temperature = cJSON_AddObjectToObject(board, "temperature");
    cJSON* diagnostics = cJSON_AddObjectToObject(board, "diagnostics");
    if (hardware == nullptr || firmware == nullptr || memory == nullptr ||
        network == nullptr || time_item == nullptr ||
        temperature == nullptr || diagnostics == nullptr)
    {
        cJSON_Delete(board);
        return nullptr;
    }

    fill_hardware(hardware);
    fill_firmware(firmware);
    if (!fill_memory(memory))
    {
        cJSON_Delete(board);
        return nullptr;
    }
    fill_network(network);
    fill_time(time_item);
    fill_temperature(temperature);

    cJSON_AddNumberToObject(diagnostics, "boot_count", s_boot.boot_count);
    cJSON* reset_counts = cJSON_AddArrayToObject(diagnostics, "reset_counts");
    cJSON* tasks = cJSON_AddArrayToObject(diagnostics, "tasks");
    if (reset_counts == nullptr || tasks == nullptr ||
        !fill_diagnostics(reset_counts, tasks))
    {
        cJSON_Delete(board);
        return nullptr;
    }
    return board;
}

}  // namespace board_info
}  // namespace xcore
