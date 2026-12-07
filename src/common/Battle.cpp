#include "common/Comm.h"

using namespace std::string_literals;

// 每次战斗的伤害（原始 OCR 字符串）
static std::vector<std::string> g_challengeDamages;
// 当前挑战的战斗序号（ResetChallengeData 重置，每次战斗开始 +1）
static int g_battleIndex = 0;
// BOSS 阶段第一个动作是否已暂停过（用于"BOSS 第一个动作暂停，后续不暂停"）
static bool g_bossFirstActionPaused = false;
// 是否进入过小怪阶段（用于区分"刚进战斗还没识别到小怪"和"已进入 BOSS 阶段"）
static bool g_enteredMobStage = false;
// 是否首次进战斗动作（所有进阶策略第一次进战斗的第一个动作都暂停，刚进战斗可能卡顿导致动作失败）
static bool g_firstActionInBattle = true;
// 当前时间是否为正计时（屏幕中间时间从 0 增长，而非左上角倒计时）
static bool g_isCountUpTime = false;

// BOSS 筛选配置（进 BOSS 第一次暂停时识别 BOSS，按配置决定打/不打）
struct BossFilterConfig
{
    bool enabled = false;
    std::string mode = "only"; // only=只打选中的BOSS，not=不打选中的BOSS
    std::map<std::string, bool> bosses; // BOSS节点名 -> 是否选中
};
static BossFilterConfig g_bossFilter;
// 进 BOSS 第一次暂停后需要做 BOSS 筛选识别（识别必须在暂停成功之后）
static bool g_pendingBossFilter = false;

// 14 个 BOSS 节点名（与 SoulTomb.json 的 SoulTombBossFilter any_of 一致）
static const char* kSoulTombBossNames[] = {
    "SoulTombBossLahezan",
    "SoulTombBossTaliesi",
    "SoulTombBossManzudoushi",
    "SoulTombBossFubaihonglong",
    "SoulTombBossJianglinzhizhao",
    "SoulTombBossYuanjinglingzhu",
    "SoulTombBossDongzhihaojiao",
    "SoulTombBossHuosang",
    "SoulTombBossZhanzhengkuilei",
    "SoulTombBossKabala",
    "SoulTombBossGujinglingxianfeng",
    "SoulTombBossLierishenpanzhe",
    "SoulTombBossBaoliekuilei",
    "SoulTombBossLiegou",
};

// 提取数字（去掉逗号等非数字字符）
static std::string extractDigits(const std::string& s)
{
    std::string digits;
    for (char c : s) {
        if (c >= '0' && c <= '9') {
            digits += c;
        }
    }
    return digits;
}

// 去掉前导零
static std::string trimLeadingZeros(const std::string& s)
{
    size_t pos = s.find_first_not_of('0');
    if (pos == std::string::npos) {
        return "0";
    }
    return s.substr(pos);
}

// 数字字符串比较：a > b（纯字符串比较，避免数值溢出）
static bool numStrGreater(const std::string& a, const std::string& b)
{
    std::string da = trimLeadingZeros(a);
    std::string db = trimLeadingZeros(b);
    if (da.size() != db.size()) {
        return da.size() > db.size();
    }
    return da > db;
}

// 大数字字符串除以 divisor，保留两位小数，返回 "商.两位小数"
// divisor 最大 1e8，余数 < 1e8，余数*100 < 1e10，long long 不会溢出
static std::string divideForUnit(const std::string& num, long long divisor)
{
    std::string quotient;
    long long remainder = 0;
    for (char c : num) {
        remainder = remainder * 10 + (c - '0');
        quotient += char('0' + (remainder / divisor));
        remainder %= divisor;
    }
    quotient = trimLeadingZeros(quotient);
    long long frac = (remainder * 100) / divisor;
    std::string fracStr = toStr(frac);
    if (fracStr.size() < 2) {
        fracStr = std::string(2 - fracStr.size(), '0') + fracStr;
    }
    return quotient + "." + fracStr;
}

// 伤害格式化：原数字 + 简写（亿/万，保留两位小数），纯字符串处理避免数值溢出
static std::string formatDamage(const std::string& raw)
{
    std::string digits = trimLeadingZeros(extractDigits(raw));
    if (digits.empty() || digits == "0") {
        return raw;
    }
    if (numStrGreater(digits, "99999999")) { // >= 1亿
        return fmt("%1(%2亿)", digits, divideForUnit(digits, 100'000'000LL));
    }
    if (numStrGreater(digits, "9999")) { // >= 1万
        return fmt("%1(%2万)", digits, divideForUnit(digits, 10000LL));
    }
    return digits;
}

// 解析 "分:秒" 文本为总秒数
static int parseTimeText(const std::string& text)
{
    auto colon = text.find(':');
    if (colon != std::string::npos) {
        return std::atoi(text.substr(0, colon).c_str()) * 60 + std::atoi(text.substr(colon + 1).c_str());
    }
    std::string digits;
    for (char c : text) {
        if (c >= '0' && c <= '9') {
            digits += c;
        }
    }
    return digits.empty() ? -1 : std::atoi(digits.c_str());
}

static int readRemainingTime(MaaContext* context)
{
    g_isCountUpTime = false;
    ScreenCap cap(context);

    // 左上角时间（倒计时）
    std::string text = ocrText(context, cap.img, "BattleTimeInLeftUpScreenRec", "{}", nullptr);
    if (!text.empty()) {
        return parseTimeText(text);
    }

    // 屏幕中间时间（正计时，从 0 增长）
    text = ocrText(context, cap.img, "BattleTimeInCenterScreenRec", "{}", nullptr);
    if (!text.empty()) {
        g_isCountUpTime = true;
        return parseTimeText(text);
    }

    return -1;
}

