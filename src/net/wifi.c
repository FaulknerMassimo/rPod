#include "wifi.h"

#include <systemd/sd-bus.h>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define POLL_MS           50
#define RECONNECT_MS      5000
/* sd_bus_process() handles one message per call; a scan can bring dozens
 * of access points' PropertiesChanged at once. Cap the work per tick so
 * the wheel stays responsive, and pick the rest up next tick. */
#define MAX_MSGS_PER_TICK 128
/* While a screen lists the networks (rpod_wifi_scan_start()). */
#define SCAN_EVERY_MS     30000
/* A scan NetworkManager took but never reported finishing (LastScan). */
#define SCAN_TIMEOUT_MS   15000
/* Errors kept for display, one per network: the latest few. */
#define MAX_ERRORS        16
/* How long a join's active connection may be missing from the mirror
 * before the join counts as failed. */
#define JOIN_AC_WAIT_MS   3000

#define NM                  "org.freedesktop.NetworkManager"
#define NM_PATH             "/org/freedesktop/NetworkManager"
#define NM_IFACE            NM
#define DEVICE_IFACE        NM ".Device"
#define WIRELESS_IFACE      NM ".Device.Wireless"
#define AP_IFACE            NM ".AccessPoint"
#define ACTIVE_IFACE        NM ".Connection.Active"
#define SETTINGS_CONN_IFACE NM ".Settings.Connection"
#define PROPS_IFACE         "org.freedesktop.DBus.Properties"
#define OM_IFACE            "org.freedesktop.DBus.ObjectManager"
#define OM_PATH             "/org/freedesktop"

/* NetworkManager's object paths run ~50 bytes
 * ("/org/freedesktop/NetworkManager/ActiveConnection/11"). */
#define PATH_LEN 80

/* NMActiveConnectionState. */
enum {
    AC_UNKNOWN = 0,
    AC_ACTIVATING,
    AC_ACTIVATED,
    AC_DEACTIVATING,
    AC_DEACTIVATED,
};

/* NMDeviceState, the two that matter here. */
#define DEVICE_STATE_PREPARE 40
#define DEVICE_STATE_FAILED  120

/* NM80211Mode: an ad-hoc or mesh network isn't one to join. */
#define AP_MODE_ADHOC 1
#define AP_MODE_MESH  4

typedef struct {
    char path[PATH_LEN]; /* first: see table_find() */
    uint8_t ssid[32];
    uint8_t ssid_len;
    uint8_t strength;
    uint32_t flags, wpa, rsn;
    uint32_t mode;
} ap_t;

/* A saved connection profile. Only its settings say whether it's a Wi-Fi
 * one, and for which SSID: those take a GetSettings each. */
typedef struct {
    char path[PATH_LEN];
    bool known;  /* GetSettings has answered */
    bool wifi;   /* an infrastructure Wi-Fi profile with an SSID */
    uint8_t ssid[32];
    uint8_t ssid_len;
    rpod_wifi_sec_t sec;
} profile_t;

typedef struct {
    char path[PATH_LEN];
    char conn[PATH_LEN]; /* its profile */
    bool wifi;           /* Type is 802-11-wireless */
    uint32_t state;      /* AC_* */
    uint32_t reason;     /* NMActiveConnectionStateReason, from StateChanged */
} active_t;

typedef enum {
    JOIN_PENDING = 0,
    JOIN_OK,
    JOIN_FAILED,
} join_outcome_t;

/* A connect this process asked for, followed until it connects or fails. */
typedef struct {
    unsigned id;
    char key[64];
    char ac[PATH_LEN];      /* its active connection; "" until NM replies */
    char profile[PATH_LEN]; /* a profile made for it, deleted if it fails */
    bool replace;           /* made with a new password: on success, the
                             * network's other profiles go */
    bool quiet;             /* superseded or cancelled: fail without a word */
    join_outcome_t outcome;
    uint32_t reason;        /* the active connection's, when it failed */
    bool missing;           /* NM named its active connection, which isn't here */
    uint32_t missing_since;
} join_t;

typedef struct {
    char key[64];
    char text[64];
} net_error_t;

typedef struct {
    lv_obj_t *owner;
    void (*cb)(void *user);
    void *user;
} watcher_t;

/* Context for one async call's reply, freed by its slot's destroy callback. */
typedef struct {
    unsigned gen;       /* g.gen at send time: a reply from before a reset is stale */
    const char *what;   /* method name, for the log */
    char path[PATH_LEN];
    char key[64];       /* the network it was about, "" if none */
    unsigned join;      /* join_t.id, 0 if none */
    bool quiet;         /* don't log errors (scans NetworkManager turns down) */
} call_t;

static struct {
    sd_bus *bus;
    const char *address;   /* NULL: the system bus */
    uint32_t retry_at;
    bool warned_no_bus;
    unsigned gen;

    bool nm_up;
    bool enabled;          /* WirelessEnabled */
    bool hw_enabled;       /* WirelessHardwareEnabled: false is a hard rfkill block */
    bool power_pending;
    char power_error[64];

    /* The Wi-Fi device: the first NetworkManager has. */
    char dev[PATH_LEN];
    char ifname[IF_NAMESIZE];
    char (*dev_aps)[PATH_LEN]; /* its AccessPoints */
    size_t ndev_aps, dev_apcap;
    int64_t last_scan;
    uint32_t dev_fail_reason;  /* NMDeviceStateReason of its last failure */
    bool disconnect_pending;

    ap_t *aps;
    size_t naps, apcap;
    profile_t *profiles;
    size_t nprofiles, profilecap;
    active_t *actives;
    size_t nactives, activecap;
    join_t *joins;
    size_t njoins, joincap;
    unsigned next_join_id;

    net_error_t errors[MAX_ERRORS];
    size_t nerrors;

    unsigned scan_users;
    uint32_t next_scan_at;
    bool scanning;
    uint32_t scan_sent_at;

    rpod_wifi_network_t *nets; /* derived from all of the above */
    size_t nnets, netcap;

    bool dirty;
    watcher_t *watchers;
    size_t nwatch, watchcap;
} g;

static void mark_dirty(void)
{
    g.dirty = true;
}

static void copy_str(char *dst, size_t dst_size, const char *src)
{
    snprintf(dst, dst_size, "%s", src);
}

/* Copies at most dst_size - 1 bytes of src without splitting a UTF-8
 * sequence -- a half character would render as garbage. */
