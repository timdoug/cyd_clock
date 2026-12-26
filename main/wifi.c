#include "wifi.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#if CONFIG_LWIP_IPV6_DHCP6
#include "lwip/dhcp6.h"
#include "lwip/netif.h"
#endif
#include "lwip/ip_addr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "config.h"
#include "ntp.h"
#include "util.h"

static const char *TAG = "wifi";

static EventGroupHandle_t wifi_event_group;
// Set while the station has a usable address: IPv4, or a global IPv6
// address (enough on an IPv6-only network)
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1
#define WIFI_SCAN_DONE_BIT BIT2

static bool wifi_initialized = false;
static volatile int retry_count = 0;
static volatile bool ignore_next_disconnect = false;
static volatile bool scan_running = false;
static volatile bool scan_resume_reconnect = false;

// Guards the small read-modify-write sequences on the reconnect/retry
// scalars, which the WiFi event task (core 0) and the main task (core 1)
// both touch. Held only across scalar updates, never across an esp_wifi_*
// call.
static portMUX_TYPE wifi_state_lock = portMUX_INITIALIZER_UNLOCKED;

// Background reconnect: a wall clock must never stop trying. The blocking
// wifi_connect() stops WAITING after WIFI_MAX_RETRY fast retries so the
// caller gets a timely verdict (boot fallback, setup-screen feedback), but
// the disconnect handler keeps scheduling retries forever with capped
// exponential backoff - otherwise a router reboot at 3am stranded the
// clock offline until a power cycle, silently drifting on the crystal.
// The retry is a deadline polled from the watchdogged main loop rather
// than an esp_timer: task-dispatch timers have been observed to stall
// (see led.c), and this path must outlive everything.
#define WIFI_RECONNECT_MIN_MS 1000
#define WIFI_RECONNECT_MAX_MS 30000
static volatile bool     reconnect_pending = false;
static volatile uint32_t reconnect_at_ms;
static volatile uint32_t reconnect_delay_ms = WIFI_RECONNECT_MIN_MS;

