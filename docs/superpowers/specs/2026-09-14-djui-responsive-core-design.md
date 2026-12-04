# DJUI Responsive Core — Design

**Date:** 2026-09-14
**Status:** In progress
**Branch:** `android`
**Scope (user-selected):** New DJUI core (input + layout), menus only. Goals: adapts to screen, feels snappy, easy to hit. Touch *and* keyboard/mouse (and gamepad) friendly.

## Goal

Rebuild DJUI's input and layout foundation so every existing menu panel (36 panels plus Lua mod menus) becomes touch-friendly and responsive without rewriting each panel from scratch. The public widget API (`djui_button_create`, `djui_checkbox_create`, `djui_panel_add`, ...) stays source compatible.

## Non-goals

- Chat box, touch-controls overlay, player list, HUD (out of scope for this pass).
- Replacing the renderer or DJUI's retained widget tree.
- New visual theme system (existing themes keep working).

## Problems in the current core

| Problem | Cause | Effect |
|---|---|---|
| Missed taps / clicks | `djui_interactable_update()` runs at 30 Hz and *polls* `mouse_window_buttons` (`GetKeyState` / `SDL_GetMouseState`). A press+release inside one tick is never seen. | Quick taps on Android do nothing. |
| Accidental toggles while scrolling | Checkbox and selection box act on *press* (`on_cursor_down_begin`); touch drag-scroll lives in `controller_touchscreen.c` and can only suppress the *click*. | Dragging a list over a checkbox flips it. |
| Tiny targets on phones | Auto UI scale is `windowHeight / 960` rounded, ignoring DPI. Rows are 32 units, buttons 64. | On a 400 dpi phone a checkbox row is ~2 mm tall. |
| Sluggish navigation | Panel slide takes a fixed number of frames and disables input; `djui_panel_back()` is ignored mid-transition. | Fast double "Back" gets dropped. |
| Scroll feels dead | Scroll is 1:1 with no inertia, no indicator, no scrollbar for mouse; keep-in-view nudge also fires for mouse hover. | Long menus are hard to use with touch and mouse. |
| Keyboard gaps | No Tab / Shift+Tab, Space, PageUp/PageDown/Home/End; sliders need an extra "enter focus" press. | Keyboard-only use is clumsy. |

## Architecture

### 1. Pointer event queue — `djui_input.c/.h` (new)

Platform layers push events instead of DJUI polling state:

```c
enum DjuiInputDevice { DJUI_INPUT_NONE, DJUI_INPUT_MOUSE, DJUI_INPUT_TOUCH, DJUI_INPUT_KEYBOARD, DJUI_INPUT_GAMEPAD };
enum DjuiPointerType { DJUI_POINTER_DOWN, DJUI_POINTER_MOVE, DJUI_POINTER_UP, DJUI_POINTER_CANCEL };
void djui_input_pointer_event(enum DjuiPointerType type, enum DjuiInputDevice device, s64 id, f32 windowX, f32 windowY);
```

Sources:
- **SDL** (`gfx_sdl.c`): `SDL_MOUSEBUTTONDOWN/UP`, `SDL_MOUSEMOTION`. Synthetic mouse events from touch (`which == SDL_TOUCH_MOUSEID`) are dropped on `TOUCH_CONTROLS` builds (fingers arrive separately) and tagged as touch otherwise.
- **Android fingers** (`controller_touchscreen.c`): fingers not claimed by an on-screen control are forwarded. Replaces the old drag-scroll hack.
- **DXGI** (`gfx_dxgi.cpp`): `WM_LBUTTONDOWN/UP`, `WM_MOUSEMOVE` (with `SetCapture`), `WM_XBUTTON1` = back. Touch-generated mouse messages are detected via the `GetMessageExtraInfo()` pen/touch signature.

Events are queued (ring buffer) and drained in order by `djui_interactable_update()`, so a down+up in one tick still produces a click. The last device used is tracked (`djui_input_last_device()`), which drives hover sounds, cursor visibility and keep-in-view scrolling.

### 2. Gesture recognizer (in `djui_interactable.c`)

Per primary pointer:

```
DOWN   -> hit test (touch: nearest interactable within a small slop) -> PRESSED (pressed style shown immediately)
MOVE   -> beyond slop?
            slider & mostly horizontal  -> DRAG_WIDGET (on_cursor_down each move)
            touch & scrollable panel    -> SCROLLING (cancel press, no click)
            mouse                       -> stays PRESSED (click only if released inside)
UP     -> PRESSED: on_cursor_down_end + click if inside; SCROLLING: fling with release velocity
CANCEL -> drop press, no click
```

Slop is physical (≈2.5 mm) so it behaves the same on every screen. Mouse presses on a slider still jump + drag immediately.

### 3. Scrolling (`djui_three_panel.c`)