static void copy_utf8(char *dst, size_t dst_size, const char *src)
{
    size_t n = strlen(src);
    if (n >= dst_size) {
        n = dst_size - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* --- Tables ------------------------------------------------------------------
 *
 * The mirror's tables (aps, profiles, actives) all start with their
 * object's path, which these find them by. */

static bool grow(void **arr, size_t *cap, size_t need, size_t size)
{
    if (need <= *cap) {
        return true;
    }
    size_t c = *cap ? *cap * 2 : 8;
    while (c < need) {
        c *= 2;
    }
    void *p = realloc(*arr, c * size);
    if (p == NULL) {
        return false;
    }
    *arr = p;
    *cap = c;
    return true;
}

static void *table_find(void *arr, size_t n, size_t size, const char *path)
{
    for (size_t i = 0; i < n; i++) {
        char *e = (char *)arr + i * size;
        if (strcmp(e, path) == 0) {
            return e;
        }
    }
    return NULL;
}

static void *table_add(void **arr, size_t *n, size_t *cap, size_t size, const char *path)
{
    if (strlen(path) >= PATH_LEN || !grow(arr, cap, *n + 1, size)) {
        return NULL;
    }
    char *e = (char *)*arr + (*n)++ * size;
    memset(e, 0, size);
    memcpy(e, path, strlen(path) + 1);
    return e;
}

static bool table_remove(void *arr, size_t *n, size_t size, const char *path)
{
    char *e = table_find(arr, *n, size, path);
    if (e == NULL) {
        return false;
    }
    size_t i = (size_t)(e - (char *)arr) / size;
    memmove(e, e + size, (*n - i - 1) * size);
    (*n)--;
    return true;
}

static ap_t *find_ap(const char *path)
{
    return table_find(g.aps, g.naps, sizeof(ap_t), path);
}

static profile_t *find_profile(const char *path)
{
    return table_find(g.profiles, g.nprofiles, sizeof(profile_t), path);
}

static active_t *find_active(const char *path)
{
    return table_find(g.actives, g.nactives, sizeof(active_t), path);
}

static join_t *find_join(unsigned id)
{
    for (size_t i = 0; i < g.njoins; i++) {
        if (g.joins[i].id == id) {
            return &g.joins[i];
        }
    }
    return NULL;
}

static void remove_join(join_t *j)
{
    size_t i = (size_t)(j - g.joins);
    memmove(&g.joins[i], &g.joins[i + 1], (g.njoins - i - 1) * sizeof(*j));
    g.njoins--;
    mark_dirty();
}

static bool dev_has_ap(const char *path)
{
    for (size_t i = 0; i < g.ndev_aps; i++) {
        if (strcmp(g.dev_aps[i], path) == 0) {
            return true;
        }
    }
    return false;
}

/* The network key of a profile, "" if it isn't a Wi-Fi one (yet). */
static void profile_key(const profile_t *p, char key[64])
{
    if (!p->known || !p->wifi) {
        key[0] = '\0';
        return;
    }
    rpod_wifi_ssid_key(p->ssid, p->ssid_len, key);
}

/* --- Errors ------------------------------------------------------------------- */

static net_error_t *find_error(const char *key)
{
    for (size_t i = 0; i < g.nerrors; i++) {
        if (strcmp(g.errors[i].key, key) == 0) {
            return &g.errors[i];
        }
    }
    return NULL;
}

static void clear_error(const char *key)
{
    net_error_t *e = find_error(key);
    if (e != NULL) {
        size_t i = (size_t)(e - g.errors);
        memmove(&g.errors[i], &g.errors[i + 1], (g.nerrors - i - 1) * sizeof(*e));
        g.nerrors--;
        mark_dirty();
    }
}

static void set_error(const char *key, const char *text)
{
    clear_error(key);
    if (g.nerrors == MAX_ERRORS) {
        memmove(&g.errors[0], &g.errors[1], (MAX_ERRORS - 1) * sizeof(g.errors[0]));
        g.nerrors--;
    }
    net_error_t *e = &g.errors[g.nerrors++];
    copy_str(e->key, sizeof(e->key), key);
    copy_str(e->text, sizeof(e->text), text);
    mark_dirty();
}

/* Turns a NetworkManager error reply into something that fits a list row:
 * the common ones in plain English, anything else as NetworkManager says
 * it. */
static void describe_error(const sd_bus_error *e, char *out, size_t out_size)
{
    static const struct {
        const char *needle;
        const char *text;
    } known[] = {
        { "PermissionDenied",       "Not allowed (polkit rule missing?)" },
        { "Not authorized",         "Not allowed (polkit rule missing?)" },
        { "SSID not found",         "Not in range" },
        { "not available because",  "Not in range" },
        { "No suitable device",     "Not in range" },
        { "rfkill",                 "Blocked by rfkill" },
        { "NoReply",                "Timed out" },
        { "Timeout",                "Timed out" },
    };
    const char *name = e->name != NULL ? e->name : "";
    const char *msg = e->message != NULL ? e->message : "";
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (strstr(msg, known[i].needle) != NULL || strstr(name, known[i].needle) != NULL) {
            copy_str(out, out_size, known[i].text);
            return;
        }
    }
    copy_utf8(out, out_size, msg[0] != '\0' ? msg : name);
}

/* Why a connect failed, from the device's NMDeviceStateReason -- the more
 * telling one -- or else the active connection's. NULL: it didn't fail, it
 * was called off. */
static const char *failure_text(uint32_t dev_reason, uint32_t ac_reason)
{
    switch (dev_reason) {
    case 7:  /* NO_SECRETS: the password was refused, and there's no agent to
              * ask for another */
        return "Wrong password";
    case 11: /* SUPPLICANT_TIMEOUT */
        return "No answer - out of range?";
    case 53: /* SSID_NOT_FOUND */
        return "Not in range";
    case 5:  /* IP_CONFIG_UNAVAILABLE */
    case 15: /* DHCP_START_FAILED */
    case 16: /* DHCP_ERROR */
    case 17: /* DHCP_FAILED */
        return "Got no address (DHCP)";
    default:
        break;
    }
    switch (ac_reason) {
    case 2:  /* USER_DISCONNECTED */
    case 11: /* CONNECTION_REMOVED */
        return NULL;
    case 9:  /* NO_SECRETS */
        return "Wrong password";
    case 5:  /* IP_CONFIG_INVALID */
        return "Got no address (DHCP)";
    case 6:  /* CONNECT_TIMEOUT */
        return "Timed out";
    default:
        return "Couldn't connect";
    }
}

/* --- Property parsing --------------------------------------------------------
 *
 * A prop_fn is handed one a{sv} entry, positioned inside its variant. It
 * reads the value and returns > 0 if it wants the key, or returns 0 without
 * reading anything and the caller skips it. */

typedef int (*prop_fn)(void *obj, const char *key, const char *sig, sd_bus_message *m);

static int parse_props(sd_bus_message *m, prop_fn fn, void *obj)
{
    int r = sd_bus_message_enter_container(m, 'a', "{sv}");
    if (r < 0) {
        return r;
    }
    while ((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
        const char *key, *sig;
        if ((r = sd_bus_message_read_basic(m, 's', &key)) < 0 ||
            (r = sd_bus_message_peek_type(m, NULL, &sig)) < 0 ||
            (r = sd_bus_message_enter_container(m, 'v', sig)) < 0) {
            return r;
        }
        r = fn(obj, key, sig, m);
        if (r == 0) {
            r = sd_bus_message_skip(m, sig);
        }
        if (r < 0 ||
            (r = sd_bus_message_exit_container(m)) < 0 ||  /* variant */
            (r = sd_bus_message_exit_container(m)) < 0) {  /* dict entry */
            return r;
        }
    }
    if (r < 0) {
        return r;
    }
    return sd_bus_message_exit_container(m);
}

static int read_u32(uint32_t *field, sd_bus_message *m)
{
    uint32_t v;
    int r = sd_bus_message_read_basic(m, 'u', &v);
    if (r < 0) {
        return r;
    }
    if (*field != v) {
        *field = v;
        mark_dirty();
    }
    return 1;
}

static int read_bool(bool *field, sd_bus_message *m)
{
    int b;
    int r = sd_bus_message_read_basic(m, 'b', &b);
    if (r < 0) {
        return r;
    }
    if (*field != (b != 0)) {
        *field = b != 0;
        mark_dirty();
    }
    return 1;
}

static int read_ssid(uint8_t ssid[32], uint8_t *len, sd_bus_message *m)
{
    const void *p;
    size_t n;
    int r = sd_bus_message_read_array(m, 'y', &p, &n);
    if (r < 0) {
        return r;
    }
    if (n > 32) {
        n = 32;
    }
    if (n != *len || (n > 0 && memcmp(ssid, p, n) != 0)) {
        if (n > 0) {
            memcpy(ssid, p, n);
        }
        *len = (uint8_t)n;
        mark_dirty();
    }
    return 1;
}

static int nm_prop(void *obj, const char *key, const char *sig, sd_bus_message *m)
{
    (void)obj;
    if (strcmp(sig, "b") != 0) {
        return 0;
    }
    if (strcmp(key, "WirelessEnabled") == 0) {
        bool was = g.enabled;
        int r = read_bool(&g.enabled, m);
        if (g.enabled && !was) {
            g.next_scan_at = lv_tick_get(); /* a screen listing them wants them */
        }
        return r;
    }
    if (strcmp(key, "WirelessHardwareEnabled") == 0) {
        return read_bool(&g.hw_enabled, m);
    }
    return 0;
}

/* What one object's (or one PropertiesChanged's) Device and Device.Wireless
 * properties say, applied once it's known to be the Wi-Fi device. */
typedef struct {
    bool wireless;           /* has Device.Wireless at all */
    bool has_ifname;
    char ifname[IF_NAMESIZE];
    bool has_aps;
    char (*aps)[PATH_LEN];
    size_t naps, apcap;
    bool has_last_scan;
    int64_t last_scan;
} dev_update_t;

static int device_prop(void *obj, const char *key, const char *sig, sd_bus_message *m)
{
    dev_update_t *u = obj;
    if (strcmp(sig, "s") == 0 && strcmp(key, "Interface") == 0) {
        const char *s;
        int r = sd_bus_message_read_basic(m, 's', &s);
        if (r < 0) {
            return r;
        }
        copy_str(u->ifname, sizeof(u->ifname), s);
        u->has_ifname = true;
        return 1;
    }
    return 0;
}

static int wireless_prop(void *obj, const char *key, const char *sig, sd_bus_message *m)
{
    dev_update_t *u = obj;
    int r;
    if (strcmp(sig, "ao") == 0 && strcmp(key, "AccessPoints") == 0) {
        if ((r = sd_bus_message_enter_container(m, 'a', "o")) < 0) {
            return r;
        }
        const char *path;
        u->naps = 0;
        while ((r = sd_bus_message_read_basic(m, 'o', &path)) > 0) {
            if (strlen(path) < PATH_LEN && grow((void **)&u->aps, &u->apcap, u->naps + 1, PATH_LEN)) {
                copy_str(u->aps[u->naps++], PATH_LEN, path);
            }
        }
        if (r < 0 || (r = sd_bus_message_exit_container(m)) < 0) {
            return r;
        }
        u->has_aps = true;
        return 1;
    }
    if (strcmp(sig, "x") == 0 && strcmp(key, "LastScan") == 0) {
        if ((r = sd_bus_message_read_basic(m, 'x', &u->last_scan)) < 0) {
            return r;
        }
        u->has_last_scan = true;
        return 1;
    }
    return 0;
}

static void apply_dev_update(dev_update_t *u)
{
    if (u->has_ifname && strcmp(u->ifname, g.ifname) != 0) {
        copy_str(g.ifname, sizeof(g.ifname), u->ifname);
        mark_dirty();
    }
    if (u->has_aps) {
        /* Swap the lists: u frees the old one. */
        char (*old)[PATH_LEN] = g.dev_aps;
        size_t oldcap = g.dev_apcap;
        g.dev_aps = u->aps;
        g.ndev_aps = u->naps;
        g.dev_apcap = u->apcap;
        u->aps = old;
        u->apcap = oldcap;
        mark_dirty();
    }
    if (u->has_last_scan && u->last_scan != g.last_scan) {
        g.last_scan = u->last_scan;
        if (g.scanning) {
            g.scanning = false;
            mark_dirty();
        }
    }
}

static int ap_prop(void *obj, const char *key, const char *sig, sd_bus_message *m)
{
    ap_t *ap = obj;
    if (strcmp(sig, "ay") == 0 && strcmp(key, "Ssid") == 0) {
        return read_ssid(ap->ssid, &ap->ssid_len, m);
    }
    if (strcmp(sig, "y") == 0 && strcmp(key, "Strength") == 0) {
        uint8_t v;
        int r = sd_bus_message_read_basic(m, 'y', &v);
        if (r < 0) {
            return r;
        }
        if (v != ap->strength) {
            ap->strength = v;
            mark_dirty();
        }
        return 1;
    }
    if (strcmp(sig, "u") == 0) {
        if (strcmp(key, "Flags") == 0) {
            return read_u32(&ap->flags, m);
        }
        if (strcmp(key, "WpaFlags") == 0) {
            return read_u32(&ap->wpa, m);
        }
        if (strcmp(key, "RsnFlags") == 0) {
            return read_u32(&ap->rsn, m);
        }
        if (strcmp(key, "Mode") == 0) {
            return read_u32(&ap->mode, m);
        }
    }
    return 0;
}

static void note_active(const active_t *ac);

static int active_prop(void *obj, const char *key, const char *sig, sd_bus_message *m)
{
    active_t *ac = obj;
    int r;
    if (strcmp(sig, "o") == 0 && strcmp(key, "Connection") == 0) {
        const char *path;
        if ((r = sd_bus_message_read_basic(m, 'o', &path)) < 0) {
            return r;
        }
        if (strcmp(path, ac->conn) != 0) {
            copy_str(ac->conn, sizeof(ac->conn), path);
            mark_dirty();
        }
        return 1;
    }
    if (strcmp(sig, "s") == 0 && strcmp(key, "Type") == 0) {
        const char *type;
        if ((r = sd_bus_message_read_basic(m, 's', &type)) < 0) {
            return r;
        }
        ac->wifi = strcmp(type, "802-11-wireless") == 0;
        return 1;
    }
    if (strcmp(sig, "u") == 0 && strcmp(key, "State") == 0) {
        return read_u32(&ac->state, m);
    }
    return 0;
}

/* --- Saved profiles' settings ----------------------------------------------------- */

typedef struct {
    const char *group;
    char type[32];
    char mode[32];
    bool has_security;
    char key_mgmt[32];
    uint8_t ssid[32];
    uint8_t ssid_len;
} settings_t;

static int settings_prop(void *obj, const char *key, const char *sig, sd_bus_message *m)
{
    settings_t *s = obj;
    const char *str;
    int r;
    if (strcmp(s->group, "802-11-wireless") == 0 && strcmp(key, "ssid") == 0 && strcmp(sig, "ay") == 0) {
        return read_ssid(s->ssid, &s->ssid_len, m);
    }
    if (strcmp(sig, "s") != 0) {
        return 0;
    }
    char *field = NULL;
    size_t size = 0;
    if (strcmp(s->group, "connection") == 0 && strcmp(key, "type") == 0) {
        field = s->type, size = sizeof(s->type);
    } else if (strcmp(s->group, "802-11-wireless") == 0 && strcmp(key, "mode") == 0) {
        field = s->mode, size = sizeof(s->mode);
    } else if (strcmp(s->group, "802-11-wireless-security") == 0 && strcmp(key, "key-mgmt") == 0) {
        field = s->key_mgmt, size = sizeof(s->key_mgmt);
    } else {
        return 0;
    }
    if ((r = sd_bus_message_read_basic(m, 's', &str)) < 0) {
        return r;
    }
    copy_str(field, size, str);
    return 1;
}

/* GetSettings' a{sa{sv}}. */
static int parse_settings(sd_bus_message *m, profile_t *p)
{
    settings_t s = { 0 };
    int r = sd_bus_message_enter_container(m, 'a', "{sa{sv}}");
    if (r < 0) {
        return r;
    }
    while ((r = sd_bus_message_enter_container(m, 'e', "sa{sv}")) > 0) {
        if ((r = sd_bus_message_read_basic(m, 's', &s.group)) < 0 ||
            (r = parse_props(m, settings_prop, &s)) < 0 ||
            (r = sd_bus_message_exit_container(m)) < 0) {
            return r;
        }
        if (strcmp(s.group, "802-11-wireless-security") == 0) {
            s.has_security = true;
        }
    }
    if (r < 0 || (r = sd_bus_message_exit_container(m)) < 0) {
        return r;
    }
    p->known = true;
    /* Not a hotspot ("ap") or ad-hoc profile rPod's Wi-Fi might be. */
    p->wifi = strcmp(s.type, "802-11-wireless") == 0 && s.ssid_len > 0 &&
              (s.mode[0] == '\0' || strcmp(s.mode, "infrastructure") == 0);
    memcpy(p->ssid, s.ssid, sizeof(p->ssid));
    p->ssid_len = s.ssid_len;
    p->sec = rpod_wifi_sec_from_key_mgmt(s.has_security ? s.key_mgmt : NULL);
    mark_dirty();
    return 0;
}

/* --- Calls ------------------------------------------------------------------- */

static sd_bus_message *new_call(const char *path, const char *iface, const char *method)
{
    sd_bus_message *m = NULL;
    if (g.bus == NULL || sd_bus_message_new_method_call(g.bus, &m, NM, path, iface, method) < 0) {
        return NULL;
    }
    /* Never D-Bus-activate NetworkManager from here: it starts after rPod
     * at boot (docs/PLAN.md §3), and NameOwnerChanged picks it up then. */
    sd_bus_message_set_auto_start(m, 0);
    return m;
}

/* Sends `m` (consuming it) with `cb` as the reply handler; `proto`, if not
 * NULL, fills in the call's context. */
static bool send_call(sd_bus_message *m, sd_bus_message_handler_t cb, const char *what,
                      const call_t *proto, uint64_t timeout_usec)
{
    if (m == NULL) {
        return false;
    }
    call_t *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        sd_bus_message_unref(m);
        return false;
    }
    if (proto != NULL) {
        *c = *proto;
    }
    c->gen = g.gen;
    c->what = what;
    sd_bus_slot *slot = NULL;
    int r = sd_bus_call_async(g.bus, &slot, m, cb, c, timeout_usec);
    sd_bus_message_unref(m);
    if (r < 0) {
        fprintf(stderr, "rpod: wifi: %s: %s\n", what, strerror(-r));
        free(c);
        return false;
    }
    /* Floating: the bus owns the slot, which frees `c` once the reply (or
     * the bus) is gone. */
    sd_bus_slot_set_destroy_callback(slot, free);
    sd_bus_slot_set_floating(slot, 1);
    sd_bus_slot_unref(slot);
    return true;
}

/* Returns the reply's error, logging it, or NULL on success. */
static const sd_bus_error *reply_error(sd_bus_message *reply, const call_t *c)
{
    if (!sd_bus_message_is_method_error(reply, NULL)) {
        return NULL;
    }
    const sd_bus_error *e = sd_bus_message_get_error(reply);
    if (!c->quiet) {
        fprintf(stderr, "rpod: wifi: %s%s%s: %s (%s)\n", c->what, c->path[0] != '\0' ? " " : "",
                c->path, e->message != NULL ? e->message : "", e->name != NULL ? e->name : "");
    }
    return e;
}

static int on_reply_log(sd_bus_message *reply, void *userdata, sd_bus_error *ret_error)
{
    (void)ret_error;
    reply_error(reply, userdata);
    return 0;
}

static void delete_profile(const char *path)
{
    call_t c = { 0 };
    copy_str(c.path, sizeof(c.path), path);
    /* The profile leaves the mirror when NetworkManager says
     * InterfacesRemoved. */
    send_call(new_call(path, SETTINGS_CONN_IFACE, "Delete"), on_reply_log, "Delete", &c, 0);
}

static int on_settings(sd_bus_message *reply, void *userdata, sd_bus_error *ret_error)
{
    (void)ret_error;
    call_t *c = userdata;
    if (reply_error(reply, c) != NULL || c->gen != g.gen) {
        return 0;
    }
    profile_t *p = find_profile(c->path);
    if (p != NULL && parse_settings(reply, p) < 0) {
        fprintf(stderr, "rpod: wifi: GetSettings %s: bad reply\n", c->path);
    }
    return 0;
}

static void fetch_settings(const char *path)
{
    call_t c = { 0 };
    copy_str(c.path, sizeof(c.path), path);
    send_call(new_call(path, SETTINGS_CONN_IFACE, "GetSettings"), on_settings, "GetSettings", &c, 0);
}

/* --- Joins -------------------------------------------------------------------- */

/* An active connection's state changed: settles any join waiting on it. */
static void note_active(const active_t *ac)
{
    for (size_t i = 0; i < g.njoins; i++) {
        join_t *j = &g.joins[i];
        if (strcmp(j->ac, ac->path) != 0) {
            continue;
        }
        if (j->outcome == JOIN_PENDING && ac->state == AC_ACTIVATED) {
            j->outcome = JOIN_OK;
        } else if (j->outcome == JOIN_PENDING && ac->state == AC_DEACTIVATED) {
            j->outcome = JOIN_FAILED;
        }
        /* StateChanged brings the reason, maybe after PropertiesChanged
         * brought the state. */
        if (j->outcome == JOIN_FAILED && ac->reason != 0) {
            j->reason = ac->reason;
        }
    }
}

/* An active connection went away: a join still waiting on it failed. */
static void note_active_gone(const char *path)
{
    for (size_t i = 0; i < g.njoins; i++) {
        join_t *j = &g.joins[i];
        if (j->outcome == JOIN_PENDING && strcmp(j->ac, path) == 0) {
            j->outcome = JOIN_FAILED;
        }
    }
}

/* Acts on the joins that have an outcome. Run once per tick, after the bus
 * is drained, because the device's StateChanged (with the telling reason)
 * and the active connection's can come in either order. */
static void settle_joins(void)
{
    uint32_t now = lv_tick_get();
    for (size_t i = 0; i < g.njoins;) {
        join_t *j = &g.joins[i];
        if (j->outcome == JOIN_PENDING && j->ac[0] != '\0') {
            /* NetworkManager exports an active connection before replying
             * with its path, so this is a safety net: one that never shows
             * (or came and went unseen) doesn't leave the row connecting. */
            if (find_active(j->ac) != NULL) {
                j->missing = false;
            } else if (!j->missing) {
                j->missing = true;
                j->missing_since = now;
            } else if (now - j->missing_since > JOIN_AC_WAIT_MS) {
                j->outcome = JOIN_FAILED;
            }
        }
        if (j->outcome == JOIN_PENDING) {
            i++;
            continue;
        }
        if (j->outcome == JOIN_OK) {
            clear_error(j->key);
            if (j->replace) {
                /* Joined with a new password: the profiles holding the old
                 * one would only fail again. */
                for (size_t k = 0; k < g.nprofiles; k++) {
                    char key[64];
                    profile_key(&g.profiles[k], key);
                    if (strcmp(key, j->key) == 0 && strcmp(g.profiles[k].path, j->profile) != 0) {
                        delete_profile(g.profiles[k].path);
                    }
                }
            }
        } else {
            const char *text = j->quiet ? NULL : failure_text(g.dev_fail_reason, j->reason);
            if (text != NULL) {
                fprintf(stderr, "rpod: wifi: joining %s failed: %s (device reason %u, %u)\n",
                        j->key, text, g.dev_fail_reason, j->reason);
                set_error(j->key, text);
            }
            /* A new profile that never connected (most often, a wrong
             * password) isn't worth keeping. */
            if (j->profile[0] != '\0') {
                delete_profile(j->profile);
            }
        }
        remove_join(j);
    }
}

/* Every join in flight now ends without a word: another connect, or a
 * disconnect, called it off. */
static void quiet_joins(void)
{
    for (size_t i = 0; i < g.njoins; i++) {
        g.joins[i].quiet = true;
    }
}

/* --- Mirror ------------------------------------------------------------------- */

static void reset_mirror(void)
{
    g.gen++;
    g.enabled = g.hw_enabled = g.power_pending = false;
    g.power_error[0] = '\0';
    g.dev[0] = '\0';
    g.ifname[0] = '\0';
    g.ndev_aps = 0;
    g.last_scan = 0;
    g.dev_fail_reason = 0;
    g.disconnect_pending = false;
    g.naps = g.nprofiles = g.nactives = g.njoins = 0;
    g.nerrors = 0;
    g.scanning = false;
    mark_dirty();
}

/* Reads one object's a{sa{sv}} (interface -> properties), keeping the
 * interfaces this module follows and skipping the rest. */
static int parse_object(sd_bus_message *m, const char *path)
{
    dev_update_t du = { 0 };
    int r = sd_bus_message_enter_container(m, 'a', "{sa{sv}}");
    if (r < 0) {
        return r;
    }
    while ((r = sd_bus_message_enter_container(m, 'e', "sa{sv}")) > 0) {
        const char *iface;
        if ((r = sd_bus_message_read_basic(m, 's', &iface)) < 0) {
            break;
        }
        void *obj;
        if (strcmp(iface, NM_IFACE) == 0 && strcmp(path, NM_PATH) == 0) {
            r = parse_props(m, nm_prop, NULL);
        } else if (strcmp(iface, DEVICE_IFACE) == 0) {
            r = parse_props(m, device_prop, &du);
        } else if (strcmp(iface, WIRELESS_IFACE) == 0) {
            du.wireless = true;
            r = parse_props(m, wireless_prop, &du);
        } else if (strcmp(iface, AP_IFACE) == 0 &&
                   ((obj = find_ap(path)) != NULL ||
                    (obj = table_add((void **)&g.aps, &g.naps, &g.apcap, sizeof(ap_t), path)) != NULL)) {
            r = parse_props(m, ap_prop, obj);
        } else if (strcmp(iface, ACTIVE_IFACE) == 0 &&
                   ((obj = find_active(path)) != NULL ||
                    (obj = table_add((void **)&g.actives, &g.nactives, &g.activecap, sizeof(active_t),
                                     path)) != NULL)) {
            r = parse_props(m, active_prop, obj);
            note_active(obj);
            mark_dirty();
        } else if (strcmp(iface, SETTINGS_CONN_IFACE) == 0) {
            if (find_profile(path) == NULL &&
                table_add((void **)&g.profiles, &g.nprofiles, &g.profilecap, sizeof(profile_t), path) != NULL) {
                fetch_settings(path);
            }
            r = sd_bus_message_skip(m, "a{sv}");
        } else {
            r = sd_bus_message_skip(m, "a{sv}");
        }
        if (r < 0 || (r = sd_bus_message_exit_container(m)) < 0) {
            break;
        }
    }
    if (r >= 0) {
        r = sd_bus_message_exit_container(m);
    }
    /* The first Wi-Fi device found is the one. */
    if (r >= 0 && du.wireless && (g.dev[0] == '\0' || strcmp(g.dev, path) == 0) && strlen(path) < PATH_LEN) {
        if (g.dev[0] == '\0') {
            copy_str(g.dev, sizeof(g.dev), path);
            mark_dirty();
        }
        apply_dev_update(&du);
    }
    free(du.aps);
    return r;
}

/* GetManagedObjects' a{oa{sa{sv}}}. */
static int parse_objects(sd_bus_message *m)
{
    int r = sd_bus_message_enter_container(m, 'a', "{oa{sa{sv}}}");
    if (r < 0) {
        return r;
    }
    while ((r = sd_bus_message_enter_container(m, 'e', "oa{sa{sv}}")) > 0) {
        const char *path;
        if ((r = sd_bus_message_read_basic(m, 'o', &path)) < 0 ||
            (r = parse_object(m, path)) < 0 ||
            (r = sd_bus_message_exit_container(m)) < 0) {
            return r;
        }
    }
    if (r < 0) {
        return r;
    }
    return sd_bus_message_exit_container(m);
}

static int on_objects(sd_bus_message *reply, void *userdata, sd_bus_error *ret_error)
{
    (void)ret_error;
    call_t *c = userdata;
    if (c->gen != g.gen) {
        return 0;
    }
    reset_mirror();
    if (sd_bus_message_is_method_error(reply, NULL)) {
        /* Usually ServiceUnknown: NetworkManager isn't running (yet -- it
         * starts after rPod). The screen says so. */
        g.nm_up = false;
        return 0;
    }
    g.nm_up = true;
    int r = parse_objects(reply);
    if (r < 0) {
        fprintf(stderr, "rpod: wifi: GetManagedObjects: bad reply: %s\n", strerror(-r));
    }
    g.next_scan_at = lv_tick_get();
    return 0;
}

/* Rebuilds the mirror from scratch. The current one stays up (and keeps
 * taking signals) until the reply replaces it. */
static void fetch_objects(void)
{
    g.gen++;
    send_call(new_call(OM_PATH, OM_IFACE, "GetManagedObjects"), on_objects, "GetManagedObjects",
              NULL, 0);
}

/* --- Signals ----------------------------------------------------------------- */

static int on_name_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
    (void)userdata;
    (void)ret_error;
    const char *name, *old_owner, *new_owner;
    if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0 || strcmp(name, NM) != 0) {
        return 0;
    }
    if (new_owner[0] == '\0') {
        reset_mirror();
        g.nm_up = false;
    } else {
        fetch_objects();
    }
    return 0;
}

