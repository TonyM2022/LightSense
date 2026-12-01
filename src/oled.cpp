// ---------------- OLED 显示层实现 (v1.2 显示 / v1.3 三页按键交互) ----------------
// U8g2 全缓冲 (F) 模式: 1KB RAM, 整帧 sendBuffer 无闪烁
// 刷新: ① 每报告窗口 oledShow() 例行刷新 (≈1.024s)
//       ② 按键事件 oledHandleKey() 立即重绘 (响应 ≈0.2s, 不等报告窗口)
//       全部在主循环上下文执行, u8g2 单任务访问; SW I2C 全帧 ≈40~80ms,
//       远小于单块周期 204.8ms, ADC DMA 硬件节拍不受影响
// 字库: u8g2_font_wqy12/wqy16_t_gb2312 (文泉驿全量 GB2312, 与网页界面同语言)
// 综合判定短文案为判定码映射第五处 (新增判定码需同步: flicker zoneStr /
//       buildJson zoneNames / 前端 VNAME+VCLS / 本表 ZONE_OLED)
// 页面 = 网页端三页签; 按键: 左右全局切页 / 上下页内光标 / 确认执行 (v1.3)
#include <Arduino.h>
#include <math.h>
#include <U8g2lib.h>
#include "config.h"
#include "flicker.h"
#include "classroom.h"
#include "led_pwm.h"
#include "cloud.h"
#include "keypad.h"
#include "oled.h"

// SSD1309 专用构造器, SW I2C 软件模拟 (clock=GPIO5 / data=GPIO4), I2C 模块无复位引脚
// 弃用 HW I2C 的原因: arduino-esp32 2.0.17 (IDF 4.4 旧 I2C 驱动) 在总线被钳住
// (模块上电瞬态/上拉不足/接线瞬态) 时 i2c_master_cmd_begin 超时中断不触发,
// setup() 永久阻塞在 OLED 初始化; 软件位拍纯 GPIO 无驱动/无 ISR/无锁, 机制上不可能卡死
static U8G2_SSD1309_128X64_NONAME2_F_SW_I2C u8g2(U8G2_R0, OLED_SCL, OLED_SDA, U8X8_PIN_NONE);
static bool s_enabled = false;

// ---------------- 交互状态 (仅主循环上下文访问, 无需锁) ----------------
static uint8_t s_page   = 0;     // 当前页 0=频闪仪 1=LED 控制 2=教室测量
static uint8_t s_meterView = 0;  // 频闪仪子视图 0=指标摘要 1=极简波形预览
static uint8_t s_ledSel = 0;     // LED 页模式预选光标 (0..6, 确认前不改变输出)
static uint8_t s_durSel = 0;     // 教室页时长光标 (0=30s 1=1min 2=10min)
static uint8_t s_clsStage = 0;   // 教室页空闲菜单阶段 (0=选模式 1=选时长 2=确认启动)
static uint8_t s_clsMode = 0;    // 教室页模式 (0=巡检自动编号 1=普通测量)
static uint32_t s_msgUntil = 0;  // 临时提示截止时刻 (记录/任务已满等, 显示 3s)
static char s_msg[26] = "";

// 巡检结果页 (5/5 结束后进入; finish 内部置 inspCur=-1, 故此处只记任务号, 只读该任务)
static bool s_resActive = false;
static uint16_t s_resTaskId = 0;

// OTA 升级提示状态 (async_tcp 写, 主循环 oledTickOta 读并绘制, 保证 u8g2 单任务访问)
static volatile bool s_otaActive = false;
static volatile uint8_t s_otaPct = 0;
static uint8_t s_otaLastPct = 255;
static uint32_t s_otaLastDrawMs = 0;

static void oledMsg(const char *txt)   // 设置临时提示 (下次绘制显示在底行)
{
    strncpy(s_msg, txt, sizeof(s_msg) - 1);
    s_msg[sizeof(s_msg) - 1] = 0;
    s_msgUntil = millis() + 3000;
}

// 教室时长档 (窗口数/名称, 与网页端三档一致)
static const uint16_t DUR_WINDOWS[3] = {CLS_WINDOWS, CLS_WINDOWS_1MIN, CLS_WINDOWS_10MIN};
static const char *const DUR_NAMES[3] = {"30s", "1min", "10min"};

// 综合判定中文短文案 (FV_* 码 0~7, 与前端 VNAME 同源; 屏窄用短词, 1/4 为旧记录码兜底)
static const char *const ZONE_OLED[] = {
    "合规 PASS", "超标", "Pst超标", "双超标", "超标", "SVM超标", "过暗", "过亮"
};
// 波形子视图顶部紧凑徽标 (≤24 px 宽, 给右侧波动深度与主频留足间距)
static const char *const ZONE_WAVE_OLED[] = {
    "合规", "超标", "P超", "双超", "免", "S超", "过暗", "过亮"
};

// 教室级结论短文案 (CLS_SUM_* 0~3, 比网页全文案短一档; 0xFF=旧任务未汇总 → 兜底 "--")
static const char *const SUM_OLED[] = {"--", "A 合规", "B 局部风险", "C 整体风险"};

// UTF-8 安全截断: 超宽则从末尾逐整字裁剪 (动态内容如网页建的长教室号可能超 128 列,
// 本模块超右界会包绕回左侧叠印, 故绘制前必须保证宽度)
static void fitUTF8(char *s, uint16_t maxW)
{
    while (*s && u8g2.getUTF8Width(s) > maxW)
    {
        char *p = s + strlen(s) - 1;
        while (p > s && (*p & 0xC0) == 0x80) p--;    // 回退到 UTF-8 序列首字节
        *p = 0;
    }
}

