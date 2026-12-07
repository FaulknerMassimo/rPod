#include "wifi_util.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* NetworkManager's NM80211ApFlags and NM80211ApSecurityFlags. */
#define AP_FLAGS_PRIVACY      0x1u
#define AP_SEC_KEY_MGMT_PSK   0x100u
#define AP_SEC_KEY_MGMT_8021X 0x200u
#define AP_SEC_KEY_MGMT_SAE   0x400u
#define AP_SEC_KEY_MGMT_OWE   0x800u
#define AP_SEC_KEY_MGMT_OWE_TM 0x1000u
#define AP_SEC_KEY_MGMT_EAP_SUITE_B_192 0x2000u

rpod_wifi_sec_t rpod_wifi_sec_from_ap(uint32_t flags, uint32_t wpa_flags, uint32_t rsn_flags)
{
    uint32_t sec = wpa_flags | rsn_flags;
    if (sec & AP_SEC_KEY_MGMT_PSK) {
        return RPOD_WIFI_SEC_PSK;
    }
    if (sec & AP_SEC_KEY_MGMT_SAE) {
        return RPOD_WIFI_SEC_SAE;
    }
    if (sec & (AP_SEC_KEY_MGMT_8021X | AP_SEC_KEY_MGMT_EAP_SUITE_B_192)) {
        return RPOD_WIFI_SEC_ENTERPRISE;
    }
    if (sec & (AP_SEC_KEY_MGMT_OWE | AP_SEC_KEY_MGMT_OWE_TM)) {
        return RPOD_WIFI_SEC_OWE;
    }
    if (flags & AP_FLAGS_PRIVACY) {
        return RPOD_WIFI_SEC_WEP;
    }
    return RPOD_WIFI_SEC_OPEN;
}

rpod_wifi_sec_t rpod_wifi_sec_from_key_mgmt(const char *key_mgmt)
{
    if (key_mgmt == NULL || key_mgmt[0] == '\0') {
        return RPOD_WIFI_SEC_OPEN;
    }
    if (strcmp(key_mgmt, "wpa-psk") == 0) {
        return RPOD_WIFI_SEC_PSK;
    }
    if (strcmp(key_mgmt, "sae") == 0) {
        return RPOD_WIFI_SEC_SAE;
    }
    if (strcmp(key_mgmt, "owe") == 0) {
        return RPOD_WIFI_SEC_OWE;
    }
    if (strcmp(key_mgmt, "none") == 0 || strcmp(key_mgmt, "ieee8021x") == 0) {
        return RPOD_WIFI_SEC_WEP; /* static or dynamic WEP */
    }
    return RPOD_WIFI_SEC_ENTERPRISE; /* wpa-eap, wpa-eap-suite-b-192 */
}

const char *rpod_wifi_sec_key_mgmt(rpod_wifi_sec_t sec)
{
    switch (sec) {
    case RPOD_WIFI_SEC_OWE: return "owe";
    case RPOD_WIFI_SEC_PSK: return "wpa-psk";
    case RPOD_WIFI_SEC_SAE: return "sae";
    case RPOD_WIFI_SEC_OPEN:
    case RPOD_WIFI_SEC_WEP:
    case RPOD_WIFI_SEC_ENTERPRISE: break;
    }
    return NULL;
}

bool rpod_wifi_sec_joinable(rpod_wifi_sec_t sec)
{
    return sec == RPOD_WIFI_SEC_OPEN || sec == RPOD_WIFI_SEC_OWE || rpod_wifi_sec_needs_password(sec);
}

bool rpod_wifi_sec_needs_password(rpod_wifi_sec_t sec)
{
    return sec == RPOD_WIFI_SEC_PSK || sec == RPOD_WIFI_SEC_SAE;
}