static int on_interfaces_added(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
    (void)userdata;
    (void)ret_error;
    const char *path;
    if (g.nm_up && sd_bus_message_read_basic(m, 'o', &path) >= 0) {
        parse_object(m, path);
    }
    return 0;
}

static int on_interfaces_removed(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
    (void)userdata;
    (void)ret_error;
    const char *path, *iface;
    if (sd_bus_message_read_basic(m, 'o', &path) < 0 ||
        sd_bus_message_enter_container(m, 'a', "s") < 0) {
        return 0;
    }
    while (sd_bus_message_read_basic(m, 's', &iface) > 0) {
        if (strcmp(iface, AP_IFACE) == 0) {
            if (table_remove(g.aps, &g.naps, sizeof(ap_t), path)) {
                mark_dirty();
            }
        } else if (strcmp(iface, ACTIVE_IFACE) == 0) {
            note_active_gone(path);
            if (table_remove(g.actives, &g.nactives, sizeof(active_t), path)) {
                mark_dirty();
            }
        } else if (strcmp(iface, SETTINGS_CONN_IFACE) == 0) {
            if (table_remove(g.profiles, &g.nprofiles, sizeof(profile_t), path)) {
                mark_dirty();
            }
        } else if (strcmp(iface, WIRELESS_IFACE) == 0 && strcmp(path, g.dev) == 0) {
            /* Unplugged: fall back to whichever Wi-Fi device is left. */
            reset_mirror();
            fetch_objects();
            return 0;
        }
    }
    return 0;
}

