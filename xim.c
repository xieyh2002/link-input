#define _POSIX_C_SOURCE 200809L
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/XKBlib.h>
#include <errno.h>
#include <glib-unix.h>
#include <locale.h>
#include <unistd.h>
#include <stdlib.h>
#include <xcb/xcb.h>
#include <xcb/xcb_aux.h>
#include <xcb-imdkit/encoding.h>
#include <xcb-imdkit/imdkit.h>
#include "emoji.h"
#include "input-mode.h"
#include "panel.h"
#include "theme.h"
#include "x11-panel.h"

typedef struct {
    RimeSessionId session;
    InputState input;
    unsigned shift_key;
    unsigned preedit_chars;
    bool suppress_right_alt;
    bool swallowed[256];
} Context;

typedef struct {
    Display *display;
    xcb_connection_t *connection;
    xcb_im_t *im;
    xcb_window_t root;
    GMainLoop *loop;
    Theme theme;
    xcb_im_input_context_t *focus;
    xcb_im_input_context_t *panel_owner;
} Server;

static RimeApi *rime;

static void free_context(void *data)
{
    Context *c = data;
    if (c->session) rime->destroy_session(c->session);
    if (c->input.jp) japanese_free(c->input.jp);
    g_free(c);
}

static void commit_text(Server *s, xcb_im_input_context_t *ic, const char *text)
{
    size_t length;
    char *encoded = xcb_utf8_to_compound_text(text, strlen(text), &length);
    if (encoded) {
        xcb_im_commit_string(s->im, ic, XCB_XIM_LOOKUP_CHARS, encoded, length, 0);
        free(encoded);
    }
}

static void preedit(Server *s, xcb_im_input_context_t *ic, Context *c, const char *text, int cursor)
{
    if (!(xcb_im_input_context_get_input_style(ic) & XCB_IM_PreeditCallbacks)) return;
    unsigned chars = g_utf8_strlen(text, -1);
    if (!chars && !c->preedit_chars) return;
    size_t length = 0;
    char *encoded = chars ? xcb_utf8_to_compound_text(text, strlen(text), &length) : NULL;
    if ((chars && !encoded) || length > UINT16_MAX) {
        free(encoded);
        return;
    }
    if (!c->preedit_chars) xcb_im_preedit_start_callback(s->im, ic);
    g_autofree uint32_t *feedback = g_new(uint32_t, chars);
    for (unsigned i = 0; i < chars; ++i) feedback[i] = XIMUnderline;
    xcb_im_preedit_draw_fr_t frame = {
        .caret = cursor, .chg_length = c->preedit_chars,
        .status = chars ? 0 : 3,
        .length_of_preedit_string = length,
        .preedit_string = (uint8_t *)encoded,
        .feedback_array = {chars, feedback},
    };
    xcb_im_preedit_draw_callback(s->im, ic, &frame);
    free(encoded);
    if (!chars) xcb_im_preedit_done_callback(s->im, ic);
    c->preedit_chars = chars;
}

static bool caret_position(Server *s, xcb_im_input_context_t *ic, int *x, int *y, int *height)
{
    xcb_window_t window = xcb_im_input_context_get_focus_window(ic);
    if (!window) window = xcb_im_input_context_get_client_window(ic);
    const xcb_im_preedit_attr_t *attr = xcb_im_input_context_get_preedit_attr(ic);
    if (window && attr && (xcb_im_input_context_get_preedit_attr_mask(ic) & XCB_XIM_XNSpotLocation_MASK)) {
        xcb_translate_coordinates_reply_t *pos = xcb_translate_coordinates_reply(s->connection,
            xcb_translate_coordinates(s->connection, window, s->root,
                                      attr->spot_location.x, attr->spot_location.y), NULL);
        if (pos) {
            // GTK places the XIM spot at the bottom of the caret rectangle.
            // Reserve the text line when the popup has to flip above that spot.
            *height = 28;
            *x = pos->dst_x;
            *y = pos->dst_y - *height;
            free(pos);
            return true;
        }
    }
    xcb_query_pointer_reply_t *pos = xcb_query_pointer_reply(s->connection,
        xcb_query_pointer(s->connection, s->root), NULL);
    if (!pos) return false;
    *x = pos->root_x;
    *y = pos->root_y;
    *height = 16;
    free(pos);
    return true;
}

