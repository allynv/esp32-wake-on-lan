#include "devices/store.h"

#include <cstddef>
#include <cstring>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

namespace xcore {
namespace devices {
namespace {

constexpr const char* kTag = "devices";
constexpr const char* kNamespace = "xcore_dev";
constexpr const char* kKey = "devs";
// 修改 Device 布局或存储方式时必须更换 magic，旧数据会被忽略。
constexpr uint32_t kMagic = 0x32445658u;  // "XVD2"

struct Header {
    uint32_t magic;
    uint32_t count;
};

struct Image {
    Header header;
    Device items[kMaxDevices];
};

static_assert(sizeof(Header) == 8, "unexpected device header layout");
static_assert(offsetof(Image, items) == sizeof(Header),
              "unexpected device image layout");
static_assert(sizeof(Image) == sizeof(Header) + kMaxDevices * sizeof(Device),
              "unexpected device image size");

static Device s_devices[kMaxDevices];
static size_t s_count;
static SemaphoreHandle_t s_mutex;

struct Lock {
    Lock()
    {
        if (s_mutex != nullptr)
        {
            xSemaphoreTake(s_mutex, portMAX_DELAY);
        }
    }

    ~Lock()
    {
        if (s_mutex != nullptr)
        {
            xSemaphoreGive(s_mutex);
        }
    }
};

static bool valid_name(const char* name)
{
    const size_t length = strnlen(name, kNameMax + 1);
    if (length == 0 || length > kNameMax)
    {
        return false;
    }
    for (size_t i = 0; i < length; ++i)
    {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        if (c < 0x20 || c == 0x7f)
        {
            return false;
        }
    }
    return true;
}

static bool valid_mac(const uint8_t mac[6])
{
    bool all_zero = true;
    bool all_ff = true;
    for (size_t i = 0; i < 6; ++i)
    {
        all_zero = all_zero && mac[i] == 0;
        all_ff = all_ff && mac[i] == 0xff;
    }
    return !all_zero && !all_ff && (mac[0] & 0x01) == 0;
}

static bool valid(const Device& device)
{
    return valid_name(device.name) && valid_mac(device.mac) &&
           device.port != 0;
}

// 调用方必须持锁。只有 NVS 提交成功后才更新内存列表。
static esp_err_t commit(Image& image, size_t count)
{
    if (count > kMaxDevices)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    image.header = {kMagic, static_cast<uint32_t>(count)};

    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK)
    {
        ESP_LOGE(kTag, "打开设备 NVS 失败: %s", esp_err_to_name(err));
        return err;
    }
    err = nvs_set_blob(handle, kKey, &image,
                       sizeof(Header) + count * sizeof(Device));
    if (err == ESP_OK)
    {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK)
    {
        ESP_LOGE(kTag, "保存设备列表失败: %s", esp_err_to_name(err));
        return err;
    }
    std::memcpy(s_devices, image.items, count * sizeof(Device));
    s_count = count;
    return ESP_OK;
}

static size_t load(Device* out)
{
    Image image = {};
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READONLY, &handle);
    if (err == ESP_OK)
    {
        size_t length = sizeof(image);
        err = nvs_get_blob(handle, kKey, &image, &length);
        nvs_close(handle);
        if (err == ESP_OK)
        {
            if (length < sizeof(Header) || image.header.magic != kMagic ||
                image.header.count > kMaxDevices ||
                length != sizeof(Header) +
                              image.header.count * sizeof(Device))
            {
                ESP_LOGW(kTag, "设备列表格式无效，忽略旧数据");
                return 0;
            }
            size_t count = 0;
            for (size_t i = 0; i < image.header.count; ++i)
            {
                if (!valid(image.items[i]))
                {
                    ESP_LOGW(kTag, "设备 %u 数据无效，跳过",
                             static_cast<unsigned>(i));
                    continue;
                }
                out[count++] = image.items[i];
            }
            return count;
        }
    }
    if (err != ESP_ERR_NVS_NOT_FOUND)
    {
        ESP_LOGW(kTag, "读取设备列表失败: %s", esp_err_to_name(err));
    }
    return 0;
}

}  // namespace

esp_err_t init()
{
    if (s_mutex == nullptr)
    {
        s_mutex = xSemaphoreCreateMutex();
        if (s_mutex == nullptr)
        {
            return ESP_ERR_NO_MEM;
        }
    }
    Lock lock;
    s_count = load(s_devices);
    return ESP_OK;
}

size_t snapshot(Device* out)
{
    Lock lock;
    if (out != nullptr)
    {
        std::memcpy(out, s_devices, s_count * sizeof(Device));
    }
    return s_count;
}

size_t count()
{
    return snapshot(nullptr);
}

esp_err_t add(const Device& device)
{
    if (!valid(device))
    {
        return ESP_ERR_INVALID_ARG;
    }
    Lock lock;
    if (s_count >= kMaxDevices)
    {
        return ESP_ERR_INVALID_STATE;
    }
    Image image;
    std::memcpy(image.items, s_devices, s_count * sizeof(Device));
    image.items[s_count] = device;
    return commit(image, s_count + 1);
}

esp_err_t update(size_t index, const Device& device)
{
    if (!valid(device))
    {
        return ESP_ERR_INVALID_ARG;
    }
    Lock lock;
    if (index >= s_count)
    {
        return ESP_ERR_INVALID_ARG;
    }
    Image image;
    std::memcpy(image.items, s_devices, s_count * sizeof(Device));
    image.items[index] = device;
    return commit(image, s_count);
}

esp_err_t remove(size_t index)
{
    Lock lock;
    if (index >= s_count)
    {
        return ESP_ERR_INVALID_ARG;
    }
    Image image;
    std::memcpy(image.items, s_devices, s_count * sizeof(Device));
    std::memmove(&image.items[index], &image.items[index + 1],
                 (s_count - index - 1) * sizeof(Device));
    return commit(image, s_count - 1);
}

}  // namespace devices
}  // namespace xcore
