/*
 * net/wifi_util.c: the security a network has (from NetworkManager's access
 * point flags and from a saved profile's key-mgmt), the passwords it takes,
 * signal bars, and SSIDs as names and keys. Host-built: `make test`.
 */

#include "net/wifi_util.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
            failures++;                                                        \
        }                                                                      \
    } while (0)

/* NM80211ApFlags / NM80211ApSecurityFlags, as NetworkManager reports them. */
#define PRIVACY   0x1u
#define PAIR_CCMP 0x8u
#define GROUP_CCMP 0x80u
#define KM_PSK    0x100u
#define KM_8021X  0x200u
#define KM_SAE    0x400u
#define KM_OWE    0x800u
#define KM_OWE_TM 0x1000u
#define KM_SUITE_B 0x2000u
#define CCMP      (PAIR_CCMP | GROUP_CCMP)

static void test_sec_from_ap(void)
{
    CHECK(rpod_wifi_sec_from_ap(0, 0, 0) == RPOD_WIFI_SEC_OPEN);
    CHECK(rpod_wifi_sec_from_ap(PRIVACY, 0, 0) == RPOD_WIFI_SEC_WEP);
    CHECK(rpod_wifi_sec_from_ap(PRIVACY, 0, CCMP | KM_PSK) == RPOD_WIFI_SEC_PSK);
    CHECK(rpod_wifi_sec_from_ap(PRIVACY, CCMP | KM_PSK, 0) == RPOD_WIFI_SEC_PSK); /* WPA1 */
    CHECK(rpod_wifi_sec_from_ap(PRIVACY, 0, CCMP | KM_SAE) == RPOD_WIFI_SEC_SAE);
    /* WPA3 transition mode takes a WPA2 profile, which works either way. */
    CHECK(rpod_wifi_sec_from_ap(PRIVACY, 0, CCMP | KM_PSK | KM_SAE) == RPOD_WIFI_SEC_PSK);
    CHECK(rpod_wifi_sec_from_ap(PRIVACY, 0, CCMP | KM_8021X) == RPOD_WIFI_SEC_ENTERPRISE);
    CHECK(rpod_wifi_sec_from_ap(PRIVACY, 0, CCMP | KM_SUITE_B) == RPOD_WIFI_SEC_ENTERPRISE);
    /* Password and 802.1X both offered: the password's the one rPod uses. */
    CHECK(rpod_wifi_sec_from_ap(PRIVACY, 0, CCMP | KM_PSK | KM_8021X) == RPOD_WIFI_SEC_PSK);
    CHECK(rpod_wifi_sec_from_ap(PRIVACY, 0, CCMP | KM_OWE) == RPOD_WIFI_SEC_OWE);
    CHECK(rpod_wifi_sec_from_ap(0, 0, KM_OWE_TM) == RPOD_WIFI_SEC_OWE);
}

