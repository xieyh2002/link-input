#define _GNU_SOURCE
#include <errno.h>
#include <glib.h>
#include <poll.h>
#include <limits.h>
#include <math.h>
#include <linux/input-event-codes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include <rime_api.h>
#ifdef LINK_KWIN
#include "input-method-unstable-v1.h"
#include "fractional-scale-v1.h"
#include "viewporter.h"
typedef struct wl_keyboard Grab;
/* KWin sends this value even with headers predating wl_keyboard's repeated state. */
enum { KWIN_KEY_REPEATED = 2 };
#else
#include "input-method-unstable-v2.h"
#include "virtual-keyboard-unstable-v1.h"
typedef struct zwp_input_method_keyboard_grab_v2 Grab;
#endif
#include "panel.h"
#include "emoji.h"
#include "theme.h"
#include "input-mode.h"

#define CANDIDATES LINK_MAX_CANDIDATES
#define KEYS 768
#define HINT_SENSITIVE ((1u << 6) | (1u << 7))
#define PURPOSE_PASSWORD 8
#define PURPOSE_PIN 9

struct app;
struct panel_output {
    struct panel_output *next;
    struct app *app;
    struct wl_output *proxy;
    uint32_t name;
    int width, height, transform, scale;
};
struct panel_buffer {
    struct app *app;
    struct wl_shm_pool *pool;
    struct wl_buffer *buffer;
    unsigned char *pixels;
    int capacity, width, height;
    bool busy;
};

struct app {
    Theme theme;
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    double pointer_x, pointer_y;
    bool pointer_inside;
    struct panel_output *outputs;
    struct wl_output *panel_output;
    struct wl_surface *surface;
    struct wl_callback *panel_frame;
    struct panel_buffer panel_buffers[3];
    PanelContent panel;
    PanelLayout panel_layout;
    bool panel_pending;
#ifdef LINK_KWIN
    struct zwp_input_method_v1 *im;
    struct zwp_input_method_context_v1 *context;
    struct zwp_input_panel_v1 *input_panel;
    struct wp_fractional_scale_manager_v1 *fractional_manager;
    struct wp_viewporter *viewporter;
    struct wp_viewport *viewport;
    double fractional_scale;
#else
    struct zwp_input_method_manager_v2 *manager;
    struct zwp_virtual_keyboard_manager_v1 *vk_manager;
    struct zwp_input_method_v2 *im;
    struct zwp_input_popup_surface_v2 *popup;
    struct zwp_virtual_keyboard_v1 *vk;
#endif
    Grab *grab;
    struct xkb_context *xkb;
    struct xkb_state *keys;
    RimeApi *rime;
    RimeSessionId session;
    InputState input;
    guint status_timer, panel_wait;
#ifndef LINK_KWIN
    guint panel_reposition;
    int32_t caret[4];
    bool caret_known;
    uint32_t last_key_time;
    uint32_t vk_mods_depressed, vk_mods_latched, vk_mods_locked, vk_mods_group;
#endif
    const char *status;
    uint32_t serial, hint, purpose;
    int scale;
    int32_t repeat_rate, repeat_delay, repeat_code, tap_shift;
    gint64 repeat_at;
    bool active, next_active, reset, unavailable, failed, visible;
    bool consumed[KEYS], forwarded[KEYS];
};

static bool engine_start(struct app *a) {
    const char *shared = getenv("LINKINPUT_RIME_DATA");
    const char *schema = input_full_schema();
    g_autofree char *path = g_build_filename(g_get_user_data_dir(), "linkinput", "rime", NULL);
    if (g_mkdir_with_parents(path, 0700) < 0) {
        perror("Rime 数据目录");
        return false;
    }
    gboolean needs_deploy = FALSE;
    if (!input_prepare_defaults(path, &needs_deploy)) {
        fprintf(stderr, "无法保存 Rime 默认设置\n");
        return false;
    }

    g_autoptr(GError) emoji_error = NULL;
    gboolean emoji_changed = FALSE;
    if (!emoji_prepare(path, schema, &emoji_changed, &emoji_error))
        g_warning("无法部署表情候选：%s", emoji_error->message);

    gboolean double_changed = FALSE;
    g_clear_error(&emoji_error);
    if (!emoji_prepare(path, DOUBLE_PINYIN, &double_changed, &emoji_error))
        g_warning("无法部署双拼表情候选：%s", emoji_error->message);

    a->rime = rime_get_api();
    RIME_STRUCT(RimeTraits, traits);
    traits.app_name = "rime.linkinput";
    traits.shared_data_dir = shared ? shared : "/usr/share/rime-data";
    traits.user_data_dir = path;
    traits.min_log_level = 2;
    a->rime->setup(&traits);
    a->rime->initialize(&traits);
    if (a->rime->start_maintenance(needs_deploy || emoji_changed))
        a->rime->join_maintenance_thread();
    input_deploy_double(a->rime, traits.shared_data_dir, path, double_changed || needs_deploy || emoji_changed);
    a->session = a->rime->create_session();
    if (!a->session || !input_select_rime(a->rime, a->session, schema)) {
        fprintf(stderr, "无法加载 Rime 方案：%s\n", schema);
        return false;
    }
    input_apply_initial(&a->input, a->rime, a->session);
    return true;
}

static void draw_panel(struct app *a);

