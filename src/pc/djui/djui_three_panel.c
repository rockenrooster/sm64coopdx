#include <math.h>
#include "djui.h"
#include "engine/math_util.h"
#include "pc/utils/misc.h"

#define DJUI_SCROLL_FRICTION     4.0f  // fling velocity decays by e^-4 per second
#define DJUI_SCROLL_MIN_VELOCITY 20.0f // units per second
#define DJUI_SCROLL_MAX_VELOCITY 6000.0f
#define DJUI_SCROLLBAR_MIN_THUMB 24.0f

struct DjuiBase* djui_three_panel_get_header(struct DjuiThreePanel* threePanel) {
    struct DjuiBase* children[3] = { NULL };
    struct DjuiBaseChild* child = threePanel->base.child;
    for (int i = 0; i < 3; i++) {
        if (child == NULL || child->base == NULL) { break; }
        children[i] = child->base;
        child = child->next;
    }
    return children[0];
}

struct DjuiBase* djui_three_panel_get_body(struct DjuiThreePanel* threePanel) {
    struct DjuiBase* children[3] = { NULL };
    struct DjuiBaseChild* child = threePanel->base.child;
    for (int i = 0; i < 3; i++) {
        if (child == NULL || child->base == NULL) { break; }
        children[i] = child->base;
        child = child->next;
    }
    return children[1];
}

struct DjuiBase* djui_three_panel_get_footer(struct DjuiThreePanel* threePanel) {
    struct DjuiBase* children[3] = { NULL };
    struct DjuiBaseChild* child = threePanel->base.child;
    for (int i = 0; i < 3; i++) {
        if (child == NULL || child->base == NULL) { break; }
        children[i] = child->base;
        child = child->next;
    }
    return children[2];
}

void djui_three_panel_set_min_header_size_type(struct DjuiThreePanel* threePanel, enum DjuiScreenValueType minHeaderSizeType) {
    threePanel->minHeaderSize.type = minHeaderSizeType;
}

void djui_three_panel_set_min_header_size(struct DjuiThreePanel* threePanel, f32 minHeaderSize) {
    threePanel->minHeaderSize.value = minHeaderSize;
}

void djui_three_panel_set_body_size_type(struct DjuiThreePanel* threePanel, enum DjuiScreenValueType bodySizeType) {
    threePanel->bodySize.type = bodySizeType;
}

void djui_three_panel_set_body_size(struct DjuiThreePanel* threePanel, f32 bodySize) {
    threePanel->bodySize.value = bodySize;
}

void djui_three_panel_set_min_footer_size_type(struct DjuiThreePanel* threePanel, enum DjuiScreenValueType minFooterSizeType) {
    threePanel->minFooterSize.type = minFooterSizeType;
}

void djui_three_panel_set_min_footer_size(struct DjuiThreePanel* threePanel, f32 minFooterSize) {
    threePanel->minFooterSize.value = minFooterSize;
}

void djui_three_panel_recalculate_body_size(struct DjuiThreePanel* threePanel) {
    struct DjuiFlowLayout* body = (struct DjuiFlowLayout*)djui_three_panel_get_body(threePanel);
    struct DjuiBaseChild* child = body->base.child;

    if (threePanel->bodySize.value != 0) { return; }

    if (body->margin.type != DJUI_SVT_ABSOLUTE) {
        return;
    }

    f32 bodyHeight = body->margin.value;
    while (child != NULL) {
        bodyHeight += body->margin.value;
        bodyHeight += child->base->height.value;
        if (child->base->height.type != DJUI_SVT_ABSOLUTE) {
            return;
        }
        child = child->next;
    }
    if (bodyHeight < 0) { bodyHeight = 0; }
    djui_three_panel_set_body_size(threePanel, bodyHeight);
}

  ////////////
 // events //
////////////