static void hide_candidates(Server *s)
{
    s->panel_owner = NULL;
    x11_panel_hide();
}

static void candidates(Server *s, xcb_im_input_context_t *ic,
                       const char *const *choices, int count, int selected, bool has_next)
{
    int x, y, height;
    if (!count || !caret_position(s, ic, &x, &y, &height)) {
        hide_candidates(s);
        return;
    }
    s->panel_owner = ic;
    x11_panel_show(x, y, height, choices, count, selected, s->theme.dark, has_next);
}

static void publish(Server *s, xcb_im_input_context_t *ic, Context *c)
{
    const char *choices[LINK_MAX_CANDIDATES] = {0};
    if (c->input.mode == INPUT_JAPANESE) {
        g_autofree char *text = japanese_take_commit(c->input.jp);
        if (text && *text) commit_text(s, ic, text);
        const char *reading = japanese_preedit(c->input.jp);
        preedit(s, ic, c, reading, g_utf8_strlen(reading, -1));
        int selected = 0;
        int count = japanese_candidates(c->input.jp, choices, link_settings.candidates, &selected);
        candidates(s, ic, choices, count, selected, japanese_can_advance(c->input.jp));
        return;
    }
    RIME_STRUCT(RimeCommit, commit);
    if (rime->get_commit(c->session, &commit)) {
        preedit(s, ic, c, "", 0);
        commit_text(s, ic, commit.text);
        rime->free_commit(&commit);
    }
    RIME_STRUCT(RimeContext, ctx);
    if (!rime->get_context(c->session, &ctx)) {
        preedit(s, ic, c, "", 0);
        hide_candidates(s);
        return;
    }
    const char *reading = ctx.composition.preedit ? ctx.composition.preedit : "";
    int offset = CLAMP(ctx.composition.cursor_pos, 0, (int)strlen(reading));
    preedit(s, ic, c, reading, g_utf8_pointer_to_offset(reading, reading + offset));
    int count = MIN(ctx.menu.num_candidates, link_settings.candidates);
    for (int i = 0; i < count; ++i) choices[i] = ctx.menu.candidates[i].text;
    candidates(s, ic, choices, count, ctx.menu.highlighted_candidate_index, !ctx.menu.is_last_page);
    rime->free_context(&ctx);
}

static Server *server;

static void panel_clicked(int action)
{
    Server *s = server;
    xcb_im_input_context_t *ic = s->panel_owner;
    if (!ic || s->focus != ic) return;
    Context *c = xcb_im_input_context_get_data(ic);
    if (c && c->session && input_panel_action(&c->input, rime, c->session, action)) {
        publish(s, ic, c);
        xcb_flush(s->connection);
    }
}

static void repaint(gpointer data)
{
    Server *s = data;
    xcb_im_input_context_t *ic = s->panel_owner;
    if (!ic || s->focus != ic) return;
    Context *c = xcb_im_input_context_get_data(ic);
    if (c && c->session) {
        publish(s, ic, c);
        xcb_flush(s->connection);
    }
}

static void reset(Server *s, xcb_im_input_context_t *ic, Context *c)
{
    input_clear(&c->input, rime, c->session);
    memset(c->swallowed, 0, sizeof c->swallowed);
    c->shift_key = 0;
    c->suppress_right_alt = false;
    preedit(s, ic, c, "", 0);
    if (s->focus == ic) hide_candidates(s);
}