static int on_properties_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
    (void)userdata;
    (void)ret_error;
    const char *path = sd_bus_message_get_path(m);
    const char *iface;
    if (path == NULL || !g.nm_up || sd_bus_message_read_basic(m, 's', &iface) < 0) {
        return 0;
    }
    if (strcmp(iface, NM_IFACE) == 0 && strcmp(path, NM_PATH) == 0) {
        parse_props(m, nm_prop, NULL);
    } else if ((strcmp(iface, DEVICE_IFACE) == 0 || strcmp(iface, WIRELESS_IFACE) == 0) &&
               strcmp(path, g.dev) == 0) {
        dev_update_t du = { 0 };
        if (parse_props(m, strcmp(iface, DEVICE_IFACE) == 0 ? device_prop : wireless_prop, &du) >= 0) {
            apply_dev_update(&du);
        }
        free(du.aps);
    } else if (strcmp(iface, AP_IFACE) == 0) {
        ap_t *ap = find_ap(path);
        if (ap != NULL) {
            parse_props(m, ap_prop, ap);
        }
    } else if (strcmp(iface, ACTIVE_IFACE) == 0) {
        active_t *ac = find_active(path);
        if (ac != NULL && parse_props(m, active_prop, ac) >= 0) {
            note_active(ac);
        }
    }
    return 0;
}