// 豆子 ROI（从左到右），恢复方向为右→左，左边满则右边全满
static const MaaRect kBeanRois[6] = {
    { 532, 1232, 26, 25 }, { 561, 1232, 25, 25 }, { 589, 1232, 26, 25 },
    { 619, 1232, 25, 25 }, { 647, 1232, 26, 25 }, { 676, 1232, 26, 25 },
};

static int getBeanCount(MaaContext* context, int beanColorCount = 400)
{
    ScreenCap cap(context);
    // 从左到右逐个检测，找到第一个满豆，右边全满
    for (int i = 0; i < 6; ++i) {
        char json[512];
        snprintf(
            json,
            sizeof(json),
            R"({"beanCount":{"recognition":"ColorMatch","method":40,"roi":[%d,%d,%d,%d],)"
            R"("lower":[%d,%d,%d],"upper":[%d,%d,%d],"count":%d,"connected":true}})",
            kBeanRois[i].x,
            kBeanRois[i].y,
            kBeanRois[i].width,
            kBeanRois[i].height,
            g_user_battle.configParam.beanColorLower[0],
            g_user_battle.configParam.beanColorLower[1],
            g_user_battle.configParam.beanColorLower[2],
            g_user_battle.configParam.beanColorUpper[0],
            g_user_battle.configParam.beanColorUpper[1],
            g_user_battle.configParam.beanColorUpper[2],
            beanColorCount);

        auto detailBuf = MaaStringBufferCreate();
        if (!doRecognition(context, cap.img, "beanCount", json, nullptr, detailBuf)) {
            MaaStringBufferDestroy(detailBuf);
            continue;
        }

        std::string detail(MaaStringBufferGet(detailBuf), MaaStringBufferSize(detailBuf));
        MaaStringBufferDestroy(detailBuf);
        if (!json::parse(detail).value_or(json::value { })["filtered"].as_array().empty()) {
            return 6 - i; // 右边全满
        }
    }
    return 0;
}

// 用模板识别节点（SixthBeanCount~FirstBeanCount）统计豆子数，逻辑同 getBeanCount
static int getBeanCountByTemplate(MaaContext* context)
{
    ScreenCap cap(context);
    static const char* kBeanTaskNames[6] = {
        "SixthBeanCount", "FifthBeanCount", "FourthBeanCount", "ThirdBeanCount", "SecondBeanCount", "FirstBeanCount",
    };
    for (int i = 0; i < 6; ++i) {
        if (doRecognition(context, cap.img, kBeanTaskNames[i], "{}", nullptr, nullptr)) {
            return 6 - i; // 第6个满=6豆，第1个满=1豆
        }
    }
    return 0;
}

// 判断是否没豆子：识别第 1 个豆子（最右，最先满），没识别到就是空（0 豆）
static bool isBeanEmpty(MaaContext* context)
{
    ScreenCap cap(context);
    return !doRecognition(context, cap.img, "FirstBeanCount", "{}", nullptr, nullptr);
}

// 检测第 6 个豆子（最左，恢复方向右→左最后恢复满）是否接近满
static bool isSixthBeanNearlyFull(MaaContext* context)
{
    ScreenCap cap(context);
    char json[512];
    snprintf(
        json,
        sizeof(json),
        R"({"beanCount":{"recognition":"ColorMatch","method":40,"roi":[%d,%d,%d,%d],)"
        R"("lower":[%d,%d,%d],"upper":[%d,%d,%d],"count":%d,"connected":true}})",
        kBeanRois[0].x,
        kBeanRois[0].y,
        kBeanRois[0].width,
        kBeanRois[0].height,
        g_user_battle.configParam.beanColorLower[0],
        g_user_battle.configParam.beanColorLower[1],
        g_user_battle.configParam.beanColorLower[2],
        g_user_battle.configParam.beanColorUpper[0],
        g_user_battle.configParam.beanColorUpper[1],
        g_user_battle.configParam.beanColorUpper[2],
        300);

    auto detailBuf = MaaStringBufferCreate();
    if (!doRecognition(context, cap.img, "beanCount", json, nullptr, detailBuf)) {
        MaaStringBufferDestroy(detailBuf);
        return false;
    }
    std::string detail(MaaStringBufferGet(detailBuf), MaaStringBufferSize(detailBuf));
    MaaStringBufferDestroy(detailBuf);
    return !json::parse(detail).value_or(json::value { })["filtered"].as_array().empty();
}

// 判断第6个豆子是否接近满（用 NearrSixthBeanCount 模板识别）
static bool isBeanNearlyFull(MaaContext* context)
{
    ScreenCap cap(context);
    return doRecognition(context, cap.img, "NearrSixthBeanCount", "{}", nullptr, nullptr);
}

static bool isSkillReady(MaaContext* context, int skillType, MaaRect* outBox)
{
    const char* recoName = nullptr;
    if (skillType == Skill_Xiaoqing) {
        recoName = "XiaoqingSkillReady";
    }
    if (recoName == nullptr) {
        return false;
    }

    ScreenCap cap(context);
    auto id = MaaContextRunRecognition(context, recoName, "{}", cap.img);
    if (id == MaaInvalidId) {
        return false;
    }
    MaaBool hit = false;
    MaaRect box;
    MaaTaskerGetRecognitionDetail(MaaContextGetTasker(context), id, nullptr, nullptr, &hit, &box, nullptr, nullptr, nullptr);
    if (hit && outBox) {
        outBox->x = box.x + box.width / 2;
        outBox->y = box.y + box.height / 2;
    }
    return hit;
}

static void closeBattlePopup(MaaContext* context);

