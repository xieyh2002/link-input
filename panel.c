#include "panel.h"
#include "settings.h"

#include <cairo.h>
#include <math.h>
#include <pango/pangocairo.h>

enum {
    MARGIN = 2, ITEM_HEIGHT = 31, ITEM_GAP = 2,
    NUMBER_GAP = 3,
    FLOAT_SHADOW = 0, FLOAT_RADIUS = 9, FLOAT_INSET = 4, FLOAT_GAP = 2,
    FLOAT_INNER = FLOAT_SHADOW + FLOAT_INSET,
    FLOAT_NEXT_WIDTH = 31, FLOAT_SETTINGS_WIDTH = 32,
    FLOAT_CONTROLS_WIDTH = FLOAT_NEXT_WIDTH + FLOAT_SETTINGS_WIDTH,
};

bool panel_content_update(PanelContent *content, const char *const *items,
                          int count, int selected, double scale, bool dark, bool has_next)
{
    bool choices_changed = content->count != count || content->selected != selected;
    bool changed = content->scale != scale || content->dark != dark ||
                   content->has_next != has_next;
    for (int i = 0; i < MAX(count, content->count); i++) {
        const char *item = i < count ? items[i] : NULL;
        if (!g_strcmp0(content->items[i], item)) continue;
        g_free(content->items[i]);
        content->items[i] = g_strdup(item);
        choices_changed = true;
    }
    if (choices_changed || content->has_next != has_next) {
        content->browse_from = -1;
        content->browse_origin = 0;
    }
    content->count = count;
    content->selected = selected;
    content->scale = scale;
    content->dark = dark;
    content->has_next = has_next;
    return changed || choices_changed;
}

void panel_content_clear(PanelContent *content)
{
    panel_content_update(content, NULL, 0, 0, 0, false, false);
}

static PangoLayout *new_layout(cairo_t *cr, int font_size)
{
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_from_string("Noto Sans CJK SC, Noto Color Emoji, HanaMinB, BabelStone Han");
    pango_font_description_set_size(font, font_size * PANGO_SCALE);
    pango_layout_set_font_description(layout, font);
    pango_font_description_free(font);
    pango_layout_set_single_paragraph_mode(layout, TRUE);
    return layout;
}

static int item_height(void)
{
    return ITEM_HEIGHT + 2 * (link_settings.font_size - LINK_DEFAULT_FONT_SIZE);
}

static int measure(PangoLayout *layout, const char *text)
{
    int width;
    pango_layout_set_text(layout, text, -1);
    pango_layout_get_pixel_size(layout, &width, NULL);
    return width;
}

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r)
{
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 1.5 * G_PI);
    cairo_close_path(cr);
}

static unsigned color_brightness(uint32_t rgb)
{
    return 299 * ((rgb >> 16) & 255) + 587 * ((rgb >> 8) & 255) + 114 * (rgb & 255);
}

/* Foreground that stays readable on top of a filled selection rectangle. */
static uint32_t highlight_text(uint32_t selected)
{
    return color_brightness(selected) > 165000 ? 0x151923 : 0xffffff;
}

/* Blend a towards b by t in [0, 1] to derive secondary tones from a palette. */
static uint32_t mix_color(uint32_t a, uint32_t b, double t)
{
    uint32_t mixed = 0;
    for (int shift = 16; shift >= 0; shift -= 8) {
        double from = (a >> shift) & 255, to = (b >> shift) & 255;
        mixed |= (uint32_t)CLAMP(from + (to - from) * t + 0.5, 0, 255) << shift;
    }
    return mixed;
}

static void classic_size(PangoLayout *text, const PanelContent *content, PanelLayout *layout)
{
    bool status = content->selected == PANEL_STATUS;
    int inset = link_settings.standard_spacing ? 4 : 2;
    int item_pad = link_settings.standard_spacing ? 8 : 6;
    layout->width = 2 * (MARGIN + inset) + (status ? 0 : item_pad);
    layout->height = item_height() + 2 * (MARGIN + inset);
    for (int i = 0; i < content->count; ++i) {
        char number[16];
        g_snprintf(number, sizeof number, "%d.", i + 1);
        layout->width += (i ? ITEM_GAP : 0) + 2 * item_pad + (status ? 0 : measure(text, number) + NUMBER_GAP)
                         + measure(text, content->items[i]);
    }
}

