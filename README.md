# Wireless Zigbee Button

A standalone wireless button system using ESP32-C6 Zigbee to control Home Assistant lights. Press a physical button anywhere in your home — it sends a Zigbee signal to a hub, which triggers your smart home lights via WiFi.

## Architecture

```
                    Zigbee 802.15.4              UART                    WiFi
                    (~100m range)             (GPIO 21)              (2.4 GHz)

  +----------------+          +----------------+          +----------------+          +----------------+
  |                |  Toggle  |                |  JSON    |                |  REST    |                |
  |  SWITCH (C6)   | -------> |   HUB (C6)     | -------> | WIFI BRIDGE    | -------> | HOME ASSISTANT |
  |  End Device    |          |  Coordinator   |          | (ESP32 DevKit) |          |  192.168.0.x   |
  |                |          |                |          |                |          |                |
  |  GPIO 9 Button |          |  Receives &    |          |  HTTP POST to  |          |  light.toggle  |
  |  RGB LED       |          |  forwards to   |          |  HA REST API   |          |                |
  |                |          |  serial + UART |          |                |          |                |
  +----------------+          +----------------+          +----------------+          +----------------+
       Battery /           |       USB / 5V                    USB / 5V
       Powerbank           |
                           |
                  +----------------+
                  |                |
                  |  ROUTER (C6)   |  (Optional — extends range)
                  |  Range Extender|
                  |                |
                  |  Relays Zigbee |
                  |  packets for   |
                  |  distant nodes |
                  +----------------+
                       USB / 5V
```

When a switch is too far from the hub, place a router in between. The Zigbee mesh routes packets through the router automatically — no config changes needed on the switch or hub.

## Hardware

### Components

| Component | Board | Role |
|-----------|-------|------|
| **Switch** | ESP32-C6 Super Mini | Wireless button (Zigbee End Device) |
| **Hub** | ESP32-C6 Super Mini | Zigbee Coordinator + UART output |
| **Router** | ESP32-C6 Super Mini | Range extender (Zigbee Router) — optional |
| **WiFi Bridge** | ESP32 DevKit V1 | WiFi → Home Assistant REST API |

### Wiring

```
  ESP32-C6 Hub                ESP32 DevKit (WiFi Bridge)
  +-----------+               +-----------+
  |           |               |           |
  |  GPIO 21  |----[ wire ]-->|  GPIO 16  |
  |   (TX)    |               |   (RX)    |
  |           |               |           |
  |    GND    |----[ wire ]---|    GND    |
  |           |               |           |
  +-----------+               +-----------+
```

### Switch Button Wiring (External)

The switch uses the built-in BOOT button on GPIO 9. To add an external button:

```
  ESP32-C6 Switch
  +-----------+
  |           |
  |  GPIO 9   |----[ Button ]----| GND |
  |  (input)  |
  |           |    (internal pull-up enabled,
  +-----------+     press connects to ground)
```

## LED Status Guide

### Switch (ESP32-C6)

| LED Color | Meaning |
|-----------|---------|
| White | Booting |
| Blue | Searching for hub network |
| Green | Connected to hub, ready |
| White flash | Button pressed, toggle sent |
| Blink Red | Disconnected / hub not found |

### Hub (ESP32-C6)

| LED Color | Meaning |
|-----------|---------|
| White | Booting |
| Blue | Forming Zigbee network |
| Cyan | Network formed, waiting for devices |
| Green | Device connected, toggle received |
| Red | Switch disconnected / timeout |

### Router (ESP32-C6)

| LED Color | Meaning |
|-----------|---------|
| White | Booting |
| Blue | Searching for hub network |
| Green | Joined network, relaying |
| Yellow flash | Packet being relayed |
| Blink Red | Disconnected / hub not found |

## Project Structure