static void buffer_release(void *data, struct wl_buffer *buffer) {
    struct panel_buffer *slot = data;
    slot->busy = false;
    draw_panel(slot->app);
}
static const struct wl_buffer_listener buffer_listener = {buffer_release};

static void free_panel_buffer(struct panel_buffer *slot) {
    if (slot->buffer) wl_buffer_destroy(slot->buffer);
    if (slot->pool) wl_shm_pool_destroy(slot->pool);
    if (slot->pixels) munmap(slot->pixels, slot->capacity);
    *slot = (struct panel_buffer){0};
}

static bool prepare_buffer(struct app *a, struct panel_buffer *slot, int w, int h) {
    const int bytes = w * h * 4;
    if (bytes > slot->capacity) {
        int capacity = 4096;
        while (capacity < bytes) capacity *= 2;
        int fd = memfd_create("linkinput-panel", MFD_CLOEXEC);
        if (fd < 0) return false;
        if (ftruncate(fd, capacity) < 0) { close(fd); return false; }
        unsigned char *pixels = mmap(NULL, capacity, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (pixels == MAP_FAILED) { close(fd); return false; }
        struct wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, capacity);
        close(fd);
        if (!pool) { munmap(pixels, capacity); return false; }
        free_panel_buffer(slot);
        *slot = (struct panel_buffer){.app = a, .pool = pool, .pixels = pixels,
                                      .capacity = capacity};
    }
    if (!slot->buffer || slot->width != w || slot->height != h) {
        if (slot->buffer) wl_buffer_destroy(slot->buffer);
        slot->buffer = wl_shm_pool_create_buffer(slot->pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
        if (!slot->buffer) return false;
        wl_buffer_add_listener(slot->buffer, &buffer_listener, slot);
        slot->width = w;
        slot->height = h;
    }
    return true;
}

static void frame_done(void *data, struct wl_callback *callback, uint32_t time) {
    struct app *a = data;
    wl_callback_destroy(callback);
    a->panel_frame = NULL;
    draw_panel(a);
}
static const struct wl_callback_listener frame_listener = {frame_done};

static void clear_status(struct app *a) {
    if (a->status_timer) g_source_remove(a->status_timer);
    a->status_timer = 0;
    a->status = NULL;
}

static void hide(struct app *a) {
    clear_status(a);
    g_clear_handle_id(&a->panel_wait, g_source_remove);
#ifndef LINK_KWIN
    g_clear_handle_id(&a->panel_reposition, g_source_remove);
#endif
    panel_content_clear(&a->panel);
    a->panel_pending = a->pointer_inside = false;
    if (a->panel_frame) {
        wl_callback_destroy(a->panel_frame);
        a->panel_frame = NULL;
    }
    if (!a->visible) return;
    wl_surface_attach(a->surface, NULL, 0, 0);
    wl_surface_commit(a->surface);
    a->visible = false;
}

static int panel_max_width(const struct app *a) {
    int fallback = INT_MAX;
    for (const struct panel_output *output = a->outputs; output; output = output->next) {
        /* Quarter turns swap the mode dimensions. */
        int pixels = (output->transform & 1) ? output->height : output->width;
        if (pixels <= 0) continue;
        bool current = output->proxy == a->panel_output;
        double scale = output->scale;
#ifdef LINK_KWIN
        bool only_output = !a->panel_output && output == a->outputs && !output->next;
        if (a->fractional_scale > 0 && (current || only_output)) scale = a->fractional_scale;
#endif
        int width = MAX(1, (int)(pixels / scale));
        if (current) return width;
        fallback = MIN(fallback, width);
    }
    return fallback == INT_MAX ? 1280 : fallback;
}

static void draw_panel(struct app *a) {
    /* Keep only the latest content while waiting for the compositor. */
    if (!a->panel_pending || a->panel_frame || a->panel_wait || !a->active) return;
    PanelContent *p = &a->panel;
    bool has_free_slot = false;
    for (unsigned i = 0; i < G_N_ELEMENTS(a->panel_buffers); i++)
        has_free_slot |= !a->panel_buffers[i].busy;
    if (!has_free_slot) return;
    PanelLayout layout;
    panel_layout(&layout, p, p->scale, panel_max_width(a));
    int w = ceil(layout.width * p->scale), h = ceil(layout.height * p->scale);
    struct panel_buffer *slot = NULL;
    for (unsigned i = 0; i < G_N_ELEMENTS(a->panel_buffers); i++) {
        struct panel_buffer *candidate = &a->panel_buffers[i];
        if (candidate->busy) continue;
        if (!slot || (candidate->width == w && candidate->height == h))
            slot = candidate;
        if (slot->width == w && slot->height == h) break;
    }
    if (!slot || !prepare_buffer(a, slot, w, h)) return;
    panel_draw(slot->pixels, &layout, w * 4, p->scale, p);
    int x, y, width, height;
    if (panel_input_bounds(&layout, &x, &y, &width, &height)) {
        struct wl_region *region = wl_compositor_create_region(a->compositor);
        wl_region_add(region, x, y, width, height);
        wl_surface_set_input_region(a->surface, region);
        wl_region_destroy(region);
    } else if (a->panel_layout.floating) {
        wl_surface_set_input_region(a->surface, NULL);
    }
    a->panel_layout = layout;
    a->panel_frame = wl_surface_frame(a->surface);
    if (a->panel_frame) wl_callback_add_listener(a->panel_frame, &frame_listener, a);
#ifdef LINK_KWIN
    if (a->viewport && a->fractional_scale > 0) {
        wl_surface_set_buffer_scale(a->surface, 1);
        wp_viewport_set_destination(a->viewport, layout.width, layout.height);
    } else
#endif
        wl_surface_set_buffer_scale(a->surface, (int)p->scale);
    wl_surface_attach(a->surface, slot->buffer, 0, 0);
    wl_surface_damage_buffer(a->surface, 0, 0, w, h);
    wl_surface_commit(a->surface);
    slot->busy = true;
    a->panel_pending = false;
    a->visible = true;
}

static gboolean finish_panel_wait(gpointer data) {
    struct app *a = data;
    a->panel_wait = 0;
    draw_panel(a);
    return G_SOURCE_REMOVE;
}

static double panel_scale(const struct app *a) {
#ifdef LINK_KWIN
    if (a->fractional_scale > 0) return a->fractional_scale;
#endif
    return a->scale;
}

static void paint(struct app *a, const char *const *choices, int count, int selected, bool has_next) {
    if (!count || !a->active) { hide(a); return; }
    if (selected == PANEL_STATUS) {
        g_clear_handle_id(&a->panel_wait, g_source_remove);
    } else if (!a->visible && !a->panel_pending) {
        /* The client may send its new caret only after it receives the preedit. */
        a->panel_wait = g_timeout_add(24, finish_panel_wait, a);
    }
    if (panel_content_update(&a->panel, choices, count, selected, panel_scale(a), a->theme.dark, has_next))
        a->panel_pending = true;
    draw_panel(a);
}

static gboolean expire_status(gpointer data) {
    struct app *a = data;
    a->status_timer = 0;
    hide(a);
    return G_SOURCE_REMOVE;
}

static void paint_status(struct app *a) {
    const char *items[] = {a->status};
    paint(a, items, 1, PANEL_STATUS, false);
}

static void show_status(struct app *a, const char *label) {
    clear_status(a);
    if (!label || !a->active) return;
    a->status = label;
    paint_status(a);
    a->status_timer = g_timeout_add(850, expire_status, a);
}

static void paint_context(struct app *a, const RimeContext *ctx) {
    const char *choices[CANDIDATES];
    int count = MIN(ctx->menu.num_candidates, link_settings.candidates);
    for (int i = 0; i < count; i++) choices[i] = ctx->menu.candidates[i].text;
    paint(a, choices, count, ctx->menu.highlighted_candidate_index, !ctx->menu.is_last_page);
}

static void paint_japanese(struct app *a) {
    const char *choices[CANDIDATES] = {0};
    int selected = 0;
    int count = japanese_candidates(a->input.jp, choices, link_settings.candidates, &selected);
    paint(a, choices, count, selected, japanese_can_advance(a->input.jp));
}

static void repaint(gpointer data) {
    struct app *a = data;
    if (!a->active || !a->visible) return;
    if (a->status) { paint_status(a); return; }
    if (a->input.mode == INPUT_JAPANESE) { paint_japanese(a); return; }
    RIME_STRUCT(RimeContext, ctx);
    if (a->rime->get_context(a->session, &ctx)) {
        paint_context(a, &ctx);
        a->rime->free_context(&ctx);
    }
}

static void commit_text(struct app *a, const char *text) {
#ifdef LINK_KWIN
    zwp_input_method_context_v1_commit_string(a->context, a->serial, text);
#else
    zwp_input_method_v2_commit_string(a->im, text);
#endif
}

static void send_preedit(struct app *a, const char *text, int cursor) {
#ifdef LINK_KWIN
    zwp_input_method_context_v1_preedit_cursor(a->context, cursor);
    zwp_input_method_context_v1_preedit_string(a->context, a->serial, text, "");
#else
    zwp_input_method_v2_set_preedit_string(a->im, text, cursor, cursor);
#endif
}

static void flush_input(struct app *a) {
#ifndef LINK_KWIN
    zwp_input_method_v2_commit(a->im, a->serial);
#endif
}

static void publish(struct app *a) {
    clear_status(a);
    if (a->input.mode == INPUT_JAPANESE) {
        g_autofree char *commit = japanese_take_commit(a->input.jp);
        if (commit && *commit) commit_text(a, commit);
        const char *text = japanese_preedit(a->input.jp);
        int cursor = (int)strlen(text);
        send_preedit(a, text, cursor);
        paint_japanese(a);
        flush_input(a);
        return;
    }
    RIME_STRUCT(RimeCommit, commit);
    if (a->rime->get_commit(a->session, &commit)) {
        commit_text(a, commit.text);
        a->rime->free_commit(&commit);
    }
    RIME_STRUCT(RimeContext, ctx);
    if (a->rime->get_context(a->session, &ctx)) {
        const char *preedit = ctx.composition.preedit ? ctx.composition.preedit : "";
        int cursor = ctx.composition.cursor_pos;
        send_preedit(a, preedit, cursor);
        paint_context(a, &ctx);
        a->rime->free_context(&ctx);
    } else {
        send_preedit(a, "", 0);
        hide(a);
    }
    flush_input(a);
}

#ifndef LINK_KWIN
static gboolean reposition_panel(gpointer data) {
    struct app *a = data;
    a->panel_reposition = 0;
    if (a->visible && a->panel_layout.floating) wl_surface_commit(a->surface);
    return G_SOURCE_REMOVE;
}

static void schedule_panel_reposition(struct app *a) {
    if (!a->visible || !a->panel_layout.floating) return;
    /* niri repositions on popup commits. Repeat the commit after the focused
     * client has had time to apply its output resize. */
    g_clear_handle_id(&a->panel_reposition, g_source_remove);
    a->panel_reposition = g_timeout_add(120, reposition_panel, a);
}

#endif

static void update_panel_scale(struct app *a) {
    if (!a->panel.count || a->panel.scale == panel_scale(a)) return;
    a->panel.scale = panel_scale(a);
    a->panel_pending = true;
    draw_panel(a);
}

#ifdef LINK_KWIN
static void preferred_scale(void *data, struct wp_fractional_scale_v1 *scale, uint32_t numerator) {
    struct app *a = data;
    if (numerator < 60 || numerator > 960) return;
    a->fractional_scale = numerator / 120.0;
    update_panel_scale(a);
}
static const struct wp_fractional_scale_v1_listener fractional_listener = {preferred_scale};
#endif

static void scale_changed(void *data, struct wl_surface *surface, int32_t scale) {
    struct app *a = data;
    if (scale >= 1 && scale <= 8 && scale != a->scale) {
        a->scale = scale;
#ifndef LINK_KWIN
        schedule_panel_reposition(a);
#endif
        update_panel_scale(a);
    }
}
static void redraw_floating_panel(struct app *a) {
    if (!a->panel_layout.floating || !a->visible) return;
    a->panel_pending = true;
    draw_panel(a);
}

static void panel_output_enter(void *data, struct wl_surface *surface, struct wl_output *output) {
    struct app *a = data;
    a->panel_output = output;
    redraw_floating_panel(a);
}

static void panel_output_leave(void *data, struct wl_surface *surface, struct wl_output *output) {
    struct app *a = data;
    if (a->panel_output == output) panel_output_enter(a, surface, NULL);
}
static void transform_changed(void *data, struct wl_surface *surface, uint32_t transform) {}
static const struct wl_surface_listener surface_listener = {
    .enter = panel_output_enter, .leave = panel_output_leave,
    .preferred_buffer_scale = scale_changed, .preferred_buffer_transform = transform_changed,
};

static void keymap(void *data, Grab *grab,
                   uint32_t format, int32_t fd, uint32_t size) {
    struct app *a = data;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || !size) goto fail;
    const char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED) goto fail;
    struct xkb_keymap *parsed = xkb_keymap_new_from_buffer(a->xkb, map,
        map[size - 1] == '\0' ? size - 1 : size, XKB_KEYMAP_FORMAT_TEXT_V1, 0);
    munmap((void *)map, size);
    if (!parsed) goto fail;
    struct xkb_state *state = xkb_state_new(parsed);
    xkb_keymap_unref(parsed);
    if (!state) goto fail;
    xkb_state_unref(a->keys);
    a->keys = state;