static uint32_t mono_ms(void) {
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void schedule_reconnect(void) {
    portENTER_CRITICAL(&wifi_state_lock);
    reconnect_at_ms = mono_ms() + reconnect_delay_ms;
    reconnect_pending = true;
    reconnect_delay_ms *= 2;
    if (reconnect_delay_ms > WIFI_RECONNECT_MAX_MS) {
        reconnect_delay_ms = WIFI_RECONNECT_MAX_MS;
    }
    portEXIT_CRITICAL(&wifi_state_lock);
}

void wifi_poll_reconnect(void) {
    if (!reconnect_pending) return;
    if (scan_running) return;   // connecting mid-scan aborts the scan; retry after
    if ((int32_t)(mono_ms() - reconnect_at_ms) < 0) return;
    reconnect_pending = false;
    ESP_LOGI(TAG, "Background reconnect attempt");
    // On immediate failure no DISCONNECTED event will re-schedule, so
    // re-schedule here; the backoff cap bounds the retry rate.
    if (esp_wifi_connect() != ESP_OK) schedule_reconnect();
}

static struct {
    char custom_server[64];
    ntp_family_t family;
    bool nts;
    bool started;
} ntp_cfg = {
    .custom_server = DEFAULT_NTP_SERVER,
    .family = NTP_FAMILY_ANY,
    .nts = false,
    .started = false,
};

#if CONFIG_LWIP_IPV6_DHCP6
// Stateless DHCPv6 (DNS servers from the network), run in the TCP/IP
// thread. Enabled on association, not at init: esp_netif adds the lwIP
// netif at station start, and netif_add() clears the client data that
// holds the DHCPv6 state. On a later association,
// dhcp6_enable_stateless() returns ERR_OK with the client unchanged.
static esp_err_t enable_dhcp6(void *ctx) {
    struct netif *lwip_netif = esp_netif_get_netif_impl((esp_netif_t *)ctx);
    if (lwip_netif) {
        err_t err = dhcp6_enable_stateless(lwip_netif);
        if (err != ERR_OK) {
            ESP_LOGW(TAG, "DHCPv6 stateless start failed: %d", err);
        }
    }
    return ESP_OK;
}
#endif

// The station has a usable address (IPv4 or global IPv6): connect is
// complete, so setup, the main loop and time sync proceed. A dual-stack
// network calls this once per family; the repeat is harmless.
static void station_got_address(void) {
    // Under the lock like every other writer: an interleaving
    // schedule_reconnect must not resurrect pending state or leave the
    // doubled delay behind after a successful connect.
    portENTER_CRITICAL(&wifi_state_lock);
    retry_count = 0;
    reconnect_delay_ms = WIFI_RECONNECT_MIN_MS;
    reconnect_pending = false;
    portEXIT_CRITICAL(&wifi_state_lock);
    xEventGroupClearBits(wifi_event_group, WIFI_FAIL_BIT);
    xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    ntp_network_changed(true);
}

static bool have_global_ip6(esp_netif_t *netif) {
    esp_ip6_addr_t addrs[CONFIG_LWIP_IPV6_NUM_ADDRESSES];
    int count = esp_netif_get_all_ip6(netif, addrs);
    for (int i = 0; i < count; i++) {
        if (esp_netif_ip6_get_addr_type(&addrs[i]) == ESP_IP6_ADDR_IS_GLOBAL) {
            return true;
        }
    }
    return false;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data) {
    if (event_base == WIFI_EVENT) {
        switch (event_id) {
            case WIFI_EVENT_STA_START:
                ESP_LOGI(TAG, "WiFi station started");
                break;
            case WIFI_EVENT_STA_CONNECTED: {
                // Create the link-local on association, not at init: too early
                // (before the interface is up) silently yields no IPv6 address.
                esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
                if (sta) {
                    esp_netif_create_ip6_linklocal(sta);
#if CONFIG_LWIP_IPV6_DHCP6
                    esp_netif_tcpip_exec(enable_dhcp6, sta);
#endif
                }
                break;
            }
            case WIFI_EVENT_STA_DISCONNECTED: {
                const wifi_event_sta_disconnected_t *d = event_data;
                ESP_LOGI(TAG, "WiFi disconnected (reason %d, rssi %d)",
                         d->reason, d->rssi);
                ntp_network_changed(false);
                xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
                if (ignore_next_disconnect) {
                    ignore_next_disconnect = false;
                    break;
                }
                if (scan_running) {
                    // A scan is in flight; esp_wifi_connect() now would abort
                    // it (and the scan-time pause exists precisely to avoid
                    // that). Defer: resume reconnecting once the scan finishes.
                    scan_resume_reconnect = true;
                    break;
                }
                // Read-and-increment atomically against wifi_connect's reset to
                // retry_count = 0 (also under the lock), so a disconnect racing
                // a new connect can't lose the reset and give up early. The
                // esp_wifi_connect() call stays outside the critical section.
                portENTER_CRITICAL(&wifi_state_lock);
                int rc = retry_count;
                if (rc < WIFI_MAX_RETRY) retry_count = rc + 1;
                portEXIT_CRITICAL(&wifi_state_lock);
                if (rc < WIFI_MAX_RETRY) {
                    ESP_LOGI(TAG, "Retrying connection (%d/%d)", rc + 1, WIFI_MAX_RETRY);
                    // An immediate failure starts no attempt, so no further
                    // DISCONNECTED event would follow: hand it to the
                    // backoff scheduler.
                    if (esp_wifi_connect() != ESP_OK) schedule_reconnect();
                } else {
                    xEventGroupSetBits(wifi_event_group, WIFI_FAIL_BIT);
                    schedule_reconnect();
                }
                break;
            }
            case WIFI_EVENT_SCAN_DONE:
                scan_running = false;
                xEventGroupSetBits(wifi_event_group, WIFI_SCAN_DONE_BIT);
                break;
            default:
                break;
        }
    } else if (event_base == IP_EVENT) {
        if (event_id == IP_EVENT_STA_GOT_IP) {
            ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
            ESP_LOGI(TAG, "Got IPv4: " IPSTR, IP2STR(&event->ip_info.ip));
            station_got_address();
        } else if (event_id == IP_EVENT_GOT_IP6) {
            ip_event_got_ip6_t *event = (ip_event_got_ip6_t *)event_data;
            ESP_LOGI(TAG, "Got IPv6: " IPV6STR, IPV62STR(event->ip6_info.ip));
            // A link-local address arrives before any route to NTP servers.
            if (esp_netif_ip6_get_addr_type(&event->ip6_info.ip) == ESP_IP6_ADDR_IS_GLOBAL) {
                station_got_address();
            }
        } else if (event_id == IP_EVENT_STA_LOST_IP) {
            // Posted CONFIG_ESP_NETIF_IP_LOST_TIMER_INTERVAL (120 s) after
            // the IPv4 address was cleared, when it is still clear: a DHCP
            // lease that ended with the station still associated, or a
            // disconnect that lasted that long (the bit is already clear
            // then, also after a reconnect to an IPv6-only network). A
            // global IPv6 address keeps the station connected. The DHCP
            // client stays in discovery, and the next lease arrives as
            // IP_EVENT_STA_GOT_IP.
            const ip_event_got_ip_t *event = event_data;
            if (have_global_ip6(event->esp_netif)) {
                ESP_LOGW(TAG, "IPv4 address lost; IPv6 still usable");
            } else if (xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT) &
                       WIFI_CONNECTED_BIT) {
                ESP_LOGW(TAG, "IPv4 address lost");
                ntp_network_changed(false);
            }
        }
    }
}

