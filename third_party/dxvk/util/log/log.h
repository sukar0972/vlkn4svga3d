#pragma once

#include <string>

namespace dxvk {
enum class LogLevel { Trace, Debug, Info, Warn, Error, None };

class Logger {
public:
    static LogLevel logLevel() { return LogLevel::None; }
    static void trace(const std::string&) {}
    static void debug(const std::string&) {}
    static void warn(const std::string&) {}
    static void err(const std::string&) {}
};
}
