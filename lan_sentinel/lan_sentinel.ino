/*
 * LAN Sentinel —— ESP32-C3 局域网哨兵
 *
 * 1. 用板内已保存的 WiFi 凭据自动联网
 * 2. 循环扫描本网段（/24）：UDP 探针触发 ARP + 读 lwIP ARP 表，得到在线设备 IP / MAC / 开放端口
 * 3. 首次启动自动"学习"现有设备并记为可信；之后出现新的陌生 MAC 就串口报警 + 推送飞书
 * 4. 内置网页看板：设备列表、在线状态、开放端口、一键标记可信
 */

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <ESPmDNS.h>
#include <WiFiUdp.h>
#include <time.h>

// Arduino-ESP32 不自带 lwIP 头文件，但 liblwip.a 里有符号，这里按 ABI 手动声明
extern "C" {
struct netif;
struct eth_addr { uint8_t addr[6]; };
extern struct netif *netif_default;
int8_t etharp_find_addr(struct netif *netif, const uint32_t *ipaddr,
                        struct eth_addr **eth_ret, const uint32_t **ip_ret);
}

// ---------------- 参数 ----------------
#define MAX_DEVICES   64
#define MAX_KNOWN     48
#define SCAN_PORT     80
#define CONNECT_MS    70
#define SCAN_INTERVAL 300000UL   // 两轮扫描间隔（ms）
#define OFFLINE_MS    600000UL   // 10 分钟没出现算离线

// 配网
#define AP_SSID       "lan-sentinel"
#define AP_PASS       "12345678"
#define BOOT_PIN      9          // C3 的 BOOT 键
#define BOOT_HOLD_MS  5000       // 长按 5 秒重新配网
#define CONNECT_WAIT  15000      // 联网等待时间
#define AP_LINGER_MS  600000UL   // 配网成功后热点再留一会儿（够你看清 IP），也可点页面按钮立即关
#define PROV_CONNECT_WAIT 25000  // 配网页提交后等多久判定失败（密码错时板子会反复重试，15 秒不够）

// 板载蓝灯（C3 SuperMini 常见接法：GPIO8，低电平点亮）
#define LED_PIN       8
#define LED_ACTIVE_LOW 1
#define LED_ALERT_MS  30000UL    // 陌生设备双闪持续多久

struct Device {
    bool     used;
    bool     probed;        // 是否已探测过端口
    uint32_t ip;            // host order: 192.168.1.5 -> 0xC0A80105
    uint8_t  mac[6];
    uint32_t lastSeen;      // millis
    uint16_t portMask;      // bit0=80 bit1=443 bit2=22 bit3=445 bit4=8080
};

static SemaphoreHandle_t g_lock = nullptr;   // 保护 g_dev / g_known

static Device   g_dev[MAX_DEVICES];
static String   g_known[MAX_KNOWN];
static int      g_knownCount = 0;

static WebServer     g_server(80);
static Preferences   g_prefs;

static String   g_webhook;
static bool     g_wifiOk = false;
static uint32_t g_lastScanEnd = 0;
static bool     g_scanRunning = false;
static bool     g_forceScan = true;      // 开机/手动命令时强制立即扫一轮
static volatile uint32_t g_lastWebActivity = 0;   // 有人在看看板时，扫描先让路
static bool     g_learning = false;
static uint8_t  g_scanOctet = 1;
static WiFiUDP  g_probeUdp;              // 扫描探针（UDP，只为触发 ARP）
static bool     g_udpReady = false;
static uint32_t g_scanStart = 0;

// 配网状态
static bool     g_provMode = false;      // 正在配网（热点开着）
static uint8_t  g_provStage = 0;         // 0=填表 1=正在连 2=成功 3=失败
static uint32_t g_apStopAt = 0;          // 成功后热点什么时候关
static uint32_t g_connectAt = 0;         // 提交表单后延迟一会儿再真正去连，先把页面发出去
static bool     g_exitProvOnConnect = false;   // 串口 set 命令连上后自动退出配网
static volatile bool g_doConnect = false;      // 连接任务待办
static String   g_pendSsid, g_pendPass;        // 连接任务要连的目标
static uint32_t g_tryStart = 0;                // 本次连接开始时刻
// 网页上点开关热点：延后一小会儿再执行，等响应发完，否则重开 WebServer 会把当前请求打断
static volatile uint8_t  g_apAction = 0;       // 0 无 1 开热点 2 关热点
static volatile uint32_t g_apActionAt = 0;
static String   g_cfgSsid;               // 待连接 / 已保存的 SSID
static String   g_cfgPass;
static String   g_provMsg;
static String   g_oldSsid;               // 进配网前用的旧网络，失败时退回去
static String   g_oldPass;
static String   g_myIp;                  // 联网后的本机 IP，方便展示
static String   g_ledText = "正常";       // 当前指示灯含义（网页上也显示）
static uint32_t g_ledAlertUntil = 0;     // 陌生设备告警灯效截止时刻

// 配网页里可选的 WiFi 列表（扫描一次缓存下来，别在请求里现扫，会阻塞十几秒）
#define MAX_APLIST 20
static String   g_apList[MAX_APLIST];
static int      g_apRssi[MAX_APLIST];
static int      g_apChan[MAX_APLIST];
static int      g_apCount = 0;

// ---------------- 固定 IP ----------------
// 路由器的 DHCP 每次给的地址可能变，重启后还常换一个，找看板就麻烦。
// 这里把地址钉死：开机前先 WiFi.config()，之后每回都在同一个地址上。
static IPAddress ipFromHost(uint32_t v);
static String    ipToStr(uint32_t v);
static uint32_t  ipToHost(const IPAddress &ip);
static bool      arpLookup(uint32_t ip, uint8_t macOut[6]);

static bool     g_ipFix = false;
static uint32_t g_fixIp = 0;         // 主机序
static uint32_t g_fixGw = 0;
static uint32_t g_fixMask = 0xFFFFFF00UL;

static void applyStaticIfSet() {
    if (!g_ipFix || !g_fixIp || !g_fixGw) return;
    IPAddress ip = ipFromHost(g_fixIp), gw = ipFromHost(g_fixGw), mask = ipFromHost(g_fixMask);
    IPAddress dns = gw;
    WiFi.config(ip, gw, mask, dns);
    Serial.printf("[WiFi] 使用固定 IP %s（网关 %s）\n", ip.toString().c_str(), gw.toString().c_str());
}

// 把当前地址就地固定下来
static void fixCurrentIp() {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[固定IP] 现在没联网，先让板子连上 WiFi 再试");
        return;
    }
    g_fixIp = ipToHost(WiFi.localIP());
    g_fixGw = ipToHost(WiFi.gatewayIP());
    g_fixMask = ipToHost((IPAddress)WiFi.subnetMask());
    if (!g_fixGw) g_fixGw = (g_fixIp & 0xFFFFFF00UL) | 1;
    if (g_fixMask == 0) g_fixMask = 0xFFFFFF00UL;
    g_ipFix = true;
    g_prefs.putBool("ipfix", true);
    g_prefs.putULong("fixip", g_fixIp);
    g_prefs.putULong("fixgw", g_fixGw);
    g_prefs.putULong("fixmask", g_fixMask);
    Serial.printf("[固定IP] 已锁定 %s，重启后也不会变\n", ipToStr(g_fixIp).c_str());
}

