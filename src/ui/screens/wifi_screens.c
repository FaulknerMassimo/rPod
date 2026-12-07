#include "wifi_screens.h"

#include "live_list.h"
#include "net/wifi.h"
#include "ui/metrics.h"
#include "ui/theme.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* The list screens are live lists (live_list.h) rebuilt from the
 * NetworkManager mirror whenever it changes. Rows are keyed by network key
 * (net/wifi_util.h), or by a fixed tag starting with '#' and a letter that
 * isn't a hex digit -- which no network key can be. */

/* --- Shared pieces ------------------------------------------------------------ */

static rpod_live_list_t *wifi_list_create(rpod_screen_stack_t *stack, lv_obj_t *screen,
                                          rpod_live_fill_fn fill, void *ctx, void (*ctx_free)(void *))
{
    rpod_live_list_t *ll = rpod_live_list_create(stack, screen, fill, ctx, ctx_free);
    if (ll != NULL) {
        rpod_wifi_watch(screen, rpod_live_list_changed, ll);
    }
    return ll;
}

/* Shows why there's nothing to list and returns true, unless Wi-Fi is on. */
static bool show_unless_on(rpod_live_list_t *ll)
{
    switch (rpod_wifi_state()) {
    case RPOD_WIFI_UNAVAILABLE: rpod_live_list_message(ll, "Wi-Fi", "The network service isn't running."); return true;
    case RPOD_WIFI_NO_DEVICE:   rpod_live_list_message(ll, "Wi-Fi", "No Wi-Fi adapter found."); return true;
    case RPOD_WIFI_OFF:         rpod_live_list_message(ll, "Wi-Fi", "Wi-Fi is off."); return true;
    case RPOD_WIFI_ON:          break;
    }
    return false;
}

static const char *link_text(const rpod_wifi_network_t *n)
{
    switch (n->link) {
    case RPOD_WIFI_LINK_CONNECTING:    return "Connecting...";
    case RPOD_WIFI_LINK_CONNECTED:     return "Connected";
    case RPOD_WIFI_LINK_DISCONNECTING: return "Disconnecting...";
    case RPOD_WIFI_LINK_NONE:          break;
    }
    return NULL;
}

/* Copies src, cut to fit without splitting a UTF-8 character. */
static void copy_text(char *dst, size_t dst_size, const char *src)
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

static bool in_range(const rpod_wifi_network_t *n)
{
    return n->strength >= 0;
}

/* The row's right side: what's happening, else how strong it is. */
static const char *accessory_text(const rpod_wifi_network_t *n)
{
    const char *link = link_text(n);
    if (link != NULL) {
        return link;
    }
    return in_range(n) ? rpod_wifi_bars_name(rpod_wifi_bars(n->strength)) : "";
}

/* The row's second line: the last failure, else what kind it is. */
static void subtitle_text(const rpod_wifi_network_t *n, char *out, size_t out_size)
{
    if (n->error[0] != '\0') {
        snprintf(out, out_size, "%s", n->error);
    } else if (n->link == RPOD_WIFI_LINK_CONNECTED) {
        rpod_wifi_address(out, out_size);
    } else if (n->saved) {
        snprintf(out, out_size, "Saved");
    } else if (!rpod_wifi_sec_joinable(n->sec)) {
        snprintf(out, out_size, "%s - not supported", rpod_wifi_sec_name(n->sec));
    } else {
        snprintf(out, out_size, "%s", rpod_wifi_sec_name(n->sec));
    }
}

/* --- Password screen ---------------------------------------------------------- */

static void push_password_screen(rpod_screen_stack_t *stack, const rpod_wifi_network_t *n);

/* --- Network screen: Connect/Disconnect, Enter Password, Forget ---------------- */

typedef struct {
    char key[64];
    bool asked_password; /* Enter Password was on it last time */
} network_ctx_t;

static const rpod_wifi_network_t *page_network(rpod_live_list_t *ll)
{
    const network_ctx_t *ctx = rpod_live_list_ctx(ll);
    return rpod_wifi_find(ctx->key);
}

static void on_toggle(rpod_screen_stack_t *stack, void *item_ctx)
{
    rpod_live_row_t *ref = item_ctx;
    const rpod_wifi_network_t *n = page_network(ref->ll);
    if (n == NULL) {
        return;
    }
    if (n->link == RPOD_WIFI_LINK_CONNECTED || n->link == RPOD_WIFI_LINK_CONNECTING) {
        rpod_wifi_disconnect();
    } else if (!n->saved && rpod_wifi_sec_needs_password(n->sec)) {
        push_password_screen(stack, n); /* its new profile was dropped: ask again */
    } else {
        rpod_wifi_connect(n->key, NULL);
    }
}