```
wireless-zigbee-button/
  common/                    # Shared Zigbee ZCL utility (from ESP-IDF examples)
    zcl_utility/
      include/
      src/

  zb_switch_ed/              # Zigbee Switch — End Device firmware
    main/
      main.c                 # Button handler, LED, auto-join logic
      switch_driver.c/h      # GPIO interrupt-based button debounce
      idf_component.yml      # Dependencies: zigbee libs, led_strip
      CMakeLists.txt
    CMakeLists.txt
    sdkconfig.defaults       # ZB_ZED role, partition table
    partitions.csv

  zb_coordinator/            # Zigbee Hub — Coordinator firmware
    main/
      main.c                 # Receives toggles, UART bridge output, device tracking
      idf_component.yml      # Dependencies: zigbee libs, led_strip
      CMakeLists.txt
    CMakeLists.txt
    sdkconfig.defaults       # ZB_ZCZR role, partition table
    partitions.csv

  zb_router/                 # Zigbee Router — Range extender firmware
    main/
      main.c                 # Joins network, relays packets, LED status
      idf_component.yml      # Dependencies: zigbee libs, led_strip
      CMakeLists.txt
    CMakeLists.txt
    sdkconfig.defaults       # ZB_ZCZR role (router), partition table
    partitions.csv

  wifi_bridge/               # WiFi Bridge — Arduino firmware for ESP32
    wifi_bridge.ino           # Reads UART from hub, calls HA REST API

  dashboard.py               # Web dashboard (Flask) — optional, for debugging
```

## Firmware Details

### Switch (`zb_switch_ed`)

- **Role**: Zigbee End Device (ZED)
- **Button**: GPIO 9 (BOOT button + external)
- **LED**: WS2812 NeoPixel on GPIO 8
- **Behavior**:
  - Factory resets on every boot (always fresh-joins)
  - Sends `on_off toggle` command via Zigbee
  - Watchdog auto-retries join every 20s if disconnected
  - All Zigbee operations are thread-safe (scheduler alarms)

### Router (`zb_router`)

- **Role**: Zigbee Router (ZR) — range extender
- **LED**: WS2812 NeoPixel on GPIO 8
- **Behavior**:
  - Joins the coordinator's network via steering
  - Remembers network across reboots (no factory reset)
  - Keeps `permit_join` open so distant end devices join through it
  - ZBOSS stack handles mesh routing transparently
  - Flashes yellow when relaying traffic
- **Placement**: Between coordinator and distant switches, always USB-powered

### Hub (`zb_coordinator`)

- **Role**: Zigbee Coordinator (ZC)
- **LED**: WS2812 NeoPixel on GPIO 8
- **Endpoints**: HA On/Off Light (EP 10) — receives toggle commands
- **Serial Output**: JSON events on both USB (debug) and UART1 (GPIO 21 → WiFi bridge)
- **Device Tracking**: Up to 20 devices, auto-identifies type via ZDO queries
- **Network**: Always open for joining (permit_join = 254s, auto-renewed)
- **Timeout**: Marks devices lost after 30s of no communication

#### Serial Protocol (JSON)

The hub outputs JSON lines prefixed with `EVT:` on both USB and UART:

```json
EVT:{"event":"TOGGLE","light":true,"toggles":5,"devices":1,"rssi":-42,"lqi":180,"switch_connected":true,"uptime":3600}
EVT:{"event":"STATUS","light":false,"toggles":5,"devices":1,"rssi":-42,"lqi":180,"switch_connected":true,"uptime":3605}
EVT:{"event":"JOINED","light":false,"toggles":0,"devices":1,"detail":"0x1a2b"}
EVT:{"event":"SWITCH_LOST","light":false,"toggles":5,"devices":1,"switch_connected":false}
EVT:{"event":"SWITCH_RECONNECTED","light":false,"toggles":5,"devices":1,"switch_connected":true}
```

| Event | Description |
|-------|-------------|
| `BOOT` | Hub just powered on |
| `FORMED` | Zigbee network created |
| `OPEN` | Network accepting joins |
| `JOINED` | New device joined (detail = address) |
| `DEVICE_INFO` | Device type identified |
| `TOGGLE` | Toggle command received from switch |
| `STATUS` | Periodic status (every 5s) |
| `SWITCH_LOST` | Device timeout (30s no communication) |
| `SWITCH_RECONNECTED` | Device came back |
| `SCAN` | Channel energy scan results |

### WiFi Bridge (`wifi_bridge`)