static bool useSkill(MaaContext* context, const MaaRect& skillPoint)
{
    closeBattlePopup(context); // 释放技能前检测并关闭弹框

    auto* ctrl = MaaTaskerGetController(MaaContextGetTasker(context));
    auto id = MaaControllerPostClick(ctrl, skillPoint.x, skillPoint.y);
    MaaControllerWait(ctrl, id);
    Sleep(200);

    MaaRect releaseBox;
    if (!waitUntilRecognitionSuccess(context, "UseSkill", "{}", &releaseBox, nullptr, 1000)) {
        return false;
    }
    // waitUntilRecognitionSuccess 内部会重新获取 controller，之前的 ctrl 已失效，需重新取
    ctrl = MaaTaskerGetController(MaaContextGetTasker(context));
    auto rid = MaaControllerPostClick(ctrl, releaseBox.x + releaseBox.width / 2, releaseBox.y + releaseBox.height / 2);
    MaaControllerWait(ctrl, rid);
    Sleep(1500);
    return true;
}

bool isInBattle(MaaContext* context)
{
    for (int i = 0; i < 20; ++i) {
        ScreenCap cap(context);
        if (doRecognition(context, cap.img, "InBattle", { }, nullptr, nullptr)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return false;
}

// 判断战斗是否结束，返回结算界面的继续按钮位置
static bool isBattleEnd(MaaContext* context)
{
    ScreenCap cap(context);
    auto* tasker = MaaContextGetTasker(context);
    auto id = MaaContextRunRecognition(context, "InBattleResult", "{}", cap.img);
    if (id == MaaInvalidId) {
        return false;
    }
    MaaBool hit = false;
    MaaTaskerGetRecognitionDetail(tasker, id, nullptr, nullptr, &hit, nullptr, nullptr, nullptr, nullptr);
    if (hit) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return hit;
}

static BattleCryDecision decideCry(int beanCount, int remaining, DWORD lastCryTick, DWORD now)
{
    if (beanCount <= 0) {
        return BATTLE_CRY_NONE;
    }

    // 满豆无条件吼
    if (g_user_battle.cryAnywayThreshold > 0 && beanCount >= g_user_battle.cryAnywayThreshold) {
        return BATTLE_CRY_NORMAL;
    }

    // burst：最后 burstSeconds 秒，无论策略全部吼完。
    // 正计时场景（屏幕中间时间从 0 增长）不按剩余时间判断爆发，否则一上来就误判为爆发
    if (!g_isCountUpTime && g_user_battle.burstSeconds > 0 && remaining >= 0 && remaining <= g_user_battle.burstSeconds) {
        return BATTLE_CRY_BURST;
    }

    // 超过保留数才吼，受 CD 限制
    if (beanCount > g_user_battle.reserve) {
        if (lastCryTick == 0) {
            return BATTLE_CRY_NORMAL;
        }
        int sinceLast = (int)((now - lastCryTick) / 1000);
        if (sinceLast >= g_user_battle.cryInterval) {
            return BATTLE_CRY_NORMAL;
        }
    }

    return BATTLE_CRY_NONE;
}

static void adjustBattleSpeed(MaaContext* context)
{
    ScreenCap cap(context);
    MaaRect box;
    if (doRecognition(context, cap.img, "Is2XSpeed", "{}", &box, nullptr)) {
        return; // 已经是 2 倍速，不点
    }
    auto* ctrl = MaaTaskerGetController(MaaContextGetTasker(context));
    auto id = MaaControllerPostClick(ctrl, 40, 39); // target [23,23,33,32] 中心
    MaaControllerWait(ctrl, id);
}

static bool exitLoop(MaaContext* context)
{
    if (MaaTaskerStopping(MaaContextGetTasker(context)) || isBattleEnd(context)) {
        return true;
    }
    
    return false;
};

static void pauseBattle(MaaContext* context)
{
    while (true) {
        ScreenCap cap(context);
        if (exitLoop(context)) {
            return;
        }
        if (doRecognition(context, cap.img, "BattlePaused", "{}", nullptr, nullptr)) {
            return;
        }
        MaaContextRunTask(context, "PauseBattle", "{}");
    }
}

static void ResumeBattle(MaaContext* context)
{
    while (true) {
        ScreenCap cap(context);
        if (exitLoop(context)) {
            return;
        }
        
        if (doRecognition(context, cap.img, "BattleResumed", "{}", nullptr, nullptr)) {
            return;
        }
        if (doRecognition(context, cap.img, "BattlePaused", "{}", nullptr, nullptr)) {
            MaaContextRunTask(context, "ResumeBattle", "{}");
        }
    }
}

static void pauseAndResumeBattle(MaaContext* context)
{
    while (true) {
        ScreenCap cap(context);
        if (exitLoop(context)) {
            return;
        }
        if (doRecognition(context, cap.img, "BattlePaused", "{}", nullptr, nullptr)) {
            ResumeBattle(context);
            return;
        }
        MaaContextRunTask(context, "PauseBattle", "{}");
    }
}

// 复活角色：单帧检测到角色死亡且还有免费复活次数时，点击复活按钮（非阻塞）
static void reviveDeadRole(MaaContext* context, const MaaImageBuffer* img)
{
    MaaRect deadBox;
    if (!doRecognition(context, img, "RoleDead", "{}", &deadBox, nullptr)) {
        return;
    }
    // 还有免费复活次数才复活
    if (!doRecognition(context, img, "BattleFreeReviveCount", "{}", nullptr, nullptr)) {
        return;
    }

    pauseBattle(context);

    auto* ctrl = MaaTaskerGetController(MaaContextGetTasker(context));
    auto id = MaaControllerPostClick(ctrl, deadBox.x, deadBox.y);
    MaaControllerWait(ctrl, id);
    Sleep(200);

    // 复活后若停留在角色信息页，说明复活误匹配了，按 Esc 关闭并恢复战斗
    ScreenCap pauseCap(context);
    if (doRecognition(context, pauseCap.img, "InBattleRoleInfoPage", "{}", nullptr, nullptr)) {
        MaaContextRunTask(context, "PressEsc", "{}");
        MaaContextRunTask(context, "ResumeBattle", "{}");
    }
}

static bool isMobStage(MaaContext* context);
static bool checkBossFilterAfterPause(MaaContext* context);

static void closeBattlePopup(MaaContext* context)
{
    ScreenCap cap(context);
    if (doRecognition(context, cap.img, "ConfirmButton", "{}", nullptr, nullptr)) {
        MaaContextRunTask(context, "BattlePopup", "{}");
    }
}

// 暂停后吼
static void pauseBattleCry(MaaContext* context, int cryColumn, int count)
{
    // cryColumn 是 1 起始（1/2/3=第几列），cryCols 是 0 起始数组，需 -1
    if (cryColumn <= 0 || cryColumn > 3) {
        return;
    }
    auto col = g_user_battle.configParam.cryCols[cryColumn - 1];
    if (col.beginX == 0 && col.beginY == 0) {
        return;
    }
    int cryCount = 0;
    while (true) {
        if (exitLoop(context)) {
            return;
        }
        ScreenCap cap(context);
        reviveDeadRole(context,cap.img);
        closeBattlePopup(context);
        pauseBattle(context);
        if (!checkBossFilterAfterPause(context)) {
            return; // 不满足 BOSS 筛选，已退出战斗
        }
        if (doRecognition(context, cap.img, "BattlePaused", "{}", nullptr, nullptr)) {
            auto ctrl = MaaTaskerGetController(MaaContextGetTasker(context));
            auto s = MaaControllerPostSwipe(ctrl, col.beginX, col.beginY, col.endX, col.endY, col.duration);
            MaaControllerWait(ctrl, s);
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            closeBattlePopup(context); // 战吼后处理弹框
            if (++cryCount == count) {
                return;
            }
        }
    }
}

// 战吼到豆子为 0（needPause 决定每次吼前是否暂停）
static void quickBattleCryImpl(MaaContext* context, int cryColumn, bool needPause)
{
    if (cryColumn <= 0 || cryColumn > 3) {
        return;
    }
    auto col = g_user_battle.configParam.cryCols[cryColumn - 1];
    if (col.beginX == 0 && col.beginY == 0) {
        return;
    }
    int beanEmptyCount = 0;
    while (true) {
        if (exitLoop(context)) {
            return;
        }
        ScreenCap cap(context);
        reviveDeadRole(context,cap.img);
        closeBattlePopup(context);
        if (needPause) {
            pauseBattle(context);
        }
        auto ctrl = MaaTaskerGetController(MaaContextGetTasker(context));
        auto s = MaaControllerPostSwipe(ctrl, col.beginX, col.beginY, col.endX, col.endY, col.duration);
        MaaControllerWait(ctrl, s);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        int beanCnt = getBeanCountByTemplate(context);
        if (beanCnt < 1) {
            ++beanEmptyCount;
            if (beanEmptyCount == 4) {
                return;
            }
        }
        else {
            beanEmptyCount = 0;
        }
    }
}

// 快速战吼（不暂停）
static void quickBattleCry(MaaContext* context, int cryColumn)
{
    quickBattleCryImpl(context, cryColumn, false);
}

// 暂停后战吼到豆子为 0
static void pauseQuickBattleCry(MaaContext* context, int cryColumn)
{
    quickBattleCryImpl(context, cryColumn, true);
}

static void battleCry(MaaContext* context, int cryColumn, int beanCountBeforeCry, bool check = false)
{
    // cryColumn 是 1 起始（1/2/3=第几列），cryCols 是 0 起始数组，需 -1
    if (cryColumn <= 0 || cryColumn > 3) {
        return;
    }
    auto col = g_user_battle.configParam.cryCols[cryColumn - 1];
    if (col.beginX == 0 && col.beginY == 0) {
        return;
    }

    while (true) {
        if (isBattleEnd(context)) {
            return;
        }
        ScreenCap cap(context);
        reviveDeadRole(context, cap.img);
        closeBattlePopup(context);
        auto ctrl = MaaTaskerGetController(MaaContextGetTasker(context));
        auto s = MaaControllerPostSwipe(ctrl, col.beginX, col.beginY, col.endX, col.endY, col.duration);
        MaaControllerWait(ctrl, s);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        s = MaaControllerPostSwipe(ctrl, col.beginX, col.beginY, col.endX, col.endY, col.duration);
        MaaControllerWait(ctrl, s);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        closeBattlePopup(context); // 战吼后处理弹框

        if (!check) {
            std::this_thread::sleep_for(std::chrono::milliseconds(900));
            return;
        }
        // 战吼后豆子没少，可能吼失败了，再吼一次
        int beanCountAfterCry = getBeanCountByTemplate(context);
        if (beanCountAfterCry < beanCountBeforeCry) {
            std::this_thread::sleep_for(std::chrono::milliseconds(900));
            return;
        }
    }
}

// ===== 进阶战斗策略执行（网页生成编码解析）=====

// 识别当前是否小怪阶段（BOSS 阶段 = 非小怪，SoulTombBossStage 定义为 inverse 小怪，
// 但 doRecognition 不处理 inverse，故 BOSS 判断统一用 isMobStage 的否定）
static bool isMobStage(MaaContext* context)
{
    ScreenCap cap(context);
    return doRecognition(context, cap.img, "SoulTombMobStage", { }, nullptr, nullptr);
}

// 识别当前 BOSS，返回命中的 BOSS 节点名（空表示未命中）
static std::string recognizeCurrentBoss(MaaContext* context)
{
    ScreenCap cap(context);
    auto detailBuf = MaaStringBufferCreate();
    if (!doRecognition(context, cap.img, "SoulTombBossFilter", "{}", nullptr, detailBuf)) {
        MaaStringBufferDestroy(detailBuf);
        return "";
    }
    std::string detail(MaaStringBufferGet(detailBuf), MaaStringBufferSize(detailBuf));
    MaaStringBufferDestroy(detailBuf);
    auto j = json::parse(detail);
    if (!j || !j->is_array()) {
        return "";
    }
    const auto& arr = j->as_array();
    if (arr.empty()) {
        return "";
    }
    const auto& last = arr.at(arr.size() - 1);
    if (last.is_object()) {
        return last.get("name", json::value("")).as_string();
    }
    return "";
}

// 根据配置判断当前 BOSS 是否要打
static bool shouldFightCurrentBoss(MaaContext* context)
{
    std::string boss = recognizeCurrentBoss(context);
    bool selected = false;
    if (!boss.empty()) {
        auto it = g_bossFilter.bosses.find(boss);
        if (it != g_bossFilter.bosses.end()) {
            selected = it->second;
        }
    }
    bool fight;
    if (g_bossFilter.mode == "only") {
        fight = selected; // 只打选中的 BOSS
    }
    else {
        fight = !selected; // 不打选中的 BOSS
    }
    return fight;
}

// 暂停成功后，做 BOSS 筛选识别（仅在进 BOSS 第一次暂停后触发）
// 返回 false 表示不满足筛选条件、已退出战斗（调用方不要再执行动作）
static bool checkBossFilterAfterPause(MaaContext* context)
{
    if (!g_pendingBossFilter) {
        return true;
    }
    g_pendingBossFilter = false;
    if (!g_bossFilter.enabled) {
        return true;
    }
    if (!shouldFightCurrentBoss(context)) {
        MaaContextRunTask(context, "QuitBattle", "{}");
        return false;
    }
    return true;
}

// 判断当前动作是否需要先暂停战斗：
// 首次进战斗第一个动作暂停；打桩不暂停；魂墓小怪阶段都暂停、BOSS 阶段第一个动作暂停后续不暂停、刚进战斗没识别到小怪时保守暂停
static bool shouldPauseBeforeAction(MaaContext* context, BattleStage stage)
{
    // 首次进战斗第一个动作暂停（刚进战斗可能卡顿，第一个动作容易失败），一场战斗只一次
    if (g_firstActionInBattle) {
        g_firstActionInBattle = false;
        return true;
    }
    // 打桩不分阶段，不暂停
    if (stage == BattleStage::Dps) {
        return false;
    }
    if (isMobStage(context)) {
        g_enteredMobStage = true;
        return true;
    }
    // 还没进入过小怪阶段：刚进战斗或识别不到，保守暂停
    if (!g_enteredMobStage) {
        return true;
    }
    // 已进入过小怪阶段，现在非小怪 = BOSS 阶段：第一个动作暂停，后续不暂停
    if (!g_bossFirstActionPaused) {
        g_bossFirstActionPaused = true;
        // 标记暂停成功后需要做 BOSS 筛选识别（识别必须在暂停成功之后）
        g_pendingBossFilter = true;
        return true;
    }
    return false;
}

// 暂停后放技能
static bool pauseUseSkill(MaaContext* context, const MaaRect& skillPoint)
{
    pauseBattle(context);
    if (!checkBossFilterAfterPause(context)) {
        return false; // 不满足 BOSS 筛选，已退出战斗
    }
    return useSkill(context, skillPoint);
}


// 判断单个触发条件：条件是否满足
static bool checkTriggerCondition(MaaContext* context, const TriggerCondition& cond, int beanCount, int remaining, BattleStage stage)
{
    switch (cond.type) {
    case TriggerType::Time:
        // "时间"指左上角显示的剩余时间（倒计时），剩余 <= 配置值时触发
        return remaining >= 0 && remaining <= cond.value;
    case TriggerType::Bean:
        if (cond.value >= 6) {
            // 满豆：第 6 个豆子提前触发
            return beanCount >= 6 || (beanCount >= 5 && isBeanNearlyFull(context));
        }
        return beanCount >= cond.value;
    case TriggerType::Mob:
        // 暖机跨阶段：忽略阶段条件（视为满足），其余阶段按实际识别判断
        if (stage == BattleStage::Warmup) {
            return true;
        }
        return isMobStage(context);
    case TriggerType::Boss:
        if (stage == BattleStage::Warmup) {
            return true;
        }
        return !isMobStage(context); // BOSS = 非小怪（inverse 小怪）
    case TriggerType::None:
        return true;
    case TriggerType::WaitSkill:
        return isSkillReady(context, Skill_Xiaoqing, nullptr);
    }
    return false;
}

// 判断策略的所有触发条件是否满足（多个为"且"关系）
static bool checkRuleTriggered(MaaContext* context, const BattleRule& rule, int beanCount, int remaining, BattleStage stage)
{
    if (rule.triggers.empty()) {
        return false;
    }
    for (const auto& cond : rule.triggers) {
        if (!checkTriggerCondition(context, cond, beanCount, remaining, stage)) {
            return false;
        }
    }
    return true;
}

// 执行策略动作（战吼/技能），返回是否成功执行
static bool executeRuleAction(MaaContext* context, const BattleRule& rule, int beanCount, BattleStage stage)
{
    if (rule.action == RuleAction::Skill) {
        MaaRect skillBox;
        if (!isSkillReady(context, rule.skill, &skillBox)) {
            return false;
        }
        if (shouldPauseBeforeAction(context, stage)) {
            return pauseUseSkill(context, skillBox);
        }
        return useSkill(context, skillBox);
    }

    int cryCount = rule.count; // -1 表示"最大"
    if (cryCount < 0) {
        // 最大：吼到豆子为 0
        if (shouldPauseBeforeAction(context, stage)) {
            pauseQuickBattleCry(context, rule.column);
        }
        else {
            quickBattleCry(context, rule.column);
        }
        return true;
    }

    for (int i = 0; i < cryCount; ++i) {
        if (exitLoop(context)) {
            return false;
        }
        int curBean = 0;
        while ((curBean = getBeanCountByTemplate(context)) < 1) {
            if (exitLoop(context)) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        // 每次战吼前按阶段判断是否暂停
        if (shouldPauseBeforeAction(context, stage)) {
            pauseBattleCry(context, rule.column, 1);
        }
        else {
            battleCry(context, rule.column, curBean);
        }
    }
    return true;
}

// 阶段名（用于日志）
static const char* battleStageName(BattleStage stage)
{
    switch (stage) {
    case BattleStage::Warmup:
        return "暖机";
    case BattleStage::Mob:
        return "小怪";
    case BattleStage::Boss:
        return "BOSS";
    case BattleStage::Dps:
        return "打桩";
    }
    return "";
}

// 打印一组规则摘要（debug 开启时）
static void logRuleListSummary(const std::vector<BattleRule>& rules, BattleStage stage)
{
    const char* stageName = battleStageName(stage);

    for (size_t i = 0; i < rules.size(); ++i) {
        const BattleRule& rule = rules[i];

        std::string title;
        if (stageName[0] != '\0') {
            title = rule.enabled ? fmt("[%1]策略%2", stageName, i + 1) : fmt("[%1]策略%2[停用]", stageName, i + 1);
        }
        else {
            title = rule.enabled ? fmt("策略%1", i + 1) : fmt("策略%1[停用]", i + 1);
        }

        std::string triggerDesc;
        for (size_t ti = 0; ti < rule.triggers.size(); ++ti) {
            const TriggerCondition& cond = rule.triggers[ti];
            if (ti > 0) {
                triggerDesc += " 且 ";
            }
            switch (cond.type) {
            case TriggerType::Time:
                triggerDesc += fmt("第%1秒", cond.value);
                break;
            case TriggerType::Bean:
                triggerDesc += fmt("豆子>=%1", cond.value);
                break;
            case TriggerType::Mob:
                triggerDesc += "小怪阶段";
                break;
            case TriggerType::Boss:
                triggerDesc += "BOSS阶段";
                break;
            case TriggerType::None:
                triggerDesc += "无";
                break;
            case TriggerType::WaitSkill:
                triggerDesc += "技能就绪";
                break;
            }
        }

        if (rule.action == RuleAction::Skill) {
            LogUtils::info(fmt("%1: 使用技能, 触发条件：[%2]", title, triggerDesc));
        }
        else {
            std::string countDesc = (rule.count < 0) ? "最大" : toStr(rule.count);
            std::string loopDesc = (rule.loop < 0) ? "最大" : toStr(rule.loop);
            LogUtils::info(fmt("%1: 战吼第%2列%3次, 循环%4次, 触发条件[%5]", title, rule.column, countDesc, loopDesc, triggerDesc));
        }
    }
}

// 输出解析后的战斗策略摘要（debug 开启时）
static void logStrategySummary(const BattleStrategyConfig& strategy)
{
    if (strategy.mode == BattleMode::SoulTomb) {
        LogUtils::info(
            fmt("战斗策略解析: 魂墓策略(暖机%1条/小怪%2条/BOSS%3条)",
                strategy.warmupRules.size(), strategy.mobRules.size(), strategy.bossRules.size()));
        logRuleListSummary(strategy.warmupRules, BattleStage::Warmup);
        logRuleListSummary(strategy.mobRules, BattleStage::Mob);
        logRuleListSummary(strategy.bossRules, BattleStage::Boss);
    }
    else {
        LogUtils::info(fmt("战斗策略解析: 打桩策略, 策略数量:%1", strategy.rules.size()));
        logRuleListSummary(strategy.rules, BattleStage::Dps);
    }
}

// 进阶战斗策略主循环
// 执行一组规则（顺序执行，loop 完成才下一条），直到全部完成或战斗结束/停止
static void runRuleList(MaaContext* context, const std::vector<BattleRule>& rules, BattleStage stage)
{
    std::vector<int> executedLoops(rules.size(), 0);
    size_t activeRule = 0;

    while (true) {
        if (exitLoop(context)) {
            return;
        }
        ScreenCap cap(context);
        reviveDeadRole(context, cap.img);
        closeBattlePopup(context); // 等待触发条件期间也检测并关闭弹框

        int remaining = readRemainingTime(context);
        if (remaining == -1) {
            continue;
        }
        int beanCount = getBeanCountByTemplate(context);

        // 跳过停用或已完成（loop 次数达到）的策略，只处理当前活跃策略
        while (activeRule < rules.size()) {
            const BattleRule& rule = rules[activeRule];
            if (!rule.enabled || (rule.loop >= 0 && executedLoops[activeRule] >= rule.loop)) {
                ++activeRule;
            }
            else {
                break;
            }
        }

        // 该组规则全部执行完
        if (activeRule >= rules.size()) {
            return;
        }

        const BattleRule& rule = rules[activeRule];
        if (!checkRuleTriggered(context, rule, beanCount, remaining, stage)) {
            // 小怪阶段的规则：带"小怪阶段"条件但已进入 BOSS，该条件永不满足，跳过避免卡死
            // 暖机阶段跨阶段，不做此跳过（暖机规则会忽略 Mob/Boss 条件，正常执行完）
            if (stage == BattleStage::Mob) {
                bool mobExpired = false;
                for (const auto& cond : rule.triggers) {
                    if (cond.type == TriggerType::Mob && !isMobStage(context)) {
                        mobExpired = true;
                        break;
                    }
                }
                if (mobExpired) {
                    ++activeRule;
                }
            }
            continue;
        }

        if (g_battle_strategy_debug) {
            const char* actionName = (rule.action == RuleAction::Skill) ? "技能" : "战吼";
            LogUtils::info(
                fmt("战斗决策[%1]: 策略%2触发，执行%3(当前豆子数量:%4, 剩余时间:%5秒)", battleStageName(stage), activeRule + 1, actionName, beanCount, remaining));
        }
        if (executeRuleAction(context, rule, beanCount, stage)) {
            executedLoops[activeRule]++;
        }
    }
}

// 等待战斗结束
static void waitBattleEnd(MaaContext* context)
{
    while (true) {
        if (MaaTaskerStopping(MaaContextGetTasker(context))) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        if (isBattleEnd(context)) {
            return;
        }
    }
}

// 打桩策略
static bool runDpsStrategy(MaaContext* context, const BattleStrategyConfig& strategy)
{
    runRuleList(context, strategy.rules, BattleStage::Dps);
    waitBattleEnd(context);
    return true;
}

// 魂墓策略：暖机 → 判断小怪/BOSS → 执行对应阶段
static bool runSoulTombStrategy(MaaContext* context, const BattleStrategyConfig& strategy)
{
    // 1. 暖机阶段（无条件优先执行）
    runRuleList(context, strategy.warmupRules, BattleStage::Warmup);

    // 2. 暖机完成后判断当前阶段：连续识别 3 次、多数票，避免单次识别失败把"还在小怪"误判成 BOSS
    int mobVotes = 0;
    for (int i = 0; i < 3; ++i) {
        if (isMobStage(context)) {
            ++mobVotes;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }

    if (mobVotes >= 2) {
        // 小怪阶段，先执行小怪策略
        runRuleList(context, strategy.mobRules, BattleStage::Mob);

        // 等进入 BOSS 阶段（小怪阶段结束）
        while (isMobStage(context)) {
            if (exitLoop(context)) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        // 执行 BOSS 策略
        runRuleList(context, strategy.bossRules, BattleStage::Boss);
    }
    else {
        // 已经在 BOSS 阶段，直接执行 BOSS 策略
        runRuleList(context, strategy.bossRules, BattleStage::Boss);
    }

    waitBattleEnd(context);
    return true;
}

// 进阶战斗策略主循环
static bool runAdvancedStrategy(MaaContext* context, const BattleStrategyConfig& strategy)
{
    if (g_battle_strategy_debug) {
        logStrategySummary(strategy);
    }

    // 不在此处暂停战斗：暂停会导致豆子不恢复、等待触发条件时卡死。
    // 动作执行前由 shouldPauseBeforeAction 按阶段决定是否暂停（pauseUseSkill / pauseBattleCry）。

    if (strategy.mode == BattleMode::SoulTomb) {
        return runSoulTombStrategy(context, strategy);
    }
    return runDpsStrategy(context, strategy);
}

// 默认战斗策略：固定参数（reserve/cry_interval/burst_seconds/first_skill_time 等）驱动的战吼与技能
static bool runDefaultStrategy(MaaContext* context)
{
    if (g_user_battle.cryColumn == 0) {
        LogUtils::warn("当前服务器未配置战斗策略,在启动游戏任务中可进行配置");
        while (true) {
            if (MaaTaskerStopping(MaaContextGetTasker(context))) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            if (isBattleEnd(context)) {
                return true;
            }
        }
    }

    DWORD lastCryTick = 0;
    MaaRect skillBox { };
    DWORD startTick = GetTickCount();

    while (true) {
        if (MaaTaskerStopping(MaaContextGetTasker(context))) {
            return true;
        }
        ScreenCap cap(context);
        if (isBattleEnd(context)) {
            return true;
        }
        // 复活角色
        reviveDeadRole(context, cap.img);
        // 获取战斗剩余时间
        int remaining = readRemainingTime(context);
        if (remaining == -1) {
            continue;
        }
        // 获取当前豆子
        int beanCount = getBeanCountByTemplate(context);
        DWORD now = GetTickCount();

        auto cryDecision = decideCry(beanCount, remaining, lastCryTick, now);

        // 技能使用时间判断
        int battleElapsed = (int)((now - startTick) / 1000);
        if (isSkillReady(context, g_user_battle.skill, &skillBox) && g_user_battle.firstSkillTime > 0
            && battleElapsed >= g_user_battle.firstSkillTime) {
            if (beanCount >= 4) {
                // 豆子少于5不使用技能, 使用技能后连续吼两次
                if (useSkill(context, skillBox)) {
                    for (int i = 0; i < 2; ++i) {
                        battleCry(context, g_user_battle.cryColumn, beanCount);
                    }
                    lastCryTick = GetTickCount();
                    continue;
                }
            }
            else if (cryDecision == BATTLE_CRY_BURST && beanCount >= 2) {
                useSkill(context, skillBox); // burst 阶段有2个及以上豆子就使用技能
            }
            if (remaining >= 5) {
                continue;
            }
        }

        if (cryDecision == BATTLE_CRY_BURST) {
            // 最后几秒吼完所有豆子
            quickBattleCry(context, g_user_battle.cryColumn);
            continue;
        }

        if (cryDecision == BATTLE_CRY_NORMAL) {
            battleCry(context, g_user_battle.cryColumn, beanCount);
            lastCryTick = GetTickCount();
        }
    }
    return true;
}

MaaBool battleAI(
    MaaContext* context,
    MaaTaskId task_id,
    const char* node_name,
    const char* custom_action_name,
    const char* custom_action_param,
    MaaRecoId reco_id,
    const MaaRect* box,
    void* trans_arg)
{
    // attach 里的 quit_immediately 为 true 时，立即退出战斗（不走战吼/技能逻辑）
    auto attach = getNodeAttach(context, node_name);
    bool quitImmediately = attach.get("quit_immediately", json::value(false)).as_boolean();
    bool disable = attach.get("disable", json::value(false)).as_boolean();

    // 读取 BOSS 筛选配置
    g_bossFilter.enabled = attach.get("boss_filter", json::value(false)).as_boolean();
    g_bossFilter.mode = attach.get("boss_filter_mode", json::value("only")).as_string();
    g_bossFilter.bosses.clear();
    for (const char* name : kSoulTombBossNames) {
        g_bossFilter.bosses[name] = attach.get(name, json::value(false)).as_boolean();
    }
    if (quitImmediately) {
        MaaContextRunTask(context, "QuitBattle", "{}");
        return true;
    }
    if (disable) {
        // 禁用战斗策略,等待战斗结束
        while (true) {
            if (MaaTaskerStopping(MaaContextGetTasker(context))) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            if (isBattleEnd(context)) {
                return true;
            }
        }
    }

    if (!isInBattle(context)) {
        return false;
    }

    adjustBattleSpeed(context);

    // 每次进入战斗重置 BOSS 阶段第一个动作暂停标志、小怪阶段进入标志、首次动作标志、BOSS筛选待处理标志
    g_bossFirstActionPaused = false;
    g_enteredMobStage = false;
    g_firstActionInBattle = true;
    g_pendingBossFilter = false;

    // 进阶战斗策略（编码字符串配置）优先，否则走默认策略
    bool hasStrategy = !g_battle_strategy.rules.empty()
        || !g_battle_strategy.warmupRules.empty()
        || !g_battle_strategy.mobRules.empty()
        || !g_battle_strategy.bossRules.empty();
    if (hasStrategy) {
        return runAdvancedStrategy(context, g_battle_strategy);
    }
    return runDefaultStrategy(context);
}

MaaBool battleTimeTestAct(
    MaaContext* context,
    MaaTaskId task_id,
    const char* node_name,
    const char* custom_action_name,
    const char* custom_action_param,
    MaaRecoId reco_id,
    const MaaRect* box,
    void* trans_arg)
{
    ScreenCap cap(context);
    MaaRect timeBox;
    std::string time = ocrText(context, cap.img, "BattleTimeRec", "{}", &timeBox);
    if (time.empty()) {
        LogUtils::warn("BattleTimeTest: 未识别到战斗剩余时间");
    }
    else {
        LogUtils::info(fmt("BattleTimeTest: 战斗剩余时间:[%1] ", time));
    }
    return true;
}

MaaBool printBattleDamageAct(
    MaaContext* context,
    MaaTaskId task_id,
    const char* node_name,
    const char* custom_action_name,
    const char* custom_action_param,
    MaaRecoId reco_id,
    const MaaRect* box,
    void* trans_arg)
{
    ScreenCap cap(context);
    auto sub = getAndSubDetail(context, cap.img, "BattleDamage", "DamageText");
    if (!sub.is_object()) {
        LogUtils::warn("蚀辉圣驹: 未识别到战斗伤害");
        return true;
    }
    auto& all = sub["all"];
    if (!all.is_array() || all.as_array().empty()) {
        LogUtils::warn("蚀辉圣驹: 未识别到战斗伤害");
        return true;
    }
    std::string damage = all.as_array()[0]["text"].as_string();
    g_challengeDamages.push_back(damage);
    LogUtils::info(fmt("战斗伤害: %1", formatDamage(damage)), true, "#22c55e");
    return true;
}

MaaBool printChallengeResultAct(
    MaaContext* context,
    MaaTaskId task_id,
    const char* node_name,
    const char* custom_action_name,
    const char* custom_action_param,
    MaaRecoId reco_id,
    const MaaRect* box,
    void* trans_arg)
{
    if (g_challengeDamages.empty()) {
        LogUtils::warn("挑战完成，但未记录到战斗伤害");
        return true;
    }
    std::string maxDamage = g_challengeDamages[0];
    for (const auto& d : g_challengeDamages) {
        if (numStrGreater(d, maxDamage)) {
            maxDamage = d;
        }
    }
    // 战斗次数从 attach 读，未配置则用实际记录数量
    auto attach = getNodeAttach(context, node_name);
    int challengeCount = attach.get("challenge_count", json::value(0)).as_integer();
    if (challengeCount <= 0) {
        challengeCount = (int)g_challengeDamages.size();
    }
    LogUtils::info(fmt("挑战完成，共进行%1场战斗，最大伤害：%2", challengeCount, formatDamage(maxDamage)));
    g_challengeDamages.clear();
    return true;
}

MaaBool printBattleStartAct(
    MaaContext* context,
    MaaTaskId task_id,
    const char* node_name,
    const char* custom_action_name,
    const char* custom_action_param,
    MaaRecoId reco_id,
    const MaaRect* box,
    void* trans_arg)
{
    ++g_battleIndex;
    LogUtils::info(fmt("第%1次战斗开始", g_battleIndex));
    return true;
}

MaaBool resetChallengeDataAct(
    MaaContext* context,
    MaaTaskId task_id,
    const char* node_name,
    const char* custom_action_name,
    const char* custom_action_param,
    MaaRecoId reco_id,
    const MaaRect* box,
    void* trans_arg)
{
    g_challengeDamages.clear();
    g_battleIndex = 0;
    return true;
}

void registerCustomBattle(MaaResource* res, void* user_data)
{
    registerCustomAction(res, "BattleAI", battleAI, user_data);
    registerCustomAction(res, "BattleTimeTest", battleTimeTestAct, user_data);
    registerCustomAction(res, "PrintBattleDamage", printBattleDamageAct, user_data);
    registerCustomAction(res, "PrintChallengeResult", printChallengeResultAct, user_data);
    registerCustomAction(res, "PrintBattleStart", printBattleStartAct, user_data);
    registerCustomAction(res, "ResetChallengeData", resetChallengeDataAct, user_data);
}
