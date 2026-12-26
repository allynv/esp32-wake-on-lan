#include <cstdint>

#include "board/info.h"
#include "board/boot.h"
#include "devices/store.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "feishu/service.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "portal/portal.h"
#include "sdkconfig.h"
#include "wifi/wifi.h"

namespace {

constexpr const char* kTag = "xcore";
constexpr uint32_t kButtonStackSize = 4096;
constexpr uint32_t kButtonPollMs = 50;

xcore::BootButton g_button(CONFIG_XCORE_WIFI_BUTTON_GPIO,
                           CONFIG_XCORE_WIFI_BUTTON_LONG_PRESS_MS);

[[noreturn]] void fatal(const char* message, esp_err_t err)
{
    ESP_LOGE(kTag, "%s: %s", message, esp_err_to_name(err));
    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();
}

void button_task(void*)
{
    for (;;)
    {
        const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
        if (g_button.poll(now))
        {
            const esp_err_t err = xcore::portal::open();
            if (err == ESP_OK)
            {
                ESP_LOGI(kTag, "BOOT 长按，进入设置模式");
            }
            else if (err == ESP_ERR_INVALID_STATE)
            {
                ESP_LOGD(kTag, "设置模式已开启");
            }
            else
            {
                ESP_LOGW(kTag, "进入设置模式失败: %s", esp_err_to_name(err));
            }
        }
        xcore::portal::tick(now);
        vTaskDelay(pdMS_TO_TICKS(kButtonPollMs));
    }
}

}  // namespace

extern "C" void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_LOGW(kTag, "NVS 需要擦除: %s", esp_err_to_name(err));
        err = nvs_flash_erase();
        if (err == ESP_OK)
        {
            err = nvs_flash_init();
        }
    }
    if (err != ESP_OK)
    {
        fatal("初始化 NVS 失败", err);
    }
    xcore::board_info::init();

    if (g_button.init() != ESP_OK)
    {
        ESP_LOGW(kTag, "BOOT 按键不可用，无法手动进入设置模式");
    }

    err = xcore::devices::init();
    if (err != ESP_OK)
    {
        fatal("初始化设备存储失败", err);
    }
    err = xcore::feishu::init();
    if (err != ESP_OK)
    {
        fatal("初始化飞书服务失败", err);
    }

    err = xcore::wifi::start();
    if (err != ESP_OK)
    {
        fatal("启动 WiFi 失败", err);
    }
    err = xcore::portal::start();
    if (err != ESP_OK)
    {
        fatal("启动设置服务失败", err);
    }
    err = xcore::feishu::start();
    if (err != ESP_OK)
    {
        fatal("启动飞书任务失败", err);
    }

    if (!xcore::wifi::has_credentials())
    {
        err = xcore::portal::open();
        if (err != ESP_OK)
        {
            ESP_LOGE(kTag,
                     "打开设置模式失败（请检查 CONFIG_XCORE_WIFI_AP_PASSWORD "
                     "是否为 8-63 位非默认口令）: %s",
                     esp_err_to_name(err));
        }
    }

    if (xTaskCreate(&button_task, "app_button", kButtonStackSize, nullptr, 4,
                    nullptr) != pdPASS)
    {
        fatal("创建按键任务失败", ESP_ERR_NO_MEM);
    }

    xcore::board_info::record_current_task_stack();
    ESP_LOGI(kTag, "XCore 启动完成");
}
