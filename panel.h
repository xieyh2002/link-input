#ifndef PANEL_H
#define PANEL_H

#include <stdbool.h>
#include "settings.h"

enum {
    PANEL_STATUS = -2,
    PANEL_NO_ACTION = -1,
    PANEL_NEXT = LINK_MAX_CANDIDATES,
    PANEL_SETTINGS,
    PANEL_BROWSE,
};

typedef struct {
    char *items[LINK_MAX_CANDIDATES];
    int count, selected, browse_from, browse_origin;
    double scale;
    bool dark, has_next;
} PanelContent;

typedef struct {
    int width, height;
    int item_widths[LINK_MAX_CANDIDATES];
    int number_width, item_padding, controls_x, browse_next, browse_origin;
    int clipped_prefix_bytes;
    bool floating, has_next;
} PanelLayout;

bool panel_content_update(PanelContent *content, const char *const *items,
                          int count, int selected, double scale, bool dark, bool has_next);
void panel_content_clear(PanelContent *content);

void panel_layout(PanelLayout *layout, const PanelContent *content, double scale, int max_width);
void panel_draw(unsigned char *pixels, const PanelLayout *layout, int stride,
                double scale, const PanelContent *content);
bool panel_input_bounds(const PanelLayout *layout, int *x, int *y, int *width, int *height);
int panel_action_at(const PanelLayout *layout, double x, double y);
void panel_browse(PanelContent *content, const PanelLayout *layout);

#endif
