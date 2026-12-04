#include <math.h>
#include "djui.h"
#include "djui_input.h"
#include "djui_panel.h"
#include "pc/pc_main.h"
#include "pc/utils/misc.h"
#include "pc/gfx/gfx_pc.h"
#include "pc/gfx/gfx_window_manager_api.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#include <SDL2/SDL.h>

#define POINTER_QUEUE_SIZE 128

static struct DjuiPointerEvent sQueue[POINTER_QUEUE_SIZE] = { 0 };
static u32 sQueueHead = 0; // next event to pop
static u32 sQueueCount = 0;
static bool sBackRequested = false;

// start out like keyboard/gamepad navigation (cursor on the default element) until
// the mouse actually moves, which matches how DJUI always behaved
#ifdef TOUCH_CONTROLS
static enum DjuiInputDevice sLastDevice = DJUI_INPUT_TOUCH;
#else
static enum DjuiInputDevice sLastDevice = DJUI_INPUT_KEYBOARD;
#endif

  ///////////
 // queue //
///////////

void djui_input_pointer_event(enum DjuiPointerType type, enum DjuiInputDevice device, s64 id, f32 windowX, f32 windowY) {
    // coalesce consecutive moves of the same pointer, only the latest position matters
    if (type == DJUI_POINTER_MOVE && sQueueCount > 0) {
        struct DjuiPointerEvent* last = &sQueue[(sQueueHead + sQueueCount - 1) % POINTER_QUEUE_SIZE];
        if (last->type == DJUI_POINTER_MOVE && last->id == id && last->device == device) {
            last->x = windowX;
            last->y = windowY;
            last->time = clock_elapsed_f64();
            return;
        }
    }

    if (sQueueCount >= POINTER_QUEUE_SIZE) {
        // never drop presses or releases, drop the oldest event instead
        sQueueHead = (sQueueHead + 1) % POINTER_QUEUE_SIZE;
        sQueueCount--;
    }

    struct DjuiPointerEvent* ev = &sQueue[(sQueueHead + sQueueCount) % POINTER_QUEUE_SIZE];
    ev->type = type;
    ev->device = device;
    ev->id = id;
    ev->x = windowX;
    ev->y = windowY;
    ev->time = clock_elapsed_f64();
    sQueueCount++;
}

void djui_input_touch_event(enum DjuiPointerType type, s64 id, f32 normX, f32 normY) {
    if (gWindowApi == NULL) { return; }
    u32 windowWidth = 0, windowHeight = 0;
    gWindowApi->get_dimensions(&windowWidth, &windowHeight);
    f32 x = normX * (f32)windowWidth - (f32)gfx_current_dimensions.x_adjust_4by3;
    f32 y = normY * (f32)windowHeight;
    djui_input_pointer_event(type, DJUI_INPUT_TOUCH, id, x, y);
}

bool djui_input_touch_over_menu(f32 normX, f32 normY) {
    if (gDjuiDisabled || gWindowApi == NULL) { return false; }
    struct DjuiThreePanel* panel = djui_panel_get_active();
    if (panel == NULL) { return false; }

    u32 windowWidth = 0, windowHeight = 0;
    gWindowApi->get_dimensions(&windowWidth, &windowHeight);
    f32 scale = djui_gfx_get_scale();
    f32 x = (normX * (f32)windowWidth - (f32)gfx_current_dimensions.x_adjust_4by3) / scale;
    f32 y = (normY * (f32)windowHeight) / scale;
    return djui_three_panel_contains(panel, x, y);
}

void djui_input_request_back(void) {
    sBackRequested = true;
}

bool djui_input_pop_pointer_event(struct DjuiPointerEvent* out) {
    if (sQueueCount == 0) { return false; }
    *out = sQueue[sQueueHead];
    sQueueHead = (sQueueHead + 1) % POINTER_QUEUE_SIZE;
    sQueueCount--;
    return true;
}

bool djui_input_consume_back_request(void) {
    bool requested = sBackRequested;
    sBackRequested = false;
    return requested;
}

void djui_input_clear(void) {
    sQueueHead = 0;
    sQueueCount = 0;
    sBackRequested = false;
}

  ////////////
 // device //
////////////

void djui_input_set_last_device(enum DjuiInputDevice device) {
    if (device == DJUI_INPUT_NONE) { return; }
    sLastDevice = device;
}

enum DjuiInputDevice djui_input_last_device(void) {
    return sLastDevice;
}

bool djui_input_using_touch(void) {
    return sLastDevice == DJUI_INPUT_TOUCH;
}

  //////////////
 // physical //
//////////////

f32 djui_input_get_dpi(void) {
    static f32 sDpi = 0;
    static f64 sDpiCheckedAt = -100;

    // the window can move between monitors, re-check every few seconds
    f64 now = clock_elapsed_f64();
    if (sDpi > 0 && (now - sDpiCheckedAt) < 5.0) { return sDpi; }
    sDpiCheckedAt = now;

    f32 dpi = 0;
    float ddpi = 0, hdpi = 0, vdpi = 0;
    if (SDL_WasInit(SDL_INIT_VIDEO) && SDL_GetDisplayDPI(0, &ddpi, &hdpi, &vdpi) == 0) {
#ifdef __ANDROID__
        // Android reports its density bucket as the diagonal dpi. It's what the
        // system UI is sized by, and some devices report bogus physical x/y dpi.
        dpi = (ddpi > 0) ? ddpi : (hdpi + vdpi) * 0.5f;
#else
        // prefer the averaged horizontal/vertical dpi, diagonal dpi can be off
        dpi = (hdpi > 0 && vdpi > 0) ? (hdpi + vdpi) * 0.5f : ddpi;
#endif
    }

#ifdef _WIN32
    if (dpi <= 0) {
        HDC hdc = GetDC(NULL);
        if (hdc != NULL) {
            dpi = (f32)GetDeviceCaps(hdc, LOGPIXELSY);
            ReleaseDC(NULL, hdc);
        }
    }
#endif

    if (dpi <= 0 || !isfinite(dpi)) {
#ifdef TOUCH_CONTROLS
        dpi = 320.0f;
#else
        dpi = 96.0f;
#endif
    }

    sDpi = dpi;
    return sDpi;
}

f32 djui_input_mm_to_units(f32 mm) {
    f32 pixels = mm * djui_input_get_dpi() / 25.4f;
    return pixels / djui_gfx_get_scale();
}
