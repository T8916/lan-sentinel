# 局域网哨兵 / LAN Sentinel / LAN-Sentinel

把一块 **ESP32-C3**（4MB Flash 的 SuperMini 类小板）做成家用/小办公室的局域网设备哨兵：
自动扫描网段、记住每台设备，**有陌生设备接入就报警**，并提供一个"永远找得到"的网页看板。

> Firmware for ESP32-C3: scans your /24 LAN, remembers every device it has seen,
> alerts you when an unknown one appears, and serves a dashboard that stays reachable.

**作者 / Author / Autor:** [T8916](https://github.com/T8916) · **License:** MIT

---

## 语言 / Languages

- **中文**（本文件）
- [English](README.en.md)
- [Deutsch](README.de.md)

---

## 它做什么

1. 开机自动连上保存的 WiFi（凭据存在 NVS，掉电不丢）
2. 循环扫描整个 `/24` 网段：给每个 IP 发一个极小的 UDP 包触发 ARP，再读 lwIP 的 ARP 表拿到 `IP ↔ MAC`
3. **第一次运行是学习模式**：把当前在线设备全部记为"可信"，不误报
4. 之后出现不在可信名单里的 MAC，就串口告警（可选推送到飞书群 webhook），并在网页标红
5. 报过的新设备自动进名单，避免同一台机器反复刷屏

扫描节奏自适应：没人看网页时一轮约 15 秒，有人在看时自动放慢，保证页面始终秒开。

## 为什么它能"永远找得到"

这是这个项目最主要的设计目标，三件事叠起来：

- **固定 IP**：`ipfix auto` 会先扫一遍网段，找出最大已用地址，然后从 `.254` 往下取第一个空位钉住（DHCP 池通常从低段发，高段最不容易撞车）。地址存进 NVS，重启不变。
- **配网热点常备**：找不到设备时长按 BOOT 5 秒（或串口发 `ap`，或网页点一下）就进配网模式，开热点 `lan-sentinel`。
- **串口救砖**：插 USB 发 `set <SSID> <密码>`，不依赖任何网络直接把凭据写进板子。

**热点和看板用同一个地址 `192.168.1.254`**，你只需要记一个 IP。代价是：一块网卡不能同时用同一个 IP 待在两个网络里，所以开热点时固件会主动断开路由器（纯 AP 模式），连热点期间没有外网、局域网也打不开看板——必须连上热点才能访问。配成功后热点自动关，板子回到路由器上同一个地址。

## 硬件

- ESP32-C3 开发板，4MB Flash（本项目用 `huge_app` 分区，固件约 1MB / 30%）
- 板载 USB-Serial/JTAG，一根 USB 线即可烧写 + 看日志
- 蓝灯假设接在 **GPIO8、低电平点亮**（C3 SuperMini 常见接法）。如果你的板子不同，改源码顶部 `LED_PIN` / `LED_ACTIVE_LOW`
- 红灯通常是 3V3 电源指示，**固件控制不了**，所以所有状态都用蓝灯表达

## 板载蓝灯语义

| 蓝灯 | 含义 |
| --- | --- |
| 常灭 | 正常工作，无异常 |
| 常亮 | 还没配过网（NVS 里没有 WiFi 凭据） |
| 慢闪（1Hz） | 配网模式，热点开着等你连 |
| 双闪 | 扫到陌生设备，持续 30 秒 |
| 三连急闪 | 网络掉线，正在重连 |

当前灯态同时打印到串口、显示在网页顶部，方便对着实物核对。

## 网页看板

一个页面管全部，按屏幕自适应（手机单列，宽屏左侧 330px 配置栏 + 右侧设备表）：

- 顶部：本机 IP、信号强度、固定/动态 IP、可信设备数、扫描进度、当前灯态
- 「网络配置」：WiFi 下拉列表（带信号强度和信道）、手输隐藏网络、密码、保存并连接；失败原因直接红字显示，并会记住上次失败原因
- 「配网热点」：热点名/密码、热点地址、已连客户端数、开启/关闭热点、重新扫描
- 「局域网设备」：状态、IP、MAC、开放端口、最近在线、一键标记可信

接口：`/api/devices`（设备列表 JSON）、`/api/state`（自身状态 JSON）。

## 烧写

需要 [arduino-cli](https://arduino.github.io/arduino-cli/) 与 **ESP32 Arduino Core 2.0.x**（本项目在 2.0.17 上验证）：

```bash
arduino-cli core install esp32:esp32@2.0.17
```

Windows 一键脚本：

```powershell
.\rebuild.ps1 -Port COM3            # 编译 + 烧写
.\rebuild.ps1 -BuildOnly            # 只编译
```

FQBN（`CDCOnBoot=cdc` 不能去掉，否则日志跑到 UART0，USB 口什么都看不到）：

```
esp32:esp32:esp32c3:CDCOnBoot=cdc,FlashMode=dio,FlashFreq=80,FlashSize=4M,PartitionScheme=huge_app,DebugLevel=none
```

## 串口命令（115200）

| 命令 | 作用 |
| --- | --- |
| `scan` | 立即重新扫描网段 |
| `list` | 打印当前设备表（含可信/陌生） |
| `ip` | 打印当前 IP |
| `wifi` | 打印 WiFi 状态与信号 |
| `ap` / `apinfo` | 进配网模式 / 查看热点状态（配网中、信道、热点 IP、客户端数） |
| `set <SSID> <密码>` | 直接写凭据并连接，不依赖网络（救砖用） |
| `ipfix` / `ipfix auto` / `ipfix off` | 固定当前 IP / 自动挑高位空址并固定 / 回到 DHCP |
| `hook <url>` / `test` | 设置/测试 webhook 推送 |
| `reset` | 清空可信名单，下一轮重新学习 |

## 参数（源码顶部）

| 宏 | 说明 |
| --- | --- |
| `SCAN_INTERVAL` | 两轮扫描间隔，默认 5 分钟 |
| `OFFLINE_MS` | 多久没出现算离线，默认 10 分钟 |
| `MAX_DEVICES` / `MAX_KNOWN` | 设备表 / 可信名单容量（64 / 48） |
| `AP_SSID` / `AP_PASS` | 配网热点名与密码 |
| `BOOT_PIN` / `BOOT_HOLD_MS` | 重配按键与长按时长（GPIO9 / 5 秒） |
| `LED_PIN` / `LED_ACTIVE_LOW` | 板载蓝灯引脚与极性 |
| `PROV_CONNECT_WAIT` | 配网提交后多久判定失败，默认 25 秒 |

## 已知限制

- **只扫 `/24`**，且依赖设备的 ARP 回应。很多路由器默认开双频隔离/AP 隔离，跨频段（2.4G ↔ 5G）的设备会看不到，这不是固件 bug；要看得全就把设备挂同一频段，或关掉 AP 隔离。
- 只支持 **WPA2**，WPA3 网络连不上。
- ESP32-C3 只有 2.4G，5G 网络扫不到。
- 热点与看板同址，所以**开热点期间设备不在原网络上**（见上文）。
- 端口识别只探常见 HTTP/管理端口，不是完整端口扫描。

## 许可

MIT，见 [LICENSE](LICENSE)。