// ---------------- 开机 logo (C 版 图形主导; 设计稿 docs/oled-screens/boot-logo.md) ----------------
// 单帧绘制后立即整帧发送; 复用现有 1KB u8g2 全缓冲, 无 new/无堆/无额外静态缓冲
static void drawBootLogo(void)
{
    u8g2.clearBuffer();
    u8g2.drawLine(64, 1, 64, 2);                  // 顶部光点
    u8g2.drawCircle(64, 19, 16, U8G2_DRAW_ALL);   // 圆环 = 镜头/灯具口径
    u8g2.drawLine(53, 21, 58, 16);                // 环内频闪波形
    u8g2.drawLine(58, 16, 61, 19);                // 本段在 (61,19)/(61,20) 拆开,
    u8g2.drawLine(61, 20, 63, 22);                // 复现草图的 1px 台阶 (逐像素对齐)
    u8g2.drawLine(63, 22, 68, 17);
    u8g2.drawLine(68, 17, 75, 20);
    u8g2.drawLine(41, 19, 46, 19);                // 左右光条
    u8g2.drawLine(82, 19, 87, 19);
    u8g2.setFont(u8g2_font_logisoso16_tf);
    u8g2.drawUTF8(18, 57, "LightSense");          // 品牌字标, 实测宽 92
    u8g2.sendBuffer();
}

bool oledBegin(void)
{
    // 软件模拟 I2C 无 ACK 反馈, 不做地址探测: 模块未接时位拍空总线无副作用,
    // 屏幕黑屏、主功能不受影响 (u8g2.begin 内部完成引脚方向配置与显示初始化)
    u8g2.begin();
    drawBootLogo();                 // 首帧 logo: 首个报告窗口 (≈1.024s) 首次 oledShow() 覆盖
    s_enabled = true;
    Serial.println("OLED   : SSD1309 128x64 ready (SW I2C, 3 pages).");
    return true;
}

// ---------------- 顶部 tab 栏 (三页签 + 右侧视图/步骤/后台状态指示, 安全边距 x=2..124) ----------------
static void drawWifiIcon(int x, int y)     // 9×6 像素迷你 WiFi 扇形图标 (外弧/内弧/中心点)
{
    u8g2.drawHLine(x + 2, y, 5);
    u8g2.drawPixel(x + 1, y + 1);
    u8g2.drawPixel(x + 7, y + 1);
    u8g2.drawPixel(x,     y + 2);
    u8g2.drawPixel(x + 8, y + 2);
    u8g2.drawHLine(x + 3, y + 2, 3);
    u8g2.drawPixel(x + 2, y + 3);
    u8g2.drawPixel(x + 6, y + 3);
    u8g2.drawPixel(x + 4, y + 5);
}

static void drawTabBar(void)
{
    static const char *const tabs[3] = {"频闪仪", "LED", "教室"};
    u8g2.setFont(u8g2_font_wqy12_t_gb2312);
    int x = 4;
    for (int i = 0; i < 3; i++)
    {
        int w = u8g2.getUTF8Width(tabs[i]);
        if (i == (int)s_page)
        {
            u8g2.drawBox(x - 2, 0, w + 4, 12);
            u8g2.setDrawColor(0);
            u8g2.drawUTF8(x, 10, tabs[i]);
            u8g2.setDrawColor(1);
        }
        else
        {
            u8g2.drawUTF8(x, 10, tabs[i]);
        }
        x += w + 5;                         // Tab2 框右缘 x=93, 为右侧留出 x=95..124
    }

    // 右侧自右向左排布: 子视图/步骤 (1/2·1/3) ← 测量运行中 (●) ← STA 已联网 (WiFi 图标)
    int rx = 124;
    char ind[8] = "";
    if (s_page == 0)
        snprintf(ind, sizeof(ind), "%u/2", (unsigned)(s_meterView + 1));
    else if (s_page == 2 && !classroomIsRunning() && !classroomInspectTask())
        snprintf(ind, sizeof(ind), "%u/3", (unsigned)(s_clsStage + 1));

    if (ind[0])
    {
        int iw = u8g2.getUTF8Width(ind);
        u8g2.drawUTF8(rx - iw, 10, ind);
        rx -= iw + 2;
    }
    if (classroomIsRunning() && rx >= 100)
    {
        u8g2.drawDisc(rx - 2, 6, 2, U8G2_DRAW_ALL);
        rx -= 7;
    }
    if (cloudGetState() == CL_ONLINE && rx - 9 >= 95)
    {
        drawWifiIcon(rx - 9, 3);
    }

    u8g2.drawHLine(2, 12, 124);
}

