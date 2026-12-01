#include "wol_mqtt.h"

#include <cstdio>
#include <cstring>
#include <cctype>

#include "pico/cyw43_arch.h"
#include "pico/time.h"
#include "pico/unique_id.h"
#include "hardware/watchdog.h"

#include "lwip/netif.h"
#include "lwip/ip4_addr.h"
#include "lwip/dns.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "lwip/pbuf.h"
#include "lwip/apps/mqtt.h"

#include "bt.h"
#include "wake.h"
#include "config.h"

#if __has_include("wol_secrets.h")
#include "wol_secrets.h"
#define WOL_HAS_LOCAL_SECRETS 1
#else
#include "wol_secrets.example.h"
#define WOL_HAS_LOCAL_SECRETS 0
#endif

#ifndef WOL_MQTT_CMD_PASS
#define WOL_MQTT_CMD_PASS ""
#endif

namespace {

// ---------------------------------------------------------------------------
// Configuration loaded from wol_secrets.h (gitignored) or CMake defines
// ---------------------------------------------------------------------------
struct BrokerEndpoint {
    const char *host;
    uint16_t    port;
};

constexpr BrokerEndpoint MQTT_BROKERS[] = {
    { "broker.emqx.io",    1883 },
    { "broker.hivemq.com", 1883 },
};
constexpr size_t MQTT_BROKER_COUNT = sizeof(MQTT_BROKERS) / sizeof(MQTT_BROKERS[0]);

constexpr const char *TOPIC_CMD    = WOL_MQTT_TOPIC_PREFIX "/cmd";
constexpr const char *TOPIC_STATUS = WOL_MQTT_TOPIC_PREFIX "/status";
constexpr const char *TOPIC_ONLINE = WOL_MQTT_TOPIC_PREFIX "/online";

struct WanEndpoint {
    const char *host;
    const char *path;
};

constexpr WanEndpoint WAN_ENDPOINTS[] = {
    { "api.ipify.org",         "/" },
    { "checkip.amazonaws.com", "/" },
};
constexpr size_t WAN_ENDPOINT_COUNT = sizeof(WAN_ENDPOINTS) / sizeof(WAN_ENDPOINTS[0]);

constexpr uint8_t TARGET_MAC_LAN[6]  = WOL_TARGET_MAC_LAN;
constexpr uint8_t TARGET_MAC_WIFI[6] = WOL_TARGET_MAC_WIFI;

// ---------------------------------------------------------------------------
// Runtime State
// ---------------------------------------------------------------------------
enum class WifiState {
    DISABLED,
    JOINING,
    SCANNING,
    WAIT_RETRY,
    READY
};

enum class MqttState {
    IDLE,
    RESOLVING_DNS,
    DNS_READY,
    CONNECTING,
    CONNECTED,
    WAIT_RETRY
};

char candidate_ssids[3][33]{};
size_t candidate_count = 0;
size_t wifi_cred_idx = 0;
uint8_t nonet_retries = 0;

WifiState wifi_state = WifiState::DISABLED;
uint64_t  wifi_state_ts_us = 0;
uint32_t  wifi_retry_delay_ms = 0;
char      scanned_ssid[33]{};
int       scanned_best_rssi = -127;

MqttState      mqtt_state = MqttState::IDLE;
mqtt_client_t *mqtt_client = nullptr;
size_t         broker_idx = 0;
uint8_t        broker_fail_streak = 0;
ip_addr_t      broker_ip{};
uint64_t       mqtt_state_ts_us = 0;
uint32_t       mqtt_retry_delay_ms = 2000;
bool           announce_pending = false;

char client_id_buf[40] = "ds5pico-wol";

// Incoming MQTT command buffer (filled in lwIP callback, consumed in main loop)
char          rx_accum_buf[128]{};
uint16_t      rx_accum_len = 0;
char          pending_cmd_buf[128]{};
volatile bool pending_cmd_ready = false;

// Deferred Wake-on-LAN burst state
uint8_t  wol_bursts_left = 0;
uint64_t wol_next_burst_us = 0;
bool     has_custom_mac = false;
uint8_t  custom_mac[6]{};

// Non-blocking LED feedback when WoL triggers (only used while BT disconnected)
uint8_t  led_toggles_left = 0;
bool     led_toggle_val = false;
uint64_t led_next_toggle_us = 0;

uint64_t last_poll_us = 0;

// Non-blocking HTTP WAN IP lookup state
enum class WanState {
    IDLE,
    RESOLVING_DNS,
    CONNECTING,
    WAITING_HTTP
};

WanState        wan_state = WanState::IDLE;
struct tcp_pcb *wan_pcb = nullptr;
size_t          wan_ep_idx = 0;
ip_addr_t       wan_ep_ip{};
uint64_t        wan_state_ts_us = 0;
char            wan_rx_buf[512]{};
size_t          wan_rx_len = 0;
char            wan_ip_result[20] = "unknown";
bool            wan_reply_pending = false;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
bool starts_with_ci(const char *str, const char *prefix) {
    if (!prefix || prefix[0] == '\0') return false;
    for (size_t i = 0; prefix[i] != '\0'; ++i) {
        if (str[i] == '\0') return false;
        if (std::tolower(static_cast<unsigned char>(str[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool auth_pass_matches(const char *candidate, size_t len) {
    const char *expected = WOL_MQTT_CMD_PASS;
    const size_t expected_len = strlen(expected);
    if (expected_len == 0) return true;
    if (len != expected_len) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < expected_len; ++i) {
        diff |= static_cast<uint8_t>(candidate[i]) ^ static_cast<uint8_t>(expected[i]);
    }
    return diff == 0;
}

bool netif_has_valid_ip() {
    if (!netif_default) return false;
    const ip4_addr_t *ip = netif_ip4_addr(netif_default);
    return ip && !ip4_addr_isany_val(*ip);
}

void format_current_ip(char *out, size_t out_len) {
    if (netif_has_valid_ip()) {
        ip4addr_ntoa_r(netif_ip4_addr(netif_default), out, static_cast<int>(out_len));
    } else {
        snprintf(out, out_len, "0.0.0.0");
    }
}

bool mac_is_valid(const uint8_t mac[6]) {
    for (int i = 0; i < 6; ++i) {
        if (mac[i] != 0) return true;
    }
    return false;
}

bool send_wol_packet_to(const uint8_t mac[6], const ip_addr_t &dest_ip, uint16_t port) {
    uint8_t magic[102];
    memset(magic, 0xFF, 6);
    for (int i = 0; i < 16; ++i) {
        memcpy(magic + 6 + i * 6, mac, 6);
    }

    struct udp_pcb *pcb = udp_new();
    if (!pcb) return false;
    ip_set_option(pcb, SOF_BROADCAST);

    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, sizeof(magic), PBUF_RAM);
    if (!p) {
        udp_remove(pcb);
        return false;
    }
    memcpy(p->payload, magic, sizeof(magic));

    const err_t err = udp_sendto(pcb, p, &dest_ip, port);
    pbuf_free(p);
    udp_remove(pcb);
    return err == ERR_OK;
}

bool send_wol_for_mac(const uint8_t mac[6]) {
    if (!mac_is_valid(mac)) return false;

    ip_addr_t global_bcast{};
    IP_ADDR4(&global_bcast, 255, 255, 255, 255);

    bool ok = false;
    ok = send_wol_packet_to(mac, global_bcast, 9) || ok;
    ok = send_wol_packet_to(mac, global_bcast, 7) || ok;

    if (netif_has_valid_ip()) {
        const uint32_t ip_u32   = ip4_addr_get_u32(netif_ip4_addr(netif_default));
        const uint32_t mask_u32 = ip4_addr_get_u32(netif_ip4_netmask(netif_default));
        if (mask_u32 != 0 && mask_u32 != 0xFFFFFFFFu) {
            ip_addr_t subnet_bcast{};
            ip4_addr_set_u32(ip_2_ip4(&subnet_bcast), ip_u32 | (~mask_u32));
            IP_SET_TYPE_VAL(subnet_bcast, IPADDR_TYPE_V4);
            ok = send_wol_packet_to(mac, subnet_bcast, 9) || ok;
            ok = send_wol_packet_to(mac, subnet_bcast, 7) || ok;
        }
    }
    return ok;
}

int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool try_extract_mac(const char *s, uint8_t out_mac[6]) {
    for (size_t i = 0; s[i] != '\0'; ++i) {
        bool match = true;
        uint8_t parsed[6]{};
        for (int b = 0; b < 6; ++b) {
            const char c1 = s[i + b * 3];
            const char c2 = s[i + b * 3 + 1];
            if (c1 == '\0' || c2 == '\0') { match = false; break; }
            const int h1 = hex_nibble(c1);
            const int h2 = hex_nibble(c2);
            if (h1 < 0 || h2 < 0) { match = false; break; }
            if (b < 5) {
                const char sep = s[i + b * 3 + 2];
                if (sep != ':' && sep != '-') { match = false; break; }
            }
            parsed[b] = static_cast<uint8_t>((h1 << 4) | h2);
        }
        if (match) {
            memcpy(out_mac, parsed, 6);
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// WiFi Scan Callback (discovers matching 2.4 GHz SSID if primary/fallback miss)
// ---------------------------------------------------------------------------
int on_wifi_scan_result(void *env, const cyw43_ev_scan_result_t *res) {
    (void)env;
    if (!res || res->ssid_len == 0) return 0;

    char ssid[33]{};
    const size_t n = res->ssid_len < 32 ? res->ssid_len : 32;
    memcpy(ssid, res->ssid, n);
    ssid[n] = '\0';

    if (starts_with_ci(ssid, WOL_WIFI_AUTO_PREFIX) && res->rssi > scanned_best_rssi) {
        scanned_best_rssi = res->rssi;
        memcpy(scanned_ssid, ssid, sizeof(scanned_ssid));
        printf("[WiFi] Scan candidate '%s' ch=%u rssi=%d\n", ssid, res->channel, res->rssi);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// MQTT Callbacks (non-blocking)
// ---------------------------------------------------------------------------
void on_mqtt_publish_start(void *arg, const char *topic, u32_t tot_len) {
    (void)arg;
    (void)topic;
    (void)tot_len;
    rx_accum_len = 0;
}

void on_mqtt_publish_data(void *arg, const u8_t *data, u16_t len, u8_t flags) {
    (void)arg;
    if (data && len > 0) {
        const size_t space = sizeof(rx_accum_buf) - 1 - rx_accum_len;
        const size_t copy_n = len < space ? len : space;
        if (copy_n > 0) {
            memcpy(rx_accum_buf + rx_accum_len, data, copy_n);
            rx_accum_len += static_cast<uint16_t>(copy_n);
        }
    }
    if (flags & MQTT_DATA_FLAG_LAST) {
        rx_accum_buf[rx_accum_len] = '\0';
        memcpy(pending_cmd_buf, rx_accum_buf, rx_accum_len + 1);
        pending_cmd_ready = true;
        rx_accum_len = 0;
    }
}

void on_mqtt_sub_done(void *arg, err_t err) {
    (void)arg;
    printf("[MQTT] Subscribe result: %d\n", (int)err);
}

void on_mqtt_pub_done(void *arg, err_t err) {
    (void)arg;
    (void)err;
}

void on_mqtt_connection(mqtt_client_t *client, void *arg, mqtt_connection_status_t status) {
    (void)arg;
    if (status == MQTT_CONNECT_ACCEPTED) {
        printf("[MQTT] Connected to %s\n", MQTT_BROKERS[broker_idx].host);
        mqtt_state = MqttState::CONNECTED;
        broker_fail_streak = 0;
        mqtt_retry_delay_ms = 3000;

        mqtt_set_inpub_callback(client, on_mqtt_publish_start, on_mqtt_publish_data, nullptr);
        mqtt_subscribe(client, TOPIC_CMD, 1, on_mqtt_sub_done, nullptr);
        announce_pending = true;
    } else {
        printf("[MQTT] Disconnected/refused (status=%d)\n", (int)status);
        mqtt_state = MqttState::WAIT_RETRY;
        mqtt_state_ts_us = time_us_64();
        if (++broker_fail_streak >= 2) {
            broker_fail_streak = 0;
            broker_idx = (broker_idx + 1) % MQTT_BROKER_COUNT;
        }
        if (mqtt_retry_delay_ms < 20000) {
            mqtt_retry_delay_ms += 3000;
        }
    }
}

void on_dns_found(const char *name, const ip_addr_t *ipaddr, void *callback_arg) {
    (void)name;
    (void)callback_arg;
    if (mqtt_state != MqttState::RESOLVING_DNS) return;

    if (ipaddr) {
        broker_ip = *ipaddr;
        mqtt_state = MqttState::DNS_READY;
    } else {
        mqtt_state = MqttState::WAIT_RETRY;
        mqtt_state_ts_us = time_us_64();
        if (++broker_fail_streak >= 2) {
            broker_fail_streak = 0;
            broker_idx = (broker_idx + 1) % MQTT_BROKER_COUNT;
        }
    }
}

void publish_status_json(const char *event_name, const char *wan_ip = nullptr) {
    if (!mqtt_client || !mqtt_client_is_connected(mqtt_client)) return;
    const uint32_t up_s = static_cast<uint32_t>(time_us_64() / 1000000ULL);

    char msg[128]{};
    int n = 0;
    if (wan_ip != nullptr) {
        n = snprintf(
            msg, sizeof(msg),
            "{\"event\":\"%s\",\"wan_ip\":\"%s\",\"bt\":%d,\"uptime_s\":%lu}",
            event_name,
            wan_ip,
            bt_is_connected() ? 1 : 0,
            static_cast<unsigned long>(up_s));
    } else {
        n = snprintf(
            msg, sizeof(msg),
            "{\"event\":\"%s\",\"bt\":%d,\"uptime_s\":%lu}",
            event_name,
            bt_is_connected() ? 1 : 0,
            static_cast<unsigned long>(up_s));
    }
    if (n > 0) {
        const u16_t len = static_cast<u16_t>(static_cast<size_t>(n) < sizeof(msg) ? n : (sizeof(msg) - 1));
        mqtt_publish(mqtt_client, TOPIC_STATUS, msg, len, 0, 0, on_mqtt_pub_done, nullptr);
    }
}

// ---------------------------------------------------------------------------
// Non-blocking WAN IP Fetcher (plain HTTP port 80 over raw lwIP TCP)
// ---------------------------------------------------------------------------
void wan_start_current_endpoint(uint64_t now_us);

bool wan_close_pcb(bool abort_conn) {
    if (!wan_pcb) return false;
    struct tcp_pcb *pcb = wan_pcb;
    wan_pcb = nullptr;
    tcp_arg(pcb, nullptr);
    tcp_recv(pcb, nullptr);
    tcp_err(pcb, nullptr);
    if (!abort_conn && tcp_close(pcb) == ERR_OK) {
        return false;
    }
    tcp_abort(pcb);
    return true;
}

void wan_reset() {
    wan_close_pcb(true);
    wan_state = WanState::IDLE;
    wan_rx_len = 0;
    wan_reply_pending = false;
}

bool parse_content_length(const char *headers, size_t headers_len, size_t *out_clen) {
    const char key[] = "content-length:";
    constexpr size_t klen = sizeof(key) - 1;
    for (size_t i = 0; i + klen <= headers_len; ++i) {
        if (i > 0 && headers[i - 1] != '\n') continue;
        bool match = true;
        for (size_t j = 0; j < klen; ++j) {
            if (std::tolower(static_cast<unsigned char>(headers[i + j])) != key[j]) {
                match = false;
                break;
            }
        }
        if (match) {
            size_t pos = i + klen;
            while (pos < headers_len && (headers[pos] == ' ' || headers[pos] == '\t')) ++pos;
            size_t val = 0;
            bool any_digit = false;
            while (pos < headers_len && headers[pos] >= '0' && headers[pos] <= '9') {
                any_digit = true;
                val = val * 10 + static_cast<size_t>(headers[pos] - '0');
                ++pos;
            }
            if (any_digit) {
                *out_clen = val;
                return true;
            }
        }
    }
    return false;
}

bool try_parse_http_wan_ip(const char *buf, bool final_eof, char *out_ip, size_t out_size) {
    const char *sep = strstr(buf, "\r\n\r\n");
    const char *body_start = sep ? (sep + 4) : nullptr;
    if (!body_start) {
        sep = strstr(buf, "\n\n");
        body_start = sep ? (sep + 2) : nullptr;
    }
    if (!body_start) return false;

    const size_t body_raw_len = strlen(body_start);
    size_t clen = 0;
    if (!final_eof) {
        if (parse_content_length(buf, static_cast<size_t>(sep - buf), &clen)) {
            if (body_raw_len < clen) return false;
        } else if (body_raw_len == 0 ||
                   (body_start[body_raw_len - 1] != '\n' && body_start[body_raw_len - 1] != '\r')) {
            return false;
        }
    }

    const char *p = body_start;
    while (*p && std::isspace(static_cast<unsigned char>(*p))) ++p;
    size_t blen = strlen(p);
    while (blen > 0 && std::isspace(static_cast<unsigned char>(p[blen - 1]))) {
        --blen;
    }
    if (blen < 7 || blen > 15) return false;

    char candidate[16]{};
    memcpy(candidate, p, blen);
    candidate[blen] = '\0';

    ip4_addr_t parsed{};
    if (ip4addr_aton(candidate, &parsed) == 0 || ip4_addr_isany_val(parsed)) {
        return false;
    }
    ip4addr_ntoa_r(&parsed, out_ip, static_cast<int>(out_size));
    return true;
}

bool wan_finish(bool ok) {
    const bool aborted = wan_close_pcb(!ok);
    if (ok) {
        wan_state = WanState::IDLE;
        wan_reply_pending = true;
        return aborted;
    }
    if (wan_ep_idx + 1 < WAN_ENDPOINT_COUNT) {
        ++wan_ep_idx;
        wan_start_current_endpoint(time_us_64());
    } else {
        snprintf(wan_ip_result, sizeof(wan_ip_result), "unknown");
        wan_state = WanState::IDLE;
        wan_reply_pending = true;
    }
    return aborted;
}

err_t on_wan_tcp_recv(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err) {
    (void)arg;
    if (tpcb != wan_pcb) {
        if (p) {
            tcp_recved(tpcb, p->tot_len);
            pbuf_free(p);
        }
        return ERR_OK;
    }
    if (p == nullptr) {
        const bool ok = try_parse_http_wan_ip(wan_rx_buf, true, wan_ip_result, sizeof(wan_ip_result));
        return wan_finish(ok) ? ERR_ABRT : ERR_OK;
    }
    if (err != ERR_OK) {
        pbuf_free(p);
        return wan_finish(false) ? ERR_ABRT : ERR_OK;
    }

    const size_t space = sizeof(wan_rx_buf) - 1 - wan_rx_len;
    if (space > 0) {
        const u16_t to_copy = p->tot_len < space ? p->tot_len : static_cast<u16_t>(space);
        pbuf_copy_partial(p, wan_rx_buf + wan_rx_len, to_copy, 0);
        wan_rx_len += to_copy;
        wan_rx_buf[wan_rx_len] = '\0';
    }
    tcp_recved(tpcb, p->tot_len);
    pbuf_free(p);

    if (try_parse_http_wan_ip(wan_rx_buf, false, wan_ip_result, sizeof(wan_ip_result))) {
        return wan_finish(true) ? ERR_ABRT : ERR_OK;
    }
    return ERR_OK;
}

void on_wan_tcp_err(void *arg, err_t err) {
    (void)arg;
    (void)err;
    // lwIP already freed wan_pcb before calling tcp_err
    wan_pcb = nullptr;
    wan_finish(false);
}

err_t on_wan_tcp_connected(void *arg, struct tcp_pcb *tpcb, err_t err) {
    (void)arg;
    if (tpcb != wan_pcb || err != ERR_OK) {
        if (tpcb == wan_pcb) {
            return wan_finish(false) ? ERR_ABRT : ERR_OK;
        }
        return ERR_OK;
    }

    const WanEndpoint &ep = WAN_ENDPOINTS[wan_ep_idx];
    char req[160]{};
    const int n = snprintf(
        req, sizeof(req),
        "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: ds5pico\r\nConnection: close\r\n\r\n",
        ep.path, ep.host);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(req)) {
        return wan_finish(false) ? ERR_ABRT : ERR_OK;
    }

    if (tcp_write(tpcb, req, static_cast<u16_t>(n), TCP_WRITE_FLAG_COPY) != ERR_OK ||
        tcp_output(tpcb) != ERR_OK) {
        return wan_finish(false) ? ERR_ABRT : ERR_OK;
    }

    wan_state = WanState::WAITING_HTTP;
    wan_state_ts_us = time_us_64();
    return ERR_OK;
}

void wan_connect_resolved(uint64_t now_us) {
    wan_pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (!wan_pcb) {
        wan_finish(false);
        return;
    }
    wan_rx_len = 0;
    wan_rx_buf[0] = '\0';
    tcp_arg(wan_pcb, nullptr);
    tcp_recv(wan_pcb, on_wan_tcp_recv);
    tcp_err(wan_pcb, on_wan_tcp_err);

    if (tcp_connect(wan_pcb, &wan_ep_ip, 80, on_wan_tcp_connected) != ERR_OK) {
        wan_finish(false);
        return;
    }
    wan_state = WanState::CONNECTING;
    wan_state_ts_us = now_us;
}

void on_wan_dns_found(const char *name, const ip_addr_t *ipaddr, void *arg) {
    (void)name;
    (void)arg;
    if (wan_state != WanState::RESOLVING_DNS) return;
    if (ipaddr) {
        wan_ep_ip = *ipaddr;
        wan_connect_resolved(time_us_64());
    } else {
        wan_finish(false);
    }
}

void wan_start_current_endpoint(uint64_t now_us) {
    wan_close_pcb(true);
    const err_t err = dns_gethostbyname(
        WAN_ENDPOINTS[wan_ep_idx].host, &wan_ep_ip, on_wan_dns_found, nullptr);
    if (err == ERR_OK) {
        wan_connect_resolved(now_us);
    } else if (err == ERR_INPROGRESS) {
        wan_state = WanState::RESOLVING_DNS;
        wan_state_ts_us = now_us;
    } else {
        wan_finish(false);
    }
}

void wan_lookup_start(uint64_t now_us) {
    if (wan_state != WanState::IDLE) return;
    wan_ep_idx = 0;
    snprintf(wan_ip_result, sizeof(wan_ip_result), "unknown");
    wan_start_current_endpoint(now_us);
}

void start_wifi_join(uint64_t now_us) {
    const char *ssid = candidate_ssids[wifi_cred_idx];
    const char *pass = WOL_WIFI_PASSWORD;
    const uint32_t auth = (pass && pass[0] != '\0') ? CYW43_AUTH_WPA2_MIXED_PSK : CYW43_AUTH_OPEN;

    printf("[WiFi] Joining SSID '%s' (async)...\n", ssid);
    const int rc = cyw43_arch_wifi_connect_async(ssid, (pass && pass[0] != '\0') ? pass : nullptr, auth);
    wifi_state_ts_us = now_us;
    if (rc == 0) {
        wifi_state = WifiState::JOINING;
    } else {
        printf("[WiFi] Connect async kickoff error=%d\n", rc);
        wifi_state = WifiState::WAIT_RETRY;
        wifi_retry_delay_ms = bt_is_connected() ? 60000 : 4000;
    }
}

void reset_mqtt_on_wifi_down(uint64_t now_us) {
    wan_reset();
    if (mqtt_client && mqtt_state != MqttState::IDLE) {
        mqtt_disconnect(mqtt_client);
    }
    mqtt_state = MqttState::IDLE;
    mqtt_state_ts_us = now_us;
    announce_pending = false;
}

void process_pending_command(uint64_t now_us) {
    if (!pending_cmd_ready) return;
    char cmd[128]{};
    memcpy(cmd, pending_cmd_buf, sizeof(cmd));
    pending_cmd_ready = false;

    char *p = cmd;
    while (*p && std::isspace(static_cast<unsigned char>(*p))) ++p;
    size_t len = strlen(p);
    while (len > 0 && std::isspace(static_cast<unsigned char>(p[len - 1]))) {
        p[--len] = '\0';
    }

    bool is_wake = false;
    bool is_ping = false;
    const char *after_verb = nullptr;

    if (starts_with_ci(p, "wake") && (p[4] == ':' || std::isspace(static_cast<unsigned char>(p[4])))) {
        is_wake = true;
        after_verb = p + 5;
    } else if (starts_with_ci(p, "ping") && (p[4] == ':' || std::isspace(static_cast<unsigned char>(p[4])))) {
        is_ping = true;
        after_verb = p + 5;
    } else if (starts_with_ci(p, "wanip") && (p[5] == ':' || std::isspace(static_cast<unsigned char>(p[5])))) {
        is_ping = true;
        after_verb = p + 6;
    } else if (starts_with_ci(p, "ip") && (p[2] == ':' || std::isspace(static_cast<unsigned char>(p[2])))) {
        is_ping = true;
        after_verb = p + 3;
    } else {
        return;
    }

    while (*after_verb && std::isspace(static_cast<unsigned char>(*after_verb))) ++after_verb;
    const char *pass_start = after_verb;
    while (*after_verb && !std::isspace(static_cast<unsigned char>(*after_verb))) ++after_verb;
    const size_t pass_len = static_cast<size_t>(after_verb - pass_start);

    if (!auth_pass_matches(pass_start, pass_len)) {
        // Silently ignore unauthorized or malformed commands
        return;
    }

    if (is_wake) {
        has_custom_mac = try_extract_mac(after_verb, custom_mac);
        wol_bursts_left = 3;
        wol_next_burst_us = now_us;

        wake_trigger_external();

        if (!bt_is_connected() && !get_config().disable_pico_led) {
            led_toggles_left = 8;
            led_toggle_val = true;
            led_next_toggle_us = now_us;
        }

        publish_status_json("wol_sent");
    } else if (is_ping) {
        wan_lookup_start(now_us);
    }
}

void add_candidate_ssid(const char *ssid) {
    if (!ssid || ssid[0] == '\0' || candidate_count >= 3) return;
    for (size_t i = 0; i < candidate_count; ++i) {
        if (strcmp(candidate_ssids[i], ssid) == 0) return;
    }
    snprintf(candidate_ssids[candidate_count], sizeof(candidate_ssids[0]), "%s", ssid);
    ++candidate_count;
}

} // namespace

// ---------------------------------------------------------------------------
// Public Entry Points
// ---------------------------------------------------------------------------
void wol_mqtt_init(void) {
#if !WOL_HAS_LOCAL_SECRETS
    if (strcmp(WOL_WIFI_SSID_PRIMARY, "YOUR_2.4GHZ_WIFI_SSID") == 0 ||
        WOL_WIFI_SSID_PRIMARY[0] == '\0') {
        wifi_state = WifiState::DISABLED;
        return;
    }
#endif
    add_candidate_ssid(WOL_WIFI_SSID_PRIMARY);
    add_candidate_ssid(WOL_WIFI_SSID_FALLBACK);
    if (candidate_count == 0) {
        wifi_state = WifiState::DISABLED;
        return;
    }

    char uid_hex[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1]{};
    pico_get_unique_board_id_string(uid_hex, sizeof(uid_hex));
    snprintf(client_id_buf, sizeof(client_id_buf), "ds5pico-%.12s", uid_hex);

    cyw43_arch_enable_sta_mode();
    cyw43_wifi_pm(&cyw43_state, CYW43_PERFORMANCE_PM);
#if LWIP_NETIF_HOSTNAME
    if (netif_default) {
        netif_set_hostname(netif_default, "ds5-pico2w");
    }
#endif

    mqtt_client = mqtt_client_new();

    wifi_cred_idx = 0;
    nonet_retries = 0;
    start_wifi_join(time_us_64());
}

void wol_mqtt_task(void) {
    if (wifi_state == WifiState::DISABLED) return;

    const uint64_t now_us = time_us_64();

    // 1. Service non-blocking LED blink feedback
    if (led_toggles_left > 0 && now_us >= led_next_toggle_us) {
        if (!bt_is_connected()) {
            cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, led_toggle_val);
        }
        led_toggle_val = !led_toggle_val;
        --led_toggles_left;
        led_next_toggle_us = now_us + 80000ULL;
        if (led_toggles_left == 0 && !bt_is_connected()) {
            cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, false);
        }
    }

    // 2. Service pending MQTT command & WoL UDP bursts
    process_pending_command(now_us);

    if (wol_bursts_left > 0 && now_us >= wol_next_burst_us) {
        send_wol_for_mac(TARGET_MAC_LAN);
        send_wol_for_mac(TARGET_MAC_WIFI);
        if (has_custom_mac) {
            send_wol_for_mac(custom_mac);
        }
        --wol_bursts_left;
        wol_next_burst_us = now_us + 70000ULL;
    }

    // 3. Throttle WiFi/MQTT supervision state machine to 10 Hz
    if (now_us - last_poll_us < 100000ULL) {
        return;
    }
    last_poll_us = now_us;

    static bool prev_bt_conn = false;
    const bool cur_bt_conn = bt_is_connected();
    if (cur_bt_conn != prev_bt_conn) {
        prev_bt_conn = cur_bt_conn;
        cyw43_wifi_pm(&cyw43_state, cur_bt_conn ? CYW43_DEFAULT_PM : CYW43_PERFORMANCE_PM);
    }

    const int link = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
    const bool ip_ready = (link == CYW43_LINK_UP) && netif_has_valid_ip();

    switch (wifi_state) {
        case WifiState::DISABLED:
            return;

        case WifiState::JOINING: {
            if (ip_ready) {
                char ip_str[20]{};
                format_current_ip(ip_str, sizeof(ip_str));
                printf("[WiFi] Connected to '%s', IP=%s\n", candidate_ssids[wifi_cred_idx], ip_str);
                wifi_state = WifiState::READY;
                wifi_retry_delay_ms = 5000;
                nonet_retries = 0;
                mqtt_state = MqttState::IDLE;
                mqtt_state_ts_us = now_us;
                break;
            }

            // Mirror Pico SDK cyw43_arch.c: immediately re-kick join on transient NONET
            if (link == CYW43_LINK_NONET && nonet_retries < 2) {
                ++nonet_retries;
                start_wifi_join(now_us);
                return;
            }

            const bool hard_fail = (link == CYW43_LINK_FAIL || link == CYW43_LINK_NONET || link == CYW43_LINK_BADAUTH);
            const uint64_t elapsed_ms = (now_us - wifi_state_ts_us) / 1000ULL;
            if ((hard_fail && elapsed_ms >= 3500) || elapsed_ms >= 18000) {
                nonet_retries = 0;
                const size_t next_idx = (wifi_cred_idx + 1) % candidate_count;
                wifi_cred_idx = next_idx;

                // If we cycled through configured SSIDs and have an auto-prefix, scan 2.4 GHz once
                if (next_idx == 0 && WOL_WIFI_AUTO_PREFIX[0] != '\0' &&
                    candidate_count < 3 && !bt_is_connected() &&
                    !cyw43_wifi_scan_active(&cyw43_state)) {
                    scanned_ssid[0] = '\0';
                    scanned_best_rssi = -127;
                    cyw43_wifi_scan_options_t scan_opts{};
                    if (cyw43_wifi_scan(&cyw43_state, &scan_opts, nullptr, on_wifi_scan_result) == 0) {
                        wifi_state = WifiState::SCANNING;
                        wifi_state_ts_us = now_us;
                        return;
                    }
                }

                wifi_state = WifiState::WAIT_RETRY;
                wifi_state_ts_us = now_us;
                wifi_retry_delay_ms = bt_is_connected() ? 60000 : 3000;
            }
            return;
        }

        case WifiState::SCANNING: {
            if (!cyw43_wifi_scan_active(&cyw43_state) || (now_us - wifi_state_ts_us) / 1000ULL >= 6000) {
                if (scanned_ssid[0] != '\0') {
                    add_candidate_ssid(scanned_ssid);
                    wifi_cred_idx = candidate_count - 1;
                    start_wifi_join(now_us);
                } else {
                    wifi_state = WifiState::WAIT_RETRY;
                    wifi_state_ts_us = now_us;
                    wifi_retry_delay_ms = bt_is_connected() ? 60000 : 4000;
                }
            }
            return;
        }

        case WifiState::WAIT_RETRY: {
            const uint32_t gate_ms = (bt_is_connected() && wifi_retry_delay_ms < 60000)
                                         ? 60000
                                         : wifi_retry_delay_ms;
            if ((now_us - wifi_state_ts_us) / 1000ULL >= gate_ms) {
                start_wifi_join(now_us);
            }
            return;
        }

        case WifiState::READY: {
            if (!ip_ready) {
                reset_mqtt_on_wifi_down(now_us);
                wifi_state = WifiState::WAIT_RETRY;
                wifi_state_ts_us = now_us;
                wifi_retry_delay_ms = bt_is_connected() ? 60000 : 3000;
                return;
            }
            break;
        }
    }

    if (wan_state != WanState::IDLE && (now_us - wan_state_ts_us) / 1000ULL >= 5000) {
        wan_finish(false);
    }

    if (!mqtt_client) return;

    switch (mqtt_state) {
        case MqttState::IDLE: {
            const BrokerEndpoint &ep = MQTT_BROKERS[broker_idx];
            const err_t err = dns_gethostbyname(ep.host, &broker_ip, on_dns_found, nullptr);
            if (err == ERR_OK) {
                mqtt_state = MqttState::DNS_READY;
            } else if (err == ERR_INPROGRESS) {
                mqtt_state = MqttState::RESOLVING_DNS;
                mqtt_state_ts_us = now_us;
            } else {
                mqtt_state = MqttState::WAIT_RETRY;
                mqtt_state_ts_us = now_us;
            }
            break;
        }

        case MqttState::RESOLVING_DNS: {
            if ((now_us - mqtt_state_ts_us) / 1000ULL >= 10000) {
                broker_idx = (broker_idx + 1) % MQTT_BROKER_COUNT;
                mqtt_state = MqttState::WAIT_RETRY;
                mqtt_state_ts_us = now_us;
            }
            break;
        }

        case MqttState::DNS_READY: {
            mqtt_disconnect(mqtt_client);

            mqtt_connect_client_info_t info{};
            info.client_id    = client_id_buf;
            info.client_user  = nullptr;
            info.client_pass  = nullptr;
            info.keep_alive   = 45;
            info.will_topic   = TOPIC_ONLINE;
            info.will_msg     = "offline";
            info.will_msg_len = 0;
            info.will_qos     = 1;
            info.will_retain  = 1;

            const BrokerEndpoint &ep = MQTT_BROKERS[broker_idx];
            const err_t err = mqtt_client_connect(
                mqtt_client, &broker_ip, ep.port, on_mqtt_connection, nullptr, &info);
            if (err == ERR_OK) {
                mqtt_state = MqttState::CONNECTING;
                mqtt_state_ts_us = now_us;
            } else {
                mqtt_state = MqttState::WAIT_RETRY;
                mqtt_state_ts_us = now_us;
            }
            break;
        }

        case MqttState::CONNECTING: {
            if ((now_us - mqtt_state_ts_us) / 1000ULL >= 12000) {
                mqtt_disconnect(mqtt_client);
                if (++broker_fail_streak >= 2) {
                    broker_fail_streak = 0;
                    broker_idx = (broker_idx + 1) % MQTT_BROKER_COUNT;
                }
                mqtt_state = MqttState::WAIT_RETRY;
                mqtt_state_ts_us = now_us;
            }
            break;
        }

        case MqttState::CONNECTED: {
            if (!mqtt_client_is_connected(mqtt_client)) {
                mqtt_state = MqttState::WAIT_RETRY;
                mqtt_state_ts_us = now_us;
                break;
            }
            if (announce_pending) {
                announce_pending = false;
                mqtt_publish(mqtt_client, TOPIC_ONLINE, "online", 6, 1, 1, on_mqtt_pub_done, nullptr);
                publish_status_json("online");
            }
            if (wan_reply_pending) {
                wan_reply_pending = false;
                publish_status_json("pong", wan_ip_result);
            }
            break;
        }

        case MqttState::WAIT_RETRY: {
            if ((now_us - mqtt_state_ts_us) / 1000ULL >= mqtt_retry_delay_ms) {
                mqtt_state = MqttState::IDLE;
            }
            break;
        }
    }
}