/* Connection.Active.StateChanged (u state, u reason): the reason is only
 * here, not in the properties. */
static int on_active_state(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
    (void)userdata;
    (void)ret_error;
    const char *path = sd_bus_message_get_path(m);
    uint32_t state, reason;
    active_t *ac;
    if (path == NULL || (ac = find_active(path)) == NULL ||
        sd_bus_message_read(m, "uu", &state, &reason) < 0) {
        return 0;
    }
    if (ac->state != state) {
        ac->state = state;
        mark_dirty();
    }
    ac->reason = reason;
    note_active(ac);
    return 0;
}

/* Device.StateChanged (u new, u old, u reason): why it failed, which says
 * more than the active connection's reason (a wrong password, say). */
static int on_device_state(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
    (void)userdata;
    (void)ret_error;
    const char *path = sd_bus_message_get_path(m);
    uint32_t state, old, reason;
    if (path == NULL || strcmp(path, g.dev) != 0 ||
        sd_bus_message_read(m, "uuu", &state, &old, &reason) < 0) {
        return 0;
    }
    if (state == DEVICE_STATE_FAILED) {
        g.dev_fail_reason = reason;
    } else if (state == DEVICE_STATE_PREPARE) {
        g.dev_fail_reason = 0; /* a new try */
    }
    return 0;
}

/* Settings.Connection.Updated: a profile's settings changed (its SSID,
 * even). */