bool djui_three_panel_render(struct DjuiBase* base) {
    struct DjuiThreePanel* threePanel = (struct DjuiThreePanel*)base;

    struct DjuiBase* children[3] = { NULL };
    struct DjuiBaseChild* child = base->child;
    for (int i = 0; i < 3; i++) {
        if (child == NULL || child->base == NULL) { break; }
        children[i] = child->base;
        child = child->next;
    }

    struct DjuiBase* head = children[0];
    struct DjuiBase* body = children[1];
    struct DjuiBase* foot = children[2];

    if (body == NULL) { return false; }

    struct DjuiBaseRect* parentComp = &base->comp;
    f32 tPad = (base->padding.top.type == DJUI_SVT_RELATIVE)    ? parentComp->height * base->padding.top.value    : base->padding.top.value;
    f32 bPad = (base->padding.bottom.type == DJUI_SVT_RELATIVE) ? parentComp->height * base->padding.bottom.value : base->padding.bottom.value;

    f32 myHeight = base->comp.height - tPad - bPad;
    f32 minHeaderSize = (threePanel->minHeaderSize.type == DJUI_SVT_RELATIVE) ? base->comp.height * threePanel->minHeaderSize.value : threePanel->minHeaderSize.value;
    f32 minFooterSize = (threePanel->minFooterSize.type == DJUI_SVT_RELATIVE) ? base->comp.height * threePanel->minFooterSize.value : threePanel->minFooterSize.value;
    f32 largestMinSize = fmax(minHeaderSize, minFooterSize);

    f32 headerSize = minHeaderSize;
    f32 bodySize   = (threePanel->bodySize.type == DJUI_SVT_RELATIVE) ? base->comp.height * threePanel->bodySize.value : threePanel->bodySize.value;
    f32 footerSize = minFooterSize;

    if (minHeaderSize + minFooterSize >= myHeight) {
        bodySize = 0;
        headerSize = myHeight * (minHeaderSize / (minHeaderSize + minFooterSize));
        footerSize = myHeight * (minFooterSize / (minHeaderSize + minFooterSize));
    } else if (minHeaderSize + bodySize + minFooterSize >= myHeight) {
        bodySize = myHeight - headerSize - footerSize;
    } else if (largestMinSize * 2.0f + bodySize >= myHeight) {
        if (minHeaderSize > minFooterSize) {
            footerSize = myHeight - headerSize - bodySize;
        } else {
            headerSize = myHeight - footerSize - bodySize;
        }
    } else {
        headerSize = (myHeight - bodySize) / 2.0f;
        footerSize = (myHeight - bodySize) / 2.0f;
    }

    if (head != NULL) {
        //djui_base_set_location_type(head, DJUI_SVT_ABSOLUTE, DJUI_SVT_ABSOLUTE);
        //djui_base_set_location(head, 0, 0);
        djui_base_set_size_type(head, DJUI_SVT_RELATIVE, DJUI_SVT_ABSOLUTE);
        djui_base_set_size(head, 1.0f, headerSize);
        djui_base_set_alignment(head, DJUI_HALIGN_LEFT, DJUI_VALIGN_TOP);
    }

    if (body != NULL) {
        djui_base_set_location_type(body, DJUI_SVT_ABSOLUTE, DJUI_SVT_ABSOLUTE);
        djui_base_set_location(body, 0, headerSize);
        djui_base_set_size_type(body, DJUI_SVT_RELATIVE, DJUI_SVT_ABSOLUTE);
        djui_base_set_size(body, 1.0f, bodySize);
        djui_base_set_alignment(body, DJUI_HALIGN_LEFT, DJUI_VALIGN_TOP);

        // scrollable body: when the menu content is taller than the visible body
        // area, shift the children up so the rest of the menu can be reached
        bool canScroll = threePanel->scrollable && (body->child != NULL);
        f32 contentHeight = 0;
        if (canScroll) {
            struct DjuiFlowLayout* flow = (struct DjuiFlowLayout*)body;
            canScroll = (flow->margin.type == DJUI_SVT_ABSOLUTE);
            struct DjuiBaseChild* child = body->child;
            while (child != NULL && canScroll) {
                if (child->base->height.type != DJUI_SVT_ABSOLUTE
                    || child->base->y.type != DJUI_SVT_ABSOLUTE) {
                    canScroll = false;
                    break;
                }
                // hidden children take no space in the flow layout
                if (child->base->visible) {
                    contentHeight += child->base->height.value + flow->margin.value;
                }
                child = child->next;
            }
        }

        threePanel->scrollMax = (canScroll && contentHeight > bodySize) ? (contentHeight - bodySize) : 0;
        threePanel->contentHeight = contentHeight;

        // kinetic scrolling: advance the fling by real time so it feels the same at any framerate
        f64 now = clock_elapsed_f64();
        f32 dt = (threePanel->scrollLastUpdate > 0) ? (f32)(now - threePanel->scrollLastUpdate) : 0;
        threePanel->scrollLastUpdate = now;
        if (dt > 0.1f) { dt = 0.1f; }
        if (!threePanel->scrollHeld && threePanel->scrollVelocity != 0 && dt > 0) {
            threePanel->scrollY += threePanel->scrollVelocity * dt;
            threePanel->scrollVelocity *= exp(-DJUI_SCROLL_FRICTION * dt);
            if (fabs(threePanel->scrollVelocity) < DJUI_SCROLL_MIN_VELOCITY) { threePanel->scrollVelocity = 0; }
            if (threePanel->scrollY <= 0 || threePanel->scrollY >= threePanel->scrollMax) { threePanel->scrollVelocity = 0; }
            threePanel->scrollNudgeUntil = clock_elapsed() + 0.5f;
        }

        if (threePanel->scrollMax <= 0) {
            threePanel->scrollY = 0;
            threePanel->scrollVelocity = 0;
        } else {
            threePanel->scrollY = clamp(threePanel->scrollY, 0.0f, threePanel->scrollMax);

            // keep the focused/hovered element visible while navigating with a
            // keyboard or gamepad. With a mouse or touch the user scrolls
            // themselves, and nudging would fight them.
            struct DjuiBase* focusBase = NULL;
            enum DjuiInputDevice device = djui_input_last_device();
            bool navigating = (device == DJUI_INPUT_KEYBOARD || device == DJUI_INPUT_GAMEPAD);
            if (clock_elapsed() > threePanel->scrollNudgeUntil && !threePanel->scrollHeld) {
                if (gInteractableFocus != NULL) {
                    focusBase = gInteractableFocus;
                } else if (navigating) {
                    focusBase = gDjuiHovered;
                }
            }
            if (focusBase != NULL) {
                struct DjuiBase* parent = focusBase;
                while (parent != NULL && parent != body) { parent = parent->parent; }
                if (parent == body) {
                    f32 bodyTop    = base->comp.y + tPad + headerSize;
                    f32 bodyBottom = bodyTop + bodySize;
                    f32 elemTop    = focusBase->elem.y;
                    f32 elemBottom = elemTop + focusBase->elem.height;
                    if (elemTop < bodyTop) {
                        threePanel->scrollY -= (bodyTop - elemTop);
                    } else if (elemBottom > bodyBottom) {
                        threePanel->scrollY += (elemBottom - bodyBottom);
                    }
                    threePanel->scrollY = clamp(threePanel->scrollY, 0.0f, threePanel->scrollMax);
                }
            }
        }

        // shift all body children up by the scroll offset (0 when not scrolling)
        struct DjuiBaseChild* child = body->child;
        while (child != NULL) {
            if (child->base->y.type == DJUI_SVT_ABSOLUTE) {
                child->base->y.value = -threePanel->scrollY;
            }
            child = child->next;
        }
    }

    if (foot != NULL) {
        djui_base_set_location_type(foot, DJUI_SVT_ABSOLUTE, DJUI_SVT_ABSOLUTE);
        djui_base_set_location(foot, 0, headerSize + bodySize);
        djui_base_set_size_type(foot, DJUI_SVT_RELATIVE, DJUI_SVT_ABSOLUTE);
        djui_base_set_size(foot, 1.0f, footerSize);
        djui_base_set_alignment(foot, DJUI_HALIGN_LEFT, DJUI_VALIGN_TOP);
    }

    djui_rect_render(base);
    return true;
}