- Kinetic scroll: velocity from drag, exponential friction, clamped at edges.
- Scroll indicator drawn on top of the body; mouse can drag the thumb.
- Mouse wheel and PageUp/PageDown/Home/End scroll the active panel.
- Keep-focused-element-in-view only when the last device was keyboard/gamepad.

### 4. Scale and metrics

- `djui_gfx_get_scale()` auto mode: unchanged for pointer layouts; in touch layout it is raised so one DJUI unit is a fixed physical size (64-unit button ≈ 9 mm), using the display DPI, while keeping at least ~420 units of height.
- `gDjuiMetrics` tokens (recomputed when panels are built): `rowHeight` (32 pointer / 48 touch), `buttonHeight`, `margin`, `panelPadding`, `headerHeight`.
- Touch layout: Auto (on for `TOUCH_CONTROLS` builds) / On / Off, new option in Menu Options.
- Built-in widgets size themselves from metrics; panels use `DJUI_ROW_HEIGHT` / `DJUI_BUTTON_HEIGHT` instead of literal 32 / 64.

### 5. Responsive panel frame (`djui_panel_menu_create`)

- Panel width is clamped to the screen (full width on narrow screens).
- Short screens get a smaller header and padding.
- Main menu logo shrinks with available height.

### 6. Widgets

- Checkbox / selection box act on click (release), never on press.
- Slider: touch tap sets value, horizontal drag adjusts; vertical drag scrolls the panel.
- Keyboard/gamepad: Left/Right on a hovered slider or selection box changes the value directly; Tab / Shift+Tab move between elements; Space/Enter activate.
- Clear high-contrast hover (mouse), pressed (all), and focus (keyboard/gamepad) states.
- Hover sound only for mouse/keyboard/gamepad.

### 7. Panel transitions

- Time-based (~120 ms) instead of frame-count based.
- A new add/back while a transition runs finishes the current one instantly instead of being dropped.

## Compatibility

- All existing `djui_*_create` signatures unchanged. `on_cursor_down_begin` hooks still fire on press.
- Lua mod menus use the same widgets and inherit the changes.
- `mouse_window_buttons` polling stays for Lua (`djui_hud_get_mouse_buttons*`) and gameplay.
- `djui_interactable_suppress_next_click()` kept as a no-op-safe shim.

## Phases

1. [x] Input queue + gesture recognizer + click-on-release widgets + kinetic scroll (remove touchscreen hack).
2. [x] Scale / metrics / touch layout option / responsive panel frame.
3. [x] Keyboard navigation (Tab, Left/Right adjust, PageUp/Down/Home/End, Space), scroll indicator + thumb drag, whole-row selection box highlight.
4. [x] Panel sweep: 32-unit rows to `DJUI_ROW_HEIGHT`, adaptive main menu (logo shrinks, 2x2 button grid on short screens), time-based interruptible transitions.
5. [x] Build Windows + Android. Verified on Windows with scripted mouse, keyboard and simulated touch input (touch layout forced on with a fake 400 dpi).

## Files

| File | Change |
|---|---|
| `src/pc/djui/djui_input.c/.h` | New: pointer event queue, last-device tracking, DPI helpers |
| `src/pc/djui/djui_metrics.c/.h` | New: touch layout switch and row/button metrics |
| `src/pc/djui/djui_interactable.c/.h` | Event-driven pointer gestures, keyboard latch, Tab/Space/Page keys, `on_step` hook |
| `src/pc/djui/djui_three_panel.c/.h` | Kinetic scroll, scrollbar drawing + dragging, hidden children excluded from content height |
| `src/pc/djui/djui_cursor.c/.h` | Device-aware cursor, clip-aware hit tests, sequential (Tab) navigation |
| `src/pc/djui/djui_gfx.c` | DPI-aware scale in the touch layout |
| `src/pc/djui/djui_panel.c` | Time-based, interruptible transitions |
| `src/pc/djui/djui_panel_menu.c` | Panel width clamps to the screen |
| `src/pc/djui/djui_checkbox.c`, `djui_selectionbox.c`, `djui_slider.c`, `djui_inputbox.c`, `djui_button.c`, `djui_paginated.c`, `djui_lobby_entry.c` | Click-on-release, `on_step`, metric sizes |
| `src/pc/djui/djui_panel_*.c` | Row sizes, main menu layout, touch layout option |
| `src/pc/gfx/gfx_sdl.c`, `gfx_dxgi.cpp` | Push mouse/touch events, mouse back button |
| `src/pc/controller/controller_touchscreen.c` | Forward free fingers (and fingers on the open menu) to DJUI; old drag-scroll hack removed |
| `src/pc/configfile.c/.h`, `lang/*.ini` | `djui_touch_layout` option (Auto/On/Off) |

## Not verified yet

- On a real Android device (no device was connected). Touch scale uses Android's density DPI; if menus come out too large or small, tune `DJUI_TOUCH_MM_PER_UNIT` in `djui_gfx.c`.
- Windows touchscreens (touch-generated mouse messages are detected but untested).
