#pragma once
#include <PR/ultratypes.h>
#include <stdbool.h>

// Event-based pointer input for DJUI.
//
// Platform layers (SDL, DXGI, the Android touchscreen controller) push pointer
// events here as they arrive. DJUI drains them in order during
// djui_interactable_update(), so a press and release that happen within the
// same 30hz tick still produce a click (polling the button state would miss it).

enum DjuiInputDevice {
    DJUI_INPUT_NONE,
    DJUI_INPUT_MOUSE,
    DJUI_INPUT_TOUCH,
    DJUI_INPUT_KEYBOARD,
    DJUI_INPUT_GAMEPAD,
};

enum DjuiPointerType {
    DJUI_POINTER_DOWN,
    DJUI_POINTER_MOVE,
    DJUI_POINTER_UP,
    DJUI_POINTER_CANCEL,
};

struct DjuiPointerEvent {
    enum DjuiPointerType type;
    enum DjuiInputDevice device;
    s64 id;
    f32 x;    // window pixels, already adjusted for the 4:3 offset
    f32 y;
    f64 time; // clock_elapsed_f64() when the event arrived
};

// window-pixel coordinates (mouse, or touch delivered as mouse messages)
void djui_input_pointer_event(enum DjuiPointerType type, enum DjuiInputDevice device, s64 id, f32 windowX, f32 windowY);
// normalized 0..1 window coordinates (SDL finger events)
void djui_input_touch_event(enum DjuiPointerType type, s64 id, f32 normX, f32 normY);
// true if a touch at these normalized coordinates lands on the open menu panel
bool djui_input_touch_over_menu(f32 normX, f32 normY);
// ask DJUI to go back one panel (mouse back button), handled on the next update
void djui_input_request_back(void);

bool djui_input_pop_pointer_event(struct DjuiPointerEvent* out);
bool djui_input_consume_back_request(void);
void djui_input_clear(void);

void djui_input_set_last_device(enum DjuiInputDevice device);
enum DjuiInputDevice djui_input_last_device(void);
bool djui_input_using_touch(void);

// physical size helpers, based on the display DPI and the current DJUI scale
f32 djui_input_get_dpi(void);
f32 djui_input_mm_to_units(f32 mm);