void wifi_init(void) {
    if (wifi_initialized) return;

    ESP_LOGI(TAG, "Initializing WiFi");

    wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    // Credentials live in our own NVS namespace and are re-applied on every
    // connect; the driver's default WIFI_STORAGE_FLASH would keep a second
    // plaintext copy (stale-able) in nvs.net80211.
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler,
                                                        NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler,
                                                        NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_LOST_IP,
                                                        &wifi_event_handler,
                                                        NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_GOT_IP6,
                                                        &wifi_event_handler,
                                                        NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());

    // IDF defaults to WIFI_PS_MIN_MODEM, where the radio sleeps between DTIM
    // beacons and the AP buffers inbound unicast until the next wake - up to
    // ~100 ms (AP-dependent) of INBOUND-ONLY delay on NTP responses. That
    // one-directional delay is exactly the path asymmetry that biases the
    // NTP offset by half the buffering time. We're wall-powered; keep the
    // receiver on.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    wifi_initialized = true;
    ESP_LOGI(TAG, "WiFi initialized");
}

static int wifi_scan_collect(wifi_network_t *networks, int max_networks) {
    if (!networks || max_networks <= 0) return 0;

    uint16_t ap_count = 0;
    esp_err_t err = esp_wifi_scan_get_ap_num(&ap_count);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "WiFi scan count failed: %s", esp_err_to_name(err));
        return 0;
    }

    if (ap_count == 0) {
        ESP_LOGI(TAG, "No networks found");
        return 0;
    }

    wifi_ap_record_t *ap_records = malloc(sizeof(wifi_ap_record_t) * ap_count);
    if (!ap_records) {
        ESP_LOGE(TAG, "Failed to allocate memory for scan results");
        return 0;
    }

    err = esp_wifi_scan_get_ap_records(&ap_count, ap_records);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "WiFi scan records failed: %s", esp_err_to_name(err));
        free(ap_records);
        return 0;
    }

    int count = 0;
    for (int i = 0; i < ap_count && count < max_networks; i++) {
        if (ap_records[i].ssid[0] == '\0') continue;

        bool duplicate = false;
        for (int j = 0; j < count; j++) {
            if (strcmp(networks[j].ssid, (char *)ap_records[i].ssid) == 0) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;

        str_copy(networks[count].ssid, sizeof(networks[count].ssid), (char *)ap_records[i].ssid);
        networks[count].rssi = ap_records[i].rssi;
        networks[count].authmode = (ap_records[i].authmode != WIFI_AUTH_OPEN) ? 1 : 0;
        count++;
    }

    free(ap_records);
    ESP_LOGI(TAG, "Found %d networks", count);
    return count;
}

static void wifi_scan_finish(void) {
    scan_running = false;
    if (scan_resume_reconnect && !wifi_is_connected()) schedule_reconnect();
    scan_resume_reconnect = false;
}

bool wifi_scan_start_async(void) {
    if (!wifi_initialized) {
        wifi_init();
    }
    if (scan_running) return true;

    ESP_LOGI(TAG, "Starting WiFi scan");

    // Pause any pending background reconnect for the scan window - a
    // connect attempt in flight makes esp_wifi_scan_start fail. One critical
    // section for the handoff AND scan_running: a disconnect event landing
    // between them would see scan_running still false and connect (or
    // re-arm reconnect_pending) mid-scan, aborting it.
    portENTER_CRITICAL(&wifi_state_lock);
    scan_resume_reconnect = reconnect_pending;
    reconnect_pending = false;
    scan_running = true;
    portEXIT_CRITICAL(&wifi_state_lock);
    xEventGroupClearBits(wifi_event_group, WIFI_SCAN_DONE_BIT);

    wifi_scan_config_t scan_config = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active.min = 100,
        .scan_time.active.max = 300,
    };

    esp_err_t err = esp_wifi_scan_start(&scan_config, false);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "WiFi scan failed to start: %s", esp_err_to_name(err));
        wifi_scan_finish();
        return false;
    }

    return true;
}