// 扫一遍网段：取最大已用地址往上找一个空位（用户要的“IP 最大值”方案）
static void fixAutoIp() {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[固定IP] 现在没联网，先让板子连上 WiFi 再试");
        return;
    }
    uint32_t self = ipToHost(WiFi.localIP());
    uint32_t base = self & 0xFFFFFF00UL;
    uint32_t selfIp = self;
    Serial.println("[固定IP] 正在扫网段找最大地址…");
    uint16_t usedMask[256 / 16];
    memset(usedMask, 0, sizeof(usedMask));
    for (int h = 1; h < 255; h++) {
        uint32_t ip = base | (uint32_t)h;
        if (ip == selfIp) { usedMask[h / 16] |= (1 << (h % 16)); continue; }
        WiFiClient c;
        c.connect(ipFromHost(ip), 80, 40);
        c.stop();
        uint8_t mac[6];
        if (arpLookup(ip, mac)) usedMask[h / 16] |= (1 << (h % 16));
    }
    int maxUsed = 0;
    for (int h = 254; h >= 1; h--)
        if (usedMask[h / 16] & (1 << (h % 16))) { maxUsed = h; break; }
    int pick = 0;
    for (int h = 254; h >= 2; h--)                    // 从 254 往下取第一个空位，尽量避开 DHCP 常发的低段
        if (!(usedMask[h / 16] & (1 << (h % 16)))) { pick = h; break; }
    if (!pick) { Serial.println("[固定IP] 找不到空闲地址，保持 DHCP"); return; }
    Serial.printf("[固定IP] 网段最大已用 .%d，取最高空位 .%d\n", maxUsed, pick);
    g_fixIp = base | (uint32_t)pick;
    g_fixGw = ipToHost(WiFi.gatewayIP());
    if (!g_fixGw) g_fixGw = base | 1;
    g_fixMask = 0xFFFFFF00UL;
    g_ipFix = true;
    g_prefs.putBool("ipfix", true);
    g_prefs.putULong("fixip", g_fixIp);
    g_prefs.putULong("fixgw", g_fixGw);
    g_prefs.putULong("fixmask", g_fixMask);
    Serial.printf("[固定IP] 已锁定 %s，正在切换…\n", ipToStr(g_fixIp).c_str());
}

// 应用新地址：重新 config + 重连（不用重启）
static void reloadWithStatic() {
    applyStaticIfSet();
    WiFi.disconnect();
    delay(200);
    if (g_cfgSsid.length()) WiFi.begin(g_cfgSsid.c_str(), g_cfgPass.c_str());
    else WiFi.begin();
}

// ---------------- 小工具 ----------------
static IPAddress ipFromHost(uint32_t v) {
    return IPAddress((uint8_t)(v >> 24), (uint8_t)(v >> 16),
                     (uint8_t)(v >> 8), (uint8_t)v);
}

static uint32_t ipToHost(const IPAddress &a) {
    return ((uint32_t)a[0] << 24) | ((uint32_t)a[1] << 16) |
           ((uint32_t)a[2] << 8) | (uint32_t)a[3];
}

static String ipToStr(uint32_t v) {
    return String((v >> 24) & 0xFF) + "." + String((v >> 16) & 0xFF) + "." +
           String((v >> 8) & 0xFF) + "." + String(v & 0xFF);
}

static String macToStr(const uint8_t *m) {
    char buf[18];
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
             m[0], m[1], m[2], m[3], m[4], m[5]);
    return String(buf);
}