static void djui_three_panel_render_flat_rect(struct DjuiBase* base, f32 x, f32 y, f32 w, f32 h, struct DjuiColor color) {
    struct DjuiBaseRect* clip = &base->clip;
    f32 x1 = fmax(x, clip->x);
    f32 y1 = fmax(y, clip->y);
    f32 x2 = fmin(x + w, clip->x + clip->width);
    f32 y2 = fmin(y + h, clip->y + clip->height);
    if (x2 <= x1 || y2 <= y1) { return; }

    f32 translatedX = x1;
    f32 translatedY = y1;
    djui_gfx_position_translate(&translatedX, &translatedY);
    create_dl_translation_matrix(DJUI_MTX_PUSH, translatedX, translatedY, 0);

    f32 translatedWidth  = x2 - x1;
    f32 translatedHeight = y2 - y1;
    djui_gfx_scale_translate(&translatedWidth, &translatedHeight);
    create_dl_scale_matrix(DJUI_MTX_NOPUSH, translatedWidth, translatedHeight, 1.0f);

    gDPSetEnvColor(gDisplayListHead++, color.r, color.g, color.b, color.a);
    gSPDisplayList(gDisplayListHead++, dl_djui_simple_rect);
    gSPPopMatrix(gDisplayListHead++, G_MTX_MODELVIEW);
}

