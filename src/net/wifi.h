/*
 * NetworkManager client for Settings > Wi-Fi (docs/PLAN.md §8.9): Wi-Fi on
 * and off, the networks in range, joining one (open, or with a WPA2/WPA3
 * password), connecting to and disconnecting from a saved one, and
 * forgetting it.
 *
 * Talks to NetworkManager over D-Bus (sd-bus, from libsystemd) on the LVGL
 * thread only, the way audio/bluetooth.h talks to BlueZ: every call is
 * asynchronous, and an lv_timer drains the connection, so a join that takes
 * 20 seconds never blocks the click wheel.
 *
 * The module mirrors NetworkManager's objects -- its Wi-Fi switch, the
 * first Wi-Fi device, the access points, the active connections, and the
 * saved Wi-Fi profiles (whose SSIDs take a GetSettings each) -- seeded by
 * ObjectManager.GetManagedObjects and kept current by its signals. From
 * that it derives one list of networks, by SSID: an access point's or a
 * saved profile's. It survives NetworkManager starting after rPod (as it
 * does at boot: it's ordered after rpod.service) or restarting.
 *
 * NetworkManager asks polkit about everything here, and rPod runs as a
 * service with no session: system/network/50-rpod-network.rules allows its
 * user. Profiles it saves are system-wide, with the password stored in
 * them, so they connect at boot with no one logged in.
 *
 * The device uses the system bus. The sim doesn't touch the desktop's own
 * Wi-Fi unless asked to (see rpod_wifi_init()): tools/fake-nm.py is a fake
 * NetworkManager on a private bus for it.
 */

#ifndef RPOD_WIFI_H
#define RPOD_WIFI_H

#include "lvgl.h"
#include "net/wifi_util.h"

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    RPOD_WIFI_UNAVAILABLE, /* no bus, or NetworkManager isn't running */
    RPOD_WIFI_NO_DEVICE,   /* NetworkManager is up but has no Wi-Fi device */
    RPOD_WIFI_OFF,
    RPOD_WIFI_ON,
} rpod_wifi_state_t;

typedef enum {
    RPOD_WIFI_LINK_NONE = 0,
    RPOD_WIFI_LINK_CONNECTING,
    RPOD_WIFI_LINK_CONNECTED,
    RPOD_WIFI_LINK_DISCONNECTING,
} rpod_wifi_link_t;

typedef struct {
    char key[64];     /* from the SSID (rpod_wifi_ssid_key()): the id to pass back in */
    char name[96];    /* the SSID, for display */
    int strength;     /* 0-100, its strongest access point's; -1: not in range */
    rpod_wifi_sec_t sec;
    bool saved;       /* NetworkManager has a profile for it */
    rpod_wifi_link_t link;
    char error[64];   /* why the last try to join it failed; "" if it didn't */
} rpod_wifi_network_t;

/* Connects to `bus` and starts the lv_timer that drives it. Call once,
 * after lv_init(). `bus`: NULL for the system bus, "" for none at all (the
 * state stays RPOD_WIFI_UNAVAILABLE), else a D-Bus address. Never fails:
 * with no bus it just retries every few seconds. */
void rpod_wifi_init(const char *bus);

rpod_wifi_state_t rpod_wifi_state(void);

/* A switch on or off is in flight. */
bool rpod_wifi_power_pending(void);

/* Why Wi-Fi can't be (or failed to be) switched, for display -- e.g.
 * "Blocked by rfkill". "" if nothing's wrong. */
const char *rpod_wifi_error(void);

/* A scan rPod asked for hasn't finished yet. */
bool rpod_wifi_scanning(void);

/* The networks: every one in range, and every saved one, in no particular
 * order. Pointers stay valid until the bus is next processed (the next
 * lv_timer tick) -- keep a network's key, not the pointer. rpod_wifi_find()
 * returns NULL for a key that isn't (or is no longer) there. */
size_t rpod_wifi_network_count(void);
const rpod_wifi_network_t *rpod_wifi_network_at(size_t i);
const rpod_wifi_network_t *rpod_wifi_find(const char *key);

/* The Wi-Fi interface's IPv4 address while connected, else "". */
void rpod_wifi_address(char *out, size_t out_size);

/* Calls cb(user) on the LVGL thread after anything visible changes, at most
 * once per timer tick, until `owner` is deleted -- or, for a NULL owner, for
 * the life of the process. Never called from inside one of the functions
 * below. */
void rpod_wifi_watch(lv_obj_t *owner, void (*cb)(void *user), void *user);

void rpod_wifi_set_enabled(bool on);

/* Scans now and every half a minute between a start and its stop (calls
 * nest), for a screen listing the networks in range. NetworkManager scans
 * by itself too, but rarely while connected. */
void rpod_wifi_scan_start(void);
void rpod_wifi_scan_stop(void);

/* Connects to `key`'s network: a saved one with its profile (`password`
 * NULL), anything else with a new profile made with `password` (NULL for an
 * open network). A new profile that fails to connect is deleted again -- a
 * wrong password isn't kept -- and one that connects replaces the network's
 * older profiles (a password changed on the router). Whatever the device
 * was joining is called off. */
void rpod_wifi_connect(const char *key, const char *password);

/* Disconnects the device, which then stays off Wi-Fi until a network is
 * picked (or the Pi restarts: every saved network connects by itself). */
void rpod_wifi_disconnect(void);

/* Deletes every saved profile for `key`'s network. */
void rpod_wifi_forget(const char *key);

#endif /* RPOD_WIFI_H */