static void test_sec_from_key_mgmt(void)
{
    CHECK(rpod_wifi_sec_from_key_mgmt(NULL) == RPOD_WIFI_SEC_OPEN);
    CHECK(rpod_wifi_sec_from_key_mgmt("") == RPOD_WIFI_SEC_OPEN);
    CHECK(rpod_wifi_sec_from_key_mgmt("wpa-psk") == RPOD_WIFI_SEC_PSK);
    CHECK(rpod_wifi_sec_from_key_mgmt("sae") == RPOD_WIFI_SEC_SAE);
    CHECK(rpod_wifi_sec_from_key_mgmt("owe") == RPOD_WIFI_SEC_OWE);
    CHECK(rpod_wifi_sec_from_key_mgmt("none") == RPOD_WIFI_SEC_WEP);
    CHECK(rpod_wifi_sec_from_key_mgmt("ieee8021x") == RPOD_WIFI_SEC_WEP);
    CHECK(rpod_wifi_sec_from_key_mgmt("wpa-eap") == RPOD_WIFI_SEC_ENTERPRISE);
    CHECK(rpod_wifi_sec_from_key_mgmt("wpa-eap-suite-b-192") == RPOD_WIFI_SEC_ENTERPRISE);

    /* What a new profile's saved with reads back as the same kind. */
    const rpod_wifi_sec_t joinable[] = { RPOD_WIFI_SEC_OPEN, RPOD_WIFI_SEC_OWE, RPOD_WIFI_SEC_PSK,
                                         RPOD_WIFI_SEC_SAE };
    for (size_t i = 0; i < sizeof(joinable) / sizeof(joinable[0]); i++) {
        CHECK(rpod_wifi_sec_joinable(joinable[i]));
        CHECK(rpod_wifi_sec_from_key_mgmt(rpod_wifi_sec_key_mgmt(joinable[i])) == joinable[i]);
    }
    CHECK(rpod_wifi_sec_key_mgmt(RPOD_WIFI_SEC_OPEN) == NULL);
    CHECK(!rpod_wifi_sec_joinable(RPOD_WIFI_SEC_WEP));
    CHECK(!rpod_wifi_sec_joinable(RPOD_WIFI_SEC_ENTERPRISE));
    CHECK(rpod_wifi_sec_needs_password(RPOD_WIFI_SEC_PSK));
    CHECK(rpod_wifi_sec_needs_password(RPOD_WIFI_SEC_SAE));
    CHECK(!rpod_wifi_sec_needs_password(RPOD_WIFI_SEC_OPEN));
    CHECK(!rpod_wifi_sec_needs_password(RPOD_WIFI_SEC_OWE));
    CHECK(strcmp(rpod_wifi_sec_name(RPOD_WIFI_SEC_PSK), "WPA2") == 0);
    CHECK(strcmp(rpod_wifi_sec_name(RPOD_WIFI_SEC_SAE), "WPA3") == 0);
}

static void test_passwords(void)
{
    char s[80];
    CHECK(!rpod_wifi_password_ok(RPOD_WIFI_SEC_PSK, NULL));
    CHECK(!rpod_wifi_password_ok(RPOD_WIFI_SEC_PSK, "1234567"));
    CHECK(rpod_wifi_password_ok(RPOD_WIFI_SEC_PSK, "12345678"));
    memset(s, 'a', 63);
    s[63] = '\0';
    CHECK(rpod_wifi_password_ok(RPOD_WIFI_SEC_PSK, s));
    /* 64 characters is the key itself, in hex. */
    memset(s, 'F', 64);
    s[64] = '\0';
    CHECK(rpod_wifi_password_ok(RPOD_WIFI_SEC_PSK, s));
    s[10] = 'g';
    CHECK(!rpod_wifi_password_ok(RPOD_WIFI_SEC_PSK, s));
    memset(s, 'a', 65);
    s[65] = '\0';
    CHECK(!rpod_wifi_password_ok(RPOD_WIFI_SEC_PSK, s));

    CHECK(!rpod_wifi_password_ok(RPOD_WIFI_SEC_SAE, ""));
    CHECK(rpod_wifi_password_ok(RPOD_WIFI_SEC_SAE, "x"));
    CHECK(rpod_wifi_password_ok(RPOD_WIFI_SEC_OPEN, NULL));
    CHECK(rpod_wifi_password_ok(RPOD_WIFI_SEC_OWE, NULL));
    CHECK(!rpod_wifi_password_ok(RPOD_WIFI_SEC_WEP, "12345678"));
    CHECK(!rpod_wifi_password_ok(RPOD_WIFI_SEC_ENTERPRISE, "12345678"));
}

static void test_bars(void)
{
    CHECK(rpod_wifi_bars(100) == 4);
    CHECK(rpod_wifi_bars(81) == 4);
    CHECK(rpod_wifi_bars(80) == 3);
    CHECK(rpod_wifi_bars(56) == 3);
    CHECK(rpod_wifi_bars(55) == 2);
    CHECK(rpod_wifi_bars(31) == 2);
    CHECK(rpod_wifi_bars(30) == 1);
    CHECK(rpod_wifi_bars(6) == 1);
    CHECK(rpod_wifi_bars(5) == 0);
    CHECK(rpod_wifi_bars(-1) == 0);
    CHECK(strcmp(rpod_wifi_bars_name(4), "Excellent") == 0);
    CHECK(strcmp(rpod_wifi_bars_name(1), "Weak") == 0);
    CHECK(strcmp(rpod_wifi_bars_name(0), "Weak") == 0);
}

