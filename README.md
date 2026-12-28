# ESP32 PowerGuard (UPS Controller)

ESP-IDF firmware that watches a mains-backed `+5V` USB rail on `GPIO34`. On sustained power loss it calls a host shutdown API, confirms the host went offline, and sends Wake-on-LAN once power returns. State, event logs, and remote controls are exposed to Home Assistant over MQTT, with LAN OTA updates and automatic rollback.

![Target](https://img.shields.io/badge/target-ESP32%20(4%20MB)-orange)
![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v6.1.1-blue)
![License](https://img.shields.io/badge/license-PolyForm%20Noncommercial%201.0.0-lightgrey)

## Contents

- [How it works](#how-it-works)
- [Hardware & wiring](#hardware--wiring)
- [Status LEDs](#status-leds)
- [Build it yourself](#build-it-yourself)
- [Configuration](#configuration)
- [Host API & Wake-on-LAN](#host-api--wake-on-lan)
- [Build & flash](#build--flash)
- [LAN OTA updates](#lan-ota-updates)
- [MQTT & Home Assistant](#mqtt--home-assistant)
- [Troubleshooting](#troubleshooting)
- [Security notes](#security-notes)
- [Project layout](#project-layout)
- [License](#license)

## How it works

Boot order (`main/app/main.c`): `event_log_init` → `wifi_manager_init` → `time_sync_start` → `ota_manager_init` → `mqtt_manager_init` → `ups_init`, then polls `GPIO34` every `power_poll_interval_ms`.

State machine (`main/app/ups.c`):

```text
IDLE → COUNTDOWN → WAITING_FOR_HOST_DOWN → HOST_DOWN_WAITING_FOR_POWER → WAITING_FOR_HOST_UP → IDLE
```

1. **First boot sample** is adopted silently (sets LEDs and state without emitting a fake `POWER_RESTORED` or `POWER_LOST`). If mains is already lost at boot, the shutdown countdown still starts (without incrementing `total_powercuts`).
2. **Power lost:** sets red LED, publishes `power_state = lost`, records `POWER_LOST` (increments `total_powercuts`), and starts the countdown if in `IDLE`.
3. **Power restored during countdown:** sets green LED, cancels the timer, records `POWER_RESTORED` and `SHUTDOWN_CANCELLED`.
4. **Countdown expires:** POSTs `<shutdown_url>`, then polls `<healthcheck_url>` until the host stops answering. `2xx` means the host is still up (shutdown not confirmed yet) and `503` means it is actively shutting down; in both cases the controller keeps waiting and only confirms the shutdown when the endpoint stops responding.
5. **Power restored after confirmed shutdown:** waits for Wi-Fi, sends Wake-on-LAN, and polls `<healthcheck_url>` until the host returns `2xx`.

### Timing constants (`ups.c`)

| Constant | Value | Purpose |
|---|---|---|
| `HOST_CHECK_RETRY_INTERVAL_MS` | `3 s` | Minimum gap between health checks |
| Shutdown retry interval | `15 s` | Gap between shutdown POST retries |
| `MAX_SHUTDOWN_RETRIES` | `20` | After 20 tries, backs off to `300 s` (`SHUTDOWN_RETRY_BACKOFF_MS`) |
| `SHUTDOWN_CONFIRM_TIMEOUT_MS` | `300 s` | Wait for host shutdown after power returns mid-shutdown |
| `WOL_RECOVERY_TIMEOUT_MS` | `600 s` | Max window to send WOL (starts once Wi-Fi is up) |
| `WOL_RETRY_INTERVAL_MS` | `5 s` | Gap between WOL retries |
| `MAX_WOL_RETRIES` | `20` | Total WOL attempts before relying on `HOST_UP_GIVE_UP_MS` |
| `HOST_UP_GIVE_UP_MS` | `300 s` | After retries finish, settle back to `IDLE` (`host_state = down`) |
| `IDLE_HOST_CHECK_INTERVAL_MS` | `60 s` | Passive health probe while `IDLE` and host believed down (never sends WOL) |

Other behavior details:

- **Manual shutdown (`force_shutdown`):** leaves the host off if mains stays present; wakes it again only if power is out (or drops before shutdown finishes). A controller reboot does not preserve that—startup recovery still wakes an offline host when mains is present.
- **No software debounce:** `power_sensor_read()` reads `GPIO34` directly. Stability relies on the `15 kΩ` pull-down to ESP32 `GND` (plus an optional filter cap).
- **Blocking HTTP:** health checks run synchronously in the main loop (up to `health_check_timeout_ms`, rate-limited to every `3 s`), so a power change during an active check can be noticed late by up to ~`10 s`. Don't shorten `health_check_timeout_ms`—a slow healthy host could look unreachable and trigger a spurious WOL.
- **Shutdown POST** runs from the FreeRTOS timer callback (5 s HTTP timeout).

## Hardware & wiring

> **Warning:** ESP32 GPIOs are **not 5 V tolerant**. Never connect USB `+5V` directly to `GPIO34` without the resistor divider below.

![ESP32 UPS controller board wiring](./assets/1782849502688.png)

```text
Mains USB +5V (red) ──[ 10 kΩ ]──┬──[ 1 kΩ ]──► GPIO34 (sense input)
                                 │
                              [ 15 kΩ ]
                                 │
Mains USB GND (black) ───────────┴────────────► ESP32 GND (common ground)

GPIO25 ──[ 220 Ω ]──► Green LED (+|-) ────────► ESP32 GND
GPIO26 ──[ 220 Ω ]──► Red LED   (+|-) ────────► ESP32 GND
GPIO2  ── onboard blue LED (active high)
```

At `5.0 V` input the divider outputs `5.0 × 15 / (10 + 15) = 3.0 V` (roughly `2.88–3.12 V` for typical `4.8–5.2 V` USB adapters).

| GPIO | Role | Notes |
|---|---|---|
| `GPIO34` | Power sense input | Input-only, no internal pull-up/pull-down. `HIGH` = power present, `LOW` = lost |
| `GPIO25` | Green LED | Active high via `220 Ω` |
| `GPIO26` | Red LED | Active high via `220 Ω` |
| `GPIO2` | Onboard LED | Active high, Wi-Fi IP status |

## Status LEDs

The external power LEDs (`GPIO25`/`GPIO26`) and onboard Wi-Fi LED (`GPIO2`) are independent. There are **no blink patterns**—all LEDs are steady on/off.

| Green (`GPIO25`) | Red (`GPIO26`) | Meaning |
|---|---|---|
| **ON** | OFF | `POWER_PRESENT` — `GPIO34` is `HIGH` (mains USB powered) |
| OFF | **ON** | `POWER_LOST` — `GPIO34` is `LOW` (mains lost; countdown or waiting for power) |
| OFF | OFF | `POWER_UNKNOWN` — brief state on boot before first read, or firmware not running |

| Onboard (`GPIO2`) | Meaning |
|---|---|
| **ON** | Wi-Fi connected with an IPv4 address (`IP_EVENT_STA_GOT_IP`) |
| OFF | Wi-Fi disconnected, associating, or no IP yet |

Countdown, shutdown-in-progress, and WOL-retry states do **not** change the LEDs—check `powerguard/countdown` and `powerguard/last_event` over MQTT or serial logs for those.

## Build it yourself

### Parts

- ESP32 dev board (4 MB flash, e.g. ESP32-D0WD-V3 / DevKit v1)
- `6 cm × 8 cm` perfboard (and pin headers if you want the ESP32 removable)
- Resistors (1/4 W, 1–5%): `1× 10 kΩ`, `1× 15 kΩ`, `1× 1 kΩ`, `2× 220 Ω`
- LEDs: `1×` green, `1×` red
- Hookup wire
- Mains-backed 5 V USB adapter + spare USB cable for sensing (cut end: red = `+5V`, black = `GND`)
- Separate UPS-backed 5 V USB supply to power the ESP32 itself
- *(Optional)* `100 nF–1 µF` capacitor from `GPIO34` to `GND` for extra noise filtering

### Tools

- Soldering iron, solder, flux, wire strippers/cutters
- Multimeter with continuity, Ω, and DC V modes
- Data-capable USB cable for the first flash

### Verification tests

Run these in order before connecting the board to a live host:

1. **Unpowered continuity & shorts** (ESP32 and mains USB both unplugged):
   - USB `GND` (black) ↔ ESP32 `GND`: `< 1 Ω` (beep)
   - Green and red LED cathodes ↔ ESP32 `GND`: `< 1 Ω` (beep)
   - `GPIO34` / divider node ↔ LED legs, `3V3`, `VIN`: `OL`

2. **Unpowered resistor divider** (Ω mode, ±1–5%):
   - Divider node ↔ ESP32 `GND`: `~15 kΩ`
   - `GPIO34` ↔ divider node: `~1 kΩ`
   - `GPIO34` ↔ ESP32 `GND`: `~16 kΩ`
   - Divider node ↔ USB `+5V` (red): `~10 kΩ`
   - Hold probes on `GPIO34 ↔ ESP32 GND` and wiggle wires/LEDs — the reading should not jump or flash `OL`.

3. **Powered DC voltage** (ESP32 powered, black probe fixed on ESP32 `GND`, DC V 20 V range):

   | Red probe point | Mains USB unplugged | Mains USB plugged in |
   |---|---|---|
   | USB `+5V` (red wire pad) | `0 V` | `~5.0 V` |
   | Divider node (3-resistor junction) | `0 V` (`< 0.1 V`) | `~3.0 V` (`2.88–3.12 V`) |
   | `GPIO34` pin | `0 V` (`< 0.1 V`) | `~3.0 V` (`2.88–3.12 V`) |

   Wiggle wires and press lightly on the LEDs while holding the probe on `GPIO34` — voltage should stay steady.

4. **Live firmware tests** (after flashing):
   - Boot logs only `ESP_BOOTED` (no fake `POWER_RESTORED` or `POWER_LOST`).
   - Mains USB plugged in → steady green LED, `powerguard/power_state = online`.
   - Mains USB unplugged → one `POWER_LOST`, steady red LED, `power_state = lost`, `countdown` ticking down once per second (wiggle LEDs/wires to confirm no toggling).
   - Mains USB plugged back in → `POWER_RESTORED` + `SHUTDOWN_CANCELLED`, steady green LED, `power_state = online`.
   - Optional MQTT/OTA checks: `clear_log` (empties `event_log`, preserves `total_powercuts`), `cancel_shutdown`, `GET /ota/status`, and a test `POST /ota` confirming `running_partition` alternates between `ota_0` and `ota_1`.

## Configuration

Create `main/config/config.c` (gitignored; struct declared in `main/config/config.h`):

```c
#include "config.h"

const ups_config_t g_ups_config = {
    .power_poll_interval_ms = 100,
    .shutdown_delay_seconds = 900,
    .health_check_timeout_ms = 10000,
    .wifi_ssid = "YOUR_WIFI_SSID",
    .wifi_password = "YOUR_WIFI_PASSWORD",
    .wake_mac = "AA:BB:CC:DD:EE:FF",
    .shutdown_url = "http://192.168.0.89:8787/api/v1/host/poweroff",
    .shutdown_bearer_token = "YOUR_SHUTDOWN_TOKEN",
    .healthcheck_url = "http://192.168.0.89:8787/health",
    .mqtt_broker_url = "mqtt://192.168.0.89",
    .mqtt_port = 1883,
    .mqtt_username = "esp32",
    .mqtt_password = "YOUR_MQTT_PASSWORD",
    .ota_port = 3232,
    .ota_bearer_token = "YOUR_OTA_TOKEN",
    .ntp_server = "pool.ntp.org",
    .device_hostname = "powerguard",
};
```

| Field | Required | Notes |
|---|---|---|
| `power_poll_interval_ms` | Yes | Sensor poll interval in ms |
| `shutdown_delay_seconds` | Yes | Delay before calling the shutdown API |
| `health_check_timeout_ms` | Yes | HTTP timeout for health checks (keep generous, e.g. `10000`) |
| `wifi_ssid` / `wifi_password` | Yes | 2.4 GHz STA credentials (no SoftAP fallback; retries forever) |
| `wake_mac` | Yes | Colon-separated hex MAC (`AA:BB:CC:DD:EE:FF`) |
| `shutdown_url` | Yes | Shutdown API endpoint (`POST`) |
| `shutdown_bearer_token` | Yes | Sent as `Authorization: Bearer <token>`; POST fails immediately if unset |
| `healthcheck_url` | Yes | Health check endpoint (`GET`, no auth header sent) |
| `mqtt_broker_url` / `mqtt_port` | Yes | Broker URI (e.g. `mqtt://192.168.0.89`) and port (typically `1883`) |
| `mqtt_username` / `mqtt_password` | Yes | Broker credentials |
| `ota_port` | No | `0` defaults to `3232` |
| `ota_bearer_token` | No | `NULL`/empty allows unauthenticated LAN uploads |
| `ntp_server` | No | `NULL` defaults to `pool.ntp.org` (UTC, re-syncs every `60 s`) |
| `device_hostname` | No | DHCP hostname (`NULL` defaults to `powerguard`; router reservations take precedence) |

## Host API & Wake-on-LAN

- **Shutdown (`POST <shutdown_url>`):** sends `Authorization: Bearer <token>`, `5 s` HTTP timeout. Expects `2xx` (e.g. `202 Accepted`). Connection drops/timeouts after sending (`FETCH_HEADER`, `READ_TIMEOUT`, `CONNECTION_CLOSED`, `INCOMPLETE_DATA`) are logged as unconfirmed rather than failed, and the health check decides the outcome.
- **Health check (`GET <healthcheck_url>`):** no auth header, `health_check_timeout_ms` timeout. HTTP `2xx` counts as `HOST_REACHABLE`; `503` counts as `HOST_SHUTTING_DOWN` — the host is still up (the shutdown server reports it is shutting down), so the controller does not confirm the shutdown or send Wake-on-LAN yet, it just waits for the host to stop answering; any other `4xx`/`5xx` is treated as unhealthy. `ESP_ERR_HTTP_CONNECT` and `ESP_ERR_HTTP_FETCH_HEADER` are treated as expected shutdown/boot.
- **Wake-on-LAN (`wake_on_lan.c`):** native 102-byte magic packet (`6× 0xFF` + `16× MAC`) sent via UDP broadcast to `255.255.255.255:9`. Enable WOL in BIOS/UEFI and OS/NIC settings, and allow LAN UDP port 9 broadcast.

## Build & flash

Toolchain: **ESP-IDF v6.1.1**, target `esp32`, managed dependency `espressif/mqtt` (pinned to `1.0.0` in `dependencies.lock`, manifest uses `"*"`). Defaults in `sdkconfig.defaults` enable the custom partition table, app rollback, `-Os` size optimization, disable SoftAP, and set `CONFIG_LWIP_SNTP_UPDATE_DELAY=60000` (with `CONFIG_FREERTOS_HZ=100`, task WDT `5 s`).

```sh
idf.py set-target esp32
idf.py build
idf.py -p <port> flash monitor   # e.g. /dev/ttyUSB0 or COM3, baud 115200
```

- Because `partitions.csv` has no `factory` partition, flash the first OTA-capable image over USB. Later updates can use LAN OTA.
- Serial monitor baud rate is **`115200`**. If auto-reset doesn't enter download mode, hold **BOOT** when flashing starts, then release.
- Image size is ~`854 KB` inside an `1856 KB` OTA slot.

## LAN OTA updates

Push a new build (raw binary body; `Content-Length` required):

```sh
idf.py build
curl -X POST -H "Authorization: Bearer YOUR_OTA_TOKEN" \
  --data-binary "@build/UPS_Controller_ESP32.bin" \
  http://<esp32-ip>:3232/ota
```

Check running firmware and slot:

```sh
curl -H "Authorization: Bearer YOUR_OTA_TOKEN" http://<esp32-ip>:3232/ota/status
```

Response fields: `project`, `version`, `idf`, `running_partition`, `next_partition`, `update_in_progress`, `port`.

HTTP status codes:

| Code | Meaning |
|---|---|
| `200` | Validated and selected; device reboots after ~500 ms |
| `401` | Missing or invalid `Authorization: Bearer <token>` |
| `411` | Missing `Content-Length` (don't use chunked encoding; use `curl --data-binary`) |
| `413` | Image larger than the `1856 KB` slot |
| `500` | Flash write, image validation, or boot-partition selection error |
| `503` | Upload already in progress, or controller is in `COUNTDOWN` / `WAITING_FOR_HOST_DOWN` |

Partition layout (`partitions.csv`, 4 MB flash):

| Partition | Offset | Size | Purpose |
|---|---|---|---|
| `nvs` | `0x9000` | 24K | Wi-Fi calibration and event log (`evt_log`) |
| `otadata` | `0xF000` | 8K | Active OTA slot |
| `phy_init` | `0x11000` | 4K | RF init data |
| `ota_0` | `0x20000` | 1856K | App slot 0 |
| `ota_1` | `0x1F0000` | 1856K | App slot 1 |

- **Rollback:** `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`; `ota_manager_init()` marks the image valid after `event_log_init`, `wifi_manager_init`, and `time_sync_start` finish (before MQTT/UPS init). A crash before that reverts to the previous slot on reset.
- **Safe states:** OTA is allowed in `IDLE`, `HOST_DOWN_WAITING_FOR_POWER`, and `WAITING_FOR_HOST_UP` so an offline host doesn't block updating the controller.
- **Auth:** token check is constant-time; omit the header only if `ota_bearer_token` is unset (logs a warning at boot).

## MQTT & Home Assistant

The MQTT client starts after `IP_EVENT_STA_GOT_IP` (no boot-time unreachable spam). On every connect, it publishes retained discovery configs under `homeassistant/.../powerguard/...`, grouped into one **PowerGuard** device (`powerguard_<mac>`).

### Published topics

| Topic | Payload | QoS / Retained |
|---|---|---|
| `powerguard/power_state` | `"online"` / `"lost"` | QoS 1, retained |
| `powerguard/host_state` | `"up"` / `"down"` | QoS 1, retained |
| `powerguard/countdown` | Seconds remaining (1 Hz) or `"idle"` | QoS 0, not retained (dropped while offline) |
| `powerguard/last_event` | Human-readable status string | QoS 1, retained |
| `powerguard/event_log` | `{"events":[...]}` (last 30 events, 4 KB buffer) | QoS 1, retained |
| `powerguard/total_powercuts` | Cumulative `POWER_LOST` count (NVS key `evt_cuts`; survives `clear_log`) | QoS 1, retained |
| `powerguard/availability` | `"online"` / `"offline"` (MQTT LWT) | QoS 1, retained |
| `powerguard/ota_status` | `"starting"`, `"updating <n>%"` (every 10%), `"complete, rebooting"`, or `"failed: ..."` | QoS 1, retained |

### Command topics

Subscribed at QoS 1. Only the topic is matched (any payload works):

| Topic | Action |
|---|---|
| `powerguard/command/cancel_shutdown` | Cancels an active countdown |
| `powerguard/command/force_wol` | Sends a Wake-on-LAN packet immediately |
| `powerguard/command/force_shutdown` | Skips countdown and sends the shutdown request |
| `powerguard/command/clear_log` | Clears the 30-event NVS buffer (keeps `total_powercuts`) |

### Home Assistant entities (11)

| Entity | Component | Topic / Icon |
|---|---|---|
| Mains Power | `binary_sensor` | `power_state` (`power`) |
| Host Online | `binary_sensor` | `host_state` (`connectivity`) |
| Shutdown Countdown | `sensor` | `countdown` (`mdi:timer-alert-outline`) |
| Last Event | `sensor` | `last_event` (`mdi:message-text-clock-outline`) |
| Event Log | `sensor` | `event_log` (`mdi:math-log`, JSON attributes) |
| Total Powercuts | `sensor` | `total_powercuts` (`mdi:flash-off`) |
| OTA Status | `sensor` | `ota_status` (`mdi:cloud-download-outline`) |
| Cancel Shutdown | `button` | `command/cancel_shutdown` (`mdi:cancel`) |
| Force Wake-on-LAN | `button` | `command/force_wol` (`mdi:power`) |
| Force Shutdown | `button` | `command/force_shutdown` (`mdi:power-plug-off`) |
| Clear Event Log | `button` | `command/clear_log` (`mdi:delete-sweep`) |

### Event log format

Each entry in `powerguard/event_log` is `{"t":<uptime_s>,"e":"<EVENT>"}` with optional:
- `"x"`: context byte (omitted when `0`) — WOL retry number, or failure code for `SHUTDOWN_FAILED` (`0` undelivered, `1` manual undelivered, `2` retries exhausted, `3` confirm timeout) and `WOL_FAILED` (`0` send failed, `1` no network in recovery window, `2` host didn't come up)
- `"ts"`: UTC ISO-8601 timestamp (RAM-only, added only after SNTP syncs to year ≥ 2024; omitted for boot events or entries restored from NVS)

Event names: `ESP_BOOTED`, `POWER_LOST`, `POWER_RESTORED`, `SHUTDOWN_TRIGGERED`, `SHUTDOWN_FAILED`, `SHUTDOWN_CANCELLED`, `HOST_DOWN_CONFIRMED`, `HOST_BACK_ONLINE`, `WOL_SENT`, `WOL_RETRY`, `WOL_FAILED`.

Optional Lovelace Markdown card:

```markdown
<details open>
<summary><b>Latest 30 Events</b></summary>

| Uptime | Event | Details |
| :--- | :--- | :--- |
{%- set events = state_attr('sensor.powerguard_event_log', 'events') %}
{%- if events %}
{%- for evt in events | reverse %}
  {%- set h = (evt.t / 3600) | int %}
  {%- set m = ((evt.t % 3600) / 60) | int %}
  {%- set s = evt.t % 60 %}
| `{{ "%02d:%02d:%02d" | format(h, m, s) }}` | **{{ evt.e }}** | {{ evt.x | default('-') }} |
{%- endfor %}
{%- else %}
| - | No events recorded | - |
{%- endif %}

</details>
<span style="display:none">{{ states('sensor.powerguard_last_event') }}</span>
```

## Troubleshooting

Log tags: `WIFI`, `MQTT`, `UPS`, `SHUTDOWN`, `WOL`, `OTA`, `TIMESYNC`, `EVTLOG`.

- **Wi-Fi won't connect (`reason=<n>`):**
  - `201` (`NO_AP_FOUND`): check exact SSID (case matters), 2.4 GHz enabled, channel 1–11.
  - `202` / `204`: check `wifi_password`.
- **Expected HTTP errors during shutdown/boot:** `ESP_ERR_HTTP_CONNECT`, `Connection reset by peer`, and `select() timeout` are normal while the host is stopping or starting.
- **OTA rejected or rolled back:** check the HTTP status table above. If it boots back onto the previous slot, the new image crashed before `ota_manager_init()` confirmed it.
- **WOL doesn't wake host:** check BIOS/UEFI WOL, OS/NIC settings, `wake_mac` format, and LAN broadcast routing.
- **Host wakes but stays waiting:** test `curl http://<host>:8787/health` from another machine and verify it returns HTTP `2xx`.
- **GPIO34 flapping when unplugged:** check that the `15 kΩ` pull-down goes directly to **ESP32 GND** (not only the mains USB cable ground) and measures `~16 kΩ` from `GPIO34` to `GND` unpowered.

## Security notes

Built for a trusted home LAN:

- Set `ota_bearer_token` so random LAN clients can't push unsigned firmware.
- Restrict the shutdown port on the host to the ESP32's IP (e.g. `ufw allow from <esp32-ip> to any port 8787 proto tcp && ufw deny 8787/tcp`).
- Use a dedicated MQTT user scoped to `powerguard/#` if possible.
- Shutdown traffic is plain HTTP (TLS was tried and dropped to avoid cert/pinning maintenance on a home LAN).
- Flash encryption and Secure Boot are intentionally disabled: they are irreversible, unsafe if power browns out during first-boot encryption, and ESP-IDF Wi-Fi NVS still stores the PSK unless NVS encryption is also enabled.

## Project layout

```text
main/
  app/
    main.c             # Boot sequence and poll loop
    ups.c/.h           # State machine and control logic
    event_log.c/.h     # 30-entry NVS ring buffer and powercut counter
  config/
    config.h
    config.c           # Local only (gitignored)
  drivers/
    leds.c/.h          # GPIO25/26 status LEDs
    power_sensor.c/.h  # GPIO34 input
  network/
    wifi_manager.c/.h  # STA Wi-Fi, hostname, GPIO2 LED
    mqtt_manager.c/.h  # MQTT client, HA discovery, commands
    shutdown_client.c/.h
    wake_on_lan.c/.h   # Native UDP broadcast magic packet
    ota_manager.c/.h   # HTTP OTA server and rollback confirmation
    time_sync.c/.h     # SNTP (UTC)
  idf_component.yml    # espressif/mqtt dependency
dependencies.lock      # Pinned component and IDF versions
partitions.csv         # Dual-slot OTA layout
sdkconfig.defaults     # Partition table, rollback, -Os, no SoftAP, SNTP delay
```

## License

[PolyForm Noncommercial License 1.0.0](./LICENSE) (`https://polyformproject.org/licenses/noncommercial/1.0.0`).

Required Notice: Copyright 2026 Avisek (https://github.com/ruZeph/ESP32-HomeLab-PowerGuard)
