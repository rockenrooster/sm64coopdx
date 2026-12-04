#pragma once
#include "djui.h"

struct DjuiThreePanel {
    struct DjuiBase base;
    struct DjuiScreenValue minHeaderSize;
    struct DjuiScreenValue bodySize;
    struct DjuiScreenValue minFooterSize;
    bool temporary;
    bool (*on_back)(struct DjuiBase*);
    bool scrollable;
    f32 scrollY;
    f32 scrollMax;
    f32 scrollNudgeUntil; // skip the keep-in-view nudge while the user is actively scrolling
    f32 scrollVelocity;   // units per second, for kinetic (fling) scrolling
    f64 scrollLastUpdate;
    bool scrollHeld;      // a finger or the scrollbar thumb is currently controlling the scroll
    f32 scrollbarActiveUntil;
    // body geometry from the last render, used for scrollbar drawing and hit tests
    f32 bodyX, bodyY, bodyWidth, bodyHeight;
    f32 contentHeight;
    f32 scrollbarX, scrollbarWidth;
    // width the panel would like; it shrinks to fit narrow screens (0 = fixed width)
    f32 preferredWidth;
    f32 appliedWidth; // last width set by the responsive sizing, to notice panels resizing themselves
};

bool djui_three_panel_scroll(struct DjuiThreePanel* threePanel, float amount);
void djui_three_panel_scroll_to(struct DjuiThreePanel* threePanel, float scrollY);
void djui_three_panel_fling(struct DjuiThreePanel* threePanel, float velocity);
void djui_three_panel_set_scroll_held(struct DjuiThreePanel* threePanel, bool held);
bool djui_three_panel_can_scroll(struct DjuiThreePanel* threePanel);
bool djui_three_panel_contains(struct DjuiThreePanel* threePanel, f32 x, f32 y);
bool djui_three_panel_scrollbar_hit(struct DjuiThreePanel* threePanel, f32 x, f32 y);
void djui_three_panel_scrollbar_drag(struct DjuiThreePanel* threePanel, f32 y);
struct DjuiThreePanel* djui_three_panel_get_from_base(struct DjuiBase* base);

struct DjuiBase* djui_three_panel_get_header(struct DjuiThreePanel* threePanel);
struct DjuiBase* djui_three_panel_get_body(struct DjuiThreePanel* threePanel);
struct DjuiBase* djui_three_panel_get_footer(struct DjuiThreePanel* threePanel);

void djui_three_panel_set_min_header_size_type(struct DjuiThreePanel* threePanel, enum DjuiScreenValueType minHeaderSizeType);
void djui_three_panel_set_min_header_size(struct DjuiThreePanel* threePanel, f32 minHeaderSize);
void djui_three_panel_set_body_size_type(struct DjuiThreePanel* threePanel, enum DjuiScreenValueType bodySizeType);
void djui_three_panel_set_body_size(struct DjuiThreePanel* threePanel, f32 bodySize);
void djui_three_panel_set_min_footer_size_type(struct DjuiThreePanel* threePanel, enum DjuiScreenValueType minFooterSizeType);
void djui_three_panel_set_min_footer_size(struct DjuiThreePanel* threePanel, f32 minFooterSize);
void djui_three_panel_recalculate_body_size(struct DjuiThreePanel* threePanel);

struct DjuiThreePanel* djui_three_panel_create(struct DjuiBase* parent, f32 minHeaderSize, f32 bodySize, f32 minFooterSize);
