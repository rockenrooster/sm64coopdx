#pragma once
#include <PR/ultratypes.h>
#include <stdbool.h>

// Layout sizes shared by widgets and panels, so menus can switch between a
// compact mouse/keyboard layout and a touch-friendly layout with larger hit
// targets. Values are in DJUI units.

enum DjuiTouchLayoutSetting {
    DJUI_TOUCH_LAYOUT_AUTO,
    DJUI_TOUCH_LAYOUT_ON,
    DJUI_TOUCH_LAYOUT_OFF,
    DJUI_TOUCH_LAYOUT_MAX,
};

// true when menus should use the touch-friendly layout
bool djui_touch_layout(void);

// height of a single-line control row (checkbox, slider, selection box, text box)
f32 djui_metrics_row_height(void);
// height of a regular menu button
f32 djui_metrics_button_height(void);
// space between stacked elements in a menu body
f32 djui_metrics_margin(void);

#define DJUI_ROW_HEIGHT    (djui_metrics_row_height())
#define DJUI_BUTTON_HEIGHT (djui_metrics_button_height())
#define DJUI_MARGIN        (djui_metrics_margin())
// panels place row labels in a 64 unit text box laid out for 32 unit rows;
// this moves them down so they stay centered when rows are taller
#define DJUI_ROW_LABEL_OFFSET ((DJUI_ROW_HEIGHT - 32.0f) * 0.5f)
