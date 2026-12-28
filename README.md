# ESP32 PowerGuard (UPS Controller)

ESP32 firmware (ESP-IDF) that monitors a mains-backed `+5V` USB rail on `GPIO34`. When power drops for longer than a configured delay, it calls a host shutdown API, waits until the host goes offline, and sends Wake-on-LAN once power returns. State, logs, and remote controls are exposed to Home Assistant over MQTT, with LAN OTA updates and rollback support.

## How it works

1. Connects to Wi-Fi (STA mode, auto-reconnect), starts SNTP (UTC), starts the OTA HTTP server, and connects to MQTT once it has an IP.
2. Reads `GPIO34` every `power_poll_interval_ms`. The first reading on boot is adopted silently (no fake power event; if power is already lost at boot, the countdown still starts).
3. On power loss, starts a shutdown countdown (`shutdown_delay_seconds`). If power returns in time, the countdown is cancelled.
4. When the countdown expires, sends `POST <shutdown_url>` with `Authorization: Bearer <token>` and polls `GET <healthcheck_url>` until the host stops returning HTTP `2xx`.
5. Once power returns after a confirmed shutdown, sends Wake-on-LAN (UDP broadcast port 9) and polls the health endpoint until the host is back up.

Edge cases worth knowing:

- **Power returns mid-shutdown:** waits up to 5 min (`SHUTDOWN_CONFIRM_TIMEOUT_MS`) for the host to finish stopping, then wakes it immediately once down.
- **Shutdown retries:** retries every 15 s for 20 attempts, then backs off to every 5 min. A timed-out HTTP reply isn't treated as a failure because a host dropping services can close the socket before answering.
- **Manual shutdown (`force_shutdown`):** leaves the host off if mains stays present; wakes it again only if power is out (or drops mid-shutdown). Note that a reboot still runs startup recovery and wakes an offline host if mains is present.
- **Wake-on-LAN retries:** waits for Wi-Fi after power returns and retries for up to 10 min (`WOL_RECOVERY_TIMEOUT_MS`). After wake is sent, retries up to 20 times every 5 s; if the host stays down for 5 more minutes, returns to idle so OTA stays usable.
- **Idle host probe:** while idle with the host believed down, checks health every 60 s just to update `host_state` (never sends WOL).
- **Blocking HTTP:** health checks run synchronously in the main loop (up to `health_check_timeout_ms`, rate-limited to every 3 s), so a power transition during an active check can be noticed late by up to ~10 s. Don't shorten `health_check_timeout_ms` to hide this—a slow healthy host could be misread as down and trigger a spurious WOL.

## Hardware & wiring

![ESP32 UPS controller board wiring](./assets/1782849502688.png)

| GPIO | Role | Notes |
|---|---|---|
| `GPIO34` | Power sense input | Input-only, no internal pull. `HIGH` = power present, `LOW` = lost |
| `GPIO25` | Green LED | Active high via `220 Ω` (power present) |
| `GPIO26` | Red LED | Active high via `220 Ω` (power lost) |
| `GPIO2` | Onboard LED | Wi-Fi status (on when connected) |

Voltage divider from the mains-backed USB `+5V` rail (outputs ~`3.0 V` at `5.0 V` input):

