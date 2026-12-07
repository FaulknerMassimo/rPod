/*
 * Settings > Wi-Fi (docs/PLAN.md §8.9), on top of net/wifi.h:
 *
 *   Wi-Fi                 On/Off
 *   Networks              every network in range, A-Z, the connected one
 *                         first: an open one joins on select; one with a
 *                         password asks for it (a keyboard); a saved one
 *                         opens its page -- Connect or Disconnect, Forget
 *                         This Network, and Enter Password after a wrong one
 *   Not in Range          saved networks that aren't around, to forget
 *
 * Every screen rebuilds from the NetworkManager mirror whenever it changes,
 * keeping the wheel's highlight on the same row. The list scans every half
 * a minute while it's open.
 */

#ifndef RPOD_WIFI_SCREENS_H
#define RPOD_WIFI_SCREENS_H

#include "screen_stack.h"

/* build_fn for rpod_screen_stack_push(); takes no ctx (pass NULL, NULL). */
void rpod_wifi_screen_build(rpod_screen_stack_t *stack, lv_obj_t *screen, void *ctx);

#endif /* RPOD_WIFI_SCREENS_H */
