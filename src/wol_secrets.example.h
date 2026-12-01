#ifndef DS5_BRIDGE_WOL_SECRETS_EXAMPLE_H
#define DS5_BRIDGE_WOL_SECRETS_EXAMPLE_H

// Copy this file to `src/wol_secrets.h` (which is gitignored) and fill in your
// real 2.4 GHz WiFi credentials, random MQTT topic prefix, command passphrase,
// and target PC MAC addresses.

#define WOL_WIFI_SSID_PRIMARY   "YOUR_2.4GHZ_WIFI_SSID"
#define WOL_WIFI_SSID_FALLBACK  ""
#define WOL_WIFI_PASSWORD       "YOUR_WIFI_PASSWORD"

// Auto-discover any 2.4 GHz SSID starting with this prefix if primary/fallback
// are not found (leave "" to disable).
#define WOL_WIFI_AUTO_PREFIX    ""

// Random unguessable root topic on the MQTT broker (avoid predictable prefixes)
#define WOL_MQTT_TOPIC_PREFIX   "replace-with-random-16-chars"

// Required command passphrase (messages must be "wake:<pass>" or "ping:<pass>")
#define WOL_MQTT_CMD_PASS       "replace-with-secret-pass"

// Target PC MAC addresses for Wake-on-LAN Magic Packets
#define WOL_TARGET_MAC_LAN      { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x01 }
#define WOL_TARGET_MAC_WIFI     { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x02 }

#endif // DS5_BRIDGE_WOL_SECRETS_EXAMPLE_H