bool wifi_scan_poll(wifi_network_t *networks, int max_networks, int *count) {
    if (count) *count = 0;
    if (!wifi_event_group) return false;
    if ((xEventGroupGetBits(wifi_event_group) & WIFI_SCAN_DONE_BIT) == 0) {
        return false;
    }

    xEventGroupClearBits(wifi_event_group, WIFI_SCAN_DONE_BIT);
    int found = wifi_scan_collect(networks, max_networks);
    if (count) *count = found;
    wifi_scan_finish();
    return true;
}

void wifi_scan_cancel(void) {
    EventBits_t bits = wifi_event_group ? xEventGroupGetBits(wifi_event_group) : 0;
    if (!scan_running && !scan_resume_reconnect && !(bits & WIFI_SCAN_DONE_BIT)) {
        return;
    }

    if (scan_running) {
        ESP_LOGI(TAG, "Cancelling WiFi scan");
        esp_err_t err = esp_wifi_scan_stop();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "WiFi scan stop failed: %s", esp_err_to_name(err));
        }
        // scan_stop posts its SCAN_DONE event asynchronously; drain it here
        // so the bit can't land after our clear and satisfy the NEXT scan's
        // poll with this aborted scan's records.
        xEventGroupWaitBits(wifi_event_group, WIFI_SCAN_DONE_BIT,
                            pdFALSE, pdFALSE, pdMS_TO_TICKS(200));
    }
    xEventGroupClearBits(wifi_event_group, WIFI_SCAN_DONE_BIT);
    wifi_scan_finish();
}

// Apply credentials to the driver and (re)start the connection, resetting
// the retry/backoff state so this attempt supersedes any background retry.
// Returns ESP_OK once esp_wifi_connect() has been issued; the caller decides
// whether to block for a verdict. Never panics on transient driver-state
// errors - the setup UI needs a false return, not a reboot.
static esp_err_t wifi_begin_connect(const char *ssid, const char *password) {
    wifi_config_t wifi_config = {0};
    size_t ssid_len = strlen(ssid);
    if (ssid_len > sizeof(wifi_config.sta.ssid)) ssid_len = sizeof(wifi_config.sta.ssid);
    memcpy(wifi_config.sta.ssid, ssid, ssid_len);
    str_copy((char *)wifi_config.sta.password, sizeof(wifi_config.sta.password), password);
    wifi_config.sta.threshold.authmode = WIFI_AUTH_OPEN;

    bool was_connected = wifi_is_connected();

    // Set the new config FIRST so any connect that races in (a background
    // retry, or the auto-retry after the disconnect below) uses the new
    // credentials. If we cleared the wait bits before swapping the config, a
    // stray connect on the OLD config could set WIFI_CONNECTED_BIT and make
    // the wait report success for untested credentials.
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config failed: %s", esp_err_to_name(err));
        return err;
    }

    ignore_next_disconnect = was_connected;
    esp_err_t disc_err = esp_wifi_disconnect();
    if (disc_err != ESP_OK) {
        ignore_next_disconnect = false;
    }

    // Clear previous state; this attempt supersedes any background retry.
    portENTER_CRITICAL(&wifi_state_lock);
    reconnect_pending = false;
    reconnect_delay_ms = WIFI_RECONNECT_MIN_MS;
    retry_count = 0;
    portEXIT_CRITICAL(&wifi_state_lock);
    xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    err = esp_wifi_connect();
    if (err != ESP_OK) {
        // The new config is in place, so the backoff scheduler retries
        // with it; no DISCONNECTED event follows a call that failed.
        ESP_LOGE(TAG, "esp_wifi_connect failed: %s", esp_err_to_name(err));
        schedule_reconnect();
    }
    return err;
}