#ifndef LINK_KWIN
    zwp_virtual_keyboard_v1_keymap(a->vk, format, fd, size);
#endif
    close(fd);
    return;
fail:
    close(fd);
    fprintf(stderr, "无法读取 Wayland 键盘布局\n");
    a->failed = true;
}

static bool mod(struct app *a, const char *name) {
    return xkb_state_mod_name_is_active(a->keys, name, XKB_STATE_MODS_EFFECTIVE) > 0;
}

static bool editable(const struct app *a) {
    return a->active && !(a->hint & HINT_SENSITIVE) &&
           a->purpose != PURPOSE_PASSWORD && a->purpose != PURPOSE_PIN;
}

static void pointer_enter(void *data, struct wl_pointer *pointer, uint32_t serial,
                          struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
    struct app *a = data;
    a->pointer_inside = surface == a->surface;
    a->pointer_x = wl_fixed_to_double(x);
    a->pointer_y = wl_fixed_to_double(y);
}

static void pointer_leave(void *data, struct wl_pointer *pointer, uint32_t serial,
                          struct wl_surface *surface) {
    struct app *a = data;
    a->pointer_inside = false;
}

static void pointer_motion(void *data, struct wl_pointer *pointer, uint32_t time,
                           wl_fixed_t x, wl_fixed_t y) {
    struct app *a = data;
    a->pointer_x = wl_fixed_to_double(x);
    a->pointer_y = wl_fixed_to_double(y);
}