static f32 djui_three_panel_thumb_height(struct DjuiThreePanel* threePanel) {
    if (threePanel->contentHeight <= 0) { return threePanel->bodyHeight; }
    f32 thumb = threePanel->bodyHeight * (threePanel->bodyHeight / threePanel->contentHeight);
    return clamp(thumb, fmin(DJUI_SCROLLBAR_MIN_THUMB, threePanel->bodyHeight), threePanel->bodyHeight);
}

static void djui_three_panel_on_child_render(struct DjuiBase* base, struct DjuiBase* child) {
    struct DjuiThreePanel* threePanel = (struct DjuiThreePanel*)base;
    if (child != djui_three_panel_get_body(threePanel)) { return; }

    // remember where the body ended up this frame
    threePanel->bodyX = child->elem.x;
    threePanel->bodyY = child->elem.y;
    threePanel->bodyWidth = child->elem.width;
    threePanel->bodyHeight = child->elem.height;

    // the scrollbar lives in the panel's right padding so it never covers content
    f32 rPad = (base->padding.right.type == DJUI_SVT_RELATIVE) ? base->elem.width * base->padding.right.value : base->padding.right.value;
    f32 gutter = fmax(rPad, 4.0f);
    threePanel->scrollbarX = threePanel->bodyX + threePanel->bodyWidth;
    threePanel->scrollbarWidth = gutter;

    if (threePanel->scrollMax <= 0 || threePanel->bodyHeight <= 0) { return; }

    bool active = threePanel->scrollHeld
               || threePanel->scrollVelocity != 0
               || clock_elapsed() < threePanel->scrollbarActiveUntil;
    f32 barWidth = active ? fmin(gutter * 0.6f, 10.0f) : fmin(gutter * 0.35f, 6.0f);
    f32 barX = threePanel->scrollbarX + (gutter - barWidth) * 0.5f;

    // track
    struct DjuiColor track = { 255, 255, 255, active ? 40 : 24 };
    djui_three_panel_render_flat_rect(base, barX, threePanel->bodyY, barWidth, threePanel->bodyHeight, track);

    // thumb
    f32 thumbHeight = djui_three_panel_thumb_height(threePanel);
    f32 thumbY = threePanel->bodyY + (threePanel->bodyHeight - thumbHeight) * (threePanel->scrollY / threePanel->scrollMax);
    struct DjuiColor thumb = active ? (struct DjuiColor){ 255, 255, 255, 230 } : (struct DjuiColor){ 220, 220, 220, 150 };
    djui_three_panel_render_flat_rect(base, barX, thumbY, barWidth, thumbHeight, thumb);
}

static void djui_three_panel_destroy(struct DjuiBase* base) {
    struct DjuiThreePanel* threePanel = (struct DjuiThreePanel*)base;
    free(threePanel);
}

struct DjuiThreePanel* djui_three_panel_create(struct DjuiBase* parent, f32 minHeaderSize, f32 bodySize, f32 minFooterSize) {
    struct DjuiThreePanel* threePanel = calloc(1, sizeof(struct DjuiThreePanel));
    struct DjuiBase* base = &threePanel->base;

