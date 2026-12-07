#ifndef WIFI_H
#define WIFI_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "ntp.h"
#include "nvs_config.h"

#define MAX_SCAN_RESULTS 15
#define DEFAULT_NTP_SERVER "pool.ntp.org"

typedef struct {
    char ssid[WIFI_SSID_BUF_LEN];
    int8_t rssi;
    uint8_t authmode;
} wifi_network_t;

void wifi_init(void);

// Non-blocking WiFi scan. Start returns true if the scan was accepted; poll
// returns true only once results are ready and writes the network count.
bool wifi_scan_start_async(void);
bool wifi_scan_poll(wifi_network_t *networks, int max_networks, int *count);
void wifi_scan_cancel(void);

bool wifi_connect(const char *ssid, const char *password);

// Re-point the background connection at these credentials without blocking
// for a verdict (unlike wifi_connect). Restores the known-good stored network
// after an abandoned WiFi-setup attempt.
void wifi_restore_connection(const char *ssid, const char *password);

bool wifi_is_connected(void);

void wifi_poll_reconnect(void);


// Starts time sync (or applies the settings if it has started); false if
// chronyd failed to start.
bool wifi_start_ntp(void);

const char *wifi_get_custom_ntp_server(void);

// Set the NTP server (NULL keeps the current one), family and NTS
// together; once NTP has started, the source is rebuilt once.
void wifi_set_ntp_config(const char *server, ntp_family_t family, bool nts);

void wifi_get_ip_str(char *buf, size_t len);

void wifi_get_ip6_str(char *buf, size_t len);

ntp_family_t wifi_get_ntp_family(void);

bool wifi_get_nts(void);

int8_t wifi_get_rssi(void);

void wifi_get_mac_str(char *buf, size_t len);

#endif