static int on_profile_updated(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
    (void)userdata;
    (void)ret_error;
    const char *path = sd_bus_message_get_path(m);
    if (path != NULL && find_profile(path) != NULL) {
        fetch_settings(path);
    }
    return 0;
}

/* --- Bus lifetime ------------------------------------------------------------ */

static void close_bus(void)
{
    if (g.bus != NULL) {
        /* No flush: the connection is broken or never came up, and the UI
         * thread mustn't wait on it. Frees every pending call's slot (and so
         * its call_t) unanswered. */
        g.bus = sd_bus_close_unref(g.bus);
    }
    reset_mirror();
    g.nm_up = false;
    g.retry_at = lv_tick_get() + RECONNECT_MS;
}

static bool add_match(const char *rule, sd_bus_message_handler_t cb)
{
    /* Async, so a slow bus daemon can't stall the UI. With no install
     * callback, a failed AddMatch closes the connection -- which the poll
     * loop then notices and retries. */
    int r = sd_bus_add_match_async(g.bus, NULL, rule, cb, NULL, NULL);
    if (r < 0) {
        fprintf(stderr, "rpod: wifi: AddMatch: %s\n", strerror(-r));
    }
    return r >= 0;
}

static int bus_connect(sd_bus **out)
{
    if (g.address == NULL) {
        return sd_bus_open_system(out);
    }
    sd_bus *b = NULL;
    int r = sd_bus_new(&b);
    if (r >= 0) {
        r = sd_bus_set_address(b, g.address);
    }
    if (r >= 0) {
        r = sd_bus_set_bus_client(b, 1);
    }
    if (r >= 0) {
        r = sd_bus_start(b);
    }
    if (r < 0) {
        sd_bus_unref(b);
        return r;
    }
    *out = b;
    return 0;
}

static void open_bus(void)
{
    int r = bus_connect(&g.bus);
    if (r < 0) {
        if (!g.warned_no_bus) {
            fprintf(stderr, "rpod: wifi: no %s bus (%s); will keep retrying\n",
                    g.address == NULL ? "system" : "D-Bus", strerror(-r));
            g.warned_no_bus = true;
        }
        g.bus = NULL;
        close_bus();
        return;
    }
    g.warned_no_bus = false;
    /* Matches go in before the snapshot request: the bus daemon handles
     * them in order, so no change can fall between the two. */
    if (!add_match("type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',"
                   "interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='" NM "'",
                   on_name_owner_changed) ||
        !add_match("type='signal',sender='" NM "',interface='" OM_IFACE "',member='InterfacesAdded'",
                   on_interfaces_added) ||
        !add_match("type='signal',sender='" NM "',interface='" OM_IFACE "',member='InterfacesRemoved'",
                   on_interfaces_removed) ||
        !add_match("type='signal',sender='" NM "',interface='" PROPS_IFACE "',"
                   "member='PropertiesChanged',path_namespace='" NM_PATH "'",
                   on_properties_changed) ||
        !add_match("type='signal',sender='" NM "',interface='" ACTIVE_IFACE "',member='StateChanged'",
                   on_active_state) ||
        !add_match("type='signal',sender='" NM "',interface='" DEVICE_IFACE "',member='StateChanged'",
                   on_device_state) ||
        !add_match("type='signal',sender='" NM "',interface='" SETTINGS_CONN_IFACE "',member='Updated'",
                   on_profile_updated)) {
        close_bus();
        return;
    }
    fetch_objects();
}

/* --- The networks -------------------------------------------------------------- */

static rpod_wifi_network_t *net_get(const uint8_t *ssid, size_t len)
{
    char key[64];
    rpod_wifi_ssid_key(ssid, len, key);
    if (key[0] == '\0') {
        return NULL;
    }
    for (size_t i = 0; i < g.nnets; i++) {
        if (strcmp(g.nets[i].key, key) == 0) {
            return &g.nets[i];
        }
    }
    if (!grow((void **)&g.nets, &g.netcap, g.nnets + 1, sizeof(*g.nets))) {
        return NULL;
    }
    rpod_wifi_network_t *n = &g.nets[g.nnets++];
    memset(n, 0, sizeof(*n));
    memcpy(n->key, key, sizeof(key));
    rpod_wifi_ssid_name(ssid, len, n->name, sizeof(n->name));
    n->strength = -1;
    return n;
}

static rpod_wifi_network_t *net_find(const char *key)
{
    for (size_t i = 0; i < g.nnets; i++) {
        if (strcmp(g.nets[i].key, key) == 0) {
            return &g.nets[i];
        }
    }
    return NULL;
}

static void set_link(rpod_wifi_network_t *n, rpod_wifi_link_t link)
{
    /* Connected wins over the transitions; any of them over none. */
    if (n != NULL && (n->link == RPOD_WIFI_LINK_NONE || link == RPOD_WIFI_LINK_CONNECTED)) {
        n->link = link;
    }
}

/* A profile a join made and hasn't proved yet: it isn't saved until it
 * connects (it's deleted if it doesn't). */
static bool joining_with(const char *profile)
{
    for (size_t i = 0; i < g.njoins; i++) {
        if (g.joins[i].outcome != JOIN_OK && strcmp(g.joins[i].profile, profile) == 0) {
            return true;
        }
    }
    return false;
}

/* Derives the networks from the mirror: every SSID in range (its strongest
 * access point's signal and security) and every saved one. */
static void rebuild_networks(void)
{
    g.nnets = 0;
    if (rpod_wifi_state() != RPOD_WIFI_ON) {
        return;
    }
    for (size_t i = 0; i < g.naps; i++) {
        const ap_t *ap = &g.aps[i];
        if (ap->ssid_len == 0 || ap->mode == AP_MODE_ADHOC || ap->mode == AP_MODE_MESH ||
            !dev_has_ap(ap->path)) {
            continue; /* hidden, not one to join, or another device's */
        }
        rpod_wifi_network_t *n = net_get(ap->ssid, ap->ssid_len);
        if (n != NULL && ap->strength > n->strength) {
            n->strength = ap->strength;
            n->sec = rpod_wifi_sec_from_ap(ap->flags, ap->wpa, ap->rsn);
        }
    }
    for (size_t i = 0; i < g.nprofiles; i++) {
        const profile_t *p = &g.profiles[i];
        if (!p->known || !p->wifi || joining_with(p->path)) {
            continue;
        }
        rpod_wifi_network_t *n = net_get(p->ssid, p->ssid_len);
        if (n != NULL) {
            if (n->strength < 0) {
                n->sec = p->sec;
            }
            n->saved = true;
        }
    }
    for (size_t i = 0; i < g.nactives; i++) {
        const active_t *ac = &g.actives[i];
        const profile_t *p = find_profile(ac->conn);
        char key[64];
        if (!ac->wifi || p == NULL) {
            continue;
        }
        profile_key(p, key);
        rpod_wifi_network_t *n = key[0] != '\0' ? net_find(key) : NULL;
        if (n == NULL) {
            continue;
        }
        switch (ac->state) {
        case AC_ACTIVATING:   set_link(n, RPOD_WIFI_LINK_CONNECTING); break;
        case AC_ACTIVATED:
            set_link(n, g.disconnect_pending ? RPOD_WIFI_LINK_DISCONNECTING : RPOD_WIFI_LINK_CONNECTED);
            break;
        case AC_DEACTIVATING: set_link(n, RPOD_WIFI_LINK_DISCONNECTING); break;
        default: break;
        }
    }
    for (size_t i = 0; i < g.njoins; i++) {
        rpod_wifi_network_t *n = net_find(g.joins[i].key);
        if (n != NULL && g.joins[i].outcome == JOIN_PENDING && !g.joins[i].quiet) {
            n->link = RPOD_WIFI_LINK_CONNECTING; /* ours: say so from the start */
        }
    }
    for (size_t i = 0; i < g.nerrors; i++) {
        rpod_wifi_network_t *n = net_find(g.errors[i].key);
        if (n != NULL && n->link != RPOD_WIFI_LINK_CONNECTED) {
            copy_str(n->error, sizeof(n->error), g.errors[i].text);
        }
    }
}

/* --- Driving it ------------------------------------------------------------------ */

static void request_scan(void);

