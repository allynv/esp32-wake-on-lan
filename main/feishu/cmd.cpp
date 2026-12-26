#include "feishu/cmd.h"

#include <cstddef>
#include <cstring>

namespace xcore {
namespace feishu {
namespace {

static bool ascii_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == '\f' || c == '\v';
}

}  // namespace

Command parse_command(const char* text)
{
    if (text == nullptr)
    {
        return {};
    }

    const char* begin = text;
    while (ascii_space(*begin))
    {
        ++begin;
    }
    const char* end = begin + std::strlen(begin);
    while (end > begin && ascii_space(end[-1]))
    {
        --end;
    }

    const size_t length = static_cast<size_t>(end - begin);
    if (length == 5 && std::strncmp(begin, "/list", 5) == 0)
    {
        return {CommandType::List, 0};
    }
    if (length == 5 && std::strncmp(begin, "/help", 5) == 0)
    {
        return {CommandType::Help, 0};
    }

    if (length < 5 || std::strncmp(begin, "/wake", 5) != 0)
    {
        return {};
    }
    if (length == 5)
    {
        return {CommandType::Usage, 0};
    }
    if (!ascii_space(begin[5]))
    {
        return {};
    }

    const char* arg = begin + 5;
    while (arg < end && ascii_space(*arg))
    {
        ++arg;
    }
    if (arg == end)
    {
        return {CommandType::Usage, 0};
    }

    uint32_t value = 0;
    for (const char* p = arg; p < end; ++p)
    {
        if (*p < '0' || *p > '9')
        {
            return {CommandType::Usage, 0};
        }
        value = value * 10u + static_cast<uint32_t>(*p - '0');
        if (value > 100000u)
        {
            return {CommandType::Usage, 0};
        }
    }
    if (value == 0)
    {
        return {CommandType::Usage, 0};
    }
    return {CommandType::Wake, static_cast<int>(value)};
}

}  // namespace feishu
}  // namespace xcore