// ---------------- 页 1: 频闪仪 (0=判定+指标摘要 / 1=极简波形预览, 上下/确认切换) ----------------
static void drawMeterWavePage(const FlickerSnapshot *snap)
{
    char buf[32];
    u8g2.setFont(u8g2_font_wqy12_t_gb2312);

    if (snap->samples == 0)
    {
        u8g2.drawBox(3, 14, 28, 11);
        u8g2.setDrawColor(0);
        u8g2.drawUTF8(5, 23, "采样");
        u8g2.setDrawColor(1);
        u8g2.drawFrame(3, 25, 122, 27);
        const char *waitTxt = "传感器采集中...";
        u8g2.drawUTF8(64 - u8g2.getUTF8Width(waitTxt) / 2, 42, waitTxt);
        u8g2.drawUTF8(3, 63, "上下/OK:摘要");
        return;
    }

    // 1. 顶部摘要行 (y=14..24): 紧凑反白判定 + 波动深度 + 右对齐主频
    const char *zone = (snap->zone < 8) ? ZONE_WAVE_OLED[snap->zone] : "?";
    int zw = u8g2.getUTF8Width(zone);
    if (snap->zone == FV_PASS || snap->zone == FV_EXEMPT)
    {
        u8g2.drawFrame(3, 14, zw + 4, 11);
        u8g2.drawUTF8(5, 23, zone);
    }
    else
    {
        u8g2.drawBox(3, 14, zw + 4, 11);
        u8g2.setDrawColor(0);
        u8g2.drawUTF8(5, 23, zone);
        u8g2.setDrawColor(1);
    }

    snprintf(buf, sizeof(buf), "m%.1f%%", snap->flickerPercent);
    u8g2.drawUTF8(zw + 10, 23, buf);

    if (snap->freqHz >= 1000.0f)
        snprintf(buf, sizeof(buf), "%.1fkHz", snap->freqHz / 1000.0f);
    else
        snprintf(buf, sizeof(buf), "%.1fHz", snap->freqHz);
    u8g2.drawUTF8(125 - u8g2.getUTF8Width(buf), 23, buf);

    // 2. 波形视口 (x=3..124, y=25..51, 内区 120×25)
    const int X0 = 4, W = 120, Y0 = 26, H = 25;
    u8g2.drawFrame(3, 25, 122, 27);

    // DC 均值虚线 (y=38)
    int yMid = Y0 + H / 2;
    for (int x = X0; x < X0 + W; x += 4)
        u8g2.drawHLine(x, yMid, 2);

    float dHi = (float)snap->vmax - snap->vavg;
    float dLo = snap->vavg - (float)snap->vmin;
    float halfSpan = (dHi > dLo) ? dHi : dLo;
    if (halfSpan < 200.0f) halfSpan = 200.0f;          // 下限保护: 常亮噪声不放大成满屏锯齿

    const bool twoSeg = (snap->freqHz > 0.0f && snap->freqHz < 80.0f);
    int prevY0 = -1, prevY1 = -1;
    for (int col = 0; col < W; col++)
    {
        float vmin, vmax;
        if (twoSeg)
        {
            int i0 = col * 2, i1 = i0 + 1;
            vmin = (snap->wmin[i0] < snap->wmin[i1]) ? snap->wmin[i0] : snap->wmin[i1];
            vmax = (snap->wmax[i0] > snap->wmax[i1]) ? snap->wmax[i0] : snap->wmax[i1];
        }
        else
        {
            vmin = snap->wmin[col];
            vmax = snap->wmax[col];
        }
        int yTop = yMid - (int)lroundf(((vmax - snap->vavg) / halfSpan) * (float)(H / 2 - 1));
        int yBot = yMid - (int)lroundf(((vmin - snap->vavg) / halfSpan) * (float)(H / 2 - 1));
        if (yTop < Y0) yTop = Y0;
        if (yTop > Y0 + H - 1) yTop = Y0 + H - 1;
        if (yBot < Y0) yBot = Y0;
        if (yBot > Y0 + H - 1) yBot = Y0 + H - 1;
        if (yBot < yTop) { int t = yTop; yTop = yBot; yBot = t; }

        if (prevY0 >= 0)                               // 连通前一列跳变沿, 保证方波竖边不断裂
        {
            if (yTop > prevY1) yTop = prevY1;
            if (yBot < prevY0) yBot = prevY0;
        }
        u8g2.drawVLine(X0 + col, yTop, yBot - yTop + 1);
        prevY0 = yTop;
        prevY1 = yBot;
    }

    // 3. 底行核心指标 + 时间窗标尺 (y=53..63)
    snprintf(buf, sizeof(buf), "Pst%.1f S%.2f", snap->pstLM, snap->svm);
    u8g2.drawUTF8(3, 63, buf);
    const char *winStr = twoSeg ? "192ms" : "96ms";
    u8g2.drawUTF8(125 - u8g2.getUTF8Width(winStr), 63, winStr);
}