static void notify_watchers(void)
{
    g.dirty = false;
    rebuild_networks();
    /* Re-read the count each pass: a callback is free to add a watcher. */
    for (size_t i = 0; i < g.nwatch; i++) {
        g.watchers[i].cb(g.watchers[i].user);
    }
}

static void poll_cb(lv_timer_t *t)
{
    (void)t;
    uint32_t now = lv_tick_get();
    if (g.bus == NULL) {
        if ((int32_t)(now - g.retry_at) >= 0) {
            open_bus();
        }
    } else {
        for (int i = 0; i < MAX_MSGS_PER_TICK; i++) {
            int r = sd_bus_process(g.bus, NULL);
            if (r == 0) {
                break;
            }
            if (r < 0) {
                fprintf(stderr, "rpod: wifi: lost the bus (%s); reconnecting\n", strerror(-r));
                close_bus();
                break;
            }
        }
    }
    settle_joins();
    if (g.scan_users > 0 && (int32_t)(now - g.next_scan_at) >= 0) {
        g.next_scan_at = now + SCAN_EVERY_MS;
        request_scan();
    }
    if (g.scanning && now - g.scan_sent_at > SCAN_TIMEOUT_MS) {
        g.scanning = false;
        mark_dirty();
    }
    if (g.dirty) {
        notify_watchers();
    }
}

void rpod_wifi_init(const char *bus)
{
    static bool started;
    if (started) {
        return;
    }
    started = true;
    if (bus != NULL && bus[0] == '\0') {
        fprintf(stderr, "rpod: wifi: no bus given; Settings > Wi-Fi stays unavailable\n");
        return;
    }
    g.address = bus != NULL ? strdup(bus) : NULL;
    if (bus != NULL && g.address == NULL) {
        return;
    }
    open_bus();
    lv_timer_create(poll_cb, POLL_MS, NULL);
}

/* --- Queries ----------------------------------------------------------------- */

rpod_wifi_state_t rpod_wifi_state(void)
{
    if (g.bus == NULL || !g.nm_up) {
        return RPOD_WIFI_UNAVAILABLE;
    }
    if (g.dev[0] == '\0') {
        return RPOD_WIFI_NO_DEVICE;
    }
    return g.enabled && g.hw_enabled ? RPOD_WIFI_ON : RPOD_WIFI_OFF;
}

bool rpod_wifi_power_pending(void)
{
    return g.power_pending;
}

const char *rpod_wifi_error(void)
{
    if (g.power_error[0] != '\0') {
        return g.power_error;
    }
    return g.nm_up && !g.hw_enabled ? "Blocked by rfkill" : "";
}

bool rpod_wifi_scanning(void)
{
    return g.scanning;
}

size_t rpod_wifi_network_count(void)
{
    return g.nnets;
}

const rpod_wifi_network_t *rpod_wifi_network_at(size_t i)
{
    return i < g.nnets ? &g.nets[i] : NULL;
}

const rpod_wifi_network_t *rpod_wifi_find(const char *key)
{
    return key != NULL ? net_find(key) : NULL;
}

void rpod_wifi_address(char *out, size_t out_size)
{
    if (out_size == 0) {
        return;
    }
    out[0] = '\0';
    bool connected = false;
    for (size_t i = 0; i < g.nnets; i++) {
        connected = connected || g.nets[i].link == RPOD_WIFI_LINK_CONNECTED;
    }
    struct ifaddrs *ifs;
    if (!connected || g.ifname[0] == '\0' || getifaddrs(&ifs) != 0) {
        return;
    }
    for (struct ifaddrs *ifa = ifs; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr != NULL && ifa->ifa_addr->sa_family == AF_INET &&
            strcmp(ifa->ifa_name, g.ifname) == 0) {
            const struct sockaddr_in *sin = (const struct sockaddr_in *)(const void *)ifa->ifa_addr;
            inet_ntop(AF_INET, &sin->sin_addr, out, (socklen_t)out_size);
            break;
        }
    }
    freeifaddrs(ifs);
}

static void watch_owner_deleted_cb(lv_event_t *e)
{
    lv_obj_t *owner = lv_event_get_current_target(e);
    size_t out = 0;
    for (size_t i = 0; i < g.nwatch; i++) {
        if (g.watchers[i].owner != owner) {
            g.watchers[out++] = g.watchers[i];
        }
    }
    g.nwatch = out;
}

void rpod_wifi_watch(lv_obj_t *owner, void (*cb)(void *user), void *user)
{
    if (!grow((void **)&g.watchers, &g.watchcap, g.nwatch + 1, sizeof(*g.watchers))) {
        return;
    }
    g.watchers[g.nwatch++] = (watcher_t){ .owner = owner, .cb = cb, .user = user };
    if (owner != NULL) {
        lv_obj_add_event_cb(owner, watch_owner_deleted_cb, LV_EVENT_DELETE, NULL);
    }
}

/* --- Actions ----------------------------------------------------------------- */

static int on_set_enabled(sd_bus_message *reply, void *userdata, sd_bus_error *ret_error)
{
    (void)ret_error;
    call_t *c = userdata;
    const sd_bus_error *e = reply_error(reply, c);
    if (c->gen != g.gen) {
        return 0;
    }
    g.power_pending = false;
    if (e != NULL) {
        describe_error(e, g.power_error, sizeof(g.power_error));
    }
    mark_dirty();
    return 0;
}

void rpod_wifi_set_enabled(bool on)
{
    if (!g.nm_up || g.power_pending) {
        return;
    }
    sd_bus_message *m = new_call(NM_PATH, PROPS_IFACE, "Set");
    if (m != NULL && sd_bus_message_append(m, "ssv", NM_IFACE, "WirelessEnabled", "b", (int)on) < 0) {
        sd_bus_message_unref(m);
        m = NULL;
    }
    if (send_call(m, on_set_enabled, "Set WirelessEnabled", NULL, 0)) {
        g.power_pending = true;
        g.power_error[0] = '\0';
        mark_dirty();
    }
}

static int on_scan(sd_bus_message *reply, void *userdata, sd_bus_error *ret_error)
{
    (void)ret_error;
    call_t *c = userdata;
    /* Turned down (one's running, or one just ran): NetworkManager's own
     * results come in anyway. */
    if (reply_error(reply, c) != NULL && c->gen == g.gen && g.scanning) {
        g.scanning = false;
        mark_dirty();
    }
    return 0;
}

static void request_scan(void)
{
    if (rpod_wifi_state() != RPOD_WIFI_ON) {
        return;
    }
    sd_bus_message *m = new_call(g.dev, WIRELESS_IFACE, "RequestScan");
    if (m != NULL && sd_bus_message_append(m, "a{sv}", 0) < 0) {
        sd_bus_message_unref(m);
        m = NULL;
    }
    call_t c = { .quiet = true };
    if (send_call(m, on_scan, "RequestScan", &c, 0)) {
        g.scanning = true;
        g.scan_sent_at = lv_tick_get();
        mark_dirty();
    }
}

void rpod_wifi_scan_start(void)
{
    if (g.scan_users++ == 0) {
        g.next_scan_at = lv_tick_get();
    }
}

void rpod_wifi_scan_stop(void)
{
    if (g.scan_users > 0) {
        g.scan_users--;
    }
}

static int on_activate(sd_bus_message *reply, void *userdata, sd_bus_error *ret_error)
{
    (void)ret_error;
    call_t *c = userdata;
    const sd_bus_error *e = reply_error(reply, c);
    join_t *j;
    if (c->gen != g.gen || (j = find_join(c->join)) == NULL) {
        return 0;
    }
    if (e != NULL) {
        char text[64];
        describe_error(e, text, sizeof(text));
        if (!j->quiet) {
            set_error(j->key, text);
        }
        remove_join(j);
        return 0;
    }
    /* ActivateConnection: (o active); AddAndActivateConnection:
     * (o profile, o active). */
    const char *profile = NULL, *active = NULL;
    int r = strcmp(c->what, "ActivateConnection") == 0
                ? sd_bus_message_read(reply, "o", &active)
                : sd_bus_message_read(reply, "oo", &profile, &active);
    if (r < 0) {
        j->outcome = JOIN_FAILED;
        return 0;
    }
    if (profile != NULL) {
        copy_str(j->profile, sizeof(j->profile), profile);
    }
    copy_str(j->ac, sizeof(j->ac), active);
    /* Its object came before this reply (NetworkManager exports it first),
     * so it may have moved on already. */
    const active_t *ac = find_active(active);
    if (ac != NULL) {
        note_active(ac);
    }
    return 0;
}