static void on_password(rpod_screen_stack_t *stack, void *item_ctx)
{
    rpod_live_row_t *ref = item_ctx;
    const rpod_wifi_network_t *n = page_network(ref->ll);
    if (n != NULL) {
        push_password_screen(stack, n);
    }
}

static void on_forget(rpod_screen_stack_t *stack, void *item_ctx)
{
    rpod_live_row_t *ref = item_ctx;
    const network_ctx_t *ctx = rpod_live_list_ctx(ref->ll);
    rpod_wifi_forget(ctx->key);
    /* Pop deletes this screen and with it `ref` -- nothing after this. */
    rpod_screen_stack_pop(stack);
}

static void fill_network(rpod_live_list_t *ll)
{
    if (show_unless_on(ll)) {
        return;
    }
    network_ctx_t *ctx = rpod_live_list_ctx(ll);
    const rpod_wifi_network_t *n = rpod_wifi_find(ctx->key);
    if (n == NULL) {
        rpod_live_list_message(ll, "Wi-Fi", "This network is no longer around.");
        return;
    }

    const char *status = n->error[0] != '\0' ? n->error
                         : link_text(n) != NULL ? link_text(n)
                         : in_range(n) ? "Not connected" : "Not in range";
    rpod_live_list_header(ll, n->name, status);

    char note[160], addr[48] = "";
    int len = 0;
    if (in_range(n)) {
        len += snprintf(note + len, sizeof(note) - (size_t)len, "Signal: %s\n",
                        rpod_wifi_bars_name(rpod_wifi_bars(n->strength)));
    }
    len += snprintf(note + len, sizeof(note) - (size_t)len, "Security: %s", rpod_wifi_sec_name(n->sec));
    if (n->link == RPOD_WIFI_LINK_CONNECTED) {
        rpod_wifi_address(addr, sizeof(addr));
    }
    if (addr[0] != '\0') {
        snprintf(note + len, sizeof(note) - (size_t)len, "\nIP Address: %s", addr);
    }
    rpod_live_list_header(ll, NULL, note);

    rpod_list_item_t *it;
    if (n->saved || rpod_wifi_sec_joinable(n->sec) || n->link != RPOD_WIFI_LINK_NONE) {
        it = rpod_live_list_add(ll, "#toggle", on_toggle);
        if (it != NULL) {
            bool on = n->link == RPOD_WIFI_LINK_CONNECTED || n->link == RPOD_WIFI_LINK_CONNECTING;
            snprintf(it->text, sizeof(it->text), "%s", on ? "Disconnect" : "Connect");
            snprintf(it->accessory, sizeof(it->accessory), "%s",
                     n->link == RPOD_WIFI_LINK_CONNECTED ? "" : link_text(n) != NULL ? link_text(n) : "");
        }
    }
    /* A saved password that failed (changed on the router, say): a new one
     * replaces it once it works. When the row goes (the new one's
     * connecting), the highlight goes back to the top -- not onto Forget,
     * which takes its place. */
    bool ask = n->saved && rpod_wifi_sec_needs_password(n->sec) && n->error[0] != '\0';
    if (ctx->asked_password && !ask) {
        rpod_live_list_reset_focus(ll);
    }
    ctx->asked_password = ask;
    if (ask) {
        it = rpod_live_list_add(ll, "#password", on_password);
        if (it != NULL) {
            snprintf(it->text, sizeof(it->text), "Enter Password");
            it->chevron = true;
        }
    }
    if (n->saved) {
        it = rpod_live_list_add(ll, "#forget", on_forget);
        if (it != NULL) {
            snprintf(it->text, sizeof(it->text), "Forget This Network");
        }
    }
}

static void build_network_screen(rpod_screen_stack_t *stack, lv_obj_t *screen, void *ctx)
{
    network_ctx_t *page = calloc(1, sizeof(*page));
    if (page != NULL) {
        snprintf(page->key, sizeof(page->key), "%s", (const char *)ctx);
        wifi_list_create(stack, screen, fill_network, page, free);
    }
}

