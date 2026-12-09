# LAN-Sentinel

Macht aus einem **ESP32-C3** (4 MB Flash, SuperMini-Klasse) einen kleinen Netzwerk-Wächter:
Er durchsucht das Subnetz, merkt sich jedes gesehene Gerät, **meldet unbekannte Geräte**
und liefert ein Dashboard, das immer erreichbar bleibt.

**Autor:** [T8916](https://github.com/T8916) · **Lizenz:** MIT

---

## Sprachen

- [中文](README.md)
- [English](README.en.md)
- **Deutsch** (diese Datei)

---

## Was es tut

1. Verbindet sich beim Start mit dem gespeicherten WLAN (Zugangsdaten liegen im NVS,
   überstehen Stromausfall)
2. Durchläuft das ganze `/24` in einer Schleife: schickt ein winziges UDP-Paket an jede IP,
   um ARP auszulösen, und liest danach die ARP-Tabelle von lwIP für `IP ↔ MAC`
3. **Der erste Lauf ist ein Lernlauf**: alle aktuell online befindlichen Geräte werden als
   „bekannt" markiert, damit es keine Fehlalarme gibt
4. Danach wird jede MAC außerhalb der Liste über die serielle Konsole gemeldet, optional per
   Feishu/Lark-Webhook gepusht und im Dashboard rot markiert
5. Gemeldete Geräte wandern in die Liste, damit dasselbe Gerät nicht ständig erneut meldet

Das Tempo passt sich an: etwa 15 s pro Durchlauf ohne Zuschauer, langsamer bei offenem
Browser — die Seite antwortet dadurch immer in Millisekunden.

## Warum es immer erreichbar bleibt

Das ist das Hauptziel des Projekts, erreicht über drei Schichten:

- **Feste IP.** `ipfix auto` durchsucht das Subnetz, findet die höchste belegte Adresse und
  nimmt die erste freie absteigend von `.254` (DHCP-Pools vergeben niedrige Adressen, das
  obere Ende ist am sichersten). Die Adresse liegt im NVS und übersteht Neustarts.
- **Konfigurations-Hotspot.** 5 s BOOT halten (oder `ap` über die Konsole, oder ein Klick im
  Web-UI) und der Access Point `lan-sentinel` öffnet sich.
- **Rettung über die Konsole.** USB anstecken und `set <SSID> <Passwort>` senden — die
  Zugangsdaten werden ohne jedes Netzwerk geschrieben.

**Hotspot und Dashboard teilen sich die Adresse `192.168.1.254`**, es gibt also nur eine IP
zu merken. Der Preis ist real: Ein Funkmodul kann dieselbe IP nicht in zwei Netzen halten,
deshalb trennt die Firmware beim Öffnen des Hotspots die Router-Verbindung (reiner AP-Modus).
Solange du im Hotspot bist, gibt es keinen Internet-Uplink und das Dashboard ist aus dem LAN
nicht erreichbar — du musst im Hotspot sein. Nach erfolgreicher Konfiguration schließt der
Hotspot automatisch und die Platine kehrt unter derselben Adresse ins Router-Netz zurück.

## Hardware

- ESP32-C3 Board mit 4 MB Flash (Partition `huge_app`; Firmware ca. 1 MB / 30 %)
- Integriertes USB-Serial/JTAG — ein Kabel für Flashen und Logs
- Die blaue LED wird auf **GPIO8, active low** angenommen (bei C3-SuperMini-Boards üblich).
  Bei anderer Beschaltung `LED_PIN` / `LED_ACTIVE_LOW` oben im Sketch anpassen
- Die rote LED ist meist die 3V3-Betriebsanzeige und **nicht steuerbar**; alle Zustände
  werden deshalb über die blaue LED gezeigt

## Zustände der blauen LED

| LED | Bedeutung |
| --- | --- |
| Aus | Normalbetrieb, keine Auffälligkeit |
| Dauerlicht | Noch nicht konfiguriert (keine WLAN-Daten im NVS) |
| Langsames Blinken (1 Hz) | Konfigurationsmodus, Hotspot offen |
| Doppelblinken | Unbekanntes Gerät erkannt, 30 s lang |
| Dreifaches Schnellblinken | WLAN-Verbindung verloren, Neuverbindung läuft |

Der aktuelle Zustand erscheint zusätzlich auf der seriellen Konsole und oben im Web-UI.

## Web-Dashboard

Eine Seite erledigt alles und passt sich dem Bildschirm an (eine Spalte am Handy, 330 px
Konfigurationsspalte plus Gerätetabelle am breiten Bildschirm):

- Kopfzeile: eigene IP, RSSI, fest/dynamisch, Anzahl bekannter Geräte, Scanfortschritt, LED-Zustand
- **Netzwerkkonfiguration**: WLAN-Liste mit RSSI und Kanal, manuelle SSID für versteckte
  Netze, Passwort, Speichern & Verbinden; Fehler in Rot, letzter Fehler wird gemerkt
- **Konfigurations-Hotspot**: SSID/Passwort, Hotspot-Adresse, verbundene Clients, öffnen/schließen, neu scannen
- **LAN-Geräte**: Status, IP, MAC, offene Ports, zuletzt gesehen, „als bekannt markieren"

JSON-Endpunkte: `/api/devices`, `/api/state`.

## Flashen

Benötigt [arduino-cli](https://arduino.github.io/arduino-cli/) und **ESP32 Arduino Core
2.0.x** (getestet mit 2.0.17):

```bash
arduino-cli core install esp32:esp32@2.0.17
```

Windows-Hilfsskript:

```powershell
.\rebuild.ps1 -Port COM3            # bauen + flashen
.\rebuild.ps1 -BuildOnly            # nur bauen
```

FQBN (`CDCOnBoot=cdc` ist Pflicht, sonst gehen die Logs an UART0 und der USB-Port bleibt stumm):

```
esp32:esp32:esp32c3:CDCOnBoot=cdc,FlashMode=dio,FlashFreq=80,FlashSize=4M,PartitionScheme=huge_app,DebugLevel=none
```

## Serielle Befehle (115200)

| Befehl | Wirkung |
| --- | --- |
| `scan` | Subnetz sofort neu scannen |
| `list` | Gerätetabelle ausgeben (bekannt/unbekannt) |
| `ip` | Aktuelle IP ausgeben |
| `wifi` | WLAN-Status und RSSI ausgeben |
| `ap` / `apinfo` | Konfigurationsmodus starten / Hotspot-Status zeigen |
| `set <SSID> <Passwort>` | Zugangsdaten schreiben und verbinden, ohne Netzwerk |
| `ipfix` / `ipfix auto` / `ipfix off` | Aktuelle IP festnageln / hohe freie Adresse wählen / zurück zu DHCP |
| `hook <url>` / `test` | Webhook setzen / testen |
| `reset` | Bekanntenliste löschen, nächster Lauf lernt neu |

## Konfigurations-Makros

| Makro | Zweck |
| --- | --- |
| `SCAN_INTERVAL` | Pause zwischen Durchläufen, Standard 5 min |
| `OFFLINE_MS` | Gilt als offline nach, Standard 10 min |
| `MAX_DEVICES` / `MAX_KNOWN` | Kapazität Tabelle / Bekanntenliste (64 / 48) |
| `AP_SSID` / `AP_PASS` | Name und Passwort des Hotspots |
| `BOOT_PIN` / `BOOT_HOLD_MS` | Neukonfiguration-Taste und Haltezeit (GPIO9 / 5 s) |
| `LED_PIN` / `LED_ACTIVE_LOW` | Pins und Polarität der blauen LED |
| `PROV_CONNECT_WAIT` | Timeout der Konfiguration, Standard 25 s |

## Bekannte Einschränkungen

- **Nur `/24`**, und es hängt davon ab, dass Geräte ARP beantworten. Viele Router isolieren
  Frequenzbänder (2,4 GHz ↔ 5 GHz) standardmäßig, Geräte im anderen Band bleiben unsichtbar —
  das liegt am Router, nicht an der Firmware. Alles in ein Band hängen oder AP-Isolation
  abschalten.
- **Nur WPA2**; WPA3-Netze verbinden nicht.
- ESP32-C3 kann nur 2,4 GHz, 5-GHz-Netze sind unsichtbar.
- Hotspot und Dashboard teilen eine Adresse, deshalb **verlässt die Platine beim offenen
  Hotspot das LAN** (siehe oben).
- Die Port-Erkennung prüft nur gängige HTTP/Admin-Ports, kein vollständiger Portscan.

## Lizenz

MIT, siehe [LICENSE](LICENSE).