static void pointer_button(void *data, struct wl_pointer *pointer, uint32_t serial,
                           uint32_t time, uint32_t button, uint32_t state) {
    struct app *a = data;
    if (button != BTN_LEFT || state != WL_POINTER_BUTTON_STATE_RELEASED || !a->pointer_inside ||
        !a->visible || a->panel_pending || !editable(a)) return;
    int action = panel_action_at(&a->panel_layout, a->pointer_x, a->pointer_y);
    if (action == PANEL_BROWSE) {
        panel_browse(&a->panel, &a->panel_layout);
        a->panel_pending = true;
        draw_panel(a);
    } else if (input_panel_action(&a->input, a->rime, a->session, action)) {
        publish(a);
    }
}

static void pointer_axis(void *data, struct wl_pointer *pointer, uint32_t time,
                         uint32_t axis, wl_fixed_t value) {}
static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter, .leave = pointer_leave, .motion = pointer_motion,
    .button = pointer_button, .axis = pointer_axis,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t capabilities) {
    struct app *a = data;
    if (capabilities & WL_SEAT_CAPABILITY_POINTER) {
        if (!a->pointer) {
            a->pointer = wl_seat_get_pointer(seat);
            wl_pointer_add_listener(a->pointer, &pointer_listener, a);
        }
    } else if (a->pointer) {
        wl_pointer_destroy(a->pointer);
        a->pointer = NULL;
        a->pointer_inside = false;
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {}
static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities, .name = seat_name,
};

static void toggle_mode(struct app *a) {
    const char *label = input_cycle(&a->input, a->rime, a->session);
    if (!label) return;
    a->repeat_code = -1;
    publish(a);
    show_status(a, label);
}

static void forward_key(struct app *a, uint32_t serial, uint32_t time, uint32_t code, uint32_t state) {
#ifdef LINK_KWIN
    zwp_input_method_context_v1_key(a->context, serial, time, code, state);
#else
    a->last_key_time = time;
    zwp_virtual_keyboard_v1_key(a->vk, time, code, state);
#endif
}

static void key(void *data, Grab *grab,
                uint32_t serial, uint32_t time, uint32_t code, uint32_t state) {
    struct app *a = data;
#ifdef LINK_KWIN
    if (!a->context || grab != a->grab) return;
    if (!a->keys) {
        if (code < KEYS) {
            if (state == WL_KEYBOARD_KEY_STATE_RELEASED)
                a->forwarded[code] = a->consumed[code] = false;
            else
                a->forwarded[code] = true;
        }
        forward_key(a, serial, time, code, state);
        return;
    }
#else
    if (!a->keys) return;
#endif
    if (code >= KEYS) { forward_key(a, serial, time, code, state); return; }
    if (state == WL_KEYBOARD_KEY_STATE_RELEASED) {
        if (a->repeat_code == (int32_t)code) a->repeat_code = -1;
        if (a->tap_shift == (int32_t)code) {
            a->tap_shift = -1;
            if (editable(a)) toggle_mode(a);
        }
#ifdef LINK_KWIN
        /* KWin destroys the old context on deactivate and deduplicates releases via pressedKeys.
         * Forward releases unless this key press is known to have been consumed locally. */
        if (!a->consumed[code]) forward_key(a, serial, time, code, state);
#else
        if (a->forwarded[code]) forward_key(a, serial, time, code, state);
#endif
        a->forwarded[code] = a->consumed[code] = false;
        return;
    }
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        /* A fresh press overrides any stale state left over from a missed release. */
        a->forwarded[code] = a->consumed[code] = false;
    } else {
        if (a->forwarded[code]) { forward_key(a, serial, time, code, state); return; }
        if (a->consumed[code]) {
#ifdef LINK_KWIN
            /* KWin may deliver repeats itself when the focused client supports them. */
            if (state == KWIN_KEY_REPEATED && a->repeat_code != (int32_t)code &&
                editable(a) && xkb_state_key_get_one_sym(a->keys, code + 8) == XKB_KEY_BackSpace &&
                !mod(a, XKB_MOD_NAME_SHIFT) && !mod(a, XKB_MOD_NAME_CTRL) &&
                !mod(a, XKB_MOD_NAME_ALT) && !mod(a, XKB_MOD_NAME_LOGO) &&
                input_key(&a->input, a->rime, a->session, XKB_KEY_BackSpace, false))
                publish(a);
#endif
            return;
        }
    }

    xkb_keysym_t sym = xkb_state_key_get_one_sym(a->keys, code + 8);
    bool ctrl = mod(a, XKB_MOD_NAME_CTRL), shift = mod(a, XKB_MOD_NAME_SHIFT);
    bool alt = mod(a, XKB_MOD_NAME_ALT), super = mod(a, XKB_MOD_NAME_LOGO);
    a->tap_shift = -1;
    a->repeat_code = -1;
    if (sym == XKB_KEY_Shift_L || sym == XKB_KEY_Shift_R) {
        if (state == WL_KEYBOARD_KEY_STATE_PRESSED && editable(a) && !ctrl && !shift && !alt && !super)
            a->tap_shift = (int32_t)code;
        goto forward;
    }
    if (editable(a) && ctrl && alt && !shift && !super && sym >= XKB_KEY_1 && sym <= XKB_KEY_3) {
        if (state != WL_KEYBOARD_KEY_STATE_PRESSED) {
            if (sym != XKB_KEY_3 || link_settings.japanese) return;
        } else if (input_select(&a->input, a->rime, a->session, (InputMode)(sym - XKB_KEY_1))) {
            publish(a);
            show_status(a, input_mode_label(a->input.mode));
            a->consumed[code] = true;
            return;
        }
    }
    if (editable(a) && ctrl && !shift && !alt && !super && sym == XKB_KEY_space) {
        if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            toggle_mode(a);
            a->consumed[code] = true;
        }
        return;
    }
    if (editable(a) && !ctrl && !alt && !super &&
        input_key(&a->input, a->rime, a->session, sym, shift)) {
        publish(a);
        if (state == WL_KEYBOARD_KEY_STATE_PRESSED && sym == XKB_KEY_BackSpace && !shift && a->repeat_rate > 0) {
            a->repeat_code = (int32_t)code;
            a->repeat_at = g_get_monotonic_time() + 1000LL * MAX(a->repeat_delay, 1);
        }
        a->consumed[code] = true;
        return;
    }