static void drawMeterPage(const FlickerSnapshot *snap)
{
    if (s_meterView == 1)
    {
        drawMeterWavePage(snap);
        return;
    }

    char buf[32];

    if (snap->samples == 0)
    {
        u8g2.setFont(u8g2_font_wqy16_t_gb2312);
        const char *wt = "采集中...";
        uint16_t tw = u8g2.getUTF8Width(wt);
        int bw = tw + 16;
        if (bw > 124) bw = 124;
        u8g2.drawUTF8((128 - tw) / 2, 28, wt);
        u8g2.drawFrame((128 - bw) / 2, 14, bw, 16);

        u8g2.setFont(u8g2_font_wqy12_t_gb2312);
        u8g2.drawVLine(63, 33, 30);
        u8g2.drawUTF8(4, 41, "m --");
        u8g2.drawUTF8(67, 41, "Fq --");
        u8g2.drawUTF8(4, 52, "Pst --");
        u8g2.drawUTF8(67, 52, "SVM --");
        u8g2.drawUTF8(4, 63, "ADC --");
        u8g2.drawUTF8(67, 63, "FI --");
        return;
    }

    // 综合判定: 合规空心框, 异常/过暗/过亮反白实心框强化警示
    u8g2.setFont(u8g2_font_wqy16_t_gb2312);
    const char *zone = (snap->zone < 8) ? ZONE_OLED[snap->zone] : "?";
    uint16_t tw = u8g2.getUTF8Width(zone);
    int bw = tw + 16;                     // 框 = 文本宽 + 左右 8px 内边距
    if (bw > 124) bw = 124;               // 框缘限制在 [2, 125], 避开 1.54" 面板列偏移包绕
    int bx = (128 - bw) / 2;
    if (snap->zone == FV_PASS || snap->zone == FV_EXEMPT)
    {
        u8g2.drawFrame(bx, 14, bw, 16);
        u8g2.drawUTF8((128 - tw) / 2, 28, zone);
    }
    else
    {
        u8g2.drawBox(bx, 14, bw, 16);
        u8g2.setDrawColor(0);
        u8g2.drawUTF8((128 - tw) / 2, 28, zone);
        u8g2.setDrawColor(1);
    }

    u8g2.setFont(u8g2_font_wqy12_t_gb2312);
    u8g2.drawVLine(63, 33, 30);           // 细竖线区分时域/频域指标列
    snprintf(buf, sizeof(buf), "m %.1f%%", snap->flickerPercent);
    u8g2.drawUTF8(4, 41, buf);
    if (snap->freqHz >= 1000.0f)          // ≥1kHz 换 kHz 单位, 防止 11 字符 "Fq 9999.9Hz" 压出屏边
        snprintf(buf, sizeof(buf), "Fq %.1fkHz", snap->freqHz / 1000.0f);
    else
        snprintf(buf, sizeof(buf), "Fq %.1fHz", snap->freqHz);
    u8g2.drawUTF8(67, 41, buf);
    snprintf(buf, sizeof(buf), "Pst %.1f", snap->pstLM);
    u8g2.drawUTF8(4, 52, buf);
    snprintf(buf, sizeof(buf), "SVM %.2f", snap->svm);
    u8g2.drawUTF8(67, 52, buf);
    if (snap->luxEst >= 0.0f)
        snprintf(buf, sizeof(buf), "~%.0flx", snap->luxEst);
    else
        snprintf(buf, sizeof(buf), "ADC %.0f", snap->vavg);
    u8g2.drawUTF8(4, 63, buf);
    snprintf(buf, sizeof(buf), "FI %.2f", snap->flickerIndex);
    u8g2.drawUTF8(67, 63, buf);
}

// ---------------- 页 2: LED 控制 (统一选择态: 实心反白=当前输出 / 框+竖条=预选光标) ----------------
static void drawLedPage(void)
{
    u8g2.setFont(u8g2_font_wqy12_t_gb2312);
    uint8_t cur = ledPwmGetMode();

    for (uint8_t i = 0; i < LED_MODE_COUNT; i++)
    {
        int col = i / 4, row = i % 4;          // 网格列优先: 左列 0~3 / 右列 4~6
        int x = 10 + col * 62;
        int y = 24 + row * 12;                 // 行高 12 px (y=24/36/48/60), 留 1 px 行距
        const char *name = ledPwmModeName(i);
        int w = u8g2.getUTF8Width(name);
        if (i == cur)                          // 当前输出模式: 实心反白
        {
            u8g2.drawBox(x - 2, y - 10, w + 4, 11);
            u8g2.setDrawColor(0);
            u8g2.drawUTF8(x, y, name);
            u8g2.setDrawColor(1);
        }
        else
        {
            u8g2.drawUTF8(x, y, name);
        }
        if (i == s_ledSel)                     // 预选光标: 左边 2px 竖条 + 非当前项外框
        {
            u8g2.drawBox(x - 5, y - 10, 2, 11);
            if (i != cur)
                u8g2.drawFrame(x - 2, y - 10, w + 4, 11);
        }
    }
    const char *hint = "上下选 OK用";
    u8g2.drawUTF8(125 - u8g2.getUTF8Width(hint), 62, hint);
}

// ---------------- 巡检点位结果查询辅助 (页 3 实时平面图与页 4 结果汇总共用) ----------------
static const char *resZoneChar(uint8_t v)   // FV_* → 12px 单字判定 (格内用)
{
    switch (v)
    {
    case FV_PASS:      return "合";
    case FV_FAIL_PST:  return "超";
    case FV_FAIL_SVM:  return "超";
    case FV_FAIL_BOTH: return "双";
    case FV_EXEMPT:    return "免";
    case FV_DARK:      return "暗";
    case FV_BRIGHT:    return "亮";
    default:           return "超";        // FV_FAIL_M: 旧记录口径
    }
}

static const ClassroomRecord *resRecord(uint16_t taskId, uint8_t pt)   // 该点位最后一次测量
{
    uint16_t n = 0;
    const ClassroomRecord *rs = classroomRecords(&n);
    for (uint16_t i = n; i > 0; i--)
        if (rs[i - 1].taskId == taskId && rs[i - 1].pointCode == pt)
            return &rs[i - 1];
    return NULL;
}