    djui_base_init(parent, base, djui_three_panel_render, djui_three_panel_destroy);
    djui_three_panel_set_min_header_size(threePanel, minHeaderSize);
    djui_three_panel_set_body_size(threePanel, bodySize);
    djui_three_panel_set_min_footer_size(threePanel, minFooterSize);
    threePanel->scrollable = true;
    base->on_child_render = djui_three_panel_on_child_render;

    return threePanel;
}

bool djui_three_panel_scroll(struct DjuiThreePanel* threePanel, float amount) {
    if (threePanel == NULL) { return false; }
    if (threePanel->scrollMax <= 0) { return false; }
    threePanel->scrollNudgeUntil = clock_elapsed() + 0.5f;
    threePanel->scrollbarActiveUntil = clock_elapsed() + 0.8f;
    f32 oldY = threePanel->scrollY;
    threePanel->scrollY += amount;
    if (threePanel->scrollY < 0) { threePanel->scrollY = 0; }
    if (threePanel->scrollY > threePanel->scrollMax) { threePanel->scrollY = threePanel->scrollMax; }
    return threePanel->scrollY != oldY;
}

void djui_three_panel_scroll_to(struct DjuiThreePanel* threePanel, float scrollY) {
    if (threePanel == NULL) { return; }
    threePanel->scrollVelocity = 0;
    djui_three_panel_scroll(threePanel, scrollY - threePanel->scrollY);
}

void djui_three_panel_fling(struct DjuiThreePanel* threePanel, float velocity) {
    if (threePanel == NULL || threePanel->scrollMax <= 0) { return; }
    threePanel->scrollVelocity = clamp(velocity, -DJUI_SCROLL_MAX_VELOCITY, DJUI_SCROLL_MAX_VELOCITY);
    if (fabs(threePanel->scrollVelocity) < DJUI_SCROLL_MIN_VELOCITY) { threePanel->scrollVelocity = 0; }
    threePanel->scrollLastUpdate = clock_elapsed_f64();
    threePanel->scrollbarActiveUntil = clock_elapsed() + 0.8f;
}

void djui_three_panel_set_scroll_held(struct DjuiThreePanel* threePanel, bool held) {
    if (threePanel == NULL) { return; }
    threePanel->scrollHeld = held;
    if (held) { threePanel->scrollVelocity = 0; }
    threePanel->scrollbarActiveUntil = clock_elapsed() + 0.8f;
}

bool djui_three_panel_can_scroll(struct DjuiThreePanel* threePanel) {
    return threePanel != NULL && threePanel->scrollMax > 0;
}

bool djui_three_panel_contains(struct DjuiThreePanel* threePanel, f32 x, f32 y) {
    if (threePanel == NULL || !threePanel->base.visible) { return false; }
    struct DjuiBaseRect* elem = &threePanel->base.elem;
    return x >= elem->x && x <= elem->x + elem->width
        && y >= elem->y && y <= elem->y + elem->height;
}

bool djui_three_panel_scrollbar_hit(struct DjuiThreePanel* threePanel, f32 x, f32 y) {
    if (!djui_three_panel_can_scroll(threePanel)) { return false; }
    return x >= threePanel->scrollbarX && x <= threePanel->scrollbarX + threePanel->scrollbarWidth
        && y >= threePanel->bodyY && y <= threePanel->bodyY + threePanel->bodyHeight;
}

void djui_three_panel_scrollbar_drag(struct DjuiThreePanel* threePanel, f32 y) {
    if (!djui_three_panel_can_scroll(threePanel)) { return; }
    f32 thumbHeight = djui_three_panel_thumb_height(threePanel);
    f32 range = threePanel->bodyHeight - thumbHeight;
    if (range <= 0) { return; }
    f32 t = clamp((y - threePanel->bodyY - thumbHeight * 0.5f) / range, 0.0f, 1.0f);
    djui_three_panel_scroll_to(threePanel, t * threePanel->scrollMax);
}

struct DjuiThreePanel* djui_three_panel_get_from_base(struct DjuiBase* base) {
    while (base != NULL) {
        if (base->render == djui_three_panel_render) {
            return (struct DjuiThreePanel*)base;
        }
        base = base->parent;
    }
    return NULL;
}