static int number_font_size(void)
{
    return MAX(8, link_settings.font_size - 3);
}

static int prefix_bytes(PangoLayout *layout, const char *text, int graphemes)
{
    int count;
    const PangoLogAttr *attrs = pango_layout_get_log_attrs_readonly(layout, &count);
    for (int i = 1; i < count - 1; i++)
        if (attrs[i].is_cursor_position && --graphemes == 0)
            return g_utf8_offset_to_pointer(text, i) - text;
    return 0;
}

static int minimum_text_width(PangoLayout *layout, const char *text, int graphemes)
{
    int width = measure(layout, text);
    int bytes = prefix_bytes(layout, text, graphemes);
    if (!bytes) return width;
    g_autofree char *prefix = g_strdup_printf("%.*s…", bytes, text);
    return MIN(width, measure(layout, prefix));
}

static void floating_size(PangoLayout *text, PangoLayout *numbers, const PanelContent *content,
                          int max_width, PanelLayout *layout)
{
    layout->height = MAX(26, item_height() - 4) + 2 * FLOAT_INNER;
    layout->item_padding = link_settings.standard_spacing ? 7 : 5;
    layout->number_width = measure(numbers, "9");
    int item_overhead = 2 * layout->item_padding + layout->number_width + NUMBER_GAP + FLOAT_GAP;
    int budget = MAX(max_width - 2 * FLOAT_INNER - FLOAT_CONTROLS_WIDTH, FLOAT_GAP + 1);
    int preferred = CLAMP(content->selected, 0, content->count - 1);

    int minimum[LINK_MAX_CANDIDATES];
    int first = 0, end = content->count;
    int total = 0, minimum_total = 0;
    for (int i = 0; i < end; i++) {
        int natural = MIN(budget, measure(text, content->items[i]) + item_overhead);
        layout->item_widths[i] = natural;
        total += natural;
    }
    if (total > budget) {
        for (int i = 0; i < end; i++) {
            int graphemes = i == preferred || i == content->browse_from ? 2 : 1;
            minimum[i] = MIN(layout->item_widths[i],
                             item_overhead + minimum_text_width(text, content->items[i], graphemes));
            minimum_total += minimum[i];
        }
    } else {
        for (int i = 0; i < end; i++) minimum[i] = layout->item_widths[i];
        minimum_total = total;
    }

    int limit = content->count;
    bool browsing = minimum_total > budget && content->browse_from >= 0;
    if (browsing) {
        preferred = CLAMP(content->browse_from, 0, end - 1);
        /* On returning to the head, stop before the first range already seen. */
        if (preferred < content->browse_origin) limit = content->browse_origin;
        while (end > limit) {
            int i = --end;
            total -= layout->item_widths[i];
            minimum_total -= minimum[i];
            layout->item_widths[i] = 0;
        }
        for (; first < preferred; first++) {
            total -= layout->item_widths[first];
            minimum_total -= minimum[first];
            layout->item_widths[first] = 0;
        }
    }

    while (minimum_total > budget && end - first > 1) {
        int i = preferred - first > end - 1 - preferred ? first++ : --end;
        total -= layout->item_widths[i];
        minimum_total -= minimum[i];
        layout->item_widths[i] = 0;
    }

    int origin = browsing ? content->browse_origin : first;
    layout->browse_origin = origin;
    if (end < limit) {
        layout->browse_next = end;
    } else if (limit < content->count) {
        if (!content->has_next) layout->browse_next = origin;
    } else if (origin > 0 || (first > 0 && !content->has_next)) {
        layout->browse_next = 0;
    }

    int excess = MAX(0, total - budget);
    int shrinkable = total - minimum_total;
    int used = 0;
    for (int i = first; i < end; i++) {
        int room = layout->item_widths[i] - minimum[i];
        int shrink = shrinkable ? (gint64)excess * room / shrinkable : 0;
        excess -= shrink;
        shrinkable -= room;
        layout->item_widths[i] -= shrink + FLOAT_GAP;
        used += layout->item_widths[i] + FLOAT_GAP;
    }
    if (end - first == 1) {
        const char *word = content->items[first];
        int available = layout->item_widths[first] + FLOAT_GAP - item_overhead;
        if (available > 0 && available < minimum_text_width(text, word, 1)) {
            /* A recognizable first grapheme is more useful than a lone ellipsis. */
            pango_layout_set_text(text, word, -1);
            int bytes = prefix_bytes(text, word, 1);
            if (bytes) {
                g_autofree char *prefix = g_strndup(word, bytes);
                if (measure(text, prefix) <= available) layout->clipped_prefix_bytes = bytes;
            }
        }
    }
    layout->controls_x = FLOAT_INNER + used;
    layout->width = layout->controls_x + FLOAT_CONTROLS_WIDTH + FLOAT_INNER;
}

