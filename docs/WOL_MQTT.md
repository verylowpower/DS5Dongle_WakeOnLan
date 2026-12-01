# Remote Wake-on-LAN via MQTT (Pico 2 W Middleware)

This fork extends `DS5Dongle` on **Raspberry Pi Pico 2 W** with a non-blocking **WiFi STA + MQTT + Wake-on-LAN** client so the dongle can wake a sleeping or powered-off host PC remotely while powered over standby USB.

## Setup (Local Build)

1. Copy [`src/wol_secrets.example.h`](../src/wol_secrets.example.h) to `src/wol_secrets.h` *(gitignored)* and fill in:
   - `WOL_WIFI_SSID_PRIMARY` / `WOL_WIFI_PASSWORD` (must be a **2.4 GHz** WiFi network)
   - `WOL_MQTT_TOPIC_PREFIX` (use a random unguessable string when using public MQTT brokers)
   - `WOL_TARGET_MAC_LAN` / `WOL_TARGET_MAC_WIFI` (target PC network adapter MAC addresses)
2. Build the firmware as usual (`tools/build-windows.ps1` or CMake + Ninja) and flash `ds5-bridge.uf2` onto the `RP2350` BOOTSEL drive.

## Remote Trigger & Status Check

1. Copy [`tools/wol_secrets.example.json`](../tools/wol_secrets.example.json) to `tools/wol_secrets.json` *(gitignored)* and set the matching `topic_prefix`.
2. Run from any machine with Python 3 (no external packages required):
   ```bash
   python tools/remote_wol.py ping   # Check online status, WiFi SSID, and LAN IP
   python tools/remote_wol.py wake   # Send Wake-on-LAN Magic Packets + USB Remote Wakeup
   ```
3. Or publish `"wake"` (Retain = OFF) to `<topic_prefix>/cmd` from any mobile MQTT client connected to `broker.emqx.io:1883` (or `broker.hivemq.com:1883`), and subscribe to `<topic_prefix>/online` and `<topic_prefix>/status`.
