static void keyboard_enter(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                           struct wl_surface *surface, struct wl_array *pressed) {}
static void keyboard_leave(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                           struct wl_surface *surface) {}
static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keymap, .enter = keyboard_enter, .leave = keyboard_leave,
    .key = key, .modifiers = modifiers, .repeat_info = repeat,
};

static void reset_composition(struct app *a) {
    a->repeat_code = a->tap_shift = -1;
    input_clear(&a->input, a->rime, a->session);
    hide(a);
}
static void surrounding(void *data, struct zwp_input_method_context_v1 *context,
                        const char *text, uint32_t cursor, uint32_t anchor) {}
static void context_reset(void *data, struct zwp_input_method_context_v1 *context) {
    struct app *a = data;
    if (a->context != context) return;
    if (editable(a)) send_preedit(a, "", 0);
    reset_composition(a);
}
static void content(void *data, struct zwp_input_method_context_v1 *context,
                    uint32_t hint, uint32_t purpose) {
    struct app *a = data;
    if (a->context != context) return;
    a->hint = hint;
    a->purpose = purpose;
    if (!editable(a)) reset_composition(a);
}
static void invoke_action(void *data, struct zwp_input_method_context_v1 *context,
                          uint32_t button, uint32_t index) {}
static void commit_state(void *data, struct zwp_input_method_context_v1 *context, uint32_t serial) {
    struct app *a = data;
    if (a->context == context) a->serial = serial;
}
static void preferred_language(void *data, struct zwp_input_method_context_v1 *context,
                               const char *language) {}
static const struct zwp_input_method_context_v1_listener context_listener = {
    surrounding, context_reset, content, invoke_action, commit_state, preferred_language,
};

static void release_context(struct app *a) {
    a->active = false;
    reset_composition(a);
    if (a->grab) {
        if (wl_keyboard_get_version(a->grab) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
            wl_keyboard_release(a->grab);
        else
            wl_keyboard_destroy(a->grab);
        a->grab = NULL;
    }
    if (a->context) {
        zwp_input_method_context_v1_destroy(a->context);
        a->context = NULL;
    }
    g_clear_pointer(&a->keys, xkb_state_unref);
    memset(a->consumed, 0, sizeof a->consumed);
    memset(a->forwarded, 0, sizeof a->forwarded);
}
static void activate(void *data, struct zwp_input_method_v1 *im,
                     struct zwp_input_method_context_v1 *context) {
    struct app *a = data;
    if (a->context) release_context(a);
    a->context = context;
    a->hint = a->purpose = a->serial = 0;
    a->active = true;
    zwp_input_method_context_v1_add_listener(context, &context_listener, a);
    /* After restarting, KWin can activate before sending a new commit_state. */
    a->repeat_rate = 0;
    a->grab = zwp_input_method_context_v1_grab_keyboard(context);
    wl_keyboard_add_listener(a->grab, &keyboard_listener, a);
}
static void deactivate(void *data, struct zwp_input_method_v1 *im,
                       struct zwp_input_method_context_v1 *context) {
    struct app *a = data;
    if (a->context == context) release_context(a);
}
static const struct zwp_input_method_v1_listener im_listener = {activate, deactivate};