static void name_of(const char *ssid, size_t len, size_t out_size, char *out)
{
    rpod_wifi_ssid_name((const uint8_t *)ssid, len, out, out_size);
}

static void test_ssid_name(void)
{
    char out[96];
    name_of("Home", 4, sizeof(out), out);
    CHECK(strcmp(out, "Home") == 0);
    name_of("Caf\xc3\xa9 \xe2\x98\x95", 9, sizeof(out), out);
    CHECK(strcmp(out, "Caf\xc3\xa9 \xe2\x98\x95") == 0);
    /* Not UTF-8 (Latin-1 é), control characters, a NUL. */
    name_of("Caf\xe9", 4, sizeof(out), out);
    CHECK(strcmp(out, "Caf?") == 0);
    name_of("a\nb\0c", 5, sizeof(out), out);
    CHECK(strcmp(out, "a?b?c") == 0);
    /* Overlong, a surrogate, past U+10FFFF, cut short. */
    name_of("\xc0\x80", 2, sizeof(out), out);
    CHECK(strcmp(out, "??") == 0);
    name_of("\xed\xa0\x80", 3, sizeof(out), out);
    CHECK(strcmp(out, "???") == 0);
    name_of("\xf4\x90\x80\x80", 4, sizeof(out), out);
    CHECK(strcmp(out, "????") == 0);
    name_of("ab\xe2\x98", 4, sizeof(out), out);
    CHECK(strcmp(out, "ab??") == 0);
    /* Never a split character: "é" doesn't fit after "Caf" in 5 bytes. */
    name_of("Caf\xc3\xa9", 5, 5, out);
    CHECK(strcmp(out, "Caf") == 0);
    name_of("Caf\xc3\xa9", 5, 6, out);
    CHECK(strcmp(out, "Caf\xc3\xa9") == 0);
    name_of("Home", 4, 1, out);
    CHECK(out[0] == '\0');
}

static void key_of(const char *ssid, size_t len, char out[64])
{
    rpod_wifi_ssid_key((const uint8_t *)ssid, len, out);
}

static void test_ssid_key(void)
{
    char a[64], b[64];
    key_of("Home", 4, a);
    CHECK(strcmp(a, "Home") == 0);
    key_of("", 0, a);
    CHECK(a[0] == '\0');
    /* Bytes that aren't UTF-8 stay as they are: the key is the SSID. */
    key_of("Caf\xe9", 4, a);
    CHECK(strcmp(a, "Caf\xe9") == 0);
    /* A NUL, or a '#' first: hex, behind a '#' no plain key starts with. */
    key_of("a\0b", 3, a);
    CHECK(strcmp(a, "#610062") == 0);
    key_of("#1", 2, a);
    CHECK(strcmp(a, "#2331") == 0);
    key_of("2331", 4, b);
    CHECK(strcmp(a, b) != 0);

    /* 32 bytes, the most an SSID has: all of it fits plain... */
    char ssid[33];
    memset(ssid, 'x', 32);
    key_of(ssid, 32, a);
    CHECK(strlen(a) == 32);
    /* ...and the first 31 bytes as hex: 63 characters. */
    ssid[0] = '\0';
    key_of(ssid, 32, a);
    CHECK(strlen(a) == 63 && a[0] == '#');
    ssid[31] = 'y';
    key_of(ssid, 32, b);
    CHECK(strcmp(a, b) == 0); /* alike to the last byte: the documented collision */
    ssid[30] = 'y';
    key_of(ssid, 32, b);
    CHECK(strcmp(a, b) != 0);
}

int main(void)
{
    test_sec_from_ap();
    test_sec_from_key_mgmt();
    test_passwords();
    test_bars();
    test_ssid_name();
    test_ssid_key();
    if (failures != 0) {
        fprintf(stderr, "test_wifi: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_wifi: ok\n");
    return 0;
}
