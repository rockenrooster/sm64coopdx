#include <stdio.h>
#include <string.h>
#include "djui.h"

extern ALIGNED8 u8 texture_selectionbox_back_icon[];
extern ALIGNED8 u8 texture_selectionbox_forward_icon[];

static void djui_selectionbox_update_style(struct DjuiBase* base) {
    struct DjuiSelectionbox* selectionbox = (struct DjuiSelectionbox*)base;
    struct DjuiTheme* theme = gDjuiThemes[configDjuiTheme];
    // the whole row is clickable, so it highlights as a whole
    bool activeRegion = true;

    if (!selectionbox->base.enabled) {
        struct DjuiSelectionbox* selectionbox = (struct DjuiSelectionbox*)base;
        struct DjuiColor bc = djui_theme_shade_color(theme->interactables.defaultBorderColor, 0.6f);
        struct DjuiColor rc = djui_theme_shade_color(theme->interactables.defaultRectColor, 0.6f);
        struct DjuiColor tc = theme->interactables.textColor;

        djui_base_set_border_color(&selectionbox->rect->base, bc.r, bc.g, bc.b, bc.a);
        djui_base_set_color(&selectionbox->rect->base, rc.r, rc.g, rc.b, rc.a);
        djui_base_set_color(&selectionbox->rectText->base, tc.r, tc.g, tc.b, tc.a);

        djui_base_set_location(&selectionbox->rectText->base, 0.0f, 0.0f);
        djui_base_set_color(&selectionbox->rectImage->base, tc.r, tc.g, tc.b, tc.a);
        djui_base_set_color(&selectionbox->rectImage2->base, tc.r, tc.g, tc.b, tc.a);
        djui_base_set_color(&selectionbox->text->base, 220, 220, 220, 255);
    } else if (gDjuiCursorDownOn == base && activeRegion) {
        struct DjuiColor bc = theme->interactables.cursorDownBorderColor;
        struct DjuiColor rc = theme->interactables.cursorDownRectColor;

        djui_base_set_border_color(&selectionbox->rect->base, bc.r, bc.g, bc.b, bc.a);
        djui_base_set_color(&selectionbox->rect->base, rc.r, rc.g, rc.b, rc.a);

        djui_base_set_location(&selectionbox->rectText->base, 0.5f, 0.5f);
        djui_base_set_color(&selectionbox->text->base, 220, 220, 220, 255);
    } else if (gDjuiHovered == base && activeRegion) {
        struct DjuiColor bc = theme->interactables.hoveredBorderColor;
        struct DjuiColor rc = theme->interactables.hoveredRectColor;

        djui_base_set_border_color(&selectionbox->rect->base, bc.r, bc.g, bc.b, bc.a);
        djui_base_set_color(&selectionbox->rect->base, rc.r, rc.g, rc.b, rc.a);

        djui_base_set_location(&selectionbox->rectText->base, -1.0f, -1.0f);
        djui_base_set_color(&selectionbox->text->base, 220, 220, 220, 255);
    } else {
        struct DjuiSelectionbox* selectionbox = (struct DjuiSelectionbox*)base;
        struct DjuiColor bc = theme->interactables.defaultBorderColor;
        struct DjuiColor rc = theme->interactables.defaultRectColor;
        struct DjuiColor tc = theme->interactables.textColor;

        djui_base_set_border_color(&selectionbox->rect->base, bc.r, bc.g, bc.b, bc.a);
        djui_base_set_color(&selectionbox->rect->base, rc.r, rc.g, rc.b, rc.a);
        djui_base_set_color(&selectionbox->rectText->base, tc.r, tc.g, tc.b, tc.a);

        djui_base_set_location(&selectionbox->rectText->base, 0.0f, 0.0f);
        djui_base_set_color(&selectionbox->rectImage->base, tc.r, tc.g, tc.b, tc.a);
        djui_base_set_color(&selectionbox->rectImage2->base, tc.r, tc.g, tc.b, tc.a);
        djui_base_set_color(&selectionbox->text->base, 220, 220, 220, 255);
    }
}

static void djui_selectionbox_get_cursor_hover_location(struct DjuiBase* base, f32* x, f32* y) {
    struct DjuiSelectionbox* selectionbox = (struct DjuiSelectionbox*)base;
    struct DjuiBase* rectBase = &selectionbox->rect->base;
    *x = (rectBase->elem.x + rectBase->elem.width  * 3.0f / 4.0f);
    *y = (rectBase->elem.y + rectBase->elem.height * 3.0f / 4.0f);
}

void djui_selectionbox_update_value(struct DjuiBase* base) {
    struct DjuiSelectionbox* selectionbox = (struct DjuiSelectionbox*)base;
    djui_text_set_text(selectionbox->rectText, selectionbox->choices[*selectionbox->value]);
}

static void djui_selectionbox_step(struct DjuiBase* base, s32 dir) {
    struct DjuiSelectionbox* selectionbox = (struct DjuiSelectionbox*)base;
    if (selectionbox->choiceCount == 0) { return; }
    s32 value = (s32)*selectionbox->value + ((dir > 0) ? 1 : -1);
    if (value < 0) { value = selectionbox->choiceCount - 1; }
    if (value >= selectionbox->choiceCount) { value = 0; }
    *selectionbox->value = value;
    djui_selectionbox_update_value(base);
    if (base->interactable != NULL && base->interactable->on_value_change != NULL) {
        base->interactable->on_value_change(base);
    }
}