static bool handle_key(Server *s, xcb_im_input_context_t *ic, Context *c, xcb_key_press_event_t *event)
{
    unsigned code = event->detail;
    if ((event->response_type & 127) == XCB_KEY_RELEASE) {
        if (c->shift_key == code) {
            c->shift_key = 0;
            if (input_cycle(&c->input, rime, c->session)) publish(s, ic, c);
        }
        if (c->suppress_right_alt && XkbKeycodeToKeysym(s->display, code, 0, 0) == XK_Alt_R)
            c->suppress_right_alt = false;
        bool swallowed = c->swallowed[code];
        c->swallowed[code] = false;
        return swallowed;
    }
    XKeyEvent key = {
        .type = KeyPress, .display = s->display, .keycode = code,
        .state = event->state, .window = event->event,
    };
    KeySym sym;
    char ignored[8];
    XLookupString(&key, ignored, sizeof ignored, &sym, NULL);
    unsigned mods = key.state & (ControlMask | ShiftMask | Mod1Mask | Mod4Mask);
    c->shift_key = 0;
    // keyd may release right Alt with a synthetic Ctrl tap before emitting
    // the remapped key. Letting those presses through can reset Electron's preedit.
    if (sym == XK_Alt_R && !c->input.english && !(mods & ~ShiftMask)) {
        c->suppress_right_alt = true;
        c->swallowed[code] = true;
        return true;
    }
    if (sym == XK_Control_L && c->suppress_right_alt && (mods & ~ShiftMask) == Mod1Mask) {
        c->swallowed[code] = true;
        return true;
    }
    if (sym == XK_Shift_L || sym == XK_Shift_R) {
        if (!mods) c->shift_key = code;
        return false;
    }
    bool handled = false;
    if (mods == ControlMask && sym == XK_space) {
        handled = input_cycle(&c->input, rime, c->session) != NULL;
    } else if (mods == (ControlMask | Mod1Mask) && sym >= XK_1 && sym <= XK_3) {
        handled = input_select(&c->input, rime, c->session, (InputMode)(sym - XK_1));
    } else if (!(mods & ~ShiftMask)) {
        handled = input_key(&c->input, rime, c->session, sym, mods & ShiftMask);
    }
    if (handled) publish(s, ic, c);
    c->swallowed[code] = handled;
    return handled;
}

static void dispatch(xcb_im_t *im, xcb_im_client_t *client, xcb_im_input_context_t *ic,
                     const xcb_im_packet_header_fr_t *header, void *frame, void *arg, void *data)
{
    Server *s = data;
    if (!ic) return;
    Context *c = xcb_im_input_context_get_data(ic);
    switch (header->major_opcode) {
    case XCB_XIM_CREATE_IC:
        c = g_new0(Context, 1);
        c->session = rime->create_session();
        if (c->session && input_select_rime(rime, c->session, input_full_schema()))
            input_apply_initial(&c->input, rime, c->session);
        xcb_im_input_context_set_data(ic, c, free_context);
        break;
    case XCB_XIM_SET_IC_FOCUS:
        if (s->panel_owner && s->panel_owner != ic) hide_candidates(s);
        s->focus = ic;
        break;
    case XCB_XIM_UNSET_IC_FOCUS:
    case XCB_XIM_RESET_IC:
        if (c) reset(s, ic, c);
        if (header->major_opcode == XCB_XIM_UNSET_IC_FOCUS && s->focus == ic)
            s->focus = NULL;
        break;
    case XCB_XIM_DESTROY_IC:
        if (s->focus == ic) {
            s->focus = NULL;
            hide_candidates(s);
        }
        break;
    case XCB_XIM_SET_IC_VALUES:
        if (s->focus == ic && s->panel_owner == ic) {
            int x, y, height;
            if (caret_position(s, ic, &x, &y, &height))
                x11_panel_move(x, y, height);
        }
        break;
    case XCB_XIM_FORWARD_EVENT:
        if (s->panel_owner && s->panel_owner != ic) hide_candidates(s);
        s->focus = ic;
        if (!c || !c->session || !handle_key(s, ic, c, arg))
            xcb_im_forward_event(im, ic, arg);
        break;
    }
}

static gboolean read_x11(gint fd, GIOCondition condition, gpointer data)
{
    Server *s = data;
    xcb_generic_event_t *event;
    while ((event = xcb_poll_for_event(s->connection))) {
        xcb_im_filter_event(s->im, event);
        free(event);
    }
    if (xcb_connection_has_error(s->connection) || (condition & (G_IO_HUP | G_IO_ERR)))
        g_main_loop_quit(s->loop);
    return G_SOURCE_CONTINUE;
}

