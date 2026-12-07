/*
 * Shared application bootstrap. The same screen graph runs on device and in
 * the desktop simulator; only the display and input backends differ, and
 * those are supplied by the active board (src/platform/board.h). Everything
 * else -- MPD client, ListenBrainz scrobbler, status bar, screen stack, the
 * event loop, the app-level button actions and sleep -- lives here so the two
 * entry points (src/main.c on device, tools/sim/sim_main.c) stay tiny.
 */

#ifndef RPOD_APP_H
#define RPOD_APP_H

#include "platform/board.h"

#include <stdbool.h>

/* Filesystem locations the app needs. Each entry point resolves these (with
 * its own environment-variable overrides and defaults -- sim state under
 * $HOME, device state under /run and /var/lib) and passes them in already
 * decided, so rpod_app_run() itself stays free of any sim-vs-device policy.
 * NULL fields fall back to a built-in default where one exists. */
typedef struct {
    const char *mpd_socket;           /* required */
    const char *listenbrainz_token;   /* NULL/"" -> scrobbling is an inert no-op */
    /* A token saved from the web UI, which wins over listenbrainz_token
     * (audio/listenbrainz.h); NULL -> not persisted */
    const char *listenbrainz_token_state;
    const char *listenbrainz_queue;   /* required */
    const char *scrobbler_state;      /* required */
    const char *volume_state;         /* per-device volumes; NULL -> not persisted */
    const char *backlight_state;      /* backlight timeout; NULL -> not persisted */
    const char *theme_state;          /* Settings > Theme; NULL -> not persisted */
    const char *alarm_state;          /* Extras > Clock > Alarm Clock; NULL -> not persisted */
    const char *scores_state;         /* the games' best scores; NULL -> not persisted */
    const char *lock_state;           /* Extras > Screen Lock; NULL -> not persisted */
    const char *wheel_state;          /* the wheel's tuning (input/wheel_tuning.h); NULL -> not persisted */
    /* Where the web UI's daemon reaches rPod's settings (ui/control.h);
     * NULL -> not at all */
    const char *control_sock;
    const char *vis_fifo;             /* NULL -> status bar's own RPOD_VIS_FIFO default */
    const char *cover_cache_dir;      /* decoded cover art; NULL -> kept in memory only */
    const char *video_dir;            /* Main Menu > Videos (video/video_library.h); required */
    const char *video_state;          /* the web UI's Video Sync trim; NULL -> not persisted */
    /* Claim BlueZ's default pairing agent (audio/bluetooth.h): the device,
     * where nothing else pairs -- not the sim, on the desktop's BlueZ. */
    bool bt_default_agent;
    /* Where Settings > Wi-Fi finds NetworkManager (net/wifi.h): NULL for the
     * system bus (the device), "" for nowhere, else a D-Bus address -- the
     * sim's is tools/fake-nm.py's, never the desktop's own Wi-Fi unless
     * asked. */
    const char *wifi_bus;
    /* The PiSugar's I2C bus (power/battery.h); NULL/"" -> no battery */
    const char *battery_i2c;
    /* Extras > Home Assistant's server address and token (ha/ha.h); NULL ->
     * not persisted */
    const char *ha_state;
    /* Settings > Auto-Off's timeout (ui/shutdown.h); NULL -> not persisted */
    const char *shutdown_state;
    /* Really power off -- Shut Down, Auto-Off, the battery running
     * out: the device. The sim only says it would -- it would be powering
     * off the desktop. */
    bool can_power_off;
} rpod_app_config_t;

/* Runs the app on `board` to completion (never returns under normal
 * operation -- it enters the LVGL event loop). Returns non-zero only on a
 * fatal startup failure (no display, or no MPD connection). Assumes LVGL is
 * NOT yet initialised -- it calls lv_init() itself so display/metrics/timers
 * are set up in the right order. */
int rpod_app_run(const rpod_board_t *board, const rpod_app_config_t *cfg);

#endif /* RPOD_APP_H */
