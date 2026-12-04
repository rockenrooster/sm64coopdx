#include <string.h>
#include <math.h>
#include "djui.h"
#include "djui_panel.h"
#include "djui_panel_pause.h"
#include "djui_panel_modlist.h"
#include "djui_panel_playerlist.h"

#include "pc/controller/controller_sdl.h"
#include "pc/controller/controller_mouse.h"
#include "pc/controller/controller_keyboard.h"
#include "pc/controller/controller_touchscreen.h"
#include "pc/utils/misc.h"
#include "pc/network/network.h"

#include "sounds.h"
#include "audio/external.h"

#define CALL_CALLBACK(x) if (base->interactable->x != NULL) { base->interactable->x(base); }
#define CALL_CALLBACK_PARAM(x, y) if (base->interactable->x != NULL) { base->interactable->x(base, y); }

// how far a touch has to travel before it becomes a drag instead of a tap
#define DJUI_TOUCH_SLOP_MM       2.5f
// a touch that lands slightly outside a small control still hits it
#define DJUI_TOUCH_HIT_SLOP_MM   2.0f
// on a scrollable panel, a touch only shows as "pressed" after this long, so
// starting a scroll on a control doesn't flash or activate it
#define DJUI_TOUCH_PRESS_DELAY   0.09f
// a fling only happens if the finger was still moving right before release
#define DJUI_FLING_MAX_IDLE      0.08f

enum PadHoldDirection { PAD_HOLD_DIR_NONE, PAD_HOLD_DIR_UP, PAD_HOLD_DIR_DOWN, PAD_HOLD_DIR_LEFT, PAD_HOLD_DIR_RIGHT };
static enum PadHoldDirection sKeyboardHoldDirection = PAD_HOLD_DIR_NONE;
static u16 sKeyboardButtons = 0;
// presses released before the next update tick still count for one tick
static u16 sKeyboardButtonsLatched = 0;
static bool sShiftHeld = false;

static bool sIgnoreInteractableUntilCursorReleased = false;
static bool sIgnoreAllInputsWhenBinding = false;
static int sPendingConsoleToggleScancode = -1;
static bool sSuppressNextClick = false;
static bool sPadPressActive = false;

enum DjuiGesture {
    DJUI_GESTURE_NONE,
    DJUI_GESTURE_PRESS,        // pointer is down, not moved far enough to be a drag
    DJUI_GESTURE_SCROLL,       // dragging the panel content (touch)
    DJUI_GESTURE_DRAG_WIDGET,  // dragging a widget that wants continuous input (slider)
    DJUI_GESTURE_SCROLLBAR,    // dragging the scrollbar thumb
    DJUI_GESTURE_SWALLOWED,    // press that only stopped a fling, does nothing on release
};

static struct {
    bool active;
    s64 id;
    enum DjuiInputDevice device;
    enum DjuiGesture gesture;
    struct DjuiThreePanel* panel;
    bool pendingBegin;  // touch press not yet delivered to the target (see DJUI_TOUCH_PRESS_DELAY)
    f32 startX, startY;
    f32 lastX, lastY;
    f64 downTime;
    f64 lastTime;
    f32 velocityY;
} sPointer = { 0 };

// last mouse position seen, used to ignore tiny mouse jitter while navigating with keys/pad
static bool sMouseAnchorSet = false;
static f32 sMouseAnchorX = 0;
static f32 sMouseAnchorY = 0;

struct DjuiBase* gDjuiHovered = NULL;
struct DjuiBase* gDjuiCursorDownOn = NULL;
struct DjuiBase* gInteractableFocus = NULL;
struct DjuiBase* gInteractableBinding = NULL;
struct DjuiBase* gInteractableMouseDown    = NULL;
bool gInteractableOverridePad         = false;
OSContPad gInteractablePad            = { 0 };
static OSContPad sLastInteractablePad = { 0 };
static int sLastMouseButtons          = 0;

static void djui_interactable_update_style(struct DjuiBase* base) {
    if (base               == NULL) { return; }
    if (base->interactable == NULL) { return; }
    CALL_CALLBACK(update_style);
}

static void djui_interactable_on_click(struct DjuiBase* base) {
    if (base               == NULL) { return; }
    if (base->interactable == NULL) { return; }
    djui_interactable_update_style(base);
    CALL_CALLBACK(on_click);
}

static void djui_interactable_on_hover(struct DjuiBase* base) {
    if (base               == NULL) { return; }
    if (base->interactable == NULL) { return; }

    djui_interactable_update_style(base);
    CALL_CALLBACK(on_hover);
}

static void djui_interactable_on_hover_end(struct DjuiBase* base) {
    if (base               == NULL) { return; }
    if (base->interactable == NULL) { return; }

    djui_interactable_update_style(base);
    CALL_CALLBACK(on_hover_end);
}

static void djui_interactable_on_cursor_down_begin(struct DjuiBase* base, bool inputCursor) {
    if (base               == NULL) { return; }
    if (base->interactable == NULL) { return; }

    if (gDjuiHovered != NULL) {
        // clear first so the element restyles as not hovered
        struct DjuiBase* hovered = gDjuiHovered;
        gDjuiHovered = NULL;
        djui_interactable_on_hover_end(hovered);
    }

    gDjuiCursorDownOn = base;

    // a fresh press is never suppressed by a stale flag from a previous gesture
    sSuppressNextClick = false;

    djui_interactable_update_style(base);
    CALL_CALLBACK_PARAM(on_cursor_down_begin, inputCursor);
}

static void djui_interactable_on_cursor_down(struct DjuiBase* base) {
    if (base               == NULL) { return; }
    if (base->interactable == NULL) { return; }
    djui_interactable_update_style(base);
    CALL_CALLBACK(on_cursor_down);
}

enum DjuiClickMode {
    DJUI_CLICK_NEVER,
    DJUI_CLICK_IF_INSIDE,
    DJUI_CLICK_ALWAYS,
};

