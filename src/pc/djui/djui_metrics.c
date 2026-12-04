#include "djui.h"
#include "djui_metrics.h"
#include "pc/configfile.h"

bool djui_touch_layout(void) {
    switch (configDjuiTouchLayout) {
        case DJUI_TOUCH_LAYOUT_ON:  return true;
        case DJUI_TOUCH_LAYOUT_OFF: return false;
        default:
#ifdef TOUCH_CONTROLS
            return true;
#else
            return false;
#endif
    }
}

f32 djui_metrics_row_height(void) {
    return djui_touch_layout() ? 48.0f : 32.0f;
}

f32 djui_metrics_button_height(void) {
    if (djui_touch_layout()) { return 64.0f; }
    return configDjuiThemeCenter ? 50.0f : 64.0f;
}

f32 djui_metrics_margin(void) {
    return 16.0f;
}