static void push_network_screen(rpod_screen_stack_t *stack, const rpod_wifi_network_t *n)
{
    char *ctx = strdup(n->key);
    if (ctx != NULL) {
        rpod_screen_stack_push(stack, build_network_screen, ctx, free);
    }
}

/* --- Main Wi-Fi screen -------------------------------------------------------- */

static void on_power(rpod_screen_stack_t *stack, void *item_ctx)
{
    (void)stack;
    (void)item_ctx;
    rpod_wifi_set_enabled(rpod_wifi_state() != RPOD_WIFI_ON);
}

static void on_network(rpod_screen_stack_t *stack, void *item_ctx)
{
    rpod_live_row_t *ref = item_ctx;
    const rpod_wifi_network_t *n = rpod_wifi_find(ref->key);
    if (n == NULL) {
        return;
    }
    if (n->saved || n->link != RPOD_WIFI_LINK_NONE) {
        push_network_screen(stack, n);
    } else if (rpod_wifi_sec_needs_password(n->sec)) {
        push_password_screen(stack, n);
    } else if (rpod_wifi_sec_joinable(n->sec)) {
        rpod_wifi_connect(n->key, NULL); /* open: the row shows how it goes */
    }
}

/* Connected (or on the way) first, then saved, then the rest; A-Z within
 * each -- not by signal, which would shuffle the rows under the wheel at
 * every scan. */
static int rank(const rpod_wifi_network_t *n)
{
    if (n->link != RPOD_WIFI_LINK_NONE) {
        return 0;
    }
    return n->saved ? 1 : 2;
}

static int network_cmp(const void *a, const void *b)
{
    const rpod_wifi_network_t *x = *(const rpod_wifi_network_t *const *)a;
    const rpod_wifi_network_t *y = *(const rpod_wifi_network_t *const *)b;
    if (rank(x) != rank(y)) {
        return rank(x) - rank(y);
    }
    int c = strcasecmp(x->name, y->name);
    return c != 0 ? c : strcmp(x->key, y->key);
}

/* The networks passing `keep`, sorted for display. Pointers are into the
 * mirror, so only good for the rest of this fill. Caller frees the array. */
static const rpod_wifi_network_t **collect(bool (*keep)(const rpod_wifi_network_t *), size_t *count)
{
    size_t total = rpod_wifi_network_count();
    const rpod_wifi_network_t **out = malloc((total ? total : 1) * sizeof(*out));
    size_t n = 0;
    for (size_t i = 0; out != NULL && i < total; i++) {
        const rpod_wifi_network_t *w = rpod_wifi_network_at(i);
        if (keep(w)) {
            out[n++] = w;
        }
    }
    if (out != NULL) {
        qsort(out, n, sizeof(*out), network_cmp);
    }
    *count = n;
    return out;
}

static bool keep_around(const rpod_wifi_network_t *n)
{
    return in_range(n) || n->link != RPOD_WIFI_LINK_NONE;
}

static bool keep_away(const rpod_wifi_network_t *n)
{
    return !keep_around(n) && n->saved;
}

static void add_network_rows(rpod_live_list_t *ll, const rpod_wifi_network_t **nets, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        const rpod_wifi_network_t *n = nets[i];
        rpod_list_item_t *it = rpod_live_list_add(ll, n->key, on_network);
        if (it == NULL) {
            break;
        }
        snprintf(it->text, sizeof(it->text), "%s", n->name);
        subtitle_text(n, it->subtitle, sizeof(it->subtitle));
        /* The classic themes' rows are one line, with room for one value:
         * a failure (a wrong password, say) is the one to see. */
        copy_text(it->accessory, sizeof(it->accessory),
                  rpod_theme()->classic && n->error[0] != '\0' ? n->error : accessory_text(n));
        /* Rows that open a page: a saved network's, or a password's. */
        it->chevron = n->saved || n->link != RPOD_WIFI_LINK_NONE || rpod_wifi_sec_needs_password(n->sec);
    }
}