void panel_layout(PanelLayout *layout, const PanelContent *content, double scale, int max_width)
{
    *layout = (PanelLayout){
        .floating = link_settings.panel_style == LINK_PANEL_FLOATING &&
                    content->selected != PANEL_STATUS && content->count > 0,
        .has_next = content->has_next,
        .browse_next = -1,
    };
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *cr = cairo_create(surface);
    cairo_scale(cr, scale, scale);
    g_autoptr(PangoLayout) text = new_layout(cr, link_settings.font_size);

    if (layout->floating) {
        g_autoptr(PangoLayout) numbers = new_layout(cr, number_font_size());
        floating_size(text, numbers, content, max_width, layout);
    } else {
        classic_size(text, content, layout);
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
}

static void label(cairo_t *cr, PangoLayout *layout, const char *text, int x, int y, int row_height)
{
    int height;
    pango_layout_set_text(layout, text, -1);
    pango_layout_get_pixel_size(layout, NULL, &height);
    cairo_move_to(cr, x, y + (row_height - height) / 2.0);
    pango_cairo_show_layout(cr, layout);
}

static void classic_draw(cairo_t *cr, const PanelLayout *geometry, const PanelContent *content)
{
    int width = geometry->width, height = geometry->height;
    int selected = content->selected;
    const char *const *candidates = (const char *const *)content->items;

    rounded(cr, MARGIN, MARGIN, width - 2 * MARGIN, height - 2 * MARGIN, 11);
    const LinkPalette *palette = link_palette(content->dark);
    link_color(cr, palette->background);
    cairo_fill(cr);

    g_autoptr(PangoLayout) layout = new_layout(cr, link_settings.font_size);
    int inset = link_settings.standard_spacing ? 4 : 2;
    int item_pad = link_settings.standard_spacing ? 8 : 6;
    int x = MARGIN + inset, y = MARGIN + inset;
    for (int i = 0; i < content->count; ++i) {
        int text_width = measure(layout, candidates[i]);
        char number[16];
        g_snprintf(number, sizeof number, "%d.", i + 1);
        int number_width = selected == PANEL_STATUS ? 0 : measure(layout, number) + NUMBER_GAP;
        int item_width = 2 * item_pad + number_width + text_width;
        if (i == selected) {
            int left = i == 0 ? MARGIN : x - ITEM_GAP / 2;
            int right = i == content->count - 1 ? width - MARGIN : x + item_width + ITEM_GAP / 2;
            cairo_save(cr);
            rounded(cr, MARGIN, MARGIN, width - 2 * MARGIN, height - 2 * MARGIN, 11);
            cairo_clip(cr);
            cairo_rectangle(cr, left, MARGIN, right - left, height - 2 * MARGIN);
            link_color(cr, palette->selected);
            cairo_fill(cr);
            cairo_restore(cr);
        }

        uint32_t on_selected = highlight_text(palette->selected);
        link_color(cr, i == selected ? on_selected : palette->text);
        if (selected != PANEL_STATUS) label(cr, layout, number, x + item_pad, y, item_height());
        label(cr, layout, candidates[i], x + item_pad + number_width, y, item_height());
        x += item_width + ITEM_GAP;
    }

    rounded(cr, MARGIN, MARGIN, width - 2 * MARGIN, height - 2 * MARGIN, 11);
    link_color(cr, palette->border);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
}

/* Keep one baseline per font size, even when emoji change the line metrics. */
static double centered_baseline(PangoLayout *layout, const char *sample, double center_y)
{
    PangoRectangle ink;
    pango_layout_set_text(layout, sample, -1);
    pango_layout_get_extents(layout, &ink, NULL);
    return center_y + (pango_layout_get_baseline(layout) - ink.y - ink.height / 2.0) / PANGO_SCALE;
}

static void floating_label(cairo_t *cr, PangoLayout *layout, const char *text, int x, double baseline)
{
    pango_layout_set_text(layout, text, -1);
    cairo_move_to(cr, x, baseline - (double)pango_layout_get_baseline(layout) / PANGO_SCALE);
    pango_cairo_show_layout(cr, layout);
}

static void floating_draw(cairo_t *cr, const PanelLayout *layout, const PanelContent *content)
{
    int w = layout->width - 2 * FLOAT_SHADOW, h = layout->height - 2 * FLOAT_SHADOW;
    const LinkPalette *palette = link_palette(content->dark);
    /* Secondary foregrounds derived from the palette keep both themes readable. */
    uint32_t secondary = mix_color(palette->background, palette->text, 0.55);
    uint32_t faint = mix_color(palette->background, palette->text, 0.28);
    uint32_t divider = mix_color(palette->background, palette->border, 0.55);
    uint32_t on_selected = highlight_text(palette->selected);
    rounded(cr, FLOAT_SHADOW, FLOAT_SHADOW, w, h, FLOAT_RADIUS);
    link_color(cr, palette->background);
    cairo_fill(cr);

    g_autoptr(PangoLayout) text = new_layout(cr, link_settings.font_size);
    g_autoptr(PangoLayout) numbers = new_layout(cr, number_font_size());
    double center_y = layout->height / 2.0;
    double text_baseline = centered_baseline(text, "中", center_y);
    double number_baseline = centered_baseline(numbers, "0123456789", center_y);
    pango_layout_set_ellipsize(text, PANGO_ELLIPSIZE_END);
    int x = FLOAT_INNER, row_height = layout->height - 2 * FLOAT_INNER;
    for (int i = 0; i < content->count; i++) {
        int item_width = layout->item_widths[i];
        if (!item_width) continue;
        bool selected = i == content->selected;
        if (selected) {
            rounded(cr, x, FLOAT_INNER, item_width, row_height, MIN(6, item_width / 2.0));
            link_color(cr, palette->selected);
            cairo_fill(cr);
        }
        char number[] = {(char)('1' + i), '\0'};
        int text_x = x + layout->item_padding;
        cairo_save(cr);
        cairo_rectangle(cr, x, FLOAT_INNER, item_width, row_height);
        cairo_clip(cr);
        link_color(cr, selected ? on_selected : secondary);
        floating_label(cr, numbers, number, text_x, number_baseline);
        text_x += layout->number_width + NUMBER_GAP;
        int text_width = x + item_width - layout->item_padding - text_x;
        if (text_width > 0) {
            pango_layout_set_width(text, text_width * PANGO_SCALE);
            link_color(cr, selected ? on_selected : palette->text);
            g_autofree char *prefix = layout->clipped_prefix_bytes
                ? g_strndup(content->items[i], layout->clipped_prefix_bytes) : NULL;
            floating_label(cr, text, prefix ? prefix : content->items[i], text_x, text_baseline);
        }
        cairo_restore(cr);
        x += item_width + FLOAT_GAP;
    }

    double arrow_x = layout->controls_x + FLOAT_NEXT_WIDTH / 2.0;
    link_color(cr, layout->has_next || layout->browse_next >= 0 ? secondary : faint);
    cairo_set_line_width(cr, 1.35);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, arrow_x - 5, center_y - 2);
    cairo_line_to(cr, arrow_x, center_y + 3);
    cairo_line_to(cr, arrow_x + 5, center_y - 2);
    cairo_stroke(cr);

    x = layout->controls_x + FLOAT_NEXT_WIDTH;
    link_color(cr, divider);
    cairo_set_line_width(cr, 1);
    cairo_move_to(cr, x + 0.5, center_y - 11);
    cairo_line_to(cr, x + 0.5, center_y + 11);
    cairo_stroke(cr);

    /* Draw the settings shortcut symbol without depending on a symbol font. */
    link_color(cr, secondary);
    double icon_x = x + FLOAT_SETTINGS_WIDTH / 2.0;
    cairo_set_line_width(cr, 1.1);
    const double inner = 2.3, outer = 4.5, radius = outer - inner;
    cairo_move_to(cr, icon_x - inner, center_y - outer);
    cairo_arc_negative(cr, icon_x - outer, center_y - outer, radius, 0, -1.5 * G_PI);
    cairo_line_to(cr, icon_x + outer, center_y - inner);
    cairo_arc_negative(cr, icon_x + outer, center_y - outer, radius, G_PI / 2, -G_PI);
    cairo_line_to(cr, icon_x + inner, center_y + outer);
    cairo_arc_negative(cr, icon_x + outer, center_y + outer, radius, G_PI, -G_PI / 2);
    cairo_line_to(cr, icon_x - outer, center_y + inner);
    cairo_arc_negative(cr, icon_x - outer, center_y + outer, radius, -G_PI / 2, -2 * G_PI);
    cairo_close_path(cr);
    cairo_stroke(cr);

    /* Subtle hairline edge replaces the outer shadow halo across both themes. */
    rounded(cr, FLOAT_SHADOW + 0.5, FLOAT_SHADOW + 0.5, w - 1, h - 1, FLOAT_RADIUS - 0.5);
    link_color(cr, divider);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
}