static void djui_interactable_on_cursor_down_end(struct DjuiBase* base, enum DjuiClickMode clickMode) {
    if (base               == NULL) { return; }
    if (base->interactable == NULL) { return; }

    if (gDjuiCursorDownOn == base) {
        gDjuiCursorDownOn = NULL;
    }

    djui_interactable_update_style(base);
    CALL_CALLBACK(on_cursor_down_end);

    bool click = (clickMode == DJUI_CLICK_ALWAYS)
              || (clickMode == DJUI_CLICK_IF_INSIDE && djui_cursor_inside_base(base));
    if (click && !sSuppressNextClick) {
        djui_interactable_on_click(base);
    }
    sSuppressNextClick = false;
}

static void djui_interactable_on_focus_begin(struct DjuiBase* base) {
    if (base               == NULL) { return; }
    if (base->interactable == NULL) { return; }

    djui_interactable_update_style(base);
    CALL_CALLBACK(on_focus_begin);
}

static void djui_interactable_on_focus(struct DjuiBase* base) {
    if (base               == NULL) { return; }
    if (base->interactable == NULL) { return; }

    djui_interactable_update_style(base);
    CALL_CALLBACK_PARAM(on_focus, &gInteractablePad);
}

static void djui_interactable_on_focus_end(struct DjuiBase* base) {
    if (base               == NULL) { return; }
    if (base->interactable == NULL) { return; }

    djui_interactable_update_style(base);
    CALL_CALLBACK(on_focus_end);
}

UNUSED static void djui_interactable_on_value_change(struct DjuiBase* base) {
    if (base               == NULL) { return; }
    if (base->interactable == NULL) { return; }

    djui_interactable_update_style(base);
    CALL_CALLBACK(on_value_change);
}

static void djui_interactable_on_bind(struct DjuiBase* base) {
    if (base               == NULL) { return; }
    if (base->interactable == NULL) { return; }

    djui_interactable_update_style(base);
    CALL_CALLBACK(on_bind);
}

static void djui_interactable_cursor_update_active(struct DjuiBase* base) {
    if (!base->visible) { return; }
    if (!base->enabled) { return; }

    static struct DjuiBase* insideParent = NULL;

    if (!djui_cursor_inside_base(base)) { return; }

    if (base->interactable != NULL) {
        gDjuiHovered = base;
        insideParent = base;
    } else if (insideParent == NULL) {
        gDjuiHovered = NULL;
    }

    // check all children
    struct DjuiBaseChild* child = base->child;
    while (child != NULL) {
        djui_interactable_cursor_update_active(child->base);
        child = child->next;
    }

    if (insideParent == base) {
        insideParent = NULL;
    }
}

// finds the closest interactable within maxDist of the cursor, for touches that
// land just outside a small control
static void djui_interactable_find_nearest(struct DjuiBase* base, f32 maxDist, struct DjuiBase** best, f32* bestDist) {
    if (!base->visible) { return; }
    if (!base->enabled) { return; }

    if (base->interactable != NULL) {
        f32 dist = djui_cursor_distance_to_base(base);
        if (dist <= maxDist && dist < *bestDist) {
            *best = base;
            *bestDist = dist;
        }
    }

    struct DjuiBaseChild* child = base->child;
    while (child != NULL) {
        djui_interactable_find_nearest(child->base, maxDist, best, bestDist);
        child = child->next;
    }
}

static struct DjuiBase* djui_interactable_hit_test(bool allowNearby) {
    struct DjuiBase* savedHovered = gDjuiHovered;
    gDjuiHovered = NULL;
    djui_interactable_cursor_update_active(&gDjuiRoot->base);
    struct DjuiBase* hit = gDjuiHovered;
    gDjuiHovered = savedHovered;

    if (hit == NULL && allowNearby) {
        f32 bestDist = 1e9f;
        djui_interactable_find_nearest(&gDjuiRoot->base, djui_input_mm_to_units(DJUI_TOUCH_HIT_SLOP_MM), &hit, &bestDist);
    }
    return hit;
}

bool djui_interactable_is_binding(void) {
    return gInteractableBinding != NULL;
}

void djui_interactable_set_binding(struct DjuiBase* base) {
    gInteractableBinding = base;
    djui_cursor_set_visible(base == NULL);
    if (base == NULL) {
        sIgnoreInteractableUntilCursorReleased = true;
    }
}

void djui_interactable_set_input_focus(struct DjuiBase* base) {
    if (gDjuiConsoleFocus && base != &gDjuiConsole->base) {
        return;
    }

    djui_interactable_on_focus_end(gInteractableFocus);
    gInteractableFocus = base;
    djui_interactable_on_focus_begin(base);
}

bool djui_interactable_is_input_focus(struct DjuiBase* base) {
    return gInteractableFocus == base;
}

  //////////////////////
 // keyboard + scroll //
//////////////////////

static bool djui_interactable_scroll_active_panel_keys(int scancode) {
    struct DjuiThreePanel* panel = djui_panel_get_active();
    if (!djui_three_panel_can_scroll(panel)) { return false; }

    f32 page = fmax(panel->bodyHeight * 0.85f, 32.0f);
    switch (scancode) {
        case SCANCODE_PAGE_UP:   djui_three_panel_scroll(panel, -page);                     break;
        case SCANCODE_PAGE_DOWN: djui_three_panel_scroll(panel,  page);                     break;
        case SCANCODE_POS1:      djui_three_panel_scroll_to(panel, 0);                      break;
        case SCANCODE_END:       djui_three_panel_scroll_to(panel, panel->scrollMax);       break;
        default: return false;
    }
    return true;
}

