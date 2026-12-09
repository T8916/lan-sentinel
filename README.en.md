# LAN Sentinel

Turns a **ESP32-C3** board (4 MB flash, SuperMini-class) into a small LAN watchdog:
it sweeps your subnet, remembers every device it has seen, **alerts you when an
unknown device appears**, and serves a dashboard that stays reachable.

**Author:** [T8916](https://github.com/T8916) · **License:** MIT

---

## Languages

- [中文](README.md)
- **English** (this file)
- [Deutsch](README.de.md)

---

## What it does

1. Connects to the saved WiFi on boot (credentials live in NVS, survive power loss)
2. Sweeps the whole `/24` in a loop: fires a tiny UDP packet at each IP to trigger ARP,
   then reads lwIP's ARP table to map `IP ↔ MAC`
3. **The first run is a learning pass**: every device currently online is marked "known",
   so you get no false alarms
4. After that, any MAC outside the known list is reported over serial, optionally pushed
   to a Feishu/Lark webhook, and highlighted in the web dashboard
5. Reported devices are added to the list so the same machine does not spam you

Cadence adapts: about 15 s per sweep when nobody is watching, slower while a browser is
open, so the page always answers in milliseconds.

## Why it is always reachable

This is the main design goal, achieved with three layers:

- **Static IP.** `ipfix auto` sweeps the subnet, finds the highest address in use, then
  picks the first free slot downwards from `.254` (DHCP pools hand out low addresses, so
  the high end is the safest). The address is stored in NVS and survives reboots.
- **Provisioning hotspot.** Hold BOOT for 5 s (or send `ap` over serial, or click the
  button in the web UI) and the board opens the `lan-sentinel` access point.
- **Serial rescue.** Plug in USB and send `set <SSID> <password>` — credentials are written
  without touching any network.

**The hotspot and the dashboard share the address `192.168.1.254`**, so there is only one
IP to remember. The trade-off is real: one radio cannot hold the same IP in two networks,
so opening the hotspot makes the firmware drop the router (pure AP mode). While you are on
the hotspot there is no internet uplink and the dashboard is unreachable from the LAN — you
must be on the hotspot. After successful provisioning the hotspot closes automatically and
the board returns to the same address on your router.

## Hardware

- ESP32-C3 dev board with 4 MB flash (`huge_app` partition; firmware is ~1 MB / 30 %)
- On-board USB-Serial/JTAG — one cable for flashing and logs
- The blue LED is assumed to be on **GPIO8, active low** (common on C3 SuperMini boards).
  Change `LED_PIN` / `LED_ACTIVE_LOW` at the top of the sketch if yours differs
- The red LED is usually the 3V3 power indicator and **cannot be controlled** by firmware,
  so every state is expressed with the blue LED

## Blue LED states

| LED | Meaning |
| --- | --- |
| Off | Normal operation, nothing to report |
| Solid | Not provisioned yet (no WiFi credentials in NVS) |
| Slow blink (1 Hz) | Provisioning mode, hotspot open |
| Double blink | Unknown device detected, lasts 30 s |
| Triple fast blink | WiFi link lost, reconnecting |

The current state is also printed over serial and shown at the top of the web page.

## Web dashboard

One page does everything and adapts to the screen (single column on phones, 330 px config
column plus device table on wide screens):

- Header: own IP, RSSI, static/dynamic, known device count, scan progress, current LED state
- **Network config**: WiFi list with RSSI and channel, manual SSID for hidden networks,
  password, save & connect; failures are shown in red and the last failure is remembered
- **Provisioning hotspot**: SSID/password, hotspot address, connected clients, open/close
  hotspot, rescan
- **LAN devices**: state, IP, MAC, open ports, last seen, one-click "mark as known"

JSON endpoints: `/api/devices`, `/api/state`.

## Flashing

Requires [arduino-cli](https://arduino.github.io/arduino-cli/) and **ESP32 Arduino Core
2.0.x** (verified on 2.0.17):

```bash
arduino-cli core install esp32:esp32@2.0.17
```

Windows helper:

```powershell
.\rebuild.ps1 -Port COM3            # build + upload
.\rebuild.ps1 -BuildOnly            # build only
```

FQBN (`CDCOnBoot=cdc` is mandatory, otherwise logs go to UART0 and the USB port stays silent):

```
esp32:esp32:esp32c3:CDCOnBoot=cdc,FlashMode=dio,FlashFreq=80,FlashSize=4M,PartitionScheme=huge_app,DebugLevel=none
```

## Serial commands (115200)

| Command | Effect |
| --- | --- |
| `scan` | Rescan the subnet now |
| `list` | Print the device table (known/unknown) |
| `ip` | Print the current IP |
| `wifi` | Print WiFi status and RSSI |
| `ap` / `apinfo` | Enter provisioning mode / show hotspot status |
| `set <SSID> <password>` | Write credentials and connect, no network needed |
| `ipfix` / `ipfix auto` / `ipfix off` | Pin current IP / pick a high free address and pin it / back to DHCP |
| `hook <url>` / `test` | Set / test the webhook |
| `reset` | Clear the known list, relearn on the next sweep |

## Configuration macros

| Macro | Purpose |
| --- | --- |
| `SCAN_INTERVAL` | Delay between sweeps, default 5 min |
| `OFFLINE_MS` | Considered offline after, default 10 min |
| `MAX_DEVICES` / `MAX_KNOWN` | Table / known-list capacity (64 / 48) |
| `AP_SSID` / `AP_PASS` | Hotspot name and password |
| `BOOT_PIN` / `BOOT_HOLD_MS` | Reprovision button and hold time (GPIO9 / 5 s) |
| `LED_PIN` / `LED_ACTIVE_LOW` | Blue LED pin and polarity |
| `PROV_CONNECT_WAIT` | Provisioning timeout, default 25 s |

## Known limitations

- **Only `/24`**, and it depends on devices answering ARP. Many routers isolate bands
  (2.4 GHz ↔ 5 GHz) by default, so devices on the other band stay invisible — that is the
  router, not the firmware. Keep everything on one band or disable AP isolation.
- **WPA2 only**; WPA3 networks will not connect.
- ESP32-C3 is 2.4 GHz only, 5 GHz networks are invisible.
- Hotspot and dashboard share one address, so **the board leaves your LAN while the
  hotspot is open** (see above).
- Port detection only probes common HTTP/admin ports, it is not a full port scan.

## License

MIT, see [LICENSE](LICENSE).