int main(void)
{
    setlocale(LC_ALL, "");
    link_settings_load();
    const char *data_dir = g_getenv("LINKINPUT_XIM_DATA_DIR");
    if (data_dir && !g_path_is_absolute(data_dir)) {
        g_printerr("LINKINPUT_XIM_DATA_DIR 必须是绝对路径。\n");
        return 1;
    }
    const char *desktop_data = g_get_user_data_dir();
    g_autofree char *data = data_dir ? g_strdup(data_dir)
                                    : g_build_filename(desktop_data, "linkinput", "rime-xim", NULL);
    if (g_mkdir_with_parents(data, 0700) < 0) return 1;
    const char *phrases = g_getenv("LINKINPUT_XIM_PHRASES");
    g_autofree char *shared_phrases = NULL;
    if (!phrases) {
        shared_phrases = g_build_filename(desktop_data, "linkinput", "rime-ibus", "custom_phrase.txt", NULL);
        phrases = shared_phrases;
    }
    if (g_path_is_absolute(phrases)) {
        g_autofree char *path = g_build_filename(data, "custom_phrase.txt", NULL);
        if (symlink(phrases, path) < 0 && errno != EEXIST)
            g_warning("无法连接 XIM 自定义短语：%s", g_strerror(errno));
    }
    gboolean changed = FALSE;
    if (!input_prepare_defaults(data, &changed)) return 1;
    g_autoptr(GError) error = NULL;
    if (!emoji_prepare(data, input_full_schema(), &changed, &error)) {
        g_warning("无法部署表情候选：%s", error->message);
        return 1;
    }
    gboolean double_changed = FALSE;
    if (!emoji_prepare(data, DOUBLE_PINYIN, &double_changed, &error)) {
        g_warning("无法部署双拼表情候选：%s", error->message);
        return 1;
    }
    rime = rime_get_api();
    RIME_STRUCT(RimeTraits, traits);
    traits.app_name = "rime.linkinput-xim";
    const char *shared = g_getenv("LINKINPUT_RIME_DATA");
    traits.shared_data_dir = shared ? shared : "/usr/share/rime-data";
    traits.user_data_dir = data;
    traits.min_log_level = 2;
    rime->setup(&traits);
    rime->initialize(&traits);
    if (rime->start_maintenance(changed)) rime->join_maintenance_thread();
    input_deploy_double(rime, traits.shared_data_dir, data, changed || double_changed);

    Server s = {.display = XOpenDisplay(NULL)};
    int screen_number;
    s.connection = xcb_connect(NULL, &screen_number);
    xcb_screen_t *screen = xcb_aux_get_screen(s.connection, screen_number);
    if (!s.display || !screen) {
        g_printerr("XIM 无法连接到 X11 显示。\n");
        return 1;
    }
    s.root = screen->root;
    xcb_window_t window = xcb_generate_id(s.connection);
    xcb_create_window(s.connection, XCB_COPY_FROM_PARENT, window, s.root, 0, 0, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, 0, NULL);
    uint32_t style_values[] = {
        XCB_IM_PreeditCallbacks | XCB_IM_StatusNothing,
        XCB_IM_PreeditPosition | XCB_IM_StatusNothing,
        XCB_IM_PreeditNothing | XCB_IM_StatusNothing,
        XCB_IM_PreeditNothing | XCB_IM_StatusNone,
    };
    char *encoding_values[] = {"COMPOUND_TEXT"};
    xcb_im_styles_t styles = {G_N_ELEMENTS(style_values), style_values};
    xcb_im_encodings_t encodings = {G_N_ELEMENTS(encoding_values), encoding_values};
    xcb_compound_text_init();
    s.im = xcb_im_create(s.connection, screen_number, window, "link", XCB_IM_ALL_LOCALES,
                         &styles, NULL, NULL, &encodings, XCB_EVENT_MASK_KEY_PRESS |
                         XCB_EVENT_MASK_KEY_RELEASE, dispatch, &s);
    if (!s.im || !xcb_im_open_im(s.im)) {
        g_printerr("无法注册 Link XIM 输入法。\n");
        return 1;
    }
    s.loop = g_main_loop_new(NULL, FALSE);
    server = &s;
    x11_panel_set_action_handler(panel_clicked);
    theme_start(&s.theme, repaint, &s);
    g_printerr("Link 已注册 XIM 输入法。\n");
    guint source = g_unix_fd_add(xcb_get_file_descriptor(s.connection),
                                 G_IO_IN | G_IO_ERR | G_IO_HUP, read_x11, &s);
    read_x11(0, G_IO_IN, &s);
    g_main_loop_run(s.loop);
    g_source_remove(source);
    theme_stop(&s.theme);
    x11_panel_close();
    xcb_im_close_im(s.im);
    xcb_im_destroy(s.im);
    g_main_loop_unref(s.loop);
    xcb_disconnect(s.connection);
    XCloseDisplay(s.display);
    rime->finalize();
    return 0;
}