forward:
    forward_key(a, serial, time, code, state);
    a->forwarded[code] = true;
}

static void modifiers(void *data, Grab *grab,
                      uint32_t serial, uint32_t depressed, uint32_t latched,
                      uint32_t locked, uint32_t group) {
    struct app *a = data;
#ifdef LINK_KWIN
    if (!a->context || grab != a->grab) return;
    if (a->keys) xkb_state_update_mask(a->keys, depressed, latched, locked, 0, 0, group);
    zwp_input_method_context_v1_modifiers(a->context, serial, depressed, latched, locked, group);
#else
    if (!a->keys) return;
    xkb_state_update_mask(a->keys, depressed, latched, locked, 0, 0, group);
    a->vk_mods_depressed = depressed;
    a->vk_mods_latched = latched;
    a->vk_mods_locked = locked;
    a->vk_mods_group = group;
    zwp_virtual_keyboard_v1_modifiers(a->vk, depressed, latched, locked, group);
#endif
}
static void repeat(void *data, Grab *grab,
                   int32_t rate, int32_t delay) {
    struct app *a = data;
    a->repeat_rate = CLAMP(rate, 0, 1000);
    a->repeat_delay = MAX(delay, 0);
    if (!a->repeat_rate) a->repeat_code = -1;
}
#ifdef LINK_KWIN
#include "kwin-input.h"
#else
static const struct zwp_input_method_keyboard_grab_v2_listener keyboard_listener = {
    keymap, key, modifiers, repeat
};