static void fill_main(rpod_live_list_t *ll)
{
    /* Unlike the other screens, Off still lists the switch. */
    rpod_wifi_state_t state = rpod_wifi_state();
    if (state != RPOD_WIFI_OFF && show_unless_on(ll)) {
        return;
    }

    rpod_list_item_t *it = rpod_live_list_add(ll, "#power", on_power);
    if (it != NULL) {
        snprintf(it->text, sizeof(it->text), "Wi-Fi");
        snprintf(it->subtitle, sizeof(it->subtitle), "%s", rpod_wifi_error());
        snprintf(it->accessory, sizeof(it->accessory), "%s",
                 rpod_wifi_power_pending() ? "..." : state == RPOD_WIFI_ON ? "On" : "Off");
    }
    if (state != RPOD_WIFI_ON) {
        return;
    }

    size_t n = 0;
    const rpod_wifi_network_t **nets = collect(keep_around, &n);
    rpod_live_list_section(ll, rpod_wifi_scanning() ? "Networks (searching...)" : "Networks");
    if (n == 0) {
        rpod_live_list_header(ll, NULL, rpod_wifi_scanning() ? "Looking for networks..."
                                                              : "No networks in range.");
    }
    add_network_rows(ll, nets, n);
    free(nets);

    nets = collect(keep_away, &n);
    if (n > 0) {
        rpod_live_list_section(ll, "Not in Range");
        add_network_rows(ll, nets, n);
    }
    free(nets);
}

static void main_ctx_free(void *ctx)
{
    (void)ctx;
    rpod_wifi_scan_stop();
}

void rpod_wifi_screen_build(rpod_screen_stack_t *stack, lv_obj_t *screen, void *ctx)
{
    (void)ctx;
    rpod_wifi_scan_start();
    if (wifi_list_create(stack, screen, fill_main, NULL, main_ctx_free) == NULL) {
        rpod_wifi_scan_stop();
    }
}

/* --- Password screen ------------------------------------------------------------
 *
 * The New Playlist keyboard (playlist_edit_screens.c) with what a password
 * needs: lower and upper case, and every printable ASCII symbol over two
 * pages. The password shows as typed -- a wheel makes typos easy, and a
 * hidden one can't be checked. Join hands it to net/wifi.h and goes back to
 * the list, where the network's row says how it went. */

#define PASSWORD_MAX 64
#define PANEL_W      (rpod_metrics()->screen_w - 16)
#define PROMPT_Y     (rpod_metrics()->header_h + 4)
/* As search_screen.c's: tall enough for the classic themes' Chicago. */
#define FIELD_H      (rpod_theme()->classic ? lv_font_get_line_height(rpod_metrics()->font_body) + 4 : 28)
#define KEY_H        21
#define KEY_W        26
#define KB_PAD       5
#define KB_ROW_GAP   3
#define KB_COL_GAP   3
#define KB_H         (4 * KEY_H + 3 * KB_ROW_GAP + 2 * KB_PAD)
#define KB_MARGIN    6
#define CURSOR_W     2

typedef enum {
    KB_LOWER,
    KB_UPPER,
    KB_SYMBOLS,
    KB_MORE_SYMBOLS,
} kb_page_t;

enum {
    KEY_CODE_BACKSPACE = -1,
    KEY_CODE_CASE = -2,    /* abc <-> ABC */
    KEY_CODE_SYMBOLS = -3, /* letters <-> symbols */
    KEY_CODE_MORE = -4,    /* symbols <-> more symbols */
    KEY_CODE_JOIN = -5,
};

typedef struct {
    rpod_screen_stack_t *stack;
    char key[64];
    rpod_wifi_sec_t sec;
    lv_group_t *group;
    lv_obj_t *text_wrap;
    lv_obj_t *pw_label;
    lv_obj_t *cursor;
    lv_obj_t *hint;
    lv_obj_t *kb;
    lv_timer_t *blink;
    kb_page_t page;
    bool upper;            /* the letters' case, kept across symbol pages */
    int focus_code;        /* the action key to put the highlight back on */
    char pw[PASSWORD_MAX + 1];
    size_t len;
} pw_state_t;

typedef struct {
    pw_state_t *st;
    int code;
} key_ctx_t;

static const char *const kb_lower[] = { "qwertyuiop", "asdfghjkl", "zxcvbnm" };
static const char *const kb_upper[] = { "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM" };
static const char *const kb_symbols[] = { "1234567890", "-/:;()$&@\"", ".,?!'_#%*+" };
static const char *const kb_more[] = { "1234567890", "[]{}<>^~", "=\\`|" };

static void build_keyboard(pw_state_t *st);

/* What the password needs, or why Join was turned down. */
static void set_hint(pw_state_t *st, const char *text, bool problem)
{
    lv_label_set_text(st->hint, text);
    lv_obj_set_style_text_color(st->hint, problem ? RPOD_COLOR_TEXT : RPOD_COLOR_DIM_TEXT, 0);
}

