#pragma once

#include <string>

enum class LogLevel
{
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
};

// 日志队列元素（文本 + 颜色，供消息推送按颜色渲染）
struct LogEntry
{
    std::string text;
    std::string color; // 空表示无色
};

// 纯 C++ 日志，双写：
//   - stdout（Info 及以上）：无色消息直接输出；带色消息用 <span style="color:..."> 包裹，
//     MXU 日志面板通过富文本渲染上色（agent 的 stdout 本身固定渲染为灰色，不识别 ANSI/裸色值）。
//   - 文件（全部级别）：`LEVEL 消息`（纯文本，便于落盘排查，不带上色标记）。
class LogUtils
{
public:
    // 初始化：创建日志目录并打开 debug/cpp-service.log。main 里调用一次。
    static void init(const std::string& logDir = "./debug");

    // 带级别日志（新代码建议用这些）。show=false 表示只写文件、不展示到界面。
    static void debug(const std::string& message, bool show = false);
    static void info(const std::string& message, bool show = true, const std::string& color = "");
    static void warn(const std::string& message, bool show = true);
    static void error(const std::string& message, bool show = true);

    // 获取最近输出到界面的日志（纯文本，供消息推送等使用）
    static std::string getRecentLogs();

    // 非阻塞取一条日志（生产者-消费者模型），有日志返回 true，无日志返回 false
    static bool tryPopLog(LogEntry& out);

    // 仅入队（不输出 stdout、不写文件），供消息推送消费者线程统一消费
    static void pushLog(const std::string& message, const std::string& color = "");
};