const char *rpod_wifi_sec_name(rpod_wifi_sec_t sec)
{
    switch (sec) {
    case RPOD_WIFI_SEC_OPEN:       return "Open";
    case RPOD_WIFI_SEC_OWE:        return "Enhanced Open";
    case RPOD_WIFI_SEC_PSK:        return "WPA2";
    case RPOD_WIFI_SEC_SAE:        return "WPA3";
    case RPOD_WIFI_SEC_WEP:        return "WEP";
    case RPOD_WIFI_SEC_ENTERPRISE: return "Enterprise";
    }
    return "";
}

bool rpod_wifi_password_ok(rpod_wifi_sec_t sec, const char *password)
{
    size_t n = password != NULL ? strlen(password) : 0;
    switch (sec) {
    case RPOD_WIFI_SEC_PSK:
        if (n == 64) {
            for (size_t i = 0; i < n; i++) {
                if (!isxdigit((unsigned char)password[i])) {
                    return false;
                }
            }
            return true;
        }
        return n >= 8 && n <= 63;
    case RPOD_WIFI_SEC_SAE:
        return n > 0;
    case RPOD_WIFI_SEC_OPEN:
    case RPOD_WIFI_SEC_OWE:
        return true;
    case RPOD_WIFI_SEC_WEP:
    case RPOD_WIFI_SEC_ENTERPRISE:
        break;
    }
    return false;
}

int rpod_wifi_bars(int strength)
{
    if (strength > 80) {
        return 4;
    }
    if (strength > 55) {
        return 3;
    }
    if (strength > 30) {
        return 2;
    }
    if (strength > 5) {
        return 1;
    }
    return 0;
}

const char *rpod_wifi_bars_name(int bars)
{
    switch (bars) {
    case 4: return "Excellent";
    case 3: return "Good";
    case 2: return "Fair";
    default: return "Weak";
    }
}

/* Length of the valid UTF-8 sequence at s[0..n), or 0 if it isn't one.
 * Overlong forms, surrogates and code points past U+10FFFF are invalid. */
static size_t utf8_seq_len(const uint8_t *s, size_t n)
{
    uint8_t c = s[0];
    size_t len;
    uint32_t cp, min;
    if (c < 0x80) {
        return 1;
    } else if ((c & 0xE0) == 0xC0) {
        len = 2, cp = c & 0x1F, min = 0x80;
    } else if ((c & 0xF0) == 0xE0) {
        len = 3, cp = c & 0x0F, min = 0x800;
    } else if ((c & 0xF8) == 0xF0) {
        len = 4, cp = c & 0x07, min = 0x10000;
    } else {
        return 0;
    }
    if (len > n) {
        return 0;
    }
    for (size_t i = 1; i < len; i++) {
        if ((s[i] & 0xC0) != 0x80) {
            return 0;
        }
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return 0;
    }
    return len;
}

void rpod_wifi_ssid_name(const uint8_t *ssid, size_t len, char *out, size_t out_size)
{
    if (out_size == 0) {
        return;
    }
    size_t o = 0;
    for (size_t i = 0; i < len;) {
        size_t n = utf8_seq_len(ssid + i, len - i);
        if (n == 0 || (n == 1 && (ssid[i] < 0x20 || ssid[i] == 0x7F))) {
            if (o + 1 >= out_size) {
                break;
            }
            out[o++] = '?';
            i += n == 0 ? 1 : n;
            continue;
        }
        if (o + n >= out_size) {
            break;
        }
        memcpy(out + o, ssid + i, n);
        o += n;
        i += n;
    }
    out[o] = '\0';
}

void rpod_wifi_ssid_key(const uint8_t *ssid, size_t len, char out[64])
{
    if (len > 32) {
        len = 32;
    }
    bool raw = len > 0 && ssid[0] != '#' && memchr(ssid, '\0', len) == NULL;
    if (raw) {
        memcpy(out, ssid, len);
        out[len] = '\0';
        return;
    }
    if (len == 0) {
        out[0] = '\0';
        return;
    }
    size_t n = len > 31 ? 31 : len;
    out[0] = '#';
    for (size_t i = 0; i < n; i++) {
        snprintf(out + 1 + 2 * i, 3, "%02x", ssid[i]);
    }
}
