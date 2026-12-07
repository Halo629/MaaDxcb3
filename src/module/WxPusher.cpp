#include <winsock2.h>
#include <ws2tcpip.h>

#include "common/Comm.h"

#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocket.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

// ===== WxPusher 配置（SPT 极简推送，通过 attach 传入） =====
namespace
{
struct WxPusherConfig
{
    std::string spt;        // 用户自己的 SPT token（SPT_ 开头，每个用户私有）
    int pushInterval = 5;   // 定时推送间隔（分钟）
    int stuckInterval = 30; // 卡住检测：多少分钟无新日志判定卡住
    std::string mode = "instant"; // instant=即时推送（有消息就推），scheduled=定时推送（按间隔推）
    bool enabled = false;
};

WxPusherConfig g_wxpusher;

std::atomic<bool> g_pushThreadRunning{ false };

// WebSocket 是否已连上 MXU 本地服务（wxPusherAct 据此等待连接就绪，避免漏掉连接前的任务事件）
std::atomic<bool> g_wsConnected{ false };

// 累积待推送的日志（pushThreadFunc 累积，任务完成时由 handleWsMessage 同步 flush，避免进程被 MXU 提前回收）
std::string g_pendingLogs;
std::mutex g_pendingLogsMutex;

// pipeline 入口节点名(entry) -> 任务显示名(label)，与 MXU 界面一致（来自 interface.json 的 task.label）
std::map<std::string, std::string> g_entryLabelMap;
}

// ===== 极简 HTTP（调用系统 curl 子进程，零第三方依赖） =====
namespace
{
std::string execCommand(const std::string& cmd)
{
    std::string result;
#ifdef _WIN32
    FILE* pipe = _popen(cmd.c_str(), "r");
#else
    FILE* pipe = popen(cmd.c_str(), "r");
#endif
    if (!pipe) {
        return "";
    }
    char buffer[256];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        result += buffer;
    }
#ifdef _WIN32
    _pclose(pipe);
#else
    pclose(pipe);
#endif
    return result;
}

// 把 JSON body 写到临时文件，用 curl --data-binary @file 避免 shell 转义
std::string writeTempFile(const std::string& content)
{
    std::string path = "config/wxpusher_tmp.json";
    std::ofstream f(path, std::ios::binary);
    if (!f) {
        return "";
    }
    f << content;
    f.close();
    return path;
}

std::string httpPostJson(const std::string& url, const std::string& jsonBody)
{
    std::string tmp = writeTempFile(jsonBody);
    if (tmp.empty()) {
        LogUtils::debug("WxPusher: 写临时文件失败");
        return "";
    }
    std::string cmd = "curl -s --max-time 10 -X POST -H \"Content-Type: application/json\" --data-binary @" + tmp + " \"" + url + "\"";
    std::string result = execCommand(cmd);
    std::remove(tmp.c_str());
    return result;
}

std::string escapeJson(const std::string& s)
{
    std::string out;
    for (char c : s) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            out += c;
            break;
        }
    }
    return out;
}

// 转义 HTML 特殊字符，供 HTML 消息（contentType=2）使用
std::string escapeHtml(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        default:
            out += c;
            break;
        }
    }
    return out;
}
}

// ===== WxPusher SPT 推送 =====
namespace
{
// 发送消息，返回是否成功。失败时等 5 秒重试，最多重试 20 次（应对限流/网络抖动）
// contentType：1=文本，2=HTML（支持颜色）
bool pushMessage(const std::string& spt, const std::string& content, int contentType = 1)
{
    std::string body = "{\"content\":\"" + escapeJson(content) + "\",\"summary\":\"MaaDxcb3\",\"contentType\":" + std::to_string(contentType) + ",\"spt\":\"" + spt + "\"}";
    const std::string url = "https://wxpusher.zjiecode.com/api/send/message/simple-push";

    for (int attempt = 0; attempt <= 20; ++attempt) {
        std::string resp = httpPostJson(url, body);
        auto j = json::parse(resp);
        if (j && j->is_object()) {
            int code = j->get("code", json::value(0)).as_integer();
            if (code == 1000) {
                return true;
            }
        }
        // 失败，等 5 秒后重试（最后一次不等待）
        if (attempt < 20) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
        }
    }
    return false;
}
}

// ===== 对外接口：推送最近输出的日志 =====
void pushWxPusherMessage()
{
    if (!g_wxpusher.enabled || g_wxpusher.spt.empty()) {
        return;
    }
    std::string logs = LogUtils::getRecentLogs();
    if (logs.empty()) {
        LogUtils::debug("WxPusher: 暂无日志可推送");
        return;
    }
    bool ok = pushMessage(g_wxpusher.spt, logs);
    LogUtils::debug(ok ? "WxPusher: 推送成功" : "WxPusher: 推送失败");
}