static const char *requirement(rpod_wifi_sec_t sec)
{
    return sec == RPOD_WIFI_SEC_PSK ? "8 to 63 characters" : "";
}

static void update_field(pw_state_t *st)
{
    if (st->len == 0) {
        lv_label_set_text(st->pw_label, "Password");
        lv_obj_set_style_text_color(st->pw_label, RPOD_COLOR_DIM_TEXT, 0);
    } else {
        lv_label_set_text(st->pw_label, st->pw);
        lv_obj_set_style_text_color(st->pw_label, RPOD_COLOR_TEXT, 0);
    }
    /* Keep the end (where typing happens) in view, as the New Playlist
     * field does. */
    lv_obj_update_layout(st->text_wrap);
    bool overflow = st->len > 0 &&
                    lv_obj_get_width(st->pw_label) > lv_obj_get_content_width(st->text_wrap);
    if (overflow) {
        lv_obj_align(st->pw_label, LV_ALIGN_RIGHT_MID, -(CURSOR_W + 3), 0);
    } else if (st->len > 0) {
        lv_obj_align(st->pw_label, LV_ALIGN_LEFT_MID, 0, 0);
    } else {
        lv_obj_align(st->pw_label, LV_ALIGN_LEFT_MID, CURSOR_W + 4, 0);
    }
    if (st->len > 0) {
        lv_obj_align_to(st->cursor, st->pw_label, LV_ALIGN_OUT_RIGHT_MID, 2, 0);
    } else {
        lv_obj_align(st->cursor, LV_ALIGN_LEFT_MID, 0, 0);
    }
    lv_obj_remove_flag(st->cursor, LV_OBJ_FLAG_HIDDEN);
    lv_timer_reset(st->blink);
}