bool djui_interactable_on_key_down(int scancode) {
    if (gInteractableBinding != NULL) {
        return true;
    }

    if (scancode == SCANCODE_LSHIFT || scancode == SCANCODE_RSHIFT) { sShiftHeld = true; }

    if (!gDjuiChatBoxFocus) {
        for (int i = 0; i < MAX_BINDS; i++) {
            if (scancode == (int)configKeyConsole[i]) {
                sPendingConsoleToggleScancode = scancode;
                break;
            }
        }
    }

    bool keyFocused = (gInteractableFocus != NULL)
                   && (gInteractableFocus->interactable != NULL)
                   && (gInteractableFocus->interactable->on_key_down != NULL);

    if (keyFocused) {
        bool consume = gInteractableFocus->interactable->on_key_down(gInteractableFocus, scancode);
        if (consume) {
            sKeyboardHoldDirection = PAD_HOLD_DIR_NONE;
            sKeyboardButtons = 0;
            return true;
        }
    }

#ifdef TOUCH_CONTROLS
    if ((scancode == SCANCODE_ESCAPE || scancode == SCANCODE_BACK) && djui_panel_is_active()) {
#else
    if (scancode == SCANCODE_ESCAPE && djui_panel_is_active()) {
#endif
        // pressed escape button on keyboard
        djui_panel_back();
        return true;
    }

    if (gDjuiChatBox != NULL && !gDjuiChatBoxFocus) {
        bool pressChat = false;
        for (int i = 0; i < MAX_BINDS; i++) {
            if (scancode == (int)configKeyChat[i]) { pressChat = true; }
        }

        if (pressChat && !gDjuiConsoleFocus) {
            djui_chat_box_toggle();
            return true;
        }
    }

    if ((gDjuiPlayerList != NULL || gDjuiModList != NULL)) {
        for (int i = 0; i < MAX_BINDS; i++) {
            if (scancode == (int)configKeyPlayerList[i] && !gDjuiInMainMenu && gNetworkType != NT_NONE) {
                if (gServerSettings.enablePlayerList) {
                    if (gDjuiPlayerList != NULL) {
                        djui_base_set_visible(&gDjuiPlayerList->base, true);
                    }
                    if (gDjuiModList != NULL) {
                        djui_base_set_visible(&gDjuiModList->base, true);
                    }
                }
                gAttemptingToOpenPlayerlist = true;
                break;
            }
            if (gDjuiPlayerList->base.visible) {
                if (scancode == (int)configKeyNextPage[i]) {
                    sPageIndex++;
                    if (sPageIndex > ((network_player_connected_count() - 1) / sPlayerListSize)) {
                        sPageIndex = 0;
                    }
                    break;
                }
                if (scancode == (int)configKeyPrevPage[i]) {
                    if (sPageIndex == 0) {
                        sPageIndex = ((network_player_connected_count() - 1) / sPlayerListSize);
                    }
                    else {
                        sPageIndex--;
                    }
                    break;
                }
            }
        }
    }

    if (gDjuiChatBoxFocus || djui_panel_is_active()) {
        switch (scancode) {
            case SCANCODE_UP:    djui_input_set_last_device(DJUI_INPUT_KEYBOARD); sKeyboardHoldDirection = PAD_HOLD_DIR_UP;    return true;
            case SCANCODE_DOWN:  djui_input_set_last_device(DJUI_INPUT_KEYBOARD); sKeyboardHoldDirection = PAD_HOLD_DIR_DOWN;  return true;
            case SCANCODE_LEFT:  djui_input_set_last_device(DJUI_INPUT_KEYBOARD); sKeyboardHoldDirection = PAD_HOLD_DIR_LEFT;  return true;
            case SCANCODE_RIGHT: djui_input_set_last_device(DJUI_INPUT_KEYBOARD); sKeyboardHoldDirection = PAD_HOLD_DIR_RIGHT; return true;
            case SCANCODE_ENTER:
                djui_input_set_last_device(DJUI_INPUT_KEYBOARD);
                sKeyboardButtons |= PAD_BUTTON_A;
                sKeyboardButtonsLatched |= PAD_BUTTON_A;
                return true;
        }
    }

    if (djui_panel_is_active() && !gDjuiChatBoxFocus) {
        switch (scancode) {
            case SCANCODE_SPACE:
                djui_input_set_last_device(DJUI_INPUT_KEYBOARD);
                sKeyboardButtons |= PAD_BUTTON_A;
                sKeyboardButtonsLatched |= PAD_BUTTON_A;
                return true;
            case SCANCODE_TAB: {
                // in game Tab usually shows the player list, don't also move through the menu then
                bool playerListKey = false;
                for (int i = 0; i < MAX_BINDS; i++) {
                    if (scancode == (int)configKeyPlayerList[i]) { playerListKey = true; }
                }
                if (playerListKey && !gDjuiInMainMenu && gNetworkType != NT_NONE) { break; }
                djui_input_set_last_device(DJUI_INPUT_KEYBOARD);
                djui_cursor_move_sequential(sShiftHeld ? -1 : 1);
                return true;
            }
            case SCANCODE_PAGE_UP:
            case SCANCODE_PAGE_DOWN:
            case SCANCODE_POS1:
            case SCANCODE_END:
                return djui_interactable_scroll_active_panel_keys(scancode);
        }
    }

    return false;
}

void djui_interactable_on_key_up(int scancode) {

    if (scancode == SCANCODE_LSHIFT || scancode == SCANCODE_RSHIFT) { sShiftHeld = false; }

    if (sPendingConsoleToggleScancode != -1 && scancode == sPendingConsoleToggleScancode) {
        if (!gDjuiChatBoxFocus) {
            djui_console_toggle();
        }
        sPendingConsoleToggleScancode = -1;
    }

    if (gDjuiPlayerList != NULL || gDjuiModList != NULL) {
        for (int i = 0; i < MAX_BINDS; i++) {
            if (scancode == (int)configKeyPlayerList[i]) {
                if (gDjuiPlayerList != NULL) {
                    djui_base_set_visible(&gDjuiPlayerList->base, false);
                }
                if (gDjuiModList != NULL) {
                    djui_base_set_visible(&gDjuiModList->base, false);
                }
                gAttemptingToOpenPlayerlist = false;
                break;
            }
        }
    }

    bool keyFocused = (gInteractableFocus != NULL)
                   && (gInteractableFocus->interactable != NULL)
                   && (gInteractableFocus->interactable->on_key_up != NULL);

    if (keyFocused) {
        gInteractableFocus->interactable->on_key_up(gInteractableFocus, scancode);
        sKeyboardHoldDirection = PAD_HOLD_DIR_NONE;
        sKeyboardButtons = 0;
        return;
    }

    OSContPad* pad = &gInteractablePad;
    switch (scancode) {
        case SCANCODE_UP:    if (sKeyboardHoldDirection == PAD_HOLD_DIR_UP)    { sKeyboardHoldDirection = PAD_HOLD_DIR_NONE; pad->stick_y = 0; } break;
        case SCANCODE_DOWN:  if (sKeyboardHoldDirection == PAD_HOLD_DIR_DOWN)  { sKeyboardHoldDirection = PAD_HOLD_DIR_NONE; pad->stick_y = 0; } break;
        case SCANCODE_LEFT:  if (sKeyboardHoldDirection == PAD_HOLD_DIR_LEFT)  { sKeyboardHoldDirection = PAD_HOLD_DIR_NONE; pad->stick_x = 0; } break;
        case SCANCODE_RIGHT: if (sKeyboardHoldDirection == PAD_HOLD_DIR_RIGHT) { sKeyboardHoldDirection = PAD_HOLD_DIR_NONE; pad->stick_x = 0; } break;
        case SCANCODE_ENTER: sKeyboardButtons &= ~PAD_BUTTON_A; break;
        case SCANCODE_SPACE: sKeyboardButtons &= ~PAD_BUTTON_A; break;
    }
}

void djui_interactable_on_text_input(char* text) {
    if (gInteractableFocus == NULL) { return; }
    if (gInteractableFocus->interactable == NULL) { return; }
    if (gInteractableFocus->interactable->on_text_input == NULL) { return; }
    gInteractableFocus->interactable->on_text_input(gInteractableFocus, text);
}

void djui_interactable_on_text_editing(char* text, int cursorPos) {
    if (gInteractableFocus == NULL) { return; }
    if (gInteractableFocus->interactable == NULL) { return; }
    if (gInteractableFocus->interactable->on_text_editing == NULL) { return; }
    gInteractableFocus->interactable->on_text_editing(gInteractableFocus, text, cursorPos);
}

void djui_interactable_on_scroll(float x, float y) {
    // let the focused interactable handle scrolling itself if it wants to
    if (gInteractableFocus != NULL && gInteractableFocus->interactable != NULL
        && gInteractableFocus->interactable->on_scroll != NULL) {
        gInteractableFocus->interactable->on_scroll(gInteractableFocus, x, y);
        return;
    }

    // fallback: scroll the active menu panel (wheel over a menu scrolls it)
    struct DjuiThreePanel* panel = NULL;
    struct DjuiBase* base = (gInteractableFocus != NULL) ? gInteractableFocus : gDjuiHovered;
    if (base != NULL) { panel = djui_three_panel_get_from_base(base); }
    if (panel == NULL) { panel = djui_panel_get_active(); }
    if (panel != NULL) {
        panel->scrollVelocity = 0;
        djui_three_panel_scroll(panel, -y * 48.0f);
    }
}

  /////////////
 // pointer //
/////////////

void djui_interactable_on_base_destroyed(struct DjuiBase* base) {
    if (sPointer.panel != NULL && &sPointer.panel->base == base) {
        sPointer.panel = NULL;
    }
}

static void djui_interactable_pointer_set_cursor(f32 windowX, f32 windowY) {
    f32 scale = djui_gfx_get_scale();
    gCursorX = windowX / scale;
    gCursorY = windowY / scale;
}

static void djui_interactable_pointer_note_device(const struct DjuiPointerEvent* ev) {
    if (ev->device == DJUI_INPUT_MOUSE) {
        // a mouse that only jittered a few pixels shouldn't steal control from keyboard/gamepad navigation
        if (djui_input_last_device() != DJUI_INPUT_MOUSE && ev->type == DJUI_POINTER_MOVE) {
            if (!sMouseAnchorSet) {
                sMouseAnchorSet = true;
                sMouseAnchorX = ev->x;
                sMouseAnchorY = ev->y;
                return;
            }
            f32 dx = ev->x - sMouseAnchorX;
            f32 dy = ev->y - sMouseAnchorY;
            if (dx * dx + dy * dy <= 25.0f) { return; }
        }
        sMouseAnchorSet = true;
        sMouseAnchorX = ev->x;
        sMouseAnchorY = ev->y;
    }
    djui_input_set_last_device(ev->device);
}

static bool djui_interactable_pointer_target_wants_drag(struct DjuiBase* target) {
    return target != NULL && target->interactable != NULL && target->interactable->on_cursor_down != NULL;
}

// delivers a touch press that was held back by DJUI_TOUCH_PRESS_DELAY, as if it
// happened where the finger first landed
static void djui_interactable_pointer_deliver_begin(void) {
    if (!sPointer.pendingBegin) { return; }
    sPointer.pendingBegin = false;
    if (gInteractableMouseDown == NULL) { return; }

    f32 savedX = gCursorX;
    f32 savedY = gCursorY;
    gCursorX = sPointer.startX;
    gCursorY = sPointer.startY;
    djui_interactable_on_cursor_down_begin(gInteractableMouseDown, false);
    gCursorX = savedX;
    gCursorY = savedY;
}

// ends the current pointer gesture. clickMode decides whether the press target gets clicked.
static void djui_interactable_pointer_release(enum DjuiClickMode clickMode) {
    struct DjuiBase* target = gInteractableMouseDown;
    gInteractableMouseDown = NULL;

    if (target != NULL) {
        if (sPointer.pendingBegin) {
            if (clickMode == DJUI_CLICK_NEVER) {
                // never shown as pressed, nothing to undo
                target = NULL;
            } else {
                gInteractableMouseDown = target;
                djui_interactable_pointer_deliver_begin();
                gInteractableMouseDown = NULL;
            }
        }
        if (target != NULL) {
            djui_interactable_on_cursor_down_end(target, clickMode);
        }
    }

    if (sPointer.panel != NULL) {
        djui_three_panel_set_scroll_held(sPointer.panel, false);
    }

    memset(&sPointer, 0, sizeof(sPointer));
}

static void djui_interactable_pointer_down(const struct DjuiPointerEvent* ev) {
    if (sPointer.active) {
        // ignore extra fingers; a repeated press from the same pointer restarts the gesture
        if (ev->id != sPointer.id) { return; }
        djui_interactable_pointer_release(DJUI_CLICK_NEVER);
    }

    djui_interactable_pointer_note_device(ev);
    djui_interactable_pointer_set_cursor(ev->x, ev->y);
    bool touch = (ev->device == DJUI_INPUT_TOUCH);

    // pressing outside of the focused element removes focus
    if (gInteractableFocus != NULL && !djui_cursor_inside_base(gInteractableFocus) && !gDjuiChatBoxFocus) {
        djui_interactable_set_input_focus(NULL);
    }

    sPointer.active = true;
    sPointer.id = ev->id;
    sPointer.device = ev->device;
    sPointer.gesture = DJUI_GESTURE_PRESS;
    sPointer.startX = sPointer.lastX = gCursorX;
    sPointer.startY = sPointer.lastY = gCursorY;
    sPointer.downTime = sPointer.lastTime = ev->time;
    sPointer.velocityY = 0;

    struct DjuiThreePanel* panel = djui_panel_get_active();
    if (panel != NULL && panel->base.enabled && djui_three_panel_contains(panel, gCursorX, gCursorY)) {
        sPointer.panel = panel;
    }

    // grabbing the scrollbar
    if (sPointer.panel != NULL && djui_three_panel_scrollbar_hit(sPointer.panel, gCursorX, gCursorY)) {
        sPointer.gesture = DJUI_GESTURE_SCROLLBAR;
        djui_three_panel_set_scroll_held(sPointer.panel, true);
        djui_three_panel_scrollbar_drag(sPointer.panel, gCursorY);
        return;
    }

    // touching a list while it is still flinging just stops it
    if (sPointer.panel != NULL && fabs(sPointer.panel->scrollVelocity) > 150.0f) {
        sPointer.panel->scrollVelocity = 0;
        sPointer.gesture = DJUI_GESTURE_SWALLOWED;
        return;
    }

    struct DjuiBase* target = djui_interactable_hit_test(touch);
    if (target == NULL) { return; }

    if (gDjuiHovered != NULL) {
        // clear first so the element restyles as not hovered
        struct DjuiBase* hovered = gDjuiHovered;
        gDjuiHovered = NULL;
        djui_interactable_on_hover_end(hovered);
    }
    gInteractableMouseDown = target;

    // on a scrollable panel, hold the press back briefly so a scroll can start without activating anything
    if (touch && djui_three_panel_can_scroll(sPointer.panel)) {
        sPointer.pendingBegin = true;
    } else {
        djui_interactable_on_cursor_down_begin(target, false);
        if (!touch && djui_interactable_pointer_target_wants_drag(target)) {
            // mouse presses on sliders take effect right away
            djui_interactable_on_cursor_down(target);
        }
    }
}

static void djui_interactable_pointer_move(const struct DjuiPointerEvent* ev) {
    if (!sPointer.active) {
        // hovering mouse; the render-side cursor update tracks the position
        if (ev->device == DJUI_INPUT_MOUSE) {
            djui_interactable_pointer_note_device(ev);
        }
        return;
    }
    if (ev->id != sPointer.id || ev->device != sPointer.device) { return; }

    djui_interactable_pointer_set_cursor(ev->x, ev->y);
    f32 dx = gCursorX - sPointer.startX;
    f32 dy = gCursorY - sPointer.startY;
    f32 moveY = gCursorY - sPointer.lastY;
    f64 dt = ev->time - sPointer.lastTime;
    struct DjuiBase* target = gInteractableMouseDown;

    switch (sPointer.gesture) {
        case DJUI_GESTURE_PRESS: {
            if (sPointer.device != DJUI_INPUT_TOUCH) {
                // mouse: stays a press; drag-aware widgets get updates every tick
                break;
            }

            f32 slop = fmax(djui_input_mm_to_units(DJUI_TOUCH_SLOP_MM), 6.0f);
            if (fabs(dx) <= slop && fabs(dy) <= slop) { break; }

            bool horizontal = fabs(dx) > fabs(dy);
            if (target != NULL && horizontal) {
                // sliders only decide they want dragging once pressed
                djui_interactable_pointer_deliver_begin();
                if (djui_interactable_pointer_target_wants_drag(target)) {
                    sPointer.gesture = DJUI_GESTURE_DRAG_WIDGET;
                    djui_interactable_on_cursor_down(target);
                    break;
                }
            }

            if (djui_three_panel_can_scroll(sPointer.panel)) {
                // cancel the press; nothing gets clicked
                struct DjuiThreePanel* panel = sPointer.panel;
                if (target != NULL) {
                    gInteractableMouseDown = NULL;
                    if (!sPointer.pendingBegin) {
                        djui_interactable_on_cursor_down_end(target, DJUI_CLICK_NEVER);
                    }
                    sPointer.pendingBegin = false;
                }
                sPointer.gesture = DJUI_GESTURE_SCROLL;
                djui_three_panel_set_scroll_held(panel, true);
                // only apply the motion past the slop so the content doesn't jump
                f32 over = (fabs(dy) > slop) ? (dy - (dy > 0 ? slop : -slop)) : 0;
                djui_three_panel_scroll(panel, -over);
            }
            break;
        }

        case DJUI_GESTURE_SCROLL:
            if (sPointer.panel != NULL) {
                djui_three_panel_scroll(sPointer.panel, -moveY);
                if (dt > 0.0001) {
                    f32 instant = (f32)(-moveY / dt);
                    sPointer.velocityY = sPointer.velocityY * 0.3f + instant * 0.7f;
                }
            }
            break;

        case DJUI_GESTURE_DRAG_WIDGET:
            if (target != NULL) { djui_interactable_on_cursor_down(target); }
            break;

        case DJUI_GESTURE_SCROLLBAR:
            if (sPointer.panel != NULL) { djui_three_panel_scrollbar_drag(sPointer.panel, gCursorY); }
            break;

        default:
            break;
    }

    sPointer.lastX = gCursorX;
    sPointer.lastY = gCursorY;
    sPointer.lastTime = ev->time;
}

static void djui_interactable_pointer_up(const struct DjuiPointerEvent* ev) {
    if (!sPointer.active) { return; }
    if (ev->id != sPointer.id || ev->device != sPointer.device) { return; }

    djui_interactable_pointer_set_cursor(ev->x, ev->y);
    struct DjuiBase* target = gInteractableMouseDown;

    switch (sPointer.gesture) {
        case DJUI_GESTURE_PRESS: {
            enum DjuiClickMode clickMode = DJUI_CLICK_IF_INSIDE;
            if (sPointer.device == DJUI_INPUT_TOUCH && target != NULL) {
                // a tap on a slider sets the value where it landed
                djui_interactable_pointer_deliver_begin();
                if (djui_interactable_pointer_target_wants_drag(target)) {
                    djui_interactable_on_cursor_down(target);
                }
                // finger was still close to the target: that's a tap
                if (djui_cursor_distance_to_base(target) <= djui_input_mm_to_units(DJUI_TOUCH_HIT_SLOP_MM)) {
                    clickMode = DJUI_CLICK_ALWAYS;
                }
            }
            djui_interactable_pointer_release(clickMode);
            break;
        }

        case DJUI_GESTURE_SCROLL: {
            struct DjuiThreePanel* panel = sPointer.panel;
            f32 velocity = ((ev->time - sPointer.lastTime) > DJUI_FLING_MAX_IDLE) ? 0 : sPointer.velocityY;
            djui_interactable_pointer_release(DJUI_CLICK_NEVER);
            djui_three_panel_fling(panel, velocity);
            break;
        }

        case DJUI_GESTURE_DRAG_WIDGET:
        case DJUI_GESTURE_SCROLLBAR:
        case DJUI_GESTURE_SWALLOWED:
        default:
            djui_interactable_pointer_release(DJUI_CLICK_NEVER);
            break;
    }

    if (ev->device == DJUI_INPUT_TOUCH) {
        // fingers don't hover
        if (gDjuiHovered != NULL) {
            struct DjuiBase* hovered = gDjuiHovered;
            gDjuiHovered = NULL;
            djui_interactable_on_hover_end(hovered);
        }
    }
}

static void djui_interactable_process_pointer_events(void) {
    struct DjuiPointerEvent ev;
    while (djui_input_pop_pointer_event(&ev)) {
        if (sIgnoreInteractableUntilCursorReleased) {
            // the press that finished a key binding must not click anything
            if (ev.type == DJUI_POINTER_UP || ev.type == DJUI_POINTER_CANCEL) {
                sIgnoreInteractableUntilCursorReleased = false;
            }
            continue;
        }

        switch (ev.type) {
            case DJUI_POINTER_DOWN:   djui_interactable_pointer_down(&ev); break;
            case DJUI_POINTER_MOVE:   djui_interactable_pointer_move(&ev); break;
            case DJUI_POINTER_UP:     djui_interactable_pointer_up(&ev);   break;
            case DJUI_POINTER_CANCEL:
                if (sPointer.active && ev.id == sPointer.id) {
                    djui_interactable_pointer_release(DJUI_CLICK_NEVER);
                }
                break;
        }
    }

    // delayed touch press became long enough to show as pressed
    if (sPointer.active && sPointer.pendingBegin && (clock_elapsed_f64() - sPointer.downTime) >= DJUI_TOUCH_PRESS_DELAY) {
        djui_interactable_pointer_deliver_begin();
    }

    // held mouse presses keep feeding drag-aware widgets (slider drag, text selection)
    if (sPointer.active && gInteractableMouseDown != NULL && !sPointer.pendingBegin) {
        bool mousePress = (sPointer.gesture == DJUI_GESTURE_PRESS && sPointer.device != DJUI_INPUT_TOUCH);
        if (mousePress || sPointer.gesture == DJUI_GESTURE_DRAG_WIDGET) {
            djui_interactable_on_cursor_down(gInteractableMouseDown);
        }
    }
}

  /////////////
 // gamepad //
/////////////

void djui_interactable_update_pad(void) {
    OSContPad* pad = &gInteractablePad;

    // anything from an actual controller switches to gamepad navigation
    bool padActivity = (pad->button & (PAD_BUTTON_A | PAD_BUTTON_B | U_JPAD | D_JPAD | L_JPAD | R_JPAD))
                    || abs(pad->stick_x) > 40 || abs(pad->stick_y) > 40;
    if (padActivity && sKeyboardHoldDirection == PAD_HOLD_DIR_NONE && sKeyboardButtons == 0 && sKeyboardButtonsLatched == 0) {
        enum DjuiInputDevice device = djui_input_last_device();
        if (device == DJUI_INPUT_MOUSE || device == DJUI_INPUT_TOUCH) {
            djui_input_set_last_device(DJUI_INPUT_GAMEPAD);
            sMouseAnchorSet = false;
        }
    }

    pad->button |= sKeyboardButtons | sKeyboardButtonsLatched;
    sKeyboardButtonsLatched = 0;

    static enum PadHoldDirection lastPadHoldDirection = PAD_HOLD_DIR_NONE;
    static f32 padHoldTimer = 0;
    static u32 padHoldRepeats = 0;

    enum PadHoldDirection padHoldDirection = sKeyboardHoldDirection;
    // allow dpad to navigate
    if (padHoldDirection == PAD_HOLD_DIR_NONE) {
        if (pad->button & U_JPAD) {
            padHoldDirection = PAD_HOLD_DIR_UP;
        } else if (pad->button & D_JPAD) {
            padHoldDirection = PAD_HOLD_DIR_DOWN;
        } else if (pad->button & L_JPAD) {
            padHoldDirection = PAD_HOLD_DIR_LEFT;
        } else if (pad->button & R_JPAD) {
            padHoldDirection = PAD_HOLD_DIR_RIGHT;
        }
    }
    if (padHoldDirection != PAD_HOLD_DIR_NONE) {
        switch (padHoldDirection) {
            case PAD_HOLD_DIR_UP:    pad->stick_x =   0; pad->stick_y = -64; break;
            case PAD_HOLD_DIR_DOWN:  pad->stick_x =   0; pad->stick_y =  64; break;
            case PAD_HOLD_DIR_LEFT:  pad->stick_x = -64; pad->stick_y =   0; break;
            case PAD_HOLD_DIR_RIGHT: pad->stick_x =  64; pad->stick_y =   0; break;
            default: break;
        }
    } else if (pad->stick_x == 0 && pad->stick_y == 0) {
        padHoldDirection = PAD_HOLD_DIR_NONE;
    } else if (abs(pad->stick_x) > abs(pad->stick_y)) {
        padHoldDirection = (pad->stick_x < 0) ? PAD_HOLD_DIR_LEFT : PAD_HOLD_DIR_RIGHT;
    } else {
        padHoldDirection = (pad->stick_y > 0) ? PAD_HOLD_DIR_UP : PAD_HOLD_DIR_DOWN;
    }

    bool validPadHold = false;
    if (padHoldDirection == PAD_HOLD_DIR_NONE) {
        padHoldRepeats = 0;
    } else if (padHoldDirection != lastPadHoldDirection) {
        padHoldTimer = clock_elapsed() + 0.25f;
        padHoldRepeats = 0;
        validPadHold = true;
    } else if (clock_elapsed() > padHoldTimer) {
        padHoldTimer = clock_elapsed() + 0.08f;
        padHoldRepeats++;
        validPadHold = true;
    }

    if (validPadHold && gInteractableFocus == NULL && !sIgnoreAllInputsWhenBinding) {
        // left/right on a value control (slider, selection box) changes its value
        bool horizontal = (padHoldDirection == PAD_HOLD_DIR_LEFT || padHoldDirection == PAD_HOLD_DIR_RIGHT);
        struct DjuiBase* hovered = gDjuiHovered;
        if (horizontal && hovered != NULL && hovered->interactable != NULL && hovered->interactable->on_step != NULL) {
            s32 dir = (padHoldDirection == PAD_HOLD_DIR_LEFT) ? -1 : 1;
            hovered->interactable->on_step(hovered, dir, padHoldRepeats);
        } else {
            switch (padHoldDirection) {
                case PAD_HOLD_DIR_UP:    djui_cursor_move( 0, -1); break;
                case PAD_HOLD_DIR_DOWN:  djui_cursor_move( 0,  1); break;
                case PAD_HOLD_DIR_LEFT:  djui_cursor_move(-1,  0); break;
                case PAD_HOLD_DIR_RIGHT: djui_cursor_move( 1,  0); break;
                default: break;
            }
        }
    }

    lastPadHoldDirection = padHoldDirection;
}

void djui_interactable_suppress_next_click(void) {
    sSuppressNextClick = true;
}

static void djui_interactable_update_hover(void) {
    struct DjuiBase* lastHovered = gDjuiHovered;
    gDjuiHovered = NULL;
    if (!djui_input_using_touch()) {
        djui_interactable_cursor_update_active(&gDjuiRoot->base);
    }
    if (lastHovered != gDjuiHovered) {
        djui_interactable_on_hover_end(lastHovered);
        if (gDjuiHovered != NULL) {
            play_sound(SOUND_MENU_MESSAGE_NEXT_PAGE, gGlobalSoundSource);
        }
    }
    djui_interactable_on_hover(gDjuiHovered);
}

void djui_interactable_update(void) {
    // update pad
    djui_interactable_update_pad();

    // mouse / touch
    if (gInteractableBinding == NULL && !sIgnoreAllInputsWhenBinding) {
        djui_interactable_process_pointer_events();
    } else {
        if (sPointer.active) { djui_interactable_pointer_release(DJUI_CLICK_NEVER); }
        struct DjuiPointerEvent ev;
        while (djui_input_pop_pointer_event(&ev)) { }
    }

    if (djui_input_consume_back_request() && gInteractableBinding == NULL) {
        djui_panel_back();
    }

    // prevent pressing buttons when they should be ignored
    int mouseButtons = 0;
    u16 padButtons = 0;
    if (!sIgnoreAllInputsWhenBinding) {
        mouseButtons = (djui_input_last_device() == DJUI_INPUT_MOUSE) ? mouse_window_buttons : 0;
        padButtons = gInteractablePad.button;
        if (sIgnoreInteractableUntilCursorReleased) {
            if (padButtons & PAD_BUTTON_A) {
                padButtons &= ~PAD_BUTTON_A;
            } else if (!sPointer.active) {
                sIgnoreInteractableUntilCursorReleased = false;
            }
        }
    }

    // update focused
    if (gInteractableFocus) {
        u16 mainButtons = PAD_BUTTON_A | PAD_BUTTON_B;
        if ((padButtons & mainButtons) && !(sLastInteractablePad.button & mainButtons)) {
            // pressed main face button
            if (!gDjuiChatBoxFocus) {
                djui_interactable_set_input_focus(NULL);
            }
        } else {
            djui_interactable_on_focus(gInteractableFocus);
        }
    } else if ((padButtons & PAD_BUTTON_B) && !(sLastInteractablePad.button & PAD_BUTTON_B)) {
        // pressed back button on controller
        djui_panel_back();

        sLastInteractablePad = gInteractablePad;
        sLastMouseButtons = mouseButtons;
        return;
    } else if ((padButtons & PAD_BUTTON_START) && !(sLastInteractablePad.button & PAD_BUTTON_START)) {
        // pressed start button
        if (gDjuiPanelPauseCreated) { djui_panel_shutdown(); }
    }

    if (gInteractableBinding != NULL) {
        djui_interactable_on_bind(gInteractableBinding);
        // make sure to cancel all inputs when binding a key
        sIgnoreAllInputsWhenBinding = true;
        return;
    }

    if (!sPointer.active) {
        if (padButtons & PAD_BUTTON_A) {
            // gamepad / keyboard press on the element under the navigation cursor
            if (!sPadPressActive) {
                sPadPressActive = true;
                if (gDjuiHovered != NULL) {
                    gInteractableMouseDown = gDjuiHovered;
                    gDjuiHovered = NULL;
                    djui_interactable_on_cursor_down_begin(gInteractableMouseDown, true);
                }
            } else {
                djui_interactable_on_cursor_down(gInteractableMouseDown);
            }
        } else if (((padButtons & PAD_BUTTON_Z) && !(sLastInteractablePad.button & PAD_BUTTON_Z)) ||
                   ((mouseButtons & R_MOUSE_BUTTON) && !(sLastMouseButtons & R_MOUSE_BUTTON))) {
            // pressed unbind
            if (gDjuiHovered != NULL) {
                djui_bind_unbind(gDjuiHovered);
            }
        } else {
            // release
            if (sPadPressActive) {
                sPadPressActive = false;
                if (gInteractableMouseDown != NULL) {
                    struct DjuiBase* target = gInteractableMouseDown;
                    gInteractableMouseDown = NULL;
                    djui_interactable_on_cursor_down_end(target, DJUI_CLICK_IF_INSIDE);
                }
            }
            djui_interactable_update_hover();
        }
    }

    sLastInteractablePad = gInteractablePad;
    sLastMouseButtons = mouseButtons;

    // Stop ignoring inputs, but set all buttons to "pressed", so they can't reactivate during the next frame
    if (sIgnoreAllInputsWhenBinding) {
        sLastInteractablePad.button = ~0;
        sLastMouseButtons = ~0;
        sIgnoreAllInputsWhenBinding = false;
    }
}

void djui_interactable_hook_hover(struct DjuiBase* base,
                                  void (*on_hover)(struct DjuiBase*),
                                  void (*on_hover_end)(struct DjuiBase*)) {
    struct DjuiInteractable* interactable = base->interactable;
    interactable->on_hover     = on_hover;
    interactable->on_hover_end = on_hover_end;
}

void djui_interactable_hook_cursor_down(struct DjuiBase* base,
                                        void (*on_cursor_down_begin)(struct DjuiBase*, bool),
                                        void (*on_cursor_down)(struct DjuiBase*),
                                        void (*on_cursor_down_end)(struct DjuiBase*)) {
    struct DjuiInteractable* interactable = base->interactable;
    interactable->on_cursor_down_begin = on_cursor_down_begin;
    interactable->on_cursor_down       = on_cursor_down;
    interactable->on_cursor_down_end   = on_cursor_down_end;
}

void djui_interactable_hook_focus(struct DjuiBase* base,
                                  void (*on_focus_begin)(struct DjuiBase*),
                                  void (*on_focus)(struct DjuiBase*, OSContPad*),
                                  void (*on_focus_end)(struct DjuiBase*)) {
    struct DjuiInteractable* interactable = base->interactable;
    // on Android, if I don't make this change, the onscreen keyboard
    // does not automatically appear when the Player Name box is
    // touched
#ifdef __ANDROID__
    if (on_focus_begin != NULL)
#endif
    interactable->on_focus_begin = on_focus_begin;
    interactable->on_focus       = on_focus;
    interactable->on_focus_end   = on_focus_end;
}

void djui_interactable_hook_click(struct DjuiBase* base,
                                  void (*on_click)(struct DjuiBase*)) {
    struct DjuiInteractable* interactable = base->interactable;
    interactable->on_click = on_click;
}

void djui_interactable_hook_value_change(struct DjuiBase* base,
                                         void (*on_value_change)(struct DjuiBase*)) {
    struct DjuiInteractable* interactable = base->interactable;
    interactable->on_value_change = on_value_change;
}

void djui_interactable_hook_bind(struct DjuiBase* base,
                                 void (*on_bind)(struct DjuiBase*)) {
    struct DjuiInteractable* interactable = base->interactable;
    interactable->on_bind = on_bind;
}

void djui_interactable_hook_key(struct DjuiBase* base,
                                bool (*on_key_down)(struct DjuiBase*, int),
                                void (*on_key_up)(struct DjuiBase*, int)) {
    struct DjuiInteractable *interactable = base->interactable;
    interactable->on_key_down = on_key_down;
    interactable->on_key_up   = on_key_up;

}

void djui_interactable_hook_text_input(struct DjuiBase *base,
                                       void (*on_text_input)(struct DjuiBase*, char*)) {
    struct DjuiInteractable *interactable = base->interactable;
    interactable->on_text_input = on_text_input;
}

void djui_interactable_hook_text_editing(struct DjuiBase* base,
                                        void (*on_text_editing)(struct DjuiBase*, char*, int)) {
    struct DjuiInteractable *interactable = base->interactable;
    interactable->on_text_editing = on_text_editing;
}

void djui_interactable_hook_scroll(struct DjuiBase* base,
                                   void (*on_scroll)(struct DjuiBase*, float, float)) {
    struct DjuiInteractable *interactable = base->interactable;
    interactable->on_scroll = on_scroll;
}

void djui_interactable_hook_step(struct DjuiBase* base,
                                 void (*on_step)(struct DjuiBase*, s32, u32)) {
    struct DjuiInteractable *interactable = base->interactable;
    interactable->on_step = on_step;
}

void djui_interactable_hook_enabled_change(struct DjuiBase *base,
                                           void (*on_enabled_change)(struct DjuiBase*)) {
    struct DjuiInteractable *interactable = base->interactable;
    interactable->on_enabled_change = on_enabled_change;
}

void djui_interactable_create(struct DjuiBase* base, void (*update_style)(struct DjuiBase*)) {

    if (base->interactable != NULL) {
        free(base->interactable);
    }

    struct DjuiInteractable* interactable = calloc(1, sizeof(struct DjuiInteractable));
    interactable->enabled = true;
    base->interactable = interactable;

    base->interactable->update_style = update_style;
}