// 共享教室 5 点平面俯视图 (taskId=0 用于第3步启动预览; taskId>0 用于巡检实时状态)
static void drawRoomMap(uint16_t taskId, uint8_t nx)
{
    // 左侧教室平面框 (x=4..75, y=26..63) + 顶部黑板/讲台朝向条
    u8g2.drawFrame(4, 26, 72, 38);
    u8g2.drawBox(28, 25, 24, 3);

    // 5 点物理坐标: C(0), LF(1), RF(2), LB(3), RB(4) 对应 CLS_PT_C..CLS_PT_RB
    static const int px[5] = {30, 8, 54, 8, 54};
    static const int py[5] = {39, 28, 28, 50, 50};
    static const int pw[5] = {20, 18, 18, 18, 18};
    const int ph = 11;

    for (uint8_t i = 0; i < CLS_PT_COUNT; i++)
    {
        uint8_t pt = (uint8_t)(CLS_PT_C + i);
        const ClassroomRecord *r = taskId ? resRecord(taskId, pt) : NULL;
        int x = px[i], y = py[i], w = pw[i];

        if (r)
        {
            const char *ch = resZoneChar(r->verdict);   // 合/超/双/暗/亮
            if (r->verdict != FV_PASS)                  // 异常点: 反白实心块警示
            {
                u8g2.drawBox(x, y, w, ph);
                u8g2.setDrawColor(0);
                u8g2.drawUTF8(x + (w - u8g2.getUTF8Width(ch)) / 2, y + ph - 1, ch);
                u8g2.setDrawColor(1);
            }
            else                                        // 合规点: 描边框 + "合"
            {
                u8g2.drawFrame(x, y, w, ph);
                u8g2.drawUTF8(x + (w - u8g2.getUTF8Width(ch)) / 2, y + ph - 1, ch);
            }
        }
        else if (pt == nx)                              // 下一待测点: 双线高亮靶框
        {
            u8g2.drawFrame(x, y, w, ph);
            u8g2.drawFrame(x + 2, y + 2, w - 4, ph - 4);
        }
        else                                            // 尚未测点: 小圆圈
        {
            u8g2.drawCircle(x + w / 2, y + ph / 2, 3, U8G2_DRAW_ALL);
        }
    }
}