// ===== 生产者-消费者：LogUtils 写日志入队，本线程消费并推送 =====
namespace
{
// 生成 HH:MM:SS 时间戳
std::string nowTime()
{
    std::time_t t = std::time(nullptr);
    std::tm tm {};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

// 读取 interface.json（含 import 的 task 文件），建立 entry -> label 映射（与 MXU 界面的任务名一致）
void loadTaskLabels()
{
    auto readFile = [](const std::string& path) -> std::string {
        std::ifstream f(path);
        if (!f) {
            return "";
        }
        return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    };

    std::function<void(const std::string&)> loadFile = [&](const std::string& path) {
        std::string content = readFile(path);
        if (content.empty()) {
            return;
        }
        auto j = json::parsec(content); // interface.json 含 // 注释，需用 parsec 而非 parse
        if (!j || !j->is_object()) {
            return;
        }
        auto tasks = j->get("task", json::value());
        if (tasks.is_array()) {
            for (const auto& t : tasks.as_array()) {
                if (!t.is_object()) {
                    continue;
                }
                std::string entry = t.get("entry", json::value("")).as_string();
                std::string label = t.get("label", json::value("")).as_string();
                if (!entry.empty() && !label.empty()) {
                    g_entryLabelMap[entry] = label;
                }
            }
        }
        auto imports = j->get("import", json::value());
        if (imports.is_array()) {
            for (const auto& p : imports.as_array()) {
                if (p.is_string()) {
                    loadFile(p.as_string());
                }
            }
        }
    };

    loadFile("interface.json");
}

// focus 模板占位符替换：把 {name}、{task_id} 等替换成 details 里的字段值
std::string replacePlaceholders(const std::string& tmpl, const json::value& details)
{
    std::string out;
    size_t i = 0;
    while (i < tmpl.size()) {
        if (tmpl[i] == '{') {
            size_t close = tmpl.find('}', i);
            if (close == std::string::npos) {
                out += tmpl[i];
                ++i;
                continue;
            }
            std::string key = tmpl.substr(i + 1, close - i - 1);
            if (details.is_object() && details.contains(key)) {
                auto v = details.get(key, json::value());
                if (v.is_string()) {
                    out += v.as_string();
                }
                else if (v.is_number()) {
                    out += std::to_string(v.as_integer());
                }
                else {
                    out += tmpl.substr(i, close - i + 1); // 其他类型原样保留
                }
            }
            else {
                out += tmpl.substr(i, close - i + 1);
            }
            i = close + 1;
        }
        else {
            out += tmpl[i];
            ++i;
        }
    }
    return out;
}

// 解析 MXU WebSocket 推送的消息，复刻 MXU 前端 handleCallback 的日志渲染逻辑
// 消息格式：{ "type": "maa-callback", "payload": { "instance_id", "message", "details" } }
// 其中 payload.message 为事件名，payload.details 为 JSON 字符串（含 task_id、entry、focus 等）
void handleWsMessage(const std::string& raw)
{
    LogUtils::debug("WxPusher WS: " + raw);

    auto j = json::parse(raw);
    if (!j || !j->is_object()) {
        return;
    }
    if (j->get("type", json::value("")).as_string() != "maa-callback") {
        return;
    }
    auto payload = j->get("payload", json::value());
    if (!payload.is_object()) {
        return;
    }

    std::string msg = payload.get("message", json::value("")).as_string();

    std::string detailsStr = payload.get("details", json::value("")).as_string();
    auto details = json::parse(detailsStr.empty() ? "{}" : detailsStr);
    if (!details || !details->is_object()) {
        return;
    }

    // 1. focus 消息（节点日志，如"开始任务:邮件奖励"）优先处理
    auto focus = details->get("focus", json::value());
    if (focus.is_object()) {
        auto ft = focus.get(msg, json::value());
        std::string content;
        if (ft.is_string()) {
            content = ft.as_string();
        }
        else if (ft.is_object()) {
            content = ft.get("content", json::value("")).as_string();
        }
        if (!content.empty()) {
            std::string text = replacePlaceholders(content, *details);
            if (g_wxpusher.enabled && !g_wxpusher.spt.empty()) {
                LogUtils::pushLog(nowTime() + " " + text);
            }
            return;
        }
    }

    // 2. 任务事件
    std::string status;
    if (msg == "Tasker.Task.Starting") {
        status = "任务开始";
    }
    else if (msg == "Tasker.Task.Succeeded") {
        status = "任务完成";
    }
    else if (msg == "Tasker.Task.Failed") {
        status = "任务失败";
    }
    else {
        return; // 其他消息（Controller/Resource/Node 无 focus）不推送
    }

    std::string entry = details->get("entry", json::value("")).as_string();

    // 收尾：MaaFramework 的 synthetic stop task（仅手动停止/队列 abandon 时触发），停掉推送线程
    // 正常任务全部完成时 MXU 不 post_stop，真正的收尾 flush 在 main 的 waitWxPusherFinish 里
    if (entry == "MaaTaskerPostStop") {
        if (msg == "Tasker.Task.Succeeded") {
            g_pushThreadRunning = false;
        }
        return;
    }

    // 任务名：entry -> label（与 MXU 一致），拿不到回退 entry
    std::string name = entry;
    auto it = g_entryLabelMap.find(entry);
    if (it != g_entryLabelMap.end()) {
        name = it->second;
    }

    if (g_wxpusher.enabled && !g_wxpusher.spt.empty()) {
        // 任务失败用红色
        std::string color = (msg == "Tasker.Task.Failed") ? "#ef4444" : "";
        LogUtils::pushLog(nowTime() + " " + status + ": " + name, color);
    }
}

// WebSocket 线程：连接 MXU 本地 Web 服务，订阅任务事件
void wsThreadFunc()
{
    LogUtils::debug("WxPusher: WebSocket 线程启动");

    ix::initNetSystem(); // Windows 下初始化 Winsock，必须手动调用

    // MXU Web 服务默认端口 12701，被占用时会顺延到 12702、12703...（最多 +10），逐个尝试
    for (int port = 12701; port <= 12710 && g_pushThreadRunning; ++port) {
        auto connected = std::make_shared<std::atomic<bool>>(false);

        auto* ws = new ix::WebSocket();
        ws->setUrl("ws://127.0.0.1:" + std::to_string(port) + "/api/ws");
        ws->setHandshakeTimeout(1); // 1 秒握手超时，快速失败
        ws->disableAutomaticReconnection();
        ws->setOnMessageCallback([connected, port](const ix::WebSocketMessagePtr& msg) {
            switch (msg->type) {
            case ix::WebSocketMessageType::Open:
                *connected = true;
                g_wsConnected = true;
                LogUtils::debug("WxPusher: WebSocket 已连接 (端口 " + std::to_string(port) + ")");
                break;
            case ix::WebSocketMessageType::Error:
                LogUtils::debug("WxPusher: 端口 " + std::to_string(port) + " 连接失败: " + msg->errorInfo.reason);
                break;
            case ix::WebSocketMessageType::Message:
                handleWsMessage(msg->str);
                break;
            default:
                break;
            }
        });
        ws->start();

        // 等最多 3 秒看是否连上
        for (int i = 0; i < 30 && !*connected && g_pushThreadRunning; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        if (*connected) {
            // 连上了，保持运行直到任务结束
            while (g_pushThreadRunning) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            ws->stop();
            delete ws;
            return;
        }

        ws->stop();
        delete ws;
    }

    LogUtils::debug("WxPusher: 未找到 MXU Web 服务（12701~12710 均连接失败）");
}

void pushThreadFunc()
{
    auto lastPushTime = std::chrono::steady_clock::now();
    auto lastLogTime = std::chrono::steady_clock::now();
    int pushedStuckCycle = 0; // 已推送的卡住周期数，有新日志时清零

    while (g_pushThreadRunning) {
        auto now = std::chrono::steady_clock::now();

        // 非阻塞取所有日志，累积到全局 pendingLogs（任务完成时由 handleWsMessage 同步 flush）
        LogEntry log;
        bool got = false;
        while (LogUtils::tryPopLog(log)) {
            std::lock_guard<std::mutex> lock(g_pendingLogsMutex);
            std::string line = escapeHtml(log.text);
            if (!log.color.empty()) {
                line = "<span style=\"color:" + log.color + "\">" + line + "</span>";
            }
            g_pendingLogs += line;
            g_pendingLogs += "<br>";
            got = true;
        }
        if (got) {
            lastLogTime = now;
            pushedStuckCycle = 0; // 有新日志，清零卡住累计，重新计算
        }

        if (g_wxpusher.enabled && !g_wxpusher.spt.empty()) {
            // 卡住检测：累计无日志时长，每满一个 stuckInterval 周期推一次，时间累加（两种模式都生效）
            if (g_wxpusher.stuckInterval > 0) {
                auto idleSec = std::chrono::duration_cast<std::chrono::seconds>(now - lastLogTime).count();
                int cycle = static_cast<int>(idleSec / (static_cast<int64_t>(g_wxpusher.stuckInterval) * 60));
                if (cycle > pushedStuckCycle) {
                    int totalMinutes = cycle * g_wxpusher.stuckInterval;
                    pushMessage(g_wxpusher.spt, "超过" + std::to_string(totalMinutes) + "分钟未产生新日志，任务可能卡住了，请手动查看");
                    pushedStuckCycle = cycle;
                }
            }

            if (g_wxpusher.mode == "scheduled") {
                // 定时推送：超过 pushInterval 分钟且有累积日志
                auto sincePush = std::chrono::duration_cast<std::chrono::minutes>(now - lastPushTime).count();
                if (sincePush >= g_wxpusher.pushInterval) {
                    std::string toPush;
                    {
                        std::lock_guard<std::mutex> lock(g_pendingLogsMutex);
                        toPush = g_pendingLogs;
                        g_pendingLogs.clear();
                    }
                    if (!toPush.empty()) {
                        pushMessage(g_wxpusher.spt, toPush, 2); // HTML，支持颜色
                    }
                    lastPushTime = now;
                }
            }
            else {
                // 即时推送：有消息就推
                std::string toPush;
                {
                    std::lock_guard<std::mutex> lock(g_pendingLogsMutex);
                    toPush = g_pendingLogs;
                    g_pendingLogs.clear();
                }
                if (!toPush.empty()) {
                    pushMessage(g_wxpusher.spt, toPush, 2); // HTML，支持颜色
                }
            }
        }

        // 短暂 sleep，避免忙等
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    // 任务完成时，handleWsMessage 已在 MaaTaskerPostStop 里同步 flush 剩余日志，这里不再收尾
}

void startPushThread()
{
    if (g_pushThreadRunning.exchange(true)) {
        return; // 已启动
    }
    std::thread(pushThreadFunc).detach();
    std::thread(wsThreadFunc).detach();
}
}

// ===== custom action：读取配置 + 测试推送 =====
MaaBool wxPusherAct(
    MaaContext* context,
    MaaTaskId task_id,
    const char* node_name,
    const char* custom_action_name,
    const char* custom_action_param,
    MaaRecoId reco_id,
    const MaaRect* box,
    void* trans_arg)
{
    auto attach = getNodeAttach(context, node_name);

    g_wxpusher.spt = attach.get("spt", json::value("")).as_string();
    g_wxpusher.pushInterval = attach.get("push_interval", json::value(5)).as_integer();
    g_wxpusher.stuckInterval = attach.get("stuck_interval", json::value(30)).as_integer();
    g_wxpusher.mode = attach.get("mode", json::value("instant")).as_string();
    g_wxpusher.enabled = !g_wxpusher.spt.empty();

    if (!g_wxpusher.enabled) {
        LogUtils::info("WxPusher: 未配置 SPT，跳过消息推送（请去 wxpusher 扫码获取 SPT 填入配置）");
        return true;
    }

    // 加载任务名映射（interface.json 的 task.label，与 MXU 界面一致）
    loadTaskLabels();

    // 推送开启提示
    bool ok = pushMessage(g_wxpusher.spt, "MaaDxcb3消息推送功能已开启");
    LogUtils::debug(ok ? "WxPusher: 已推送开启提示" : "WxPusher: 开启提示推送失败，请检查 SPT");

    // 启动后台推送线程，并同步等 WebSocket 连上（避免漏掉连接前的任务事件）
    g_wsConnected = false;
    startPushThread();
    for (int i = 0; i < 50 && !g_wsConnected && g_pushThreadRunning; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return true;
}

void registerCustomWxPusher(MaaResource* res, void* user_data)
{
    registerCustomAction(res, "WxPusher", wxPusherAct, user_data);
}

void waitWxPusherFinish()
{
    // 任务结束（agent 断开后由 main 调用）：同步 flush 剩余日志 + 推送完成通知，再停推送线程
    if (g_wxpusher.enabled && !g_wxpusher.spt.empty()) {
        std::string toPush;
        {
            std::lock_guard<std::mutex> lock(g_pendingLogsMutex);
            toPush = g_pendingLogs;
            g_pendingLogs.clear();
        }
        // pendingLogs 已是 HTML 格式（<br> 换行、<span> 颜色），去掉末尾多余的 <br>
        while (!toPush.empty()) {
            size_t n = toPush.size();
            if (n >= 4 && toPush.substr(n - 4) == "<br>") {
                toPush.erase(n - 4);
            }
            else {
                break;
            }
        }
        LogEntry log;
        while (LogUtils::tryPopLog(log)) {
            if (!toPush.empty()) {
                toPush += "<br>";
            }
            std::string line = escapeHtml(log.text);
            if (!log.color.empty()) {
                line = "<span style=\"color:" + log.color + "\">" + line + "</span>";
            }
            toPush += line;
        }

        // 完成通知放最后，保持整体时间递增
        if (!toPush.empty()) {
            toPush += "<br>";
        }
        toPush += nowTime() + " 任务已全部运行完成，推送功能已关闭";

        pushMessage(g_wxpusher.spt, toPush, 2); // HTML
    }
    g_pushThreadRunning = false;
}