- `10 kΩ`: USB `+5V` → divider node
- `15 kΩ`: divider node → **ESP32 GND** (required so `GPIO34` doesn't float when unplugged)
- `1 kΩ`: divider node → `GPIO34`

Both LED cathodes return to common GND.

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
- USB data cable for the first flash

### Verification tests

Run these in order before trusting the board on your server:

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
   - Optional MQTT/OTA checks: `clear_log` (clears `event_log`, keeps `total_powercuts`), `cancel_shutdown`, `GET /ota/status`, and a test `POST /ota` confirming `running_partition` alternates between `ota_0` and `ota_1`.

## Configuration

Copy/create `main/config/config.c` (gitignored, matching `main/config/config.h`):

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

| Field | Notes |
|---|---|
| `power_poll_interval_ms` | Sensor poll interval in ms |
| `shutdown_delay_seconds` | Delay before calling the shutdown API |
| `health_check_timeout_ms` | HTTP timeout for health checks (keep generous, e.g. `10000`) |
| `shutdown_url` | Expected to return `2xx` (e.g. `202 Accepted`) and require `Authorization: Bearer <token>` |
| `healthcheck_url` | Expected to return `2xx` when the host is up |
| `wake_mac` | Target NIC MAC for Wake-on-LAN |
| `ota_port` | `0` defaults to `3232` |
| `ota_bearer_token` | `NULL`/empty allows unauthenticated LAN uploads |
| `ntp_server` | `NULL` defaults to `pool.ntp.org` |
| `device_hostname` | DHCP hostname (`NULL` defaults to `powerguard`; router reservations take precedence) |

Host requirements: authenticated shutdown endpoint, health endpoint, Wake-on-LAN enabled in BIOS/UEFI and OS/NIC, UDP port `9` broadcast allowed on the LAN, and a reachable MQTT broker.

## Build and flash

Requires ESP-IDF (currently built with v6.1.1).

```sh
idf.py set-target esp32
idf.py build
idf.py -p <port> flash monitor   # e.g. /dev/ttyUSB0 or COM3
```

Because `partitions.csv` uses a two-slot OTA layout (no `factory` partition), flash the first OTA-capable image over USB. Subsequent updates can go over Wi-Fi. Builds use `-Os` (`CONFIG_COMPILER_OPTIMIZATION_SIZE=y`) and produce an ~854 KB binary in an 1856 KB slot.

## LAN OTA updates

Push a new build:

```sh
idf.py build
curl -X POST -H "Authorization: Bearer YOUR_OTA_TOKEN" \
  --data-binary "@build/UPS_Controller_ESP32.bin" \
  http://<esp32-ip>:3232/ota
```

Check running version and partition:

```sh
curl -H "Authorization: Bearer YOUR_OTA_TOKEN" http://<esp32-ip>:3232/ota/status
```

Partition layout (`partitions.csv`, 4 MB flash):

| Partition | Offset | Size | Purpose |
|---|---|---|---|
| `nvs` | `0x9000` | 24K | Wi-Fi calibration and event log |
| `otadata` | `0xF000` | 8K | Active OTA slot |
| `phy_init` | `0x11000` | 4K | RF init data |
| `ota_0` | `0x20000` | 1856K | App slot 0 |
| `ota_1` | `0x1F0000` | 1856K | App slot 1 |

- **Rollback:** `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`; `ota_manager_init()` marks the running image valid on boot. If a new image crashes before that, the bootloader rolls back on reset.
- **Boot slot switching:** `esp_ota_set_boot_partition()` only runs after the image passes validation.
- **Safe states:** uploads return `503` while a shutdown countdown or host-down wait is active, or if another upload is running. Uploads are allowed during `IDLE`, `HOST_DOWN_WAITING_FOR_POWER`, and `WAITING_FOR_HOST_UP`.
- **Auth:** omit the `Authorization` header only if `ota_bearer_token` is unset.

## MQTT and Home Assistant

Home Assistant discovery runs automatically on every MQTT connect, creating 11 entities under one **PowerGuard** device (`mains_power`, `host_online`, `shutdown_countdown`, `last_event`, `event_log`, `total_powercuts`, `ota_status`, `cancel_shutdown`, `force_wol`, `force_shutdown`, `clear_log`).

### Published topics

| Topic | Payload | Retained |
|---|---|---|
| `powerguard/power_state` | `"online"` / `"lost"` | Yes |
| `powerguard/host_state` | `"up"` / `"down"` | Yes |
| `powerguard/countdown` | Seconds remaining (1 Hz) or `"idle"` | No |
| `powerguard/last_event` | Human-readable status string | Yes |
| `powerguard/event_log` | `{"events":[...]}` (last 30 events) | Yes |
| `powerguard/total_powercuts` | Cumulative `POWER_LOST` count (not reset by `clear_log`) | Yes |
| `powerguard/availability` | `"online"` / `"offline"` (MQTT LWT) | Yes |
| `powerguard/ota_status` | `"starting"`, `"updating <n>%"`, `"complete, rebooting"`, `"failed: ..."` | Yes |

### Commands

| Topic | Action |
|---|---|
| `powerguard/command/cancel_shutdown` | Cancels an active countdown |
| `powerguard/command/force_wol` | Sends a Wake-on-LAN packet immediately |
| `powerguard/command/force_shutdown` | Skips countdown and sends the shutdown request |
| `powerguard/command/clear_log` | Clears the 30-event NVS buffer (keeps `total_powercuts`) |

### Event log format

Each entry in `powerguard/event_log` is `{"t":<uptime_s>,"e":"<EVENT>"}` with optional:
- `"x"`: context byte (omitted when `0`) — e.g. WOL retry number, or failure code for `SHUTDOWN_FAILED` (`0` undelivered, `1` manual undelivered, `2` retries exhausted, `3` confirm timeout) and `WOL_FAILED` (`0` send failed, `1` no network in recovery window, `2` host didn't come up)
- `"ts"`: UTC ISO-8601 timestamp (RAM-only, added only after SNTP syncs; omitted for boot events or entries loaded from NVS)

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
- **Expected HTTP errors during shutdown/boot:** `ESP_ERR_HTTP_CONNECT`, `Connection reset by peer`, and `select() timeout` are normal while the host is shutting down or booting.
- **OTA errors:** `401` wrong/missing bearer token; `411` missing `Content-Length` (use `curl --data-binary`); `413` image larger than 1856K; `503` upload already running or shutdown in flight. If it reboots onto the old slot, the new image crashed before confirming rollback.
- **WOL doesn't wake host:** check BIOS/UEFI WOL, OS/NIC settings, `wake_mac`, and LAN broadcast routing.
- **Host wakes but stays waiting:** test `curl http://<host>:8787/health` from another machine and check firewall rules.
- **GPIO34 flapping when unplugged:** check that the `15 kΩ` pull-down goes directly to **ESP32 GND** (not only the mains USB cable ground) and measures ~`16 kΩ` from `GPIO34` to `GND` unpowered.

## Security notes

Designed for a trusted home LAN:

- Set `ota_bearer_token` so random LAN clients can't push unsigned firmware.
- Restrict the shutdown port on the host to the ESP32's IP (e.g. `ufw allow from <esp32-ip> to any port 8787 proto tcp && ufw deny 8787/tcp`).
- Use a dedicated MQTT user scoped to `powerguard/#` if possible.
- Shutdown traffic is plain HTTP (TLS was tried and dropped to avoid cert/pinning maintenance on a home LAN).
- Flash encryption and Secure Boot are intentionally disabled because they're irreversible, unsafe if power browns out during first-boot encryption, and ESP-IDF Wi-Fi NVS still stores the PSK unless NVS encryption is also enabled.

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
partitions.csv         # Dual-slot OTA layout
sdkconfig.defaults     # Partition table, rollback, -Os, SNTP delay
```

## License

[PolyForm Noncommercial License 1.0.0](./LICENSE) (`https://polyformproject.org/licenses/noncommercial/1.0.0`).

Required Notice: Copyright 2026 Avisek (https://github.com/ruZeph/ESP32-HomeLab-PowerGuard)