// changes on click (release) so starting a touch scroll on the box doesn't change it.
// The right half of the value box goes forward, the left half goes back.
static void djui_selectionbox_on_click(struct DjuiBase* base) {
    struct DjuiSelectionbox* selectionbox = (struct DjuiSelectionbox*)base;
    f32 x = selectionbox->rect->base.elem.x;
    if (gCursorX >= x) {
        bool forward = (gCursorX - x) / selectionbox->rect->base.elem.width > 0.5f;
        djui_selectionbox_step(base, forward ? 1 : -1);
    } else {
        // tapping the label cycles forward, which is what most people expect on touch
        djui_selectionbox_step(base, 1);
    }
}

static void djui_selectionbox_on_step(struct DjuiBase* base, s32 dir, UNUSED u32 repeats) {
    djui_selectionbox_step(base, dir);
}


static void djui_selectionbox_destroy(struct DjuiBase* base) {
    struct DjuiSelectionbox* selectionbox = (struct DjuiSelectionbox*)base;
    for (int i = 0; i < selectionbox->choiceCount; i++) {
        free(selectionbox->choices[i]);
    }
    free(selectionbox->choices);
    free(selectionbox);
}

struct DjuiSelectionbox* djui_selectionbox_create(struct DjuiBase* parent, const char* message, char* choices[], u8 choiceCount, unsigned int* value, void (*on_value_change)(struct DjuiBase*)) {
    struct DjuiSelectionbox* selectionbox = calloc(1, sizeof(struct DjuiSelectionbox));
    struct DjuiBase* base = &selectionbox->base;

    if (*value >= choiceCount) {
        *value = choiceCount - 1;
    }

    selectionbox->value = value;
    selectionbox->choices = calloc(choiceCount, sizeof(char*));
    for (int i = 0; i < choiceCount; i++) {
        u32 length = strlen(choices[i]);
        selectionbox->choices[i] = calloc((length + 1), sizeof(char));
        sprintf(selectionbox->choices[i], "%s", choices[i]);
    }
    selectionbox->choiceCount = choiceCount;

    djui_base_init(parent, base, NULL, djui_selectionbox_destroy);
    djui_interactable_create(base, djui_selectionbox_update_style);
    djui_interactable_hook_click(base, djui_selectionbox_on_click);
    djui_interactable_hook_step(base, djui_selectionbox_on_step);

    struct DjuiText* text = djui_text_create(&selectionbox->base, message);
    djui_base_set_alignment(&text->base, DJUI_HALIGN_LEFT, DJUI_VALIGN_CENTER);
    djui_base_set_size_type(&text->base, DJUI_SVT_RELATIVE, DJUI_SVT_RELATIVE);
    djui_base_set_size(&text->base, 0.6f, 1.0f);
    djui_text_set_alignment(text, DJUI_HALIGN_LEFT, DJUI_VALIGN_CENTER);
    djui_text_set_drop_shadow(text, 64, 64, 64, 100);
    selectionbox->text = text;

    struct DjuiRect* rect = djui_rect_create(&selectionbox->base);
    djui_base_set_alignment(&rect->base, DJUI_HALIGN_RIGHT, DJUI_VALIGN_CENTER);
    djui_base_set_size_type(&rect->base, DJUI_SVT_RELATIVE, DJUI_SVT_RELATIVE);
    djui_base_set_size(&rect->base, 0.45f, 1.0f);
    djui_base_set_color(&rect->base, 0, 0, 0, 0);
    djui_base_set_border_width(&rect->base, 2);
    djui_base_set_padding(&rect->base, 2, 2, 0, 4);
    selectionbox->rect = rect;

    struct DjuiText* rectText = djui_text_create(&rect->base, choices[*value]);
    djui_base_set_alignment(&rectText->base, DJUI_HALIGN_LEFT, DJUI_VALIGN_CENTER);
    djui_base_set_size_type(&rectText->base, DJUI_SVT_RELATIVE, DJUI_SVT_RELATIVE);
    djui_base_set_size(&rectText->base, 1.0f, 1.0f);
    djui_text_set_alignment(rectText, DJUI_HALIGN_CENTER, DJUI_VALIGN_CENTER);
    djui_text_set_drop_shadow(rectText, 64, 64, 64, 100);
    selectionbox->rectText = rectText;

    struct DjuiImage* rectImage = djui_image_create(&rect->base, texture_selectionbox_back_icon, 16, 16, G_IM_FMT_RGBA, G_IM_SIZ_16b);
    djui_base_set_location(&rectImage->base, 0, 0);
    djui_base_set_size(&rectImage->base, 16, 16);
    djui_base_set_alignment(&rectImage->base, DJUI_HALIGN_LEFT, DJUI_VALIGN_CENTER);
    selectionbox->rectImage = rectImage;

    struct DjuiImage* rectImage2 = djui_image_create(&rect->base, texture_selectionbox_forward_icon, 16, 16, G_IM_FMT_RGBA, G_IM_SIZ_16b);
    djui_base_set_location(&rectImage2->base, 0, 0);
    djui_base_set_size(&rectImage2->base, 16, 16);
    djui_base_set_alignment(&rectImage2->base, DJUI_HALIGN_RIGHT, DJUI_VALIGN_CENTER);
    selectionbox->rectImage2 = rectImage2;

    djui_selectionbox_update_style(base);

    base->get_cursor_hover_location = djui_selectionbox_get_cursor_hover_location;

    djui_base_set_size_type(base, DJUI_SVT_RELATIVE, DJUI_SVT_ABSOLUTE);
    djui_base_set_size(base, 1.0f, DJUI_ROW_HEIGHT);
    djui_interactable_hook_value_change(base, on_value_change);

    return selectionbox;
}