static bool parseMac(const String &s, uint8_t out[6]) {
    unsigned int v[6];
    if (sscanf(s.c_str(), "%x:%x:%x:%x:%x:%x",
               &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return false;
    for (int i = 0; i < 6; i++) {
        if (v[i] > 255) return false;
        out[i] = (uint8_t)v[i];
    }
    return true;
}

static String portsToStr(uint16_t mask) {
    String s;
    const uint16_t ports[5] = {80, 443, 22, 445, 8080};
    for (int i = 0; i < 5; i++)
        if (mask & (1 << i)) { s += String(ports[i]) + " "; }
    s.trim();
    return s;
}

static String agoToStr(uint32_t ms) {
    uint32_t s = ms / 1000;
    if (s < 60)   return String(s) + " 秒前";
    if (s < 3600) return String(s / 60) + " 分钟前";
    return String(s / 3600) + " 小时前";
}

static bool isKnown(const uint8_t *mac) {
    String m = macToStr(mac);
    for (int i = 0; i < g_knownCount; i++)
        if (g_known[i] == m) return true;
    return false;
}

static void persistKnown() {
    String joined;
    for (int i = 0; i < g_knownCount; i++) {
        if (i) joined += ",";
        joined += g_known[i];
    }
    g_prefs.putString("known", joined);
}

static void loadKnown() {
    g_knownCount = 0;
    String joined = g_prefs.getString("known", "");
    int start = 0;
    while (start < (int)joined.length() && g_knownCount < MAX_KNOWN) {
        int comma = joined.indexOf(',', start);
        if (comma < 0) comma = joined.length();
        String item = joined.substring(start, comma);
        item.trim();
        if (item.length() == 17) g_known[g_knownCount++] = item;
        start = comma + 1;
    }
}

static bool addKnown(const uint8_t *mac) {
    if (isKnown(mac)) return false;
    if (g_knownCount >= MAX_KNOWN) return false;
    g_known[g_knownCount++] = macToStr(mac);
    persistKnown();
    return true;
}

// ---------------- ARP ----------------
static bool arpLookup(uint32_t ipHostOrder, uint8_t macOut[6]) {
    if (!netif_default) return false;
    uint32_t raw = __builtin_bswap32(ipHostOrder);   // 转网络字节序
    struct eth_addr *eth = nullptr;
    const uint32_t *ipRet = nullptr;
    if (etharp_find_addr(netif_default, &raw, &eth, &ipRet) < 0) return false;
    if (!eth) return false;
    memcpy(macOut, eth->addr, 6);
    return true;
}

static void probePorts(Device &d) {
    static const uint16_t ports[5] = {80, 443, 22, 445, 8080};
    uint16_t mask = 0;
    for (int i = 0; i < 5; i++) {
        WiFiClient c;
        if (c.connect(ipFromHost(d.ip), ports[i], 400)) {
            mask |= (1 << i);
            c.stop();
        }
    }
    d.portMask = mask;
    d.probed = true;
}

// ---------------- 推送 ----------------
static void sendWebhook(const String &text) {
    if (g_webhook.length() < 10) return;
    HTTPClient http;
    http.setConnectTimeout(4000);
    http.setTimeout(6000);
    if (!http.begin(g_webhook)) return;
    http.addHeader("Content-Type", "application/json");
    String body = "{\"msg_type\":\"text\",\"content\":{\"text\":\"";
    body += text;
    body += "\"}}";
    int code = http.POST(body);
    Serial.printf("[推送] HTTP %d\n", code);
    http.end();
}

static void alertNewDevice(const Device &d) {
    String p = portsToStr(d.portMask);
    if (p.length() == 0) p = "无";

    g_ledAlertUntil = millis() + LED_ALERT_MS;   // 蓝灯双闪 30 秒

    String msg = "【局域网哨兵】有陌生设备接入\n";
    msg += "IP：" + ipToStr(d.ip) + "\n";
    msg += "MAC：" + macToStr(d.mac) + "\n";
    msg += "开放端口：" + p + "\n";
    msg += "如果这是你的设备，打开看板点\"标记可信\"";

    Serial.println();
    Serial.println("!!! " + msg);
    Serial.println();
    sendWebhook(msg);
}

// ---------------- 扫描 ----------------
static Device *findOrCreate(const uint8_t *mac, uint32_t ip) {
    for (int i = 0; i < MAX_DEVICES; i++)
        if (g_dev[i].used && memcmp(g_dev[i].mac, mac, 6) == 0) return &g_dev[i];

    for (int i = 0; i < MAX_DEVICES; i++) {
        if (!g_dev[i].used) {
            Device &d = g_dev[i];
            memset(&d, 0, sizeof(d));
            d.used = true;
            memcpy(d.mac, mac, 6);
            d.ip = ip;
            d.lastSeen = millis();
            return &d;
        }
    }
    return nullptr;
}

static void startScan() {
    g_scanRunning = true;
    g_scanOctet = 1;
    g_scanStart = millis();
    g_learning = (g_knownCount == 0);
    Serial.printf("[扫描] 开始%s\n", g_learning ? "（首次运行，自动学习现有设备）" : "");
    if (g_learning) {
        String m = "【局域网哨兵】已上线，正在学习现有设备，学习完成后新设备接入会通知你";
        sendWebhook(m);
    }
}

static void finishScan() {
    g_scanRunning = false;
    g_lastScanEnd = millis();
    if (g_learning) {
        int n = 0;
        xSemaphoreTake(g_lock, portMAX_DELAY);
        for (int i = 0; i < MAX_DEVICES; i++) if (g_dev[i].used) n++;
        persistKnown();
        xSemaphoreGive(g_lock);
        Serial.printf("[学习] 完成，已记录 %d 台可信设备\n", n);
        sendWebhook("【局域网哨兵】学习完成，已记录 " + String(n) + " 台设备，之后有陌生设备接入会通知你");
    }
    Serial.printf("[扫描] 完成，用时 %lu ms\n", (unsigned long)(millis() - g_scanStart));
}

static void scanStep() {
    if (!g_wifiOk) return;

    if (!g_scanRunning) {
        if (!g_forceScan && (millis() - g_lastScanEnd < SCAN_INTERVAL)) return;
        g_forceScan = false;
        startScan();
        return;
    }

    // 有人在看网页时放慢扫描节奏，别和网页抢 Wi-Fi 队列
    uint32_t pace = (millis() - g_lastWebActivity < 5000) ? 220 : 20;

    uint32_t selfIp = ipToHost(WiFi.localIP());
    uint32_t ip = (selfIp & 0xFFFFFF00UL) | g_scanOctet;

    if (ip != selfIp && (uint8_t)g_scanOctet != 255) {
        // 用 UDP 探一下就行：目的是让 lwIP 去 ARP 解析这个 IP，从而知道它是否存在。
        // 早先用 TCP connect 探测，254 次连接会把 lwIP 的 socket 池（默认 10 个）占满、
        // 剩下的卡在 TIME_WAIT 里，网页请求直接连不上——所以改成 UDP，零连接、零 TIME_WAIT。
        if (!g_udpReady) {
            g_probeUdp.begin(45678);
            g_udpReady = true;
        }
        g_probeUdp.beginPacket(ipFromHost(ip), 9);
        g_probeUdp.write((uint8_t)0);
        g_probeUdp.endPacket();
        vTaskDelay(pdMS_TO_TICKS(35));      // 给 ARP 请求一点时间往返

        uint8_t mac[6];
        bool found = arpLookup(ip, mac);
        if (!found) {                       // 有的设备回 ARP 慢一点，再等 45ms 补一次
            vTaskDelay(pdMS_TO_TICKS(45));
            found = arpLookup(ip, mac);
        }
        if (found) {
            bool needProbe = false;
            bool needAlert = false;
            Device snap;
            if (xSemaphoreTake(g_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
                Device *d = findOrCreate(mac, ip);
                if (d) {
                    d->ip = ip;
                    d->lastSeen = millis();
                    snap = *d;
                    needProbe = !d->probed && !g_learning;
                    needAlert = !isKnown(mac);
                }
                xSemaphoreGive(g_lock);
            }
            if (needProbe) {
                Device tmp = snap;
                probePorts(tmp);
                if (xSemaphoreTake(g_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
                    Device *d = findOrCreate(mac, ip);
                    if (d) {
                        d->portMask = tmp.portMask;
                        d->probed = true;
                    }
                    xSemaphoreGive(g_lock);
                }
            }
            if (needAlert) {
                if (g_learning) {
                    if (xSemaphoreTake(g_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
                        addKnown(mac);
                        xSemaphoreGive(g_lock);
                    }
                } else {
                    alertNewDevice(snap);
                    if (xSemaphoreTake(g_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
                        addKnown(mac);      // 只报一次，之后算已知，避免刷屏
                        xSemaphoreGive(g_lock);
                    }
                }
            }
        }
    }

    if (++g_scanOctet >= 255) finishScan();
    else vTaskDelay(pdMS_TO_TICKS(pace));
}

// 扫描放在独立任务里跑，socket 阻塞时会主动让出 CPU，网页就不会被拖住
static void scanTask(void *arg) {
    for (;;) {
        if (g_provMode && g_provStage < 2) {   // 填表/连接中不扫网段，抢 lwIP 会让配网页卡死；配完就恢复扫描
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        scanStep();
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

// 连接单独放一个任务：WiFi.begin() 会引起 STA 重新关联，卡在网页任务里会让整个网页服务吊死
static void connectTask(void *arg) {
    for (;;) {
        if (g_apAction && (int32_t)(millis() - g_apActionAt) >= 0) {
            uint8_t a = g_apAction;
            g_apAction = 0;
            if (a == 1 && !g_provMode) startProvisioning();
            if (a == 2 && g_provMode)  stopProvisioning();
        }
        if (g_doConnect && g_connectAt && millis() >= g_connectAt) {
            g_doConnect = false;
            g_connectAt = 0;
            g_tryStart = millis();
            // 热点和 STA 都用 192.168.1.254，同网段不能双活：先把热点收掉再连
            if (WiFi.getMode() & WIFI_AP) {
                WiFi.softAPdisconnect(true);
                WiFi.mode(WIFI_STA);
                delay(100);
                g_probeUdp.stop();
                g_udpReady = false;
                g_server.stop();
                delay(50);
                g_server.begin();
                Serial.println("[配网] 已关闭热点，开始连新网络");
            }
            applyStaticIfSet();                 // 固定地址要在 begin 之前喂进去，配完仍是 .254
            Serial.printf("[配网] 发起连接 %s\n", g_pendSsid.c_str());
            WiFi.begin(g_pendSsid.c_str(), g_pendPass.c_str());
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

// 网页单独一个高优先级任务，保证看板随时能开
static void webTask(void *arg) {
    for (;;) {
        g_server.handleClient();
        provTick();
        vTaskDelay(pdMS_TO_TICKS(3));
    }
}

// ---------------- 网页 ----------------
// 一个页面搞定：状态 + 配网 + 热点 + 设备表
static String buildPage() {
    String h;
    h.reserve(5600);
    h += F("<!DOCTYPE html><html lang='zh'><head><meta charset='utf-8'>");
    h += F("<meta name='viewport' content='width=device-width,initial-scale=1'>");
    h += F("<meta http-equiv='refresh' content='8'><title>局域网哨兵</title><style>");
    h += F("*{box-sizing:border-box}");
    h += F("body{margin:0;background:#0e1116;color:#e6edf3;font:14px/1.6 -apple-system,'Segoe UI',Roboto,sans-serif;-webkit-text-size-adjust:100%}");
    h += F("header{padding:10px 14px;background:#161b22;border-bottom:1px solid #30363d;display:flex;flex-wrap:wrap;align-items:center;gap:4px 8px}");
    h += F("h1{font-size:15px;margin:0;font-weight:600}");
    h += F(".pill{font-size:10.5px;padding:1px 7px;border-radius:20px;border:1px solid #1f6feb66;color:#58a6ff}");
    h += F(".meta{font-size:11.5px;color:#8b949e;flex:1 1 100%;line-height:1.55}");
    h += F("main{padding:10px;display:grid;gap:10px;max-width:1080px;margin:0 auto;align-items:start}");
    h += F("@media(min-width:880px){main{grid-template-columns:330px 1fr}.stack{grid-column:1}.wide{grid-column:2}}");
    h += F(".card{background:#161b22;border:1px solid #30363d;border-radius:10px;padding:12px}");
    h += F(".card+.card{margin-top:10px}");
    h += F("h2{font-size:13px;margin:0 0 8px;color:#c9d1d9;font-weight:600}");
    h += F("label{display:block;font-size:11.5px;color:#8b949e;margin:9px 0 4px}");
    h += F("input,select{width:100%;padding:8px;border-radius:7px;border:1px solid #30363d;background:#0d1117;color:#e6edf3;font-size:14px}");
    h += F("button{width:100%;margin-top:10px;padding:9px;border:0;border-radius:7px;background:#238636;color:#fff;font-size:14px;font-weight:600}");
    h += F(".ip{font-size:clamp(20px,6vw,27px);font-weight:700;color:#3fb950;letter-spacing:.5px;margin:2px 0 4px;word-break:break-all}");
    h += F(".dim{color:#8b949e;font-size:12px;line-height:1.6;margin:6px 0}");
    h += F(".err{color:#f85149;font-size:12px;line-height:1.6;margin:6px 0}");
    h += F(".tw{overflow-x:auto;-webkit-overflow-scrolling:touch}");
    h += F("table{width:100%;border-collapse:collapse;font-size:12.5px;min-width:480px}");
    h += F("th,td{padding:6px 8px;text-align:left;border-bottom:1px solid #21262d;white-space:nowrap}");
    h += F("th{color:#8b949e;font-weight:500;font-size:11px}");
    h += F(".on{color:#3fb950}.off{color:#6e7681}tr.new{background:#3d1d1d}");
    h += F(".tag{display:inline-block;padding:1px 6px;border-radius:9px;font-size:10.5px;background:#21262d;color:#8b949e}");
    h += F("a{color:#58a6ff;text-decoration:none}");
    h += F("a.btn{display:inline-block;background:#238636;color:#fff;padding:2px 8px;border-radius:6px;font-size:11px}");
    h += F(".row{display:flex;gap:8px;margin-top:10px}.row a{flex:1;text-align:center;padding:7px 6px;border:1px solid #30363d;border-radius:7px;font-size:12px}");
    h += F("</style></head><body><header><h1>局域网哨兵</h1><span class='pill'>");
    h += g_ipFix ? "固定IP" : "动态IP";
    h += F("</span><div class='meta'>");
    h += "本机 " + ipToStr(ipToHost(WiFi.localIP())) + " · 信号 " + String(WiFi.RSSI()) + " dBm";
    h += " · 可信 " + String(g_knownCount) + " 台";
    if (g_scanRunning) h += " · 扫描 " + String(g_scanOctet) + "/254";
    h += " · 蓝灯：" + g_ledText;
    h += "</div></header><main><div class='stack'>";

    // ---- 网络配置 ----
    h += F("<section class='card'><h2>网络配置</h2>");
    if (g_provStage == 2) {
        h += "<div class='ip'>" + g_myIp + "</div>";
        h += "<div class='dim'>已连上 <b>" + WiFi.SSID() + "</b></div>";
    } else if (g_provStage == 3) {
        h += "<div class='err'>连接失败：" + g_provMsg + "</div>";
    } else if (g_provStage == 1) {
        h += "<div class='dim'>正在连接 <b>" + g_cfgSsid + "</b>…（几秒后自动刷新）</div>";
    } else {
        String lastFail = g_prefs.getString("lastfail", "");
        if (lastFail.length()) h += "<div class='err'>上次没成功：" + lastFail + "</div>";
        h += F("<div class='dim'>选 2.4G 网络，填密码，保存后板子会连上并回到同一个地址。</div>");
    }

    if (g_provStage != 1) {
        h += F("<form method='POST' action='/save'>");
        h += F("<label>WiFi 名称</label><select name='ssid'>");
        for (int i = 0; i < g_apCount; i++) {
            h += "<option value='" + g_apList[i] + "'>" + g_apList[i] +
                 "（" + String(g_apRssi[i]) + "dBm · ch" + String(g_apChan[i]) + "）</option>";
        }
        if (g_apCount == 0) h += F("<option value=''>（列表空，点下面重新扫描）</option>");
        h += F("</select>");
        h += F("<label>或手输名称（隐藏网络）</label><input name='ssid2' placeholder='留空用上面的'>");
        h += F("<label>密码</label><input name='pass' type='password' placeholder='WiFi 密码'>");
        h += F("<button type='submit'>保存并连接</button></form>");
    }
    h += F("</section>");

    // ---- 配网热点 ----
    h += F("<section class='card'><h2>配网热点</h2>");
    if (g_provMode) {
        h += "<div class='ip'>" + WiFi.softAPIP().toString() + "</div>";
        h += F("<div class='dim'>");
        h += "<b>" AP_SSID "</b> / <b>" AP_PASS "</b> · 信道 " + String(WiFi.channel()) +
             " · 客户端 " + String(WiFi.softAPgetStationNum()) + " 台";
        h += F("</div><div class='dim'>连着热点时用同一个地址就能开本页（此时手机没有外网，正常）。</div>");
        h += F("<div class='row'><a href='/apstop'>关闭热点</a><a href='/rescan'>重新扫描 WiFi</a></div>");
    } else {
        h += F("<div class='dim'>未开启。换网络或没网时打开它：连上热点后仍然是 <b>http://192.168.1.254/</b>"
               "（此时板子离开路由器，本页会短暂打不开，属正常）。</div>");
        h += F("<div class='row'><a href='/apstart'>开启配网热点</a><a href='/rescan'>重新扫描 WiFi</a></div>");
    }
    h += F("</section></div>");

    // ---- 设备表 ----
    h += F("<section class='card wide'><h2>局域网设备</h2><div class='tw'><table><thead><tr>");
    h += F("<th>状态</th><th>IP</th><th>MAC</th><th>端口</th><th>最近在线</th><th>信任</th></tr></thead><tbody>");

    int rows = 0;
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (!g_dev[i].used) continue;
        Device &d = g_dev[i];
        bool on = (millis() - d.lastSeen) < OFFLINE_MS;
        bool known = isKnown(d.mac);
        String p = portsToStr(d.portMask);
        h += known ? "<tr>" : "<tr class='new'>";
        h += String("<td>") + (on ? "<span class='on'>在线</span>" : "<span class='off'>离线</span>") + "</td>";
        h += "<td>" + ipToStr(d.ip) + "</td>";
        h += "<td>" + macToStr(d.mac) + "</td>";
        h += "<td>" + (p.length() ? p : String("—")) + "</td>";
        h += "<td>" + agoToStr(millis() - d.lastSeen) + "</td>";
        h += known ? String("<td><span class='tag'>可信</span></td>")
                   : ("<td><a class='btn' href='/known?mac=" + macToStr(d.mac) + "'>标记可信</a></td>");
        h += "</tr>";
        rows++;
    }
    if (rows == 0) h += F("<tr><td colspan='6'>还没扫到设备，等十几秒刷新看看</td></tr>");
    h += F("</tbody></table></div></section></main></body></html>");
    return h;
}

// ---------------- 配网 ----------------
static void onNetConnected(bool fromProv) {
    g_wifiOk = true;
    g_myIp = WiFi.localIP().toString();
    configTime(8 * 3600, 0, "ntp.aliyun.com", "cn.pool.ntp.org", "pool.ntp.org");
    if (MDNS.begin("lan-sentinel")) {
        MDNS.addService("http", "tcp", 80);
    }
    Serial.println();
    Serial.println("==========================================");
    Serial.printf("  WiFi : %s\n", WiFi.SSID().c_str());
    Serial.printf("  本机IP: %s\n", g_myIp.c_str());
    Serial.printf("  看板  : http://%s/\n", g_myIp.c_str());
    Serial.printf("  域名  : http://lan-sentinel.local/\n");
    Serial.println("==========================================");
    Serial.println();
    if (fromProv) {
        sendWebhook("【局域网哨兵】配网成功，访问 http://" + g_myIp + "/");
    }
}

// 配网热点的客户端连入/断开日志
static void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event == ARDUINO_EVENT_WIFI_AP_STACONNECTED) {
        Serial.printf("[配网] 客户端接入 %02X:%02X:%02X:%02X:%02X:%02X\n",
                      info.wifi_ap_staconnected.mac[0], info.wifi_ap_staconnected.mac[1],
                      info.wifi_ap_staconnected.mac[2], info.wifi_ap_staconnected.mac[3],
                      info.wifi_ap_staconnected.mac[4], info.wifi_ap_staconnected.mac[5]);
    } else if (event == ARDUINO_EVENT_WIFI_AP_STADISCONNECTED) {
        Serial.printf("[配网] 客户端断开 %02X:%02X:%02X:%02X:%02X:%02X\n",
                      info.wifi_ap_stadisconnected.mac[0], info.wifi_ap_stadisconnected.mac[1],
                      info.wifi_ap_stadisconnected.mac[2], info.wifi_ap_stadisconnected.mac[3],
                      info.wifi_ap_stadisconnected.mac[4], info.wifi_ap_stadisconnected.mac[5]);
    }
}

static void doApScan() {
    WiFi.scanDelete();
    int n = WiFi.scanNetworks(false, true);
    if (n < 0) n = 0;
    g_apCount = 0;
    for (int i = 0; i < n && g_apCount < MAX_APLIST; i++) {
        String ssid = WiFi.SSID(i);
        if (ssid.length() == 0) continue;
        g_apList[g_apCount] = ssid;
        g_apRssi[g_apCount] = WiFi.RSSI(i);
        g_apChan[g_apCount] = WiFi.channel(i);
        g_apCount++;
    }
    WiFi.scanDelete();
    Serial.printf("[配网] 扫到 %d 个 WiFi\n", g_apCount);
}

static void startProvisioning() {
    g_provMode = true;
    g_provStage = 0;
    g_provMsg = "";
    g_oldSsid = g_prefs.getString("ssid", "");
    g_oldPass = g_prefs.getString("pass", "");

    // 先在 STA 态扫一遍列表（AP 状态下扫描会把热点卡住几秒）
    WiFi.mode(WIFI_STA);
    delay(200);
    doApScan();

    // 热点地址和固定 IP 用同一个：192.168.1.254，用户只需要记一个地址。
    // 代价是同网段不能双活，所以这里开“纯 AP”，配网期间 STA 断开（反正连热点也上不了外网）。
    WiFi.mode(WIFI_AP);
    delay(150);
    IPAddress apIp(192, 168, 1, 254);
    WiFi.softAPConfig(apIp, apIp, IPAddress(255, 255, 255, 0));
    bool ok = WiFi.softAP(AP_SSID, AP_PASS, 6, 0, 4);

    Serial.println();
    Serial.println("########## 进入配网模式 ##########");
    if (ok) {
        Serial.printf("  热点已开启：%s  密码：%s\n", AP_SSID, AP_PASS);
        Serial.printf("  热点地址：http://%s/  （和看板同一个地址）\n", WiFi.softAPIP().toString().c_str());
        Serial.printf("  信道：%d  已连接客户端：%d\n", WiFi.channel(), WiFi.softAPgetStationNum());
    } else {
        Serial.println("  !! 热点启动失败");
    }
    Serial.println("##################################");

    // 监听 socket 是在改 mode 之前建的，绑在旧网卡上会“能连上但没响应”，重开一次
    g_probeUdp.stop();
    g_udpReady = false;
    g_server.stop();
    delay(50);
    g_server.begin();
}

static void stopProvisioning() {
    bool wasAp = (WiFi.getMode() & WIFI_AP);
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    g_provMode = false;
    g_provStage = 0;
    // 切模式会把之前的监听 socket 弄失效，重开一次
    g_probeUdp.stop();
    g_udpReady = false;
    g_server.stop();
    delay(100);
    g_server.begin();
    // 关掉热点后自己回到已保存的网络，别当孤儿
    if (wasAp && g_cfgSsid.length() && WiFi.status() != WL_CONNECTED) {
        g_pendSsid = g_cfgSsid;
        g_pendPass = g_cfgPass;
        g_doConnect = true;
        g_connectAt = millis() + 300;
        Serial.printf("[配网] 热点已关闭，正在回到 %s\n", g_cfgSsid.c_str());
    } else {
        Serial.println("[配网] 热点已关闭，回到正常工作");
    }
    g_lastScanEnd = 0;
    g_forceScan = true;
}

// 配网页面
static String buildProvPage() {
    String h;
    h += F("<!DOCTYPE html><html><head><meta charset='utf-8'>");
    h += F("<meta name='viewport' content='width=device-width,initial-scale=1'>");
    if (g_provStage == 1) h += F("<meta http-equiv='refresh' content='2'>");
    h += F("<title>局域网哨兵 · 配网</title><style>");
    h += F("body{font-family:-apple-system,'Segoe UI',Roboto,sans-serif;background:#0e1116;color:#e6edf3;margin:0;padding:24px}");
    h += F(".card{max-width:420px;margin:0 auto;background:#161b22;border:1px solid #30363d;border-radius:14px;padding:22px}");
    h += F("h1{font-size:19px;margin:0 0 4px}p{color:#8b949e;font-size:13px;line-height:1.7;margin:8px 0}");
    h += F("label{display:block;font-size:12px;color:#8b949e;margin:16px 0 6px}");
    h += F("input,select{width:100%;box-sizing:border-box;padding:11px;border-radius:8px;border:1px solid #30363d;background:#0d1117;color:#e6edf3;font-size:15px}");
    h += F("button{width:100%;margin-top:18px;padding:12px;border:0;border-radius:8px;background:#238636;color:#fff;font-size:15px;font-weight:600}");
    h += F(".ip{font-size:30px;font-weight:700;color:#3fb950;letter-spacing:1px;margin:14px 0;word-break:break-all}");
    h += F("a{color:#58a6ff}.ok{color:#3fb950}.err{color:#f85149}");
    h += F("</style></head><body><div class='card'>");

    if (g_provStage == 2) {
        h += F("<h1 class='ok'>配网成功</h1>");
        h += F("<p>本机已连上新 WiFi，地址是：</p>");
        h += "<div class='ip'>" + g_myIp + "</div>";
        h += F("<p>请把手机/电脑连回<b>同一个 WiFi</b>，然后访问上面的地址（或 <a href='http://lan-sentinel.local/'>lan-sentinel.local</a>）。</p>");
        h += F("<p>热点会一直开着，你随时能回来这个页面查 IP；不用了再点下面关掉。</p>");
        h += F("<p><a href='/done'>已记下地址，关闭热点 →</a></p>");
    } else if (g_provStage == 1) {
        h += F("<h1>正在连接…</h1>");
        h += "<p>正在尝试连接 <b>" + g_cfgSsid + "</b>，请稍候。</p>";
    } else if (g_provStage == 3) {
        h += F("<h1 class='err'>连接失败</h1>");
        h += "<p>" + g_provMsg + "</p>";
        h += F("<p>常见原因：密码错、路由器只有 5G、信号太弱。点下面重来。</p>");
        h += F("<p><a href='/'>← 重新输入</a></p>");
    } else {
        h += F("<h1>局域网哨兵 · 配网</h1>");
        h += F("<p>选一个 2.4G 的 WiFi，填密码，保存后板子会自动连上并显示自己的 IP。</p>");
        String lastFail = g_prefs.getString("lastfail", "");
        if (lastFail.length()) {
            h += "<p style='color:#f85149'>上次没成功：" + lastFail + "</p>";
        }
        if (g_wifiOk) {
            h += "<p>当前仍连在 <b>" + WiFi.SSID() + "</b>，IP <b>" + g_myIp +
                 "</b>，也可以直接用 http://" + g_myIp + "/ 访问本页。</p>";
        }
        h += F("<form method='POST' action='/save'>");
        h += F("<label>WiFi 名称</label>");
        h += F("<select name='ssid'>");
        for (int i = 0; i < g_apCount; i++) {
            h += "<option value='" + g_apList[i] + "'>" + g_apList[i] +
                 "（" + String(g_apRssi[i]) + " dBm，信道" + String(g_apChan[i]) + "）</option>";
        }
        h += F("</select>");
        h += F("<p><a href='/rescan'>重新扫描</a></p>");
        h += F("<label>或者手动输入名称（隐藏网络）</label>");
        h += F("<input name='ssid2' placeholder='留空则用上面选的'>");
        h += F("<label>密码</label>");
        h += F("<input name='pass' type='password' placeholder='WiFi 密码'>");
        h += F("<button type='submit'>保存并连接</button>");
        h += F("</form>");
        h += F("<p><a href='/done'>不配了，关闭热点 →</a></p>");
    }
    h += F("</div></body></html>");
    return h;
}

static void handleRescan() {
    g_lastWebActivity = millis();
    if (g_provMode) doApScan();
    g_server.sendHeader("Location", "/");
    g_server.send(302, "text/plain", "");
}

// 用户点“关闭热点”：页面先发完，再延迟 2 秒收工
static void handleDone() {
    g_server.send(200, "text/html; charset=utf-8",
                  "<!doctype html><meta charset=utf-8><body style='font:17px/1.8 system-ui;padding:26px;background:#0e1116;color:#e6edf3'>"
                  "<p>热点即将关闭，板子继续在原来的 WiFi 上跑。</p>"
                  "<p style='color:#8b949e'>以后想再配网：长按 BOOT 5 秒。</p></body>");
    g_apStopAt = millis() + 2000;
}

static void handleSave() {
    g_lastWebActivity = millis();
    String ssid2 = g_server.arg("ssid2");
    ssid2.trim();
    g_cfgSsid = ssid2.length() ? ssid2 : g_server.arg("ssid");
    g_cfgPass = g_server.arg("pass");
    if (!g_cfgSsid.length()) {
        g_provStage = 3;
        g_provMsg = "没选 WiFi 名称";
    } else {
        g_provStage = 1;
        g_provMsg = "";
        g_pendSsid = g_cfgSsid;
        g_pendPass = g_cfgPass;
        g_doConnect = true;                // 交给连接任务，网页任务只管回页面
        g_connectAt = millis() + 2000;     // 等页面发完再去连，避免连接被 STA 切换冲断
        Serial.printf("[配网] 准备连接 %s\n", g_cfgSsid.c_str());
    }
    // 只回一个小页面：大页面会被拆包，STA 一断就传不完
    String tiny = F("<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>");
    tiny += F("<meta http-equiv=refresh content='2'><body style='font:17px/1.8 system-ui;padding:26px;background:#0e1116;color:#e6edf3'>");
    if (g_provStage == 0) {
        tiny += F("<p style='color:#f85149'>请填写 WiFi 名称</p>");
    } else {
        tiny += F("<p>正在连接 <b>");
        tiny += g_cfgSsid;
        tiny += F("</b> …</p><p style='color:#8b949e'>设备会先断开当前网络去连新的，本页可能中断一下，自动重连后刷新即可。<br>最多等 25 秒，成功就直接显示设备 IP。</p>");
    }
    tiny += F("</body>");
    g_server.send(200, "text/html; charset=utf-8", tiny);
}

// 配网期间的状态推进（放在 web 任务里轮询）
static void provTick() {
    if (!g_provMode && g_provStage == 0) return;
    static uint32_t lastLog = 0;

    // 配网期间老网络若连上了，也把 IP 记下来，方便从局域网直接访问
    if (g_provStage == 0 && !g_wifiOk && WiFi.status() == WL_CONNECTED) {
        onNetConnected(false);
        if (g_exitProvOnConnect) {
            g_exitProvOnConnect = false;
            g_prefs.putBool("force_ap", false);
            stopProvisioning();
            return;
        }
    }

    if (g_provStage == 1) {
        if (g_doConnect || g_connectAt) return;   // 发起连接交给独立任务，网页任务只负责看结果
        if (g_tryStart == 0) g_tryStart = millis();
        if (millis() - lastLog > 1000) {
            lastLog = millis();
            Serial.printf("[配网] 状态=%d 已等 %lus\n", (int)WiFi.status(),
                          (unsigned long)((millis() - g_tryStart) / 1000));
        }
        if (WiFi.status() == WL_CONNECTED) {
            g_tryStart = 0;
            lastLog = 0;
            g_provStage = 2;
            g_prefs.putString("ssid", g_cfgSsid);
            g_prefs.putString("pass", g_cfgPass);
            g_prefs.remove("lastfail");
            // 换了网段（比如换到 192.168.10.x），旧的固定地址就废了，自动退回 DHCP
            if (g_ipFix && (ipToHost(WiFi.localIP()) & 0xFFFFFF00UL) != (g_fixIp & 0xFFFFFF00UL)) {
                g_ipFix = false;
                g_prefs.putBool("ipfix", false);
                Serial.println("[固定IP] 网段变了，已自动关闭固定地址");
            }
            // 热点和看板是同一个地址，连上就关热点，避免两个接口抢 .254
            if (WiFi.getMode() & WIFI_AP) {
                WiFi.softAPdisconnect(true);
                WiFi.mode(WIFI_STA);
                g_probeUdp.stop();
                g_udpReady = false;
                g_server.stop();
                delay(50);
                g_server.begin();
            }
            onNetConnected(true);
        } else if (millis() - g_tryStart > PROV_CONNECT_WAIT) {
            int st = (int)WiFi.status();
            g_tryStart = 0;
            lastLog = 0;
            g_provStage = 3;
            bool inScan = false;
            for (int i = 0; i < g_apCount; i++)
                if (g_apList[i] == g_cfgSsid) { inScan = true; break; }
            if (!inScan)
                g_provMsg = "扫不到这个 WiFi（名字核对一下；如果它是 5G 网络，C3 只支持 2.4G。隐藏网络请忽略此条）。";
            else if (st == WL_CONNECT_FAILED)
                g_provMsg = "密码不对，或路由器要求 WPA3 加密（本固件只支持 WPA2）。";
            else
                g_provMsg = "25 秒内没连上（状态码 " + String(st) + "）：多半是密码错、信号太弱，或路由器开了 MAC 白名单。";
            WiFi.disconnect();
            // 退回原来的网络，别让设备变成谁都找不到的孤儿
            if (g_oldSsid.length() && g_oldSsid != g_cfgSsid) {
                g_provMsg += " 已自动退回 " + g_oldSsid + "。";
                g_doConnect = true;          // 交回连接任务处理，别在网页任务里卡住
                g_pendSsid = g_oldSsid;
                g_pendPass = g_oldPass;
                g_connectAt = millis() + 300;
            }
            g_prefs.putString("lastfail", g_provMsg);   // 存下来，下次开机配网页上还能看到上次为什么失败
            Serial.printf("[配网] 连接失败 status=%d：%s\n", st, g_provMsg.c_str());
        }
    } else if (g_apStopAt && millis() > g_apStopAt) {
        g_apStopAt = 0;
        stopProvisioning();
    }
}

static void handleRoot() {
    g_lastWebActivity = millis();
    xSemaphoreTake(g_lock, pdMS_TO_TICKS(200));
    String page = buildPage();
    xSemaphoreGive(g_lock);
    g_server.send(200, "text/html; charset=utf-8", page);
}

// 开关热点：扫描要十几秒，不能在网页任务里干，挂个标记交给连接任务
static void handleApStart() {
    g_apAction = 1;
    g_apActionAt = millis() + 700;
    // 注意：热点和看板是同一个 192.168.1.254，所以开热点后设备会离开路由器，
    // 这个页面（从局域网打开的）随即失效，必须在热点侧重新打开。
    g_server.send(200, "text/html; charset=utf-8",
                  "<!doctype html><meta charset=utf-8><meta name='viewport' content='width=device-width,initial-scale=1'>"
                  "<body style='font:15px/1.9 -apple-system,system-ui;padding:22px;background:#0e1116;color:#e6edf3'>"
                  "<p><b>正在开热点…</b>约十秒。</p>"
                  "<p style='color:#8b949e'>热点和看板共用 <b>192.168.1.254</b>，所以板子这一下会离开路由器。"
                  "本页马上会打不开，这是正常的。</p>"
                  "<p style='color:#8b949e'>接着把手机/电脑连到热点 <b>lan-sentinel</b>（密码 12345678），"
                  "再用同一个地址 http://192.168.1.254/ 打开。</p></body>");
}

static void handleApStop() {
    g_apAction = 2;
    g_apActionAt = millis() + 700;
    g_server.send(200, "text/html; charset=utf-8",
                  "<!doctype html><meta charset=utf-8><meta http-equiv='refresh' content='3'>"
                  "<body style='font:16px/1.8 system-ui;padding:24px;background:#0e1116;color:#e6edf3'>"
                  "<p>正在关闭热点…</p><p style='color:#8b949e;font-size:14px'>之后请把手机/电脑切回原来的 WiFi，"
                  "再用固定地址访问本看板。</p></body>");
}

static void handleApi() {
    g_lastWebActivity = millis();
    xSemaphoreTake(g_lock, pdMS_TO_TICKS(200));
    String list;
    int total = 0, online = 0, unknown = 0;
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (!g_dev[i].used) continue;
        Device &d = g_dev[i];
        bool on = (millis() - d.lastSeen) < OFFLINE_MS;
        bool unk = !isKnown(d.mac);
        total++;
        if (on) online++;
        if (unk) unknown++;
        if (list.length()) list += ",";
        list += "{\"ip\":\"" + ipToStr(d.ip) + "\",\"mac\":\"" + macToStr(d.mac) +
                "\",\"online\":" + (on ? "true" : "false") +
                ",\"unknown\":" + (unk ? "true" : "false") +
                ",\"ports\":\"" + portsToStr(d.portMask) + "\"}";
    }
    String j = "{\"total\":" + String(total) + ",\"online\":" + String(online) +
               ",\"unknown\":" + String(unknown) + ",\"devices\":[" + list + "]}";
    xSemaphoreGive(g_lock);
    g_server.send(200, "application/json", j);
}

static void handleState() {
    g_lastWebActivity = millis();
    String j = "{\"wifi\":" + String(g_wifiOk ? "true" : "false");
    j += ",\"ip\":\"" + ipToStr(ipToHost(WiFi.localIP())) + "\"";
    j += ",\"rssi\":" + String(WiFi.RSSI());
    j += ",\"known\":" + String(g_knownCount);
    j += ",\"scanning\":" + String(g_scanRunning ? "true" : "false");
    j += ",\"uptime\":" + String(millis() / 1000);
    j += ",\"webhook\":\"" + g_webhook + "\"}";
    g_server.send(200, "application/json", j);
}

static void handleKnown() {
    g_lastWebActivity = millis();
    uint8_t mac[6];
    if (g_server.hasArg("mac") && parseMac(g_server.arg("mac"), mac)) {
        xSemaphoreTake(g_lock, pdMS_TO_TICKS(500));
        addKnown(mac);
        xSemaphoreGive(g_lock);
        Serial.println("[网页] 已标记可信: " + macToStr(mac));
    }
    g_server.sendHeader("Location", "/");
    g_server.send(302, "text/plain", "");
}

static void handleForget() {
    g_lastWebActivity = millis();
    uint8_t mac[6];
    if (g_server.hasArg("mac") && parseMac(g_server.arg("mac"), mac)) {
        String m = macToStr(mac);
        xSemaphoreTake(g_lock, pdMS_TO_TICKS(500));
        for (int i = 0; i < g_knownCount; i++) {
            if (g_known[i] == m) {
                for (int k = i; k < g_knownCount - 1; k++) g_known[k] = g_known[k + 1];
                g_knownCount--;
                persistKnown();
                break;
            }
        }
        xSemaphoreGive(g_lock);
    }
    g_server.sendHeader("Location", "/");
    g_server.send(302, "text/plain", "");
}

static void handleSetHook() {
    if (g_server.hasArg("url")) {
        g_webhook = g_server.arg("url");
        g_prefs.putString("hook", g_webhook);
        Serial.println("[网页] webhook 已保存");
    }
    g_server.send(200, "text/plain", "ok");
}

// ---------------- 串口命令 ----------------
static void handleSerial() {
    if (!Serial.available()) return;
    String line = Serial.readStringUntil('\n');
    line.trim();
    if (!line.length()) return;

    if (line == "scan") {
        g_forceScan = true;
        Serial.println("[命令] 立即重新扫描");
    } else if (line == "list") {
        for (int i = 0; i < MAX_DEVICES; i++) {
            if (!g_dev[i].used) continue;
            Serial.printf("%-15s %s %-8s %s\n", ipToStr(g_dev[i].ip).c_str(),
                          macToStr(g_dev[i].mac).c_str(),
                          portsToStr(g_dev[i].portMask).c_str(),
                          isKnown(g_dev[i].mac) ? "可信" : "陌生");
        }
    } else if (line.startsWith("hook ")) {
        g_webhook = line.substring(5);
        g_prefs.putString("hook", g_webhook);
        Serial.println("[命令] webhook 已设置");
    } else if (line == "test") {
        sendWebhook("【局域网哨兵】测试消息");
        Serial.println("[命令] 已发送测试推送");
    } else if (line == "reset") {
        xSemaphoreTake(g_lock, portMAX_DELAY);
        g_knownCount = 0;
        g_prefs.remove("known");
        memset(g_dev, 0, sizeof(g_dev));
        xSemaphoreGive(g_lock);
        g_forceScan = true;
        Serial.println("[命令] 可信名单已清空，下一轮扫描重新学习");
    } else if (line == "ip") {
        Serial.printf("IP: %s   看板 http://%s/   域名 http://lan-sentinel.local/\n",
                      WiFi.localIP().toString().c_str(),
                      WiFi.localIP().toString().c_str());
    } else if (line == "ap") {
        Serial.println("[命令] 进入配网模式");
        g_prefs.putBool("force_ap", true);
        delay(300);
        ESP.restart();
    } else if (line.startsWith("set ")) {
        // set <ssid> <password>：不靠网络直接把 WiFi 写进板子里（救砖/应急用）
        int sp = line.indexOf(' ', 4);
        String ssid = (sp < 0) ? line.substring(4) : line.substring(4, sp);
        String pass = (sp < 0) ? "" : line.substring(sp + 1);
        ssid.trim();
        g_cfgSsid = ssid;
        g_cfgPass = pass;
        g_prefs.putString("ssid", ssid);
        g_prefs.putString("pass", pass);
        g_prefs.putBool("force_ap", false);
        Serial.printf("[命令] 已保存 WiFi：%s  正在后台连接…（15 秒内看下方是否出现 IP）\n", ssid.c_str());
        WiFi.begin(ssid.c_str(), pass.c_str());
        g_exitProvOnConnect = true;
    } else if (line == "ipfix") {
        fixCurrentIp();
        if (g_ipFix) {
            Serial.println("[固定IP] 正在切换到固定地址…");
            reloadWithStatic();
        }
    } else if (line == "ipfix auto") {
        fixAutoIp();
        if (g_ipFix) {
            Serial.println("[固定IP] 正在切换到固定地址…");
            reloadWithStatic();
        }
    } else if (line == "ipfix off") {
        g_ipFix = false;
        g_prefs.putBool("ipfix", false);
        WiFi.config(IPAddress(0, 0, 0, 0), IPAddress(0, 0, 0, 0), IPAddress(0, 0, 0, 0));
        Serial.println("[固定IP] 已关闭，改回 DHCP");
        reloadWithStatic();
    } else if (line == "wifi") {
        Serial.printf("已保存 WiFi：%s\n", g_prefs.getString("ssid", "(未设置)").c_str());
    } else if (line == "apinfo") {
        Serial.printf("配网中=%d 阶段=%d 信道=%d 客户端=%d 热点IP=%s\n",
                      (int)g_provMode, g_provStage, WiFi.channel(),
                      WiFi.softAPgetStationNum(), WiFi.softAPIP().toString().c_str());
    } else {
        Serial.println("命令: scan / list / test / reset / ip / wifi / ap / set <ssid> <密码> / ipfix [auto|off] / hook <url>");
    }
}

// ---------------- 初始化 ----------------
static void ledTick();
void setup() {
    Serial.begin(115200);
    delay(200);
    Serial.println();
    Serial.println("=== 局域网哨兵 启动 ===");

    g_prefs.begin("sentinel", false);
    g_lock = xSemaphoreCreateMutex();
    loadKnown();
    g_webhook = g_prefs.getString("hook", "");
    g_cfgSsid = g_prefs.getString("ssid", "");
    g_cfgPass = g_prefs.getString("pass", "");
    g_ipFix = g_prefs.getBool("ipfix", false);
    g_fixIp = g_prefs.getULong("fixip", 0);
    g_fixGw = g_prefs.getULong("fixgw", 0);
    g_fixMask = g_prefs.getULong("fixmask", 0xFFFFFF00UL);
    if (!g_fixMask) g_fixMask = 0xFFFFFF00UL;

    pinMode(BOOT_PIN, INPUT_PULLUP);
    pinMode(LED_PIN, OUTPUT);
    digitalWrite(LED_PIN, LED_ACTIVE_LOW ? HIGH : LOW);   // 先灭
    WiFi.onEvent(onWifiEvent);

    // 先把网络栈拉起来，再开 Web 服务（顺序反了 lwIP 会 assert 重启）
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);                // 关省电，扫描和网页响应才跟得上
    WiFi.setHostname("lan-sentinel");

    g_server.on("/", handleRoot);
    g_server.on("/save", handleSave);
    g_server.on("/rescan", handleRescan);
    g_server.on("/apstart", handleApStart);
    g_server.on("/apstop", handleApStop);
    g_server.on("/done", handleDone);
    g_server.on("/api/devices", handleApi);
    g_server.on("/api/state", handleState);
    g_server.on("/known", handleKnown);
    g_server.on("/forget", handleForget);
    g_server.on("/sethook", handleSetHook);

    bool forceAp = g_prefs.getBool("force_ap", false);
    if (forceAp) g_prefs.remove("force_ap");

    if (!forceAp) {
        applyStaticIfSet();              // 固定 IP 要在 begin 之前喂给网络栈
        if (g_cfgSsid.length()) {
            Serial.printf("[WiFi] 连接已保存的 %s\n", g_cfgSsid.c_str());
            WiFi.begin(g_cfgSsid.c_str(), g_cfgPass.c_str());
        } else {
            WiFi.begin();                // 退回板子里原有的凭据
        }
        Serial.print("[WiFi] 连接中");
        for (int i = 0; i < CONNECT_WAIT / 500 && WiFi.status() != WL_CONNECTED; i++) {
            delay(500);
            Serial.print(".");
        }
        Serial.println();
        if (WiFi.status() == WL_CONNECTED) {
            onNetConnected(false);
        } else {
            Serial.println("[WiFi] 连不上，转去配网模式");
            startProvisioning();
        }
    } else {
        Serial.println("[WiFi] 手动要求重新配网");
        startProvisioning();
    }

    g_server.begin();
    Serial.println("串口命令: scan / list / test / reset / ip / ap / hook <url>");

    g_lastScanEnd = millis();
    if (g_wifiOk) g_forceScan = true;
    xTaskCreate(scanTask, "scan", 6144, NULL, 1, NULL);
    xTaskCreate(connectTask, "conn", 4096, NULL, 2, NULL);
    xTaskCreate(webTask, "web", 8192, NULL, 3, NULL);
}

void loop() {
    handleSerial();

    // BOOT 键长按 5 秒 → 重新配网
    static uint32_t bootDownAt = 0;
    if (digitalRead(BOOT_PIN) == LOW) {
        if (bootDownAt == 0) {
            bootDownAt = millis();
        } else if (!g_provMode && millis() - bootDownAt > BOOT_HOLD_MS) {
            Serial.println("[按键] BOOT 长按，重启进入配网");
            g_prefs.putBool("force_ap", true);
            delay(300);
            ESP.restart();
        }
    } else {
        bootDownAt = 0;
    }

    if (!g_provMode && WiFi.status() != WL_CONNECTED) {
        g_wifiOk = false;
        static uint32_t lastTry = 0;
        if (millis() - lastTry > 30000) {
            lastTry = millis();
            WiFi.reconnect();
        }
    } else if (!g_provMode) {
        g_wifiOk = true;
    }

    ledTick();
    delay(2);
}

// ---------------- 蓝灯状态机 ----------------
// 0 常灭 = 正常工作   1 常亮 = 没配网   2 慢闪 = 配网模式(热点开着)
// 3 双闪 = 陌生设备   4 三连急闪 = 网络断了
static void ledTick() {
    static uint8_t lastMode = 255;
    uint8_t mode;
    const char *text;
    uint32_t t = millis();

    if (g_ledAlertUntil && (int32_t)(t - g_ledAlertUntil) < 0) {
        mode = 3; text = "陌生设备接入（双闪）";
    } else if (!g_wifiOk && g_cfgSsid.length() == 0) {
        mode = 1; text = "未配置（常亮）";
    } else if (!g_wifiOk && g_provMode) {
        mode = 2; text = "配网模式，热点已开（慢闪）";
    } else if (!g_wifiOk) {
        mode = 4; text = "网络掉线（三连急闪）";
    } else {
        mode = 0; text = "正常（灭）";
    }

    bool on = false;
    switch (mode) {
        case 0: on = false; break;
        case 1: on = true;  break;
        case 2: on = ((t / 500) & 1) == 0; break;                    // 1Hz
        case 3: { uint32_t p = t % 1200; on = (p < 100) || (p > 240 && p < 340); break; }
        case 4: { uint32_t p = t % 1300; on = (p < 90) || (p > 210 && p < 300) || (p > 420 && p < 510); break; }
        default: on = false; break;
    }
    digitalWrite(LED_PIN, LED_ACTIVE_LOW ? (on ? LOW : HIGH) : (on ? HIGH : LOW));

    if (mode != lastMode) {
        lastMode = mode;
        g_ledText = text;
        Serial.printf("[指示灯] 蓝灯：%s\n", text);
    }
}