// ---------------- 页 3: 教室测量 (空闲: 三步向导 / 巡检实时点位图 / 运行: 进度+实时状态) ----------------
static void drawClassroomPage(const FlickerSnapshot *snap)
{
    char buf[48];
    u8g2.setFont(u8g2_font_wqy12_t_gb2312);

    if (classroomIsRunning())
    {
        // 1. 顶行: 安全截断标签 + 右对齐剩余时间
        uint32_t done = classroomWindowsDone();
        uint16_t target = classroomWindowsTarget();
        if (target == 0) target = 1;
        uint32_t remS = (done < target) ? ((target - done) * 1024UL / 1000UL) : 0;
        char rem[14];
        if (remS >= 60) snprintf(rem, sizeof(rem), "余%lu:%02lu", (unsigned long)(remS / 60), (unsigned long)(remS % 60));
        else            snprintf(rem, sizeof(rem), "余%lus", (unsigned long)remS);
        int rw = u8g2.getUTF8Width(rem);
        u8g2.drawUTF8(125 - rw, 23, rem);

        snprintf(buf, sizeof(buf), "%s", classroomLabel());
        int maxW = 118 - rw;
        if (maxW < 12) maxW = 12;
        fitUTF8(buf, (uint16_t)maxW);
        u8g2.drawUTF8(3, 23, buf);

        // 2. 进度条 (x=3..124, y=27..34)
        u8g2.drawFrame(3, 27, 122, 8);
        uint32_t fill = done * 122UL / target;
        if (fill > 122) fill = 122;
        if (fill > 0) u8g2.drawBox(3, 27, (uint16_t)fill, 8);

        // 3. 窗计数 + 实时判定提醒 (过暗/过亮/超标反白警示, 避免长测白测)
        snprintf(buf, sizeof(buf), "%lu/%u 窗", (unsigned long)done, target);
        u8g2.drawUTF8(3, 48, buf);

        if (snap && snap->samples > 0)
        {
            const char *zt = (snap->zone < 8) ? ZONE_WAVE_OLED[snap->zone] : "?";
            snprintf(buf, sizeof(buf), "实时:%s", zt);
            int zw = u8g2.getUTF8Width(buf);
            if (snap->zone == FV_PASS || snap->zone == FV_EXEMPT)
            {
                u8g2.drawUTF8(125 - zw, 48, buf);
            }
            else
            {
                u8g2.drawBox(121 - zw, 38, zw + 4, 11);
                u8g2.setDrawColor(0);
                u8g2.drawUTF8(123 - zw, 48, buf);
                u8g2.setDrawColor(1);
            }

            // 4. 底行实时参考值 (光照/Pst/SVM)
            if (snap->luxEst >= 0.0f)
                snprintf(buf, sizeof(buf), "~%.0flx P%.1f S%.2f", snap->luxEst, snap->pstLM, snap->svm);
            else
                snprintf(buf, sizeof(buf), "ADC%.0f P%.1f S%.2f", snap->vavg, snap->pstLM, snap->svm);
            u8g2.drawUTF8(3, 62, buf);
        }
        else
        {
            const char *wt = "采集中";
            u8g2.drawUTF8(125 - u8g2.getUTF8Width(wt), 48, wt);
            u8g2.drawUTF8(3, 62, "等待首个统计窗...");
        }
        return;
    }

    // 空闲: 巡检进行中显示左侧 5 点教室平面点位图 + 右侧操作栏 (上下键选时长, OK 测待测点)
    const InspectionTask *it = classroomInspectTask();
    if (it)
    {
        snprintf(buf, sizeof(buf), "%s %u/5", it->room, (unsigned)it->pointsCount);
        fitUTF8(buf, 62);
        u8g2.drawUTF8(3, 23, buf);

        uint8_t nx = classroomInspectNextPoint();
        if (nx)
            snprintf(buf, sizeof(buf), "待:%s %s", classroomPointCode(nx), classroomPointName(nx));
        else
            snprintf(buf, sizeof(buf), "5点已齐");
        u8g2.drawUTF8(125 - u8g2.getUTF8Width(buf), 23, buf);

        drawRoomMap(it->id, nx);

        if (nx)
            snprintf(buf, sizeof(buf), "下:%s", classroomPointCode(nx));
        else
            snprintf(buf, sizeof(buf), "5/5齐");
        u8g2.drawUTF8(79, 36, buf);

        const char *dn = DUR_NAMES[s_durSel];
        int dw = u8g2.getUTF8Width(dn);
        u8g2.drawBox(79, 39, dw + 6, 12);
        u8g2.setDrawColor(0);
        u8g2.drawUTF8(82, 49, dn);
        u8g2.setDrawColor(1);

        u8g2.drawUTF8(79, 61, nx ? "OK:测" : "OK:完");
        return;
    }

    // 空闲且无任务: 三步菜单 (第 1 步选模式, 第 2 步选时长, 第 3 步确认启动; 步数 1/3..3/3 显示在顶栏右侧)
    uint16_t nt = 0;
    const InspectionTask *ts = classroomTasks(&nt);
    const InspectionTask *last = NULL;
    for (uint16_t i = 0; i < nt; i++)
        if (ts[i].status == INSP_ST_DONE && ts[i].pointsCount > 0)
            last = &ts[i];

    if (s_clsStage == 0)
    {
        char pre[8];
        snprintf(pre, sizeof(pre), "Z%03u", (unsigned)classroomInspectNextAutoNo());
        const char *modes[2] = {"巡检", "普通测量"};
        const int xm[2] = {4, 76};
        for (int i = 0; i < 2; i++)
        {
            char item[14];
            snprintf(item, sizeof(item), "%s%s", modes[i], (i == 0) ? pre : "");
            int w = u8g2.getUTF8Width(item);
            if (i == (int)s_clsMode)
            {
                u8g2.drawBox(xm[i] - 2, 15, w + 4, 12);
                u8g2.setDrawColor(0);
                u8g2.drawUTF8(xm[i], 25, item);
                u8g2.setDrawColor(1);
            }
            else
                u8g2.drawUTF8(xm[i], 25, item);
        }
        u8g2.drawHLine(4, 30, 120);
        if (last)
        {
            ClassroomSummary sm;
            classroomSummarize(last->id, &sm);
            snprintf(buf, sizeof(buf), "上次 %s:%s", last->room,
                     SUM_OLED[sm.verdict <= 3 ? sm.verdict : 0]);
        }
        else
            snprintf(buf, sizeof(buf), "暂无巡检记录");
        fitUTF8(buf, 120);
        u8g2.drawUTF8(4, 44, buf);
        u8g2.drawUTF8(4, 62, "上下切换");
        const char *nxt = "OK:下一步";
        u8g2.drawUTF8(124 - u8g2.getUTF8Width(nxt), 62, nxt);
        return;
    }

    if (s_clsStage == 2)
    {
        if (s_clsMode == 0)
        {
            snprintf(buf, sizeof(buf), "巡检 Z%03u", (unsigned)classroomInspectNextAutoNo());
            fitUTF8(buf, 66);
            u8g2.drawUTF8(3, 23, buf);
            const char *ptTip = "待:C 中心";
            u8g2.drawUTF8(125 - u8g2.getUTF8Width(ptTip), 23, ptTip);

            drawRoomMap(0, CLS_PT_C);              // 统一平面图样式 (C 点双框靶标)

            u8g2.drawUTF8(79, 36, "下:C");
            const char *dn = DUR_NAMES[s_durSel];
            int dw = u8g2.getUTF8Width(dn);
            u8g2.drawBox(79, 39, dw + 6, 12);
            u8g2.setDrawColor(0);
            u8g2.drawUTF8(82, 49, dn);
            u8g2.setDrawColor(1);
            u8g2.drawUTF8(79, 61, "OK:测C");
        }
        else
        {
            u8g2.drawUTF8(4, 24, "确认普通测量");
            u8g2.drawHLine(4, 28, 120);
            snprintf(buf, sizeof(buf), "时长: %s · 自动编号", DUR_NAMES[s_durSel]);
            u8g2.drawUTF8(4, 44, buf);
            u8g2.drawUTF8(4, 62, "上下:返回");
            const char *go = "OK:开始";
            u8g2.drawUTF8(124 - u8g2.getUTF8Width(go), 62, go);
        }
        return;
    }

    // 第 2 步: 显示已选模式摘要 + 三档时长选择
    if (s_clsMode == 0)
        snprintf(buf, sizeof(buf), "模式: 巡检 Z%03u", (unsigned)classroomInspectNextAutoNo());
    else
        snprintf(buf, sizeof(buf), "模式: 普通测量");
    fitUTF8(buf, 120);
    u8g2.drawUTF8(4, 24, buf);
    u8g2.drawHLine(4, 28, 120);

    const int xs[3] = {6, 48, 94};
    for (int i = 0; i < 3; i++)
    {
        if (i == (int)s_durSel)
        {
            int w = u8g2.getUTF8Width(DUR_NAMES[i]);
            u8g2.drawBox(xs[i] - 2, 34, w + 4, 12);
            u8g2.setDrawColor(0);
            u8g2.drawUTF8(xs[i], 44, DUR_NAMES[i]);
            u8g2.setDrawColor(1);
        }
        else
        {
            u8g2.drawUTF8(xs[i], 44, DUR_NAMES[i]);
        }
    }
    u8g2.drawUTF8(4, 62, "上下选时长");
    const char *nxt = "OK:下一步";
    u8g2.drawUTF8(124 - u8g2.getUTF8Width(nxt), 62, nxt);
}