static void activate(void *data, struct zwp_input_method_v2 *im) {
    struct app *a = data;
    a->next_active = a->reset = true;
    a->hint = a->purpose = 0;
}
static void deactivate(void *data, struct zwp_input_method_v2 *im) {
    struct app *a = data;
    a->next_active = false;
    a->reset = true;
}
static void surrounding(void *data, struct zwp_input_method_v2 *im,
                        const char *text, uint32_t cursor, uint32_t anchor) {}
static void cause(void *data, struct zwp_input_method_v2 *im, uint32_t value) {}
static void content(void *data, struct zwp_input_method_v2 *im,
                    uint32_t hint, uint32_t purpose) {
    struct app *a = data;
    a->hint = hint;
    a->purpose = purpose;
}
static void sync_grab(struct app *a) {
    if (!a->vk) return;
    if (editable(a) && !a->grab) {
        a->grab = zwp_input_method_v2_grab_keyboard(a->im);
        zwp_input_method_keyboard_grab_v2_add_listener(a->grab, &keyboard_listener, a);
    } else if (!editable(a) && a->grab) {
        for (uint32_t code = 0; code < KEYS; code++) {
            if (a->forwarded[code])
                forward_key(a, 0, a->last_key_time, code, WL_KEYBOARD_KEY_STATE_RELEASED);
        }
        if (a->vk_mods_depressed || a->vk_mods_latched) {
            a->vk_mods_depressed = a->vk_mods_latched = 0;
            zwp_virtual_keyboard_v1_modifiers(a->vk, 0, 0, a->vk_mods_locked, a->vk_mods_group);
        }
        zwp_input_method_keyboard_grab_v2_release(a->grab);
        a->grab = NULL;
        memset(a->consumed, 0, sizeof a->consumed);
        memset(a->forwarded, 0, sizeof a->forwarded);
        a->repeat_code = a->tap_shift = -1;
    }
}

static void done(void *data, struct zwp_input_method_v2 *im) {
    struct app *a = data;
    a->serial++;
    a->active = a->next_active;
    if (a->reset || (a->hint & HINT_SENSITIVE) ||
        a->purpose == PURPOSE_PASSWORD || a->purpose == PURPOSE_PIN) {
        a->caret_known = false;
        a->repeat_code = a->tap_shift = -1;
        input_clear(&a->input, a->rime, a->session);
        if (a->visible && a->active) publish(a);
        else hide(a);
        a->reset = false;
    }
    sync_grab(a);
}
static void unavailable(void *data, struct zwp_input_method_v2 *im) {
    struct app *a = data;
    a->unavailable = true;
    fprintf(stderr, "Wayland 输入法席位不可用，可能已被 Fcitx5 或其他输入法占用。\n");
}
static const struct zwp_input_method_v2_listener im_listener = {
    activate, deactivate, surrounding, cause, content, done, unavailable
};

static void rect(void *data, struct zwp_input_popup_surface_v2 *popup,
                 int32_t x, int32_t y, int32_t w, int32_t h) {
    struct app *a = data;
    const int32_t next[] = {x, y, w, h};
    if (a->caret_known && !memcmp(a->caret, next, sizeof next)) return;
    memcpy(a->caret, next, sizeof next);
    a->caret_known = true;
    if (a->panel_reposition) schedule_panel_reposition(a);
    if (a->panel_wait && h > 0) {
        g_clear_handle_id(&a->panel_wait, g_source_remove);
        draw_panel(a);
    }
}
static const struct zwp_input_popup_surface_v2_listener popup_listener = {rect};
#endif

static void output_geometry(void *data, struct wl_output *output,
                            int32_t x, int32_t y, int32_t physical_w, int32_t physical_h,
                            int32_t subpixel, const char *make, const char *model, int32_t transform) {
    struct panel_output *info = data;
    info->transform = transform;
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
                        int32_t width, int32_t height, int32_t refresh) {
    struct panel_output *info = data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        info->width = width;
        info->height = height;
    }
}

static void output_done(void *data, struct wl_output *output) {
    struct panel_output *info = data;
    redraw_floating_panel(info->app);
#ifndef LINK_KWIN
    schedule_panel_reposition(info->app);
#endif
}