static void cursor_blink_cb(lv_timer_t *timer)
{
    pw_state_t *st = lv_timer_get_user_data(timer);
    if (lv_obj_has_flag(st->cursor, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_remove_flag(st->cursor, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(st->cursor, LV_OBJ_FLAG_HIDDEN);
    }
}

/* The keys, row by row, are the whole group; `focus` (or else the first
 * key) gets the highlight. */
static void sync_group(pw_state_t *st, lv_obj_t *focus)
{
    lv_group_remove_all_objs(st->group);
    uint32_t rows = lv_obj_get_child_count(st->kb);
    for (uint32_t i = 0; i < rows; i++) {
        lv_obj_t *row = lv_obj_get_child(st->kb, i);
        uint32_t n = lv_obj_get_child_count(row);
        for (uint32_t k = 0; k < n; k++) {
            lv_obj_t *key = lv_obj_get_child(row, k);
            lv_group_add_obj(st->group, key);
            if (focus == NULL) {
                focus = key;
            }
        }
    }
    if (focus != NULL) {
        lv_group_focus_obj(focus);
    }
}

static void key_ctx_free_cb(lv_event_t *e)
{
    free(lv_event_get_user_data(e));
}

static void join(pw_state_t *st)
{
    if (!rpod_wifi_password_ok(st->sec, st->pw)) {
        set_hint(st, st->sec == RPOD_WIFI_SEC_PSK && st->len > 63 ? "64 characters must be a hex key"
                     : st->sec == RPOD_WIFI_SEC_PSK                ? "Needs 8 to 63 characters"
                                                                   : "Enter the password",
                 true);
        return;
    }
    if (rpod_wifi_find(st->key) == NULL) {
        set_hint(st, "This network is no longer around", true);
        return;
    }
    rpod_wifi_connect(st->key, st->pw);
    /* Pop deletes this screen, and its state (which wipes the password)
     * with it. */
    rpod_screen_stack_pop(st->stack);
}

static void key_click_cb(lv_event_t *e)
{
    key_ctx_t *k = lv_event_get_user_data(e);
    pw_state_t *st = k->st;
    switch (k->code) {
    case KEY_CODE_JOIN:
        join(st);
        return;
    case KEY_CODE_CASE:
        st->upper = !st->upper;
        st->page = st->upper ? KB_UPPER : KB_LOWER;
        break;
    case KEY_CODE_SYMBOLS:
        st->page = st->page == KB_LOWER || st->page == KB_UPPER ? KB_SYMBOLS
                   : st->upper                                  ? KB_UPPER
                                                                : KB_LOWER;
        break;
    case KEY_CODE_MORE:
        st->page = st->page == KB_SYMBOLS ? KB_MORE_SYMBOLS : KB_SYMBOLS;
        break;
    case KEY_CODE_BACKSPACE:
        if (st->len > 0) {
            st->pw[--st->len] = '\0';
            update_field(st);
        }
        return;
    default:
        if (st->len < PASSWORD_MAX) {
            st->pw[st->len++] = (char)k->code;
            st->pw[st->len] = '\0';
            update_field(st);
        }
        set_hint(st, requirement(st->sec), false);
        return;
    }
    /* A page change: new keys, the highlight back on the key pressed.
     * Empty the group before the old keys go -- see search_screen.c's
     * key_click_cb (focus cascading off the keyboard mid-rebuild). */
    st->focus_code = k->code;
    lv_group_remove_all_objs(st->group);
    build_keyboard(st); /* deletes `k` */
}

static lv_obj_t *add_key(pw_state_t *st, lv_obj_t *row, const char *text, int code, uint8_t grow)
{
    key_ctx_t *k = malloc(sizeof(*k));
    if (k == NULL) {
        return NULL;
    }
    k->st = st;
    k->code = code;

    lv_obj_t *btn = lv_button_create(row);
    lv_obj_remove_style_all(btn);
    lv_obj_set_height(btn, LV_PCT(100));
    if (grow > 0) {
        lv_obj_set_flex_grow(btn, grow);
    } else {
        lv_obj_set_width(btn, KEY_W);
    }
    lv_obj_set_style_radius(btn, rpod_theme()->classic ? 0 : 5, 0);
    lv_obj_set_style_bg_color(btn, RPOD_COLOR_KEY_FILL, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(btn, RPOD_KEY_FILL_OPA, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(btn, RPOD_COLOR_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_FOCUSED);
    lv_obj_set_style_text_color(btn, RPOD_COLOR_TEXT, LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(btn, RPOD_COLOR_SEL_TEXT, LV_STATE_FOCUSED);

    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, rpod_metrics()->font_small, 0);
    lv_obj_center(label);

    lv_obj_add_event_cb(btn, key_click_cb, LV_EVENT_CLICKED, k);
    lv_obj_add_event_cb(btn, key_ctx_free_cb, LV_EVENT_DELETE, k);
    return btn;
}

static lv_obj_t *add_kb_row(lv_obj_t *kb)
{
    lv_obj_t *row = lv_obj_create(kb);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), KEY_H);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, KB_COL_GAP, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    return row;
}

static void build_keyboard(pw_state_t *st)
{
    lv_obj_clean(st->kb);

    const char *const *rows = st->page == KB_LOWER     ? kb_lower
                              : st->page == KB_UPPER   ? kb_upper
                              : st->page == KB_SYMBOLS ? kb_symbols
                                                       : kb_more;
    for (size_t r = 0; r < 3; r++) {
        lv_obj_t *row = add_kb_row(st->kb);
        for (const char *c = rows[r]; *c != '\0'; c++) {
            char text[2] = { *c, '\0' };
            add_key(st, row, text, (unsigned char)*c, 0);
        }
    }

    lv_obj_t *row = add_kb_row(st->kb);
    lv_obj_t *focus = NULL, *key;
    bool letters = st->page == KB_LOWER || st->page == KB_UPPER;
    if (letters) {
        key = add_key(st, row, st->upper ? "abc" : "ABC", KEY_CODE_CASE, 2);
        focus = st->focus_code == KEY_CODE_CASE ? key : focus;
        key = add_key(st, row, "123", KEY_CODE_SYMBOLS, 2);
        focus = st->focus_code == KEY_CODE_SYMBOLS ? key : focus;
    } else {
        key = add_key(st, row, st->page == KB_SYMBOLS ? "#+=" : "123", KEY_CODE_MORE, 2);
        focus = st->focus_code == KEY_CODE_MORE ? key : focus;
        key = add_key(st, row, st->upper ? "ABC" : "abc", KEY_CODE_SYMBOLS, 2);
        focus = st->focus_code == KEY_CODE_SYMBOLS ? key : focus;
    }
    add_key(st, row, "space", ' ', 3);
    add_key(st, row, LV_SYMBOL_BACKSPACE, KEY_CODE_BACKSPACE, 2);
    add_key(st, row, "Join", KEY_CODE_JOIN, 3);

    sync_group(st, focus);
}

static void pw_cleanup_cb(lv_event_t *e)
{
    pw_state_t *st = lv_event_get_user_data(e);
    lv_timer_delete(st->blink);
    explicit_bzero(st->pw, sizeof(st->pw));
    free(st);
}

static void build_password_screen(rpod_screen_stack_t *stack, lv_obj_t *screen, void *ctx)
{
    const rpod_wifi_network_t *n = rpod_wifi_find((const char *)ctx);
    rpod_screen_fullscreen(screen); /* the keyboard needs the room */
    pw_state_t *st = calloc(1, sizeof(*st));
    if (st == NULL) {
        return;
    }
    st->stack = stack;
    snprintf(st->key, sizeof(st->key), "%s", (const char *)ctx);
    st->sec = n != NULL ? n->sec : RPOD_WIFI_SEC_PSK;
    st->group = lv_group_get_default();
    const rpod_metrics_t *m = rpod_metrics();
    rpod_screen_stack_set_title(stack, n != NULL ? n->name : "Wi-Fi");

    lv_obj_t *prompt = lv_label_create(screen);
    lv_obj_set_width(prompt, PANEL_W);
    lv_label_set_long_mode(prompt, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(prompt, m->font_small, 0);
    lv_obj_set_style_text_color(prompt, RPOD_COLOR_DIM_TEXT, 0);
    lv_label_set_text_fmt(prompt, "Password for %s", n != NULL ? n->name : "this network");
    lv_obj_align(prompt, LV_ALIGN_TOP_MID, 0, PROMPT_Y);

    lv_obj_t *field = lv_obj_create(screen);
    lv_obj_remove_style_all(field);
    rpod_theme_style_glass_panel(field, 8);
    lv_obj_set_size(field, PANEL_W, FIELD_H);
    lv_obj_align_to(field, prompt, LV_ALIGN_OUT_BOTTOM_MID, 0, 4);
    lv_obj_set_style_pad_hor(field, 10, 0);
    lv_obj_clear_flag(field, LV_OBJ_FLAG_SCROLLABLE);

    st->text_wrap = lv_obj_create(field);
    lv_obj_remove_style_all(st->text_wrap);
    lv_obj_set_size(st->text_wrap, LV_PCT(100), LV_PCT(100));
    lv_obj_clear_flag(st->text_wrap, LV_OBJ_FLAG_SCROLLABLE);

    st->pw_label = lv_label_create(st->text_wrap);
    lv_obj_set_style_text_font(st->pw_label, m->font_body, 0);

    st->cursor = lv_obj_create(st->text_wrap);
    lv_obj_remove_style_all(st->cursor);
    lv_obj_set_size(st->cursor, CURSOR_W, 16);
    lv_obj_set_style_radius(st->cursor, 1, 0);
    lv_obj_set_style_bg_color(st->cursor, RPOD_COLOR_ACCENT, 0);
    lv_obj_set_style_bg_opa(st->cursor, LV_OPA_COVER, 0);

    st->hint = lv_label_create(screen);
    lv_obj_set_width(st->hint, PANEL_W);
    lv_label_set_long_mode(st->hint, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(st->hint, m->font_small, 0);
    lv_obj_align_to(st->hint, field, LV_ALIGN_OUT_BOTTOM_MID, 0, 4);
    set_hint(st, requirement(st->sec), false);

    st->kb = lv_obj_create(screen);
    lv_obj_remove_style_all(st->kb);
    rpod_theme_style_glass_panel(st->kb, 10);
    lv_obj_set_size(st->kb, PANEL_W, KB_H);
    lv_obj_align(st->kb, LV_ALIGN_BOTTOM_MID, 0, -KB_MARGIN);
    lv_obj_set_flex_flow(st->kb, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(st->kb, KB_PAD, 0);
    lv_obj_set_style_pad_row(st->kb, KB_ROW_GAP, 0);
    lv_obj_clear_flag(st->kb, LV_OBJ_FLAG_SCROLLABLE);

    st->blink = lv_timer_create(cursor_blink_cb, 530, st);
    lv_obj_add_event_cb(screen, pw_cleanup_cb, LV_EVENT_DELETE, st);

    build_keyboard(st);
    update_field(st);
}

static void push_password_screen(rpod_screen_stack_t *stack, const rpod_wifi_network_t *n)
{
    char *ctx = strdup(n->key);
    if (ctx != NULL) {
        rpod_screen_stack_push(stack, build_password_screen, ctx, free);
    }
}