// ---------------- 页 4: 教室巡检结果 (A 版; 设计稿 docs/oled-screens/inspect-result.md) ----------------
// 由 5/5 结束巡检触发; 任务号在 classroomInspectFinish() 之前记下 (finish 内部置 inspCur=-1)
// 全屏瞬态页 (不画三页签); 全部复用 u8g2 全缓冲, 无 new/无堆/无额外缓冲
static bool drawInspectResultPage(void)
{
    uint16_t n = 0;
    const InspectionTask *ts = classroomTasks(&n);
    const InspectionTask *t = NULL;
    for (uint16_t i = 0; i < n; i++)
        if (ts[i].id == s_resTaskId) { t = &ts[i]; break; }
    if (!t) { s_resActive = false; return false; }   // 任务被清空 → 下一帧回普通页

    char buf[32];
    u8g2.setFont(u8g2_font_wqy12_t_gb2312);
    snprintf(buf, sizeof(buf), "巡检 %s %u/5", t->room, (unsigned)t->pointsCount);
    fitUTF8(buf, 82);                                 // 留出右侧 "键返回" 空间
    u8g2.drawUTF8(3, 10, buf);
    const char *ret = "键返回";
    u8g2.drawUTF8(125 - u8g2.getUTF8Width(ret), 10, ret);
    u8g2.drawHLine(2, 12, 124);

    // 结论反白条 (与网页汇总同文案; NONE/0xFF → 未测全兜底)
    const char *vt = "巡检未测全";
    if (t->verdict == CLS_SUM_PASS)       vt = "A 教室合规";
    else if (t->verdict == CLS_SUM_LOCAL) vt = "B 教室局部风险";
    else if (t->verdict == CLS_SUM_ALL)   vt = "C 教室整体风险";
    u8g2.drawBox(4, 14, 120, 20);
    u8g2.setFont(u8g2_font_wqy16_t_gb2312);
    u8g2.setDrawColor(0);
    u8g2.drawUTF8(64 - u8g2.getUTF8Width(vt) / 2, 29, vt);   // 基线 29 = 草图实测 (文档表格误写 30)
    u8g2.setDrawColor(1);

    // 5 点结果格 (C/LF/RF/LB/RB; 异常点反白实心警示, 与巡检中平面图视觉一致)
    u8g2.setFont(u8g2_font_wqy12_t_gb2312);
    for (uint8_t i = 0; i < CLS_PT_COUNT; i++)
    {
        int x = 3 + i * 25;
        const char *code = classroomPointCode((uint8_t)(CLS_PT_C + i));
        const ClassroomRecord *r = resRecord(t->id, (uint8_t)(CLS_PT_C + i));
        const char *st = r ? resZoneChar(r->verdict) : "-";
        if (r && r->verdict != FV_PASS)
        {
            u8g2.drawBox(x, 37, 23, 26);
            u8g2.setDrawColor(0);
            u8g2.drawUTF8(x + 11 - u8g2.getUTF8Width(code) / 2, 49, code);
            u8g2.drawUTF8(x + 11 - u8g2.getUTF8Width(st) / 2, 61, st);
            u8g2.setDrawColor(1);
        }
        else
        {
            u8g2.drawFrame(x, 37, 23, 26);
            u8g2.drawUTF8(x + 11 - u8g2.getUTF8Width(code) / 2, 49, code);
            u8g2.drawUTF8(x + 11 - u8g2.getUTF8Width(st) / 2, 61, st);
        }
    }
    return true;
}

// ---------------- 统一绘制入口 ----------------
// 底行临时提示 (oledMsg): 反白横条覆盖三页任一底行, 全页可见 (任务/记录已满/电量低等)
static void drawAll(const FlickerSnapshot *snap)
{
    u8g2.clearBuffer();
    if (s_resActive && s_page == 2 && drawInspectResultPage())   // 结果页状态分支
    {
        u8g2.sendBuffer();
        return;
    }
    drawTabBar();
    switch (s_page)
    {
    case 0:  drawMeterPage(snap);      break;
    case 1:  drawLedPage();            break;
    default: drawClassroomPage(snap);  break;
    }
    if (millis() < s_msgUntil && s_msg[0])
    {
        u8g2.drawBox(2, 52, 124, 12);
        u8g2.setDrawColor(0);
        u8g2.drawUTF8(5, 62, s_msg);
        u8g2.setDrawColor(1);
    }
    u8g2.sendBuffer();
}

// 每报告窗口例行刷新 (与网页广播同节拍)
void oledShow(const FlickerSnapshot *snap)
{
    if (!s_enabled) return;

    drawAll(snap);
}