- **Board**: ESP32 DevKit V1 (or any ESP32 with WiFi)
- **UART**: Reads from GPIO 16 (RX) at 115200 baud
- **WiFi**: Connects to configured SSID, auto-reconnects
- **HA Integration**: POST to `/api/services/light/toggle` on TOGGLE events
- **Watchdog**: Checks WiFi every 10s, reconnects if lost

## Setup Guide

### Prerequisites

- [ESP-IDF v5.4+](https://docs.espressif.com/projects/esp-idf/en/latest/esp32c6/get-started/)
- [Arduino CLI](https://arduino.github.io/arduino-cli/) with `esp32` core
- Home Assistant with a long-lived access token

### 1. Build & Flash Switch

```bash
source ~/esp/esp-idf-v5.4.1/export.sh
cd zb_switch_ed
idf.py set-target esp32c6
idf.py build
idf.py -p /dev/cu.usbmodemXXXX erase-flash flash
```

### 2. Build & Flash Router (Optional)

```bash
cd zb_router
idf.py set-target esp32c6
idf.py build
idf.py -p /dev/cu.usbmodemXXXX erase-flash flash
```

### 3. Build & Flash Hub

```bash
cd zb_coordinator
idf.py set-target esp32c6
idf.py build
idf.py -p /dev/cu.usbmodemXXXX erase-flash flash
```

### 4. Configure & Flash WiFi Bridge

Edit `wifi_bridge/wifi_bridge.ino`:
- Set `WIFI_SSID` and `WIFI_PASS`
- Set `HA_HOST` (your HA IP)
- Set `HA_TOKEN` (long-lived access token from HA)
- Set `HA_ENTITY` (e.g., `light.living_room`)

```bash
arduino-cli compile --fqbn esp32:esp32:esp32 wifi_bridge
arduino-cli upload --fqbn esp32:esp32:esp32 --port /dev/cu.usbserial-XXXX wifi_bridge
```

### 5. Wire Hub to WiFi Bridge

Connect C6 Hub **GPIO 21** → ESP32 **GPIO 16**, and **GND** to **GND**.

### 6. Power Up

Power all boards. The router (if used) will join the hub's network first, then the switch will auto-join — either directly to the hub or through the router, whichever has better signal.

## Dashboard (Optional)

A Flask web dashboard for debugging and monitoring. Reads hub serial via USB.

```bash
pip install flask pyserial requests
python dashboard.py
# Open http://localhost:5555
```

Features:
- Real-time Zigbee network status
- Device list with types and signal strength
- HA light control (Toggle / On / Off)
- RSSI-based distance estimation
- Channel energy scan
- Event log

## Zigbee Specifications

| Parameter | Value |
|-----------|-------|
| Standard | IEEE 802.15.4 / Zigbee 3.0 |
| Profile | Home Automation (0x0104) |
| Frequency | 2.4 GHz ISM band |
| Data Rate | 250 kbps |
| TX Power | 20 dBm max |
| Range | ~100m outdoor / ~30m indoor |
| Security | AES-128-CCM* |
| Max Nodes | 65,535 per network |
| Topology | Star / Tree / Mesh |
| Stack | ZBOSS by DSR |

## Troubleshooting

| Problem | Solution |
|---------|----------|
| Switch stays blue | Hub not powered or not on same channel. Power cycle both. |
| Switch blinks red | Hub not found. Check hub is running (cyan/green LED). |
| Hub stays blue | Network formation failed. Erase flash and reflash. |
| Hub red, switch green | Stale credentials. Power cycle switch (auto factory-resets). |
| Router stays blue | Hub not running. Power up hub first, then router. |
| Router blinks red | Can't find hub. Check hub is on (cyan/green). Erase router flash and reflash. |
| WiFi bridge won't connect | Check SSID/password. Ensure 2.4 GHz band is enabled on router. |
| HA not toggling | Verify HA token and entity ID. Test with `curl` first. |
| No UART data | Check wiring: Hub GPIO 21 → Bridge GPIO 16, GND connected. |

## Future Plans

- Replace WiFi bridge ESP32 with integrated PCB
- Add battery monitoring for switch
- Support multiple switches per hub
- Support multiple routers for full-house mesh coverage
- OTA firmware updates

## License

MIT

---

Built with ESP-IDF v5.4.1 and Arduino by [@nikhil8182](https://github.com/nikhil8182)