/* Appends one settings group, a{sv} of string values plus (for the
 * wireless group) the SSID. */
static int append_group(sd_bus_message *m, const char *group, const char *const *kv,
                        const uint8_t *ssid, size_t ssid_len)
{
    int r;
    if ((r = sd_bus_message_open_container(m, 'e', "sa{sv}")) < 0 ||
        (r = sd_bus_message_append_basic(m, 's', group)) < 0 ||
        (r = sd_bus_message_open_container(m, 'a', "{sv}")) < 0) {
        return r;
    }
    for (; kv[0] != NULL; kv += 2) {
        if ((r = sd_bus_message_append(m, "{sv}", kv[0], "s", kv[1])) < 0) {
            return r;
        }
    }
    if (ssid != NULL) {
        if ((r = sd_bus_message_open_container(m, 'e', "sv")) < 0 ||
            (r = sd_bus_message_append_basic(m, 's', "ssid")) < 0 ||
            (r = sd_bus_message_open_container(m, 'v', "ay")) < 0 ||
            (r = sd_bus_message_append_array(m, 'y', ssid, ssid_len)) < 0 ||
            (r = sd_bus_message_close_container(m)) < 0 ||
            (r = sd_bus_message_close_container(m)) < 0) {
            return r;
        }
    }
    if ((r = sd_bus_message_close_container(m)) < 0) {
        return r;
    }
    return sd_bus_message_close_container(m);
}

/* AddAndActivateConnection's message for a new profile: system-wide (no
 * connection.permissions), the password stored in it (psk-flags 0), so it
 * connects at boot with nobody logged in. */
static sd_bus_message *new_profile_call(const uint8_t *ssid, size_t ssid_len, const char *name,
                                        rpod_wifi_sec_t sec, const char *password)
{
    sd_bus_message *m = new_call(NM_PATH, NM_IFACE, "AddAndActivateConnection");
    if (m == NULL) {
        return NULL;
    }
    const char *conn[] = { "id", name, "type", "802-11-wireless", NULL };
    const char *wireless[] = { "mode", "infrastructure", NULL };
    const char *key_mgmt = rpod_wifi_sec_key_mgmt(sec);
    const char *security[] = { "key-mgmt", key_mgmt, "psk", password, NULL };
    if (!rpod_wifi_sec_needs_password(sec)) {
        security[2] = NULL;
    }
    int r;
    if ((r = sd_bus_message_open_container(m, 'a', "{sa{sv}}")) < 0 ||
        (r = append_group(m, "connection", conn, NULL, 0)) < 0 ||
        (r = append_group(m, "802-11-wireless", wireless, ssid, ssid_len)) < 0 ||
        (key_mgmt != NULL && (r = append_group(m, "802-11-wireless-security", security, NULL, 0)) < 0) ||
        (r = sd_bus_message_close_container(m)) < 0 ||
        /* Any of the SSID's access points: NetworkManager picks. */
        (r = sd_bus_message_append(m, "oo", g.dev, "/")) < 0) {
        sd_bus_message_unref(m);
        return NULL;
    }
    return m;
}

void rpod_wifi_connect(const char *key, const char *password)
{
    const rpod_wifi_network_t *n = rpod_wifi_find(key);
    if (n == NULL || rpod_wifi_state() != RPOD_WIFI_ON) {
        return;
    }
    for (size_t i = 0; i < g.njoins; i++) {
        if (strcmp(g.joins[i].key, key) == 0 && g.joins[i].outcome == JOIN_PENDING && !g.joins[i].quiet) {
            return; /* on its way already */
        }
    }

    /* A saved network with no new password: its own profile. */
    const profile_t *saved = NULL;
    for (size_t i = 0; i < g.nprofiles && password == NULL; i++) {
        char pkey[64];
        profile_key(&g.profiles[i], pkey);
        if (strcmp(pkey, key) == 0) {
            saved = &g.profiles[i];
            break;
        }
    }
    if (saved == NULL &&
        (!rpod_wifi_sec_joinable(n->sec) || !rpod_wifi_password_ok(n->sec, password))) {
        return;
    }

    join_t j = { .id = ++g.next_join_id };
    copy_str(j.key, sizeof(j.key), key);
    call_t c = { .join = j.id };
    copy_str(c.key, sizeof(c.key), key);
    sd_bus_message *m;
    const char *what;
    if (saved != NULL) {
        m = new_call(NM_PATH, NM_IFACE, "ActivateConnection");
        if (m != NULL && sd_bus_message_append(m, "ooo", saved->path, g.dev, "/") < 0) {
            sd_bus_message_unref(m);
            m = NULL;
        }
        what = "ActivateConnection";
    } else {
        /* The SSID's bytes, from any of its access points or profiles. */
        const uint8_t *ssid = NULL;
        size_t ssid_len = 0;
        for (size_t i = 0; i < g.naps && ssid == NULL; i++) {
            char akey[64];
            rpod_wifi_ssid_key(g.aps[i].ssid, g.aps[i].ssid_len, akey);
            if (strcmp(akey, key) == 0) {
                ssid = g.aps[i].ssid, ssid_len = g.aps[i].ssid_len;
            }
        }
        for (size_t i = 0; i < g.nprofiles && ssid == NULL; i++) {
            char pkey[64];
            profile_key(&g.profiles[i], pkey);
            if (strcmp(pkey, key) == 0) {
                ssid = g.profiles[i].ssid, ssid_len = g.profiles[i].ssid_len;
            }
        }
        if (ssid == NULL) {
            return;
        }
        m = new_profile_call(ssid, ssid_len, n->name, n->sec, password);
        what = "AddAndActivateConnection";
        j.replace = n->saved;
    }
    if (m == NULL || !grow((void **)&g.joins, &g.joincap, g.njoins + 1, sizeof(*g.joins))) {
        sd_bus_message_unref(m);
        return;
    }
    if (!send_call(m, on_activate, what, &c, 0)) {
        return;
    }
    /* The device takes one network at a time: whatever it was joining is
     * called off, and that's no failure to report. */
    quiet_joins();
    g.joins[g.njoins++] = j;
    g.dev_fail_reason = 0;
    clear_error(key);
    mark_dirty();
}

static int on_disconnect(sd_bus_message *reply, void *userdata, sd_bus_error *ret_error)
{
    (void)ret_error;
    call_t *c = userdata;
    const sd_bus_error *e = reply_error(reply, c);
    if (c->gen != g.gen) {
        return 0;
    }
    g.disconnect_pending = false;
    if (e != NULL && c->key[0] != '\0') {
        char text[64];
        describe_error(e, text, sizeof(text));
        set_error(c->key, text);
    }
    mark_dirty();
    return 0;
}

void rpod_wifi_disconnect(void)
{
    if (rpod_wifi_state() != RPOD_WIFI_ON || g.disconnect_pending) {
        return;
    }
    call_t c = { 0 };
    for (size_t i = 0; i < g.nnets; i++) {
        if (g.nets[i].link == RPOD_WIFI_LINK_CONNECTED) {
            copy_str(c.key, sizeof(c.key), g.nets[i].key);
        }
    }
    /* Device.Disconnect, not DeactivateConnection: it also keeps the device
     * from connecting again by itself until something's picked. */
    if (send_call(new_call(g.dev, DEVICE_IFACE, "Disconnect"), on_disconnect, "Disconnect", &c, 0)) {
        quiet_joins();
        g.disconnect_pending = true;
        mark_dirty();
    }
}

void rpod_wifi_forget(const char *key)
{
    for (size_t i = 0; i < g.nprofiles; i++) {
        char pkey[64];
        profile_key(&g.profiles[i], pkey);
        if (strcmp(pkey, key) == 0) {
            delete_profile(g.profiles[i].path);
        }
    }
    clear_error(key);
}