// ---------------- 按键事件处理 (主循环上下文) ----------------
// 左右: 全局循环切页; 上下: 页内光标 (LED 同列行移动 / 教室时长循环); OK: 执行
void oledHandleKey(uint8_t ev)
{
    if (!s_enabled || ev == KEY_NONE) return;

    if (s_resActive)                        // 结果页: 任意键退出
    {
        s_resActive = false;
        if (ev != KEY_LEFT && ev != KEY_RIGHT)
        {
            s_clsStage = 0;                 // UP/DOWN/OK: 回教室页第 1 步菜单
            drawAll(flickerSnapshot());
            return;
        }
        // LEFT/RIGHT: 保留原切页意图, 继续走下方分支
    }

    switch (ev)
    {
    case KEY_LEFT:
        s_page = (s_page + 2) % 3;
        if (s_page == 2) s_clsStage = 0;    // 进入教室页回到菜单第 1 步
        break;
    case KEY_RIGHT:
        s_page = (s_page + 1) % 3;
        if (s_page == 2) s_clsStage = 0;
        break;
    case KEY_UP:
    case KEY_DOWN:
        if (s_page == 0)                    // 页 1 频闪仪: 切换指标摘要 ↔ 极简波形预览
        {
            s_meterView = (uint8_t)(1 - s_meterView);
        }
        else if (s_page == 1)               // LED 网格: 上下键在 7 个模式间循环
        {                                   // (列优先: 先左列 0常灭/1常亮/2 50Hz/3 100Hz, 再右列 4 500Hz/5 1kHz/6 5kHz)
            s_ledSel = (uint8_t)((s_ledSel + ((ev == KEY_DOWN) ? 1 : LED_MODE_COUNT - 1)) % LED_MODE_COUNT);
        }
        else if (s_page == 2 && !classroomIsRunning())
        {
            if (classroomInspectActive() || s_clsStage == 1)
                s_durSel = (uint8_t)((s_durSel + ((ev == KEY_DOWN) ? 1 : 2)) % 3);
            else if (s_clsStage == 2)
                s_clsStage = 1;                          // 第 3 步上下键: 返回选时长
            else
                s_clsMode = (uint8_t)(1 - s_clsMode);   // 第 1 步: 巡检(自动编号) ↔ 普通测量
        }
        break;
    case KEY_OK:
        if (s_page == 0)
        {
            s_meterView = (uint8_t)(1 - s_meterView);
        }
        else if (s_page == 1)
        {
            ledPwmSetMode(s_ledSel);        // 应用预选模式 (与网页 /led 同一接口)
        }
        else if (s_page == 2 && !classroomIsRunning())
        {
            if (classroomInspectActive())            // 巡检进行中: 测下一个点位 / 5 点齐全则结束巡检
            {
                uint8_t nx = classroomInspectNextPoint();
                if (nx)
                    classroomInspectStartPoint(nx, DUR_WINDOWS[s_durSel], 0);  // epoch 0 → 完成时回落 NTP 校时
                else
                {
                    uint16_t rid = classroomInspectTaskId();   // finish 内部置 inspCur=-1, 先记任务号
                    if (classroomInspectFinish())
                    {
                        s_resTaskId = rid;
                        s_resActive = true;    // 本次按键末尾 drawAll 立即绘制结果页
                    }
                }
            }
            else if (s_clsStage < 2)
            {
                s_clsStage++;                        // 第 1/2 步确认 → 下一步 (模式 → 时长 → 确认)
            }
            else if (s_clsMode == 0)
            {
                // 第 3 步确认 (巡检): 教室号自动编号 (Z001 起递增) 建任务并立即开始 C 点测量
                if (classroomInspectCreateAuto(0))
                {
                    s_clsStage = 0;                  // 菜单复位, 下次空闲回第 1 步
                    classroomInspectStartPoint(classroomInspectNextPoint(), DUR_WINDOWS[s_durSel], 0);
                }
                else
                    oledMsg("任务/记录已满");
            }
            else if (classroomStart(NULL, DUR_WINDOWS[s_durSel]))    // 普通测量 (NULL → 自动命名灯具 N)
            {
                s_clsStage = 0;
            }
            else
            {
                oledMsg("记录已满, 请先清空");
            }
        }
        break;                              // 页 3 运行中确认忽略 (防误触重启)
    default:
        return;
    }

    drawAll(flickerSnapshot());             // 立即重绘 (不等报告窗口)
}

void oledSetOtaStatus(bool active, uint8_t pct)
{
    s_otaPct = (pct > 100) ? 100 : pct;
    s_otaActive = active;
    if (!active)
        s_otaLastPct = 255;
}

bool oledTickOta(void)
{
    if (!s_otaActive)
        return false;
    if (!s_enabled)
        return true;

    uint8_t pct = s_otaPct;
    uint32_t now = millis();
    if (pct != s_otaLastPct || now - s_otaLastDrawMs >= 300)
    {
        s_otaLastPct = pct;
        s_otaLastDrawMs = now;
        u8g2.clearBuffer();
        u8g2.setFont(u8g2_font_wqy16_t_gb2312);
        const char *title = "固件升级中";
        u8g2.drawUTF8(64 - u8g2.getUTF8Width(title) / 2, 24, title);
        u8g2.drawFrame(14, 32, 100, 10);
        if (pct > 0)
            u8g2.drawBox(14, 32, pct, 10);
        u8g2.setFont(u8g2_font_wqy12_t_gb2312);
        char buf[16];
        snprintf(buf, sizeof(buf), "%u%%", (unsigned)pct);
        u8g2.drawUTF8(64 - u8g2.getUTF8Width(buf) / 2, 57, buf);
        u8g2.sendBuffer();
    }
    return true;
}
