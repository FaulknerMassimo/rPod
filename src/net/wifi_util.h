/*
 * The pure parts of Settings > Wi-Fi (net/wifi.h), unit-tested by
 * tests/test_wifi.c: what kind of security a network has, from
 * NetworkManager's access point flags or a saved profile's key-mgmt, what
 * password it takes, its signal as bars, and its SSID as a name to show and
 * as a key to find it by.
 */

#ifndef RPOD_WIFI_UTIL_H
#define RPOD_WIFI_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    RPOD_WIFI_SEC_OPEN,
    RPOD_WIFI_SEC_OWE,        /* Enhanced Open: encrypted, but no password */
    RPOD_WIFI_SEC_PSK,        /* WPA/WPA2 Personal, or WPA3 in transition mode */
    RPOD_WIFI_SEC_SAE,        /* WPA3 Personal only */
    RPOD_WIFI_SEC_WEP,        /* not joinable from rPod */
    RPOD_WIFI_SEC_ENTERPRISE, /* 802.1X, which needs a username: not joinable */
} rpod_wifi_sec_t;

/* From an AccessPoint's Flags, WpaFlags and RsnFlags. An access point
 * offering a password as well as 802.1X counts as the password kind. */
rpod_wifi_sec_t rpod_wifi_sec_from_ap(uint32_t flags, uint32_t wpa_flags, uint32_t rsn_flags);

/* From a saved profile's 802-11-wireless-security.key-mgmt; NULL (no
 * security setting) is an open network. */
rpod_wifi_sec_t rpod_wifi_sec_from_key_mgmt(const char *key_mgmt);

/* The key-mgmt to save a new profile with, or NULL for none (open). */
const char *rpod_wifi_sec_key_mgmt(rpod_wifi_sec_t sec);

/* rPod can join it: open, Enhanced Open, or a password. */
bool rpod_wifi_sec_joinable(rpod_wifi_sec_t sec);
bool rpod_wifi_sec_needs_password(rpod_wifi_sec_t sec);

/* "Open", "WPA2", "WPA3", ... for display. */
const char *rpod_wifi_sec_name(rpod_wifi_sec_t sec);

/* What NetworkManager accepts as `sec`'s password: WPA's 8-63 characters
 * (or 64 hex digits, the key itself), WPA3's anything not empty. */
bool rpod_wifi_password_ok(rpod_wifi_sec_t sec, const char *password);

/* Strength (0-100) as 0-4 bars, nmcli's way. */
int rpod_wifi_bars(int strength);

/* "Excellent", "Good", "Fair", "Weak" for bars 4..1, else "Weak". */
const char *rpod_wifi_bars_name(int bars);

/* An SSID is up to 32 arbitrary bytes. As a name: valid UTF-8 kept,
 * anything else (and control characters) shown as '?'. Never splits a
 * character to fit `out`. */
void rpod_wifi_ssid_name(const uint8_t *ssid, size_t len, char *out, size_t out_size);

/* As a key (a list row's, 63 bytes at most, so `out` must hold 64): the
 * SSID itself, unless it holds a NUL or starts with '#' -- then '#' and its
 * first 31 bytes in hex. Different SSIDs get different keys, but for two
 * 32-byte ones of that kind alike to their last byte. "" for an empty SSID. */
void rpod_wifi_ssid_key(const uint8_t *ssid, size_t len, char out[64]);

#endif /* RPOD_WIFI_UTIL_H */