bool wifi_connect(const char *ssid, const char *password) {
    if (!ssid || !ssid[0]) return false;
    if (!password) password = "";
    if (!wifi_initialized) {
        wifi_init();
    }

    ESP_LOGI(TAG, "Connecting to %s", ssid);

    if (wifi_begin_connect(ssid, password) != ESP_OK) {
        // Transient driver-state error; report failure to the setup UI
        // rather than panic-rebooting. The background retry machinery (and
        // any subsequent wifi_connect) will recover.
        return false;
    }

    EventBits_t bits = xEventGroupWaitBits(wifi_event_group,
                                           WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                           pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS));

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "Connected to %s", ssid);
        return true;
    } else {
        // Stop WAITING, not trying: the disconnect handler keeps fast
        // retries and then capped-backoff retries running autonomously
        // (tearing the attempt down here also risked a lingering
        // ignore_next_disconnect eating the next real disconnect event and
        // breaking the retry chain). For the boot path the active config is
        // the stored, previously proven credentials; after a failed setup
        // attempt the retries burn harmlessly until the user fixes them,
        // and any new wifi_connect() supersedes the timer.
        ESP_LOGW(TAG, "No connection to %s within %d ms; retrying in background",
                 ssid, WIFI_CONNECT_TIMEOUT_MS);
        return false;
    }
}

bool wifi_is_connected(void) {
    if (!wifi_event_group) return false;
    return (xEventGroupGetBits(wifi_event_group) & WIFI_CONNECTED_BIT) != 0;
}

void wifi_restore_connection(const char *ssid, const char *password) {
    if (!ssid || !ssid[0]) return;
    if (!password) password = "";
    if (!wifi_initialized) return;
    // Re-point the background connection at these (known-good, stored)
    // credentials without blocking for a verdict, unlike wifi_connect(). Used
    // to recover after a WiFi-setup attempt is abandoned having left the
    // driver aimed at an untested SSID that the retry loop would hammer.
    ESP_LOGI(TAG, "Restoring connection to %s", ssid);
    wifi_begin_connect(ssid, password);
}


bool wifi_start_ntp(void) {
    const char *server = wifi_get_custom_ntp_server();
    ESP_LOGI(TAG, "Starting NTP (server: %s)", server);

    if (ntp_cfg.started) {
        ntp_set_config(server, ntp_cfg.family, ntp_cfg.nts);
    } else {
        ntp_cfg.started = ntp_init(server, ntp_cfg.family, ntp_cfg.nts);
    }
    return ntp_cfg.started;
}


const char *wifi_get_custom_ntp_server(void) {
    return ntp_cfg.custom_server[0] ? ntp_cfg.custom_server : DEFAULT_NTP_SERVER;
}

void wifi_set_ntp_config(const char *server, ntp_family_t family, bool nts) {
    if (server) str_copy(ntp_cfg.custom_server, sizeof(ntp_cfg.custom_server), server);
    ntp_cfg.family = family;
    ntp_cfg.nts = nts;
    if (ntp_cfg.started) ntp_set_config(wifi_get_custom_ntp_server(), family, nts);
}

ntp_family_t wifi_get_ntp_family(void) {
    return ntp_cfg.family;
}

bool wifi_get_nts(void) {
    return ntp_cfg.nts;
}

void wifi_get_ip_str(char *buf, size_t len) {
    if (!buf || len == 0) return;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif && wifi_is_connected()) {
        esp_netif_ip_info_t ip_info;
        if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
            snprintf(buf, len, IPSTR, IP2STR(&ip_info.ip));
            return;
        }
    }
    snprintf(buf, len, "0.0.0.0");
}

void wifi_get_ip6_str(char *buf, size_t len) {
    if (!buf || len == 0) return;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif && wifi_is_connected()) {
        esp_ip6_addr_t ip6_addrs[CONFIG_LWIP_IPV6_NUM_ADDRESSES];
        int count = esp_netif_get_all_ip6(netif, ip6_addrs);
        for (int i = 0; i < count; i++) {
            if (!ip6_addr_islinklocal(&ip6_addrs[i])) {
                snprintf(buf, len, IPV6STR, IPV62STR(ip6_addrs[i]));
                return;
            }
        }
        if (count > 0) {
            snprintf(buf, len, IPV6STR, IPV62STR(ip6_addrs[0]));
            return;
        }
    }
    buf[0] = '\0';
}

int8_t wifi_get_rssi(void) {
    if (!wifi_is_connected()) return 0;
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        return ap_info.rssi;
    }
    return 0;
}

void wifi_get_mac_str(char *buf, size_t len) {
    if (!buf || len == 0) return;
    uint8_t mac[6];
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
        snprintf(buf, len, "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        snprintf(buf, len, "??:??:??:??:??:??");
    }
}