static void output_scale(void *data, struct wl_output *output, int32_t scale) {
    struct panel_output *info = data;
    info->scale = MAX(1, scale);
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry, .mode = output_mode, .done = output_done, .scale = output_scale,
};

static void global(void *data, struct wl_registry *reg, uint32_t id,
                   const char *interface, uint32_t version) {
    struct app *a = data;
#define BIND(field, iface, ver) \
    if (!a->field && !strcmp(interface, #iface)) \
        a->field = wl_registry_bind(reg, id, &iface##_interface, MIN(version, ver))
    BIND(compositor, wl_compositor, 6);
    BIND(shm, wl_shm, 1);
#ifdef LINK_KWIN
    BIND(input_panel, zwp_input_panel_v1, 1);
    BIND(fractional_manager, wp_fractional_scale_manager_v1, 1);
    BIND(viewporter, wp_viewporter, 1);
    if (!a->im && !strcmp(interface, zwp_input_method_v1_interface.name)) {
        a->im = wl_registry_bind(reg, id, &zwp_input_method_v1_interface, 1);
        zwp_input_method_v1_add_listener(a->im, &im_listener, a);
    }
#else
    BIND(manager, zwp_input_method_manager_v2, 1);
    BIND(vk_manager, zwp_virtual_keyboard_manager_v1, 1);
#endif
#undef BIND
    bool floating = link_settings.panel_style == LINK_PANEL_FLOATING;
    if (!a->seat && !strcmp(interface, wl_seat_interface.name)) {
        a->seat = wl_registry_bind(reg, id, &wl_seat_interface, 1);
        if (floating) wl_seat_add_listener(a->seat, &seat_listener, a);
    } else if (floating && version >= 2 && !strcmp(interface, wl_output_interface.name)) {
        struct panel_output *output = g_new0(struct panel_output, 1);
        output->app = a;
        output->name = id;
        output->scale = 1;
        output->proxy = wl_registry_bind(reg, id, &wl_output_interface, 2);
        output->next = a->outputs;
        a->outputs = output;
        wl_output_add_listener(output->proxy, &output_listener, output);
    }
}
static void removed(void *data, struct wl_registry *reg, uint32_t id) {
    struct app *a = data;
    struct panel_output **entry = &a->outputs;
    while (*entry && (*entry)->name != id) entry = &(*entry)->next;
    if (!*entry) return;
    struct panel_output *output = *entry;
    *entry = output->next;
    if (a->panel_output == output->proxy) a->panel_output = NULL;
    wl_output_destroy(output->proxy);
    g_free(output);
    redraw_floating_panel(a);
}
static const struct wl_registry_listener registry_listener = {global, removed};

static int engine_check(struct app *a) {
    if (!input_select_rime(a->rime, a->session, FULL_PINYIN)) return 1;
    for (const char *p = "nihao"; *p; p++)
        if (!a->rime->process_key(a->session, *p, 0)) return 1;
    RIME_STRUCT(RimeContext, ctx);
    if (!a->rime->get_context(a->session, &ctx)) return 1;
    printf("Rime 每页上限：%d 个候选词\n", ctx.menu.page_size);
    bool correct = ctx.menu.num_candidates > 0 && !strcmp(ctx.menu.candidates[0].text, "你好");
    a->rime->free_context(&ctx);
    if (!correct || !a->rime->process_key(a->session, XKB_KEY_space, 0)) return 1;
    RIME_STRUCT(RimeCommit, commit);
    if (!a->rime->get_commit(a->session, &commit)) return 1;
    correct = !strcmp(commit.text, "你好");
    printf("nihao + 空格 → %s\n", commit.text);
    a->rime->free_commit(&commit);
    return !correct;
}

static int run(struct app *a) {
    a->display = wl_display_connect(NULL);
    if (!a->display) { fprintf(stderr, "无法连接 Wayland\n"); return 1; }
#ifdef LINK_KWIN
    a->xkb = xkb_context_new(0);
    if (!a->xkb) return 1;
    struct wl_registry *reg = wl_display_get_registry(a->display);
    wl_registry_add_listener(reg, &registry_listener, a);
    if (wl_display_roundtrip(a->display) < 0 || !a->im || !a->input_panel ||
        !a->shm || !a->compositor || wl_compositor_get_version(a->compositor) < 4) {
        fprintf(stderr, "KWin 没有提供 Link 所需的输入法接口。\n");
        return 1;
    }
    a->surface = wl_compositor_create_surface(a->compositor);
    wl_surface_add_listener(a->surface, &surface_listener, a);
    struct zwp_input_panel_surface_v1 *popup =
        zwp_input_panel_v1_get_input_panel_surface(a->input_panel, a->surface);
    zwp_input_panel_surface_v1_set_overlay_panel(popup);
    if (a->fractional_manager && a->viewporter) {
        a->viewport = wp_viewporter_get_viewport(a->viewporter, a->surface);
        struct wp_fractional_scale_v1 *scale =
            wp_fractional_scale_manager_v1_get_fractional_scale(a->fractional_manager, a->surface);
        wp_fractional_scale_v1_add_listener(scale, &fractional_listener, a);
    }
    if (wl_display_roundtrip(a->display) < 0 || a->failed) return 1;
    fprintf(stderr, "Link 已连接 KWin 原生 Wayland 输入法接口。\n");
#else
    struct wl_registry *reg = wl_display_get_registry(a->display);
    wl_registry_add_listener(reg, &registry_listener, a);
    if (wl_display_roundtrip(a->display) < 0 || !a->manager || !a->vk_manager ||
        !a->seat || !a->shm || !a->compositor || wl_compositor_get_version(a->compositor) < 4) {
        fprintf(stderr, "Wayland 会话缺少所需协议\n");
        return 1;
    }
    a->im = zwp_input_method_manager_v2_get_input_method(a->manager, a->seat);
    zwp_input_method_v2_add_listener(a->im, &im_listener, a);
    if (wl_display_roundtrip(a->display) < 0 || a->unavailable) return 1;
    a->xkb = xkb_context_new(0);
    if (!a->xkb) return 1;
    a->vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(a->vk_manager, a->seat);
    a->surface = wl_compositor_create_surface(a->compositor);
    wl_surface_add_listener(a->surface, &surface_listener, a);
    a->popup = zwp_input_method_v2_get_input_popup_surface(a->im, a->surface);
    zwp_input_popup_surface_v2_add_listener(a->popup, &popup_listener, a);
    sync_grab(a);
    if (wl_display_roundtrip(a->display) < 0 || a->unavailable || a->failed) return 1;
    fprintf(stderr, "link输入法已连接 Wayland；单击 Shift 或按 Ctrl+空格循环切换中、英、日。\n");
#endif
    theme_start(&a->theme, repaint, a);
    GMainContext *context = g_main_context_default();
    g_autoptr(GArray) fds = g_array_new(FALSE, FALSE, sizeof(GPollFD));
    while (!a->unavailable && !a->failed) {
        if (wl_display_dispatch_pending(a->display) < 0) break;
        if (a->unavailable || a->failed) break;
        GPollFD fd = {.fd = wl_display_get_fd(a->display), .events = G_IO_IN};
        if (wl_display_flush(a->display) < 0) {
            if (errno != EAGAIN) break;
            fd.events |= G_IO_OUT;
        }
        int timeout = -1;
        if (a->repeat_code >= 0) {
            gint64 remaining = a->repeat_at - g_get_monotonic_time();
            timeout = (int)CLAMP((remaining + 999) / 1000, 0, INT_MAX);
        }
        gint priority, glib_timeout, n;
        g_main_context_acquire(context);
        g_main_context_prepare(context, &priority);
        do {
            n = g_main_context_query(context, priority, &glib_timeout,
                                     (GPollFD *)fds->data, (gint)fds->len);
            if (n <= (gint)fds->len) break;
            g_array_set_size(fds, n);
        } while (TRUE);
        g_array_set_size(fds, n);
        g_array_append_val(fds, fd);
        if (glib_timeout >= 0 && (timeout < 0 || glib_timeout < timeout))
            timeout = glib_timeout;
        int result = g_poll((GPollFD *)fds->data, n + 1, timeout);
        int saved_errno = errno;
        fd = g_array_index(fds, GPollFD, n);
        if (result >= 0 && g_main_context_check(context, priority, (GPollFD *)fds->data, n))
            g_main_context_dispatch(context);
        g_main_context_release(context);
        if (result < 0) {
            if (saved_errno == EINTR) continue;
            break;
        }
        if (fd.revents & (G_IO_ERR | G_IO_HUP | G_IO_NVAL)) break;
        if ((fd.revents & G_IO_IN) && wl_display_dispatch(a->display) < 0) break;
        if (a->repeat_code >= 0 && g_get_monotonic_time() >= a->repeat_at) {
            if (editable(a) && input_key(&a->input, a->rime, a->session, XKB_KEY_BackSpace, false)) {
                publish(a);
                a->repeat_at = g_get_monotonic_time() + 1000000LL / a->repeat_rate;
            } else {
                a->repeat_code = -1;
            }
        }
    }
    return 1;
}

int main(int argc, char **argv) {
    bool check = argc == 2 && !strcmp(argv[1], "--check-engine");
    if (argc != 1 && !check) { fprintf(stderr, "用法：%s [--check-engine]\n", argv[0]); return 2; }
    link_settings_load();
    struct app a = {.scale = 1, .repeat_code = -1, .tap_shift = -1};
    int result = engine_start(&a) ? (check ? engine_check(&a) : run(&a)) : 1;
    clear_status(&a);
    g_clear_handle_id(&a.panel_wait, g_source_remove);
#ifndef LINK_KWIN
    g_clear_handle_id(&a.panel_reposition, g_source_remove);
#endif
    theme_stop(&a.theme);
    if (a.input.jp) japanese_free(a.input.jp);
    panel_content_clear(&a.panel);
    if (a.panel_frame) wl_callback_destroy(a.panel_frame);
    for (unsigned i = 0; i < G_N_ELEMENTS(a.panel_buffers); i++)
        free_panel_buffer(&a.panel_buffers[i]);
    while (a.outputs) {
        struct panel_output *output = a.outputs;
        a.outputs = output->next;
        wl_output_destroy(output->proxy);
        g_free(output);
    }
    if (a.pointer) wl_pointer_destroy(a.pointer);
    if (a.display) wl_display_disconnect(a.display);
    xkb_state_unref(a.keys);
    xkb_context_unref(a.xkb);
    if (a.session) a.rime->destroy_session(a.session);
    if (a.rime) a.rime->finalize();
    return result;
}
