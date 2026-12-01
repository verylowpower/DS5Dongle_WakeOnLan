# Remote Wake-on-LAN via MQTT (Pico 2 W Middleware)

This fork extends `DS5Dongle` on **Raspberry Pi Pico 2 W** with a non-blocking **WiFi STA + MQTT + Wake-on-LAN** client so the dongle can wake a sleeping or powered-off host PC remotely while powered over standby USB.

## Setup (Local Build)

1. Copy [`src/wol_secrets.example.h`](../src/wol_secrets.example.h) to `src/wol_secrets.h` *(gitignored)* and fill in:
   - `WOL_WIFI_SSID_PRIMARY` / `WOL_WIFI_PASSWORD` (must be a **2.4 GHz** WiFi network)
   - `WOL_MQTT_TOPIC_PREFIX` (use a random unguessable root string without predictable prefixes when using public MQTT brokers)
   - `WOL_MQTT_CMD_PASS` (required passphrase for `wake:<pass>`, `ping:<pass>`, `wanip:<pass>`, and `ip:<pass>` commands; unauthenticated/malformed messages are silently ignored)
   - `WOL_TARGET_MAC_LAN` / `WOL_TARGET_MAC_WIFI` (target PC network adapter MAC addresses)
2. Build the firmware as usual (`tools/build-windows.ps1` or CMake + Ninja) and flash `ds5-bridge.uf2` onto the `RP2350` BOOTSEL drive.

## Security Notes

- Every command published to `<topic_prefix>/cmd` must match `wake:<pass>`, `ping:<pass>`, `wanip:<pass>`, or `ip:<pass>` (or space-separated `<cmd> <pass>`). Wrong or unauthenticated commands are silently dropped with no reply.
- Automatic `online` and `wol_sent` status payloads on `<topic_prefix>/status` intentionally omit all network telemetry (WiFi SSID, LAN IP, WAN IP, and target MAC addresses).
- Only an authenticated `ping:<pass>` (or `wanip:<pass>` / `ip:<pass>`) request queries the home public `wan_ip` on demand and returns it in the `pong` response (`{"event":"pong","wan_ip":"...","bt":0,"uptime_s":...}`).

## Remote Trigger & Status Check

1. Copy [`tools/wol_secrets.example.json`](../tools/wol_secrets.example.json) to `tools/wol_secrets.json` *(gitignored)* and set the matching `topic_prefix` and `cmd_pass`.
2. Run from any machine with Python 3 (no external packages required):
   ```bash
   python tools/remote_wol.py ping   # Check online status, uptime, and home WAN IP
   python tools/remote_wol.py wake   # Send Wake-on-LAN Magic Packets + USB Remote Wakeup
   ```
3. Or publish `wake:<pass>` or `ping:<pass>` (Retain = OFF) to `<topic_prefix>/cmd` from any mobile MQTT client connected to `broker.emqx.io:1883` (or `broker.hivemq.com:1883`), and subscribe to `<topic_prefix>/online` and `<topic_prefix>/status`.