void panel_draw(unsigned char *pixels, const PanelLayout *layout, int stride,
                double scale, const PanelContent *content)
{
    cairo_surface_t *surface = cairo_image_surface_create_for_data(
        pixels, CAIRO_FORMAT_ARGB32, ceil(layout->width * scale), ceil(layout->height * scale), stride);
    cairo_t *cr = cairo_create(surface);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_scale(cr, scale, scale);

    if (layout->floating) floating_draw(cr, layout, content);
    else classic_draw(cr, layout, content);

    cairo_destroy(cr);
    cairo_surface_destroy(surface);
}

bool panel_input_bounds(const PanelLayout *layout, int *x, int *y, int *width, int *height)
{
    if (!layout->floating) return false;
    *x = *y = FLOAT_SHADOW;
    *width = layout->width - 2 * FLOAT_SHADOW;
    *height = layout->height - 2 * FLOAT_SHADOW;
    return true;
}

int panel_action_at(const PanelLayout *layout, double x, double y)
{
    if (!layout->floating || y < FLOAT_INNER || y >= layout->height - FLOAT_INNER ||
        x < FLOAT_INNER || x >= layout->width - FLOAT_INNER)
        return PANEL_NO_ACTION;
    int left = FLOAT_INNER;
    for (int i = 0; i < LINK_MAX_CANDIDATES; i++) {
        int width = layout->item_widths[i];
        if (!width) continue;
        if (x >= left && x < left + width) return i;
        left += width + FLOAT_GAP;
    }
    if (x >= layout->controls_x + FLOAT_NEXT_WIDTH) return PANEL_SETTINGS;
    if (x < layout->controls_x) return PANEL_NO_ACTION;
    if (layout->browse_next >= 0) return PANEL_BROWSE;
    return layout->has_next ? PANEL_NEXT : PANEL_NO_ACTION;
}

