#ifndef CYD_NTP_H
#define CYD_NTP_H

// Time synchronization is chronyd (components/chrony). This layer turns the
// settings into chrony's configuration: one "pool <server> iburst" source,
// as in chrony's example configuration, with chrony's "nts" option and
// "ipv4"/"ipv6" family options. Status comes from chronyd_esp.h.

#include <stdbool.h>

typedef enum {
    NTP_FAMILY_ANY  = 0,  // no family option: addresses of both families
    NTP_FAMILY_IPV4 = 1,  // chrony source option "ipv4"
    NTP_FAMILY_IPV6 = 2,  // chrony source option "ipv6"
} ntp_family_t;

// Starts chronyd and the settings worker; false if either failed to start,
// in which case a later call retries.
bool ntp_init(const char *server, ntp_family_t family, bool nts);

// The station lost its connection (false) or gained an IPv4/IPv6 address
// (true); passed to chronyd as chronyc's "offline"/"onoffline" would be.
// Safe from the Wi-Fi event handler: the change is applied by a worker task.
void ntp_network_changed(bool up);

// True if `server` is usable as the source's host name or address (the
// characters and length allowed in a chronyd "pool" directive).
bool ntp_valid_server(const char *server);

// False if `server` is an IP address of the other family than `family`
// allows; chronyd fails to add such a source (NSR_InvalidAF).
bool ntp_server_family_ok(const char *server, ntp_family_t family);

// Apply server, family and NTS together (no-op before ntp_init()).
void ntp_set_config(const char *server, ntp_family_t family, bool nts);

#endif
