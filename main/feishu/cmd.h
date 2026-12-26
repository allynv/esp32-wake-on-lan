#pragma once

namespace xcore {
namespace feishu {

enum class CommandType {
    Ignore,
    Wake,
    List,
    Help,
    Usage,
};

struct Command {
    CommandType type;
    int index;
};

Command parse_command(const char* text);

}  // namespace feishu
}  // namespace xcore
