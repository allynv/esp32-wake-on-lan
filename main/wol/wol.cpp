#include "wol/wol.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"

#include "wifi/wifi.h"

namespace xcore {
namespace wol {
namespace {

constexpr const char* kTag = "wol";
constexpr int kInterPacketDelayMs = 100;

int hex_nibble(char c)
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

void build_magic_packet(const uint8_t mac[6], uint8_t out[102])
{
    std::memset(out, 0xff, 6);
    for (int i = 0; i < 16; ++i)
    {
        std::memcpy(out + 6 + i * 6, mac, 6);
    }
}

}  // namespace

esp_err_t parse_mac(const char* text, uint8_t out[6])
{
    if (text == nullptr || out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    while (std::isspace(static_cast<unsigned char>(*text)))
    {
        ++text;
    }
    const char* end = text + std::strlen(text);
    while (end > text && std::isspace(static_cast<unsigned char>(end[-1])))
    {
        --end;
    }

    uint8_t bytes[6] = {};
    int high = -1;
    size_t count = 0;
    for (const char* p = text; p < end; ++p)
    {
        if (*p == ':' || *p == '-')
        {
            continue;
        }
        const int nibble = hex_nibble(*p);
        if (nibble < 0)
        {
            return ESP_ERR_INVALID_ARG;
        }
        if (high < 0)
        {
            high = nibble;
            continue;
        }
        if (count == sizeof(bytes))
        {
            return ESP_ERR_INVALID_ARG;
        }
        bytes[count++] = static_cast<uint8_t>((high << 4) | nibble);
        high = -1;
    }
    if (high >= 0 || count != sizeof(bytes) || (bytes[0] & 1) != 0)
    {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t any = 0;
    uint8_t all = 0xff;
    for (const uint8_t b : bytes)
    {
        any |= b;
        all &= b;
    }
    if (any == 0 || all == 0xff)
    {
        return ESP_ERR_INVALID_ARG;
    }
    std::memcpy(out, bytes, sizeof(bytes));
    return ESP_OK;
}

void format_mac(const uint8_t mac[6], char out[18])
{
    std::snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1],
                  mac[2], mac[3], mac[4], mac[5]);
}

Result send(const devices::Device& device)
{
    Result result = {};

    const wifi::NetInfo net = wifi::netinfo();
    if (!net.connected || net.ip == 0)
    {
        result.error = "WiFi 未连接";
        return result;
    }
    // ip/netmask 与 sockaddr_in 同为网络字节序，可直接按位计算广播地址。
    const uint32_t broadcast = (net.ip & net.netmask) | ~net.netmask;
    if (net.netmask == 0xffffffffu || broadcast == 0xffffffffu)
    {
        result.error = "无法获取局域网广播地址";
        return result;
    }

    const struct in_addr target = {broadcast};
    inet_ntop(AF_INET, &target, result.target, sizeof(result.target));

    uint8_t packet[102];
    build_magic_packet(device.mac, packet);

    const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (fd < 0)
    {
        result.error = "创建 UDP 套接字失败";
        return result;
    }

    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));

    struct sockaddr_in source = {};
    source.sin_family = AF_INET;
    source.sin_addr.s_addr = net.ip;
    if (bind(fd, reinterpret_cast<struct sockaddr*>(&source), sizeof(source)) != 0)
    {
        close(fd);
        result.error = "绑定 WiFi 发送地址失败";
        return result;
    }

    struct sockaddr_in destination = {};
    destination.sin_family = AF_INET;
    destination.sin_port = htons(device.port);
    destination.sin_addr.s_addr = broadcast;

    for (int i = 0; i < CONFIG_XCORE_WOL_SEND_REPEAT; ++i)
    {
        const ssize_t sent =
            sendto(fd, packet, sizeof(packet), 0,
                   reinterpret_cast<struct sockaddr*>(&destination),
                   sizeof(destination));
        if (sent != static_cast<ssize_t>(sizeof(packet)))
        {
            ESP_LOGW(kTag, "发送魔术包失败: %d", static_cast<int>(sent));
            result.error = "魔术包发送失败";
            break;
        }
        ++result.packets;
        if (i + 1 < CONFIG_XCORE_WOL_SEND_REPEAT)
        {
            vTaskDelay(pdMS_TO_TICKS(kInterPacketDelayMs));
        }
    }

    close(fd);
    return result;
}

}  // namespace wol
}  // namespace xcore