void panel_browse(PanelContent *content, const PanelLayout *layout)
{
    content->browse_from = layout->browse_next;
    content->browse_origin = layout->browse_origin;
}

#ifdef PANEL_PREVIEW
int main(int argc, char **argv)
{
    link_settings_load();
    bool dark = argc > 1 && g_str_equal(argv[1], "--dark");
    const char *candidates[] = {"开心", "😄", "😃", "开新", "开", "𫔭", "凯"};
    const int scale = 2, count = G_N_ELEMENTS(candidates);
    PanelContent content = {0};
    PanelLayout layout;
    panel_content_update(&content, candidates, count, 0, scale, dark, true);
    panel_layout(&layout, &content, scale, 1280);
    cairo_surface_t *surface = cairo_image_surface_create(
        CAIRO_FORMAT_ARGB32, layout.width * scale, layout.height * scale);
    panel_draw(cairo_image_surface_get_data(surface), &layout,
               cairo_image_surface_get_stride(surface), scale, &content);
    panel_content_clear(&content);
    cairo_surface_mark_dirty(surface);
    cairo_status_t status = cairo_surface_write_to_png(surface, dark ? "panel-preview-dark.png" : "panel-preview.png");
    cairo_surface_destroy(surface);
    return status != CAIRO_STATUS_SUCCESS;
}
#endif
