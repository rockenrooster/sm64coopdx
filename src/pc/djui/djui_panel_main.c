#include "djui.h"
#include "djui_panel.h"
#include "djui_panel_host.h"
#include "djui_panel_join.h"
#include "djui_panel_options.h"
#include "djui_panel_menu.h"
#include "djui_panel_confirm.h"
#include "pc/controller/controller_sdl.h"
#include "pc/pc_main.h"
#include "pc/network/version.h"
#include "pc/update_checker.h"
#include "engine/math_util.h"

extern ALIGNED8 u8 texture_coopdx_logo[];

bool gDjuiPanelMainCreated = false;

static void djui_panel_main_quit_yes(UNUSED struct DjuiBase* caller) {
    game_exit();
}

static void djui_panel_main_quit(struct DjuiBase* caller) {
    djui_panel_confirm_create(caller,
                              DLANG(MAIN, QUIT_TITLE),
                              DLANG(MAIN, QUIT_CONFIRM),
                              djui_panel_main_quit_yes);
}

void djui_panel_main_create(struct DjuiBase* caller) {
    struct DjuiThreePanel* panel = djui_panel_menu_create(configExCoopTheme ? "\\#ff0800\\SM\\#1be700\\64\\#00b3ff\\EX\n\\#ffef00\\COOP" : "", false);
    {
        struct DjuiBase* body = djui_three_panel_get_body(panel);
        {
            f32 maxLogoHeight = configDjuiThemeCenter ? 275 : 240;
            f32 rowHeight = DJUI_BUTTON_HEIGHT + 16;

            // how much room the body has, to adapt to short screens (landscape phones)
            f32 bodyHeight = 10000;
            u32 windowWidth = 0, windowHeight = 0;
            gfx_get_dimensions(&windowWidth, &windowHeight);
            if (windowHeight > 0) {
                f32 screenHeight = (f32)windowHeight / djui_gfx_get_scale();
                f32 panelHeight = screenHeight * (configDjuiThemeCenter ? DJUI_THEME_CENTERED_HEIGHT : 1.0f);
                bodyHeight = panelHeight - 16 * 2 - 8 * 2 - 64; // padding, border, header
            }

            // stacked buttons normally; a 2x2 grid when that leaves too little room for the logo
            bool grid = (bodyHeight - 4 * rowHeight) < 160.0f;
            // flow layout: top margin + logo margin, rows already include their margins
            f32 logoHeight = fmin(bodyHeight - (grid ? 2 : 4) * rowHeight - 32, maxLogoHeight);

            // the buttons overlap the empty bottom edge of the logo image a bit
            bool logoShown = false;
            if (!configExCoopTheme) {
                struct DjuiImage* logo = djui_image_create(body, texture_coopdx_logo, 2048, 1024, G_IM_FMT_RGBA, G_IM_SIZ_32b);
                if (logoHeight < 80.0f) {
                    // no room for a readable logo, give the space to the buttons
                    logoHeight = 0;
                    djui_base_set_visible(&logo->base, false);
                }
                djui_base_set_size(&logo->base, logoHeight * 2.0f, logoHeight);
                logoShown = (logoHeight > 0);
                djui_base_set_alignment(&logo->base, DJUI_HALIGN_CENTER, DJUI_VALIGN_TOP);
                djui_base_set_location_type(&logo->base, DJUI_SVT_RELATIVE, DJUI_SVT_ABSOLUTE);
                djui_base_set_location(&logo->base, 0, -30);
            }

            if (grid) {
                struct DjuiRect* rect1 = djui_rect_container_create(body, DJUI_BUTTON_HEIGHT);
                if (logoShown) { djui_base_set_location(&rect1->base, 0, -30); }
                struct DjuiButton* button1 = djui_button_left_create(&rect1->base, DLANG(MAIN, HOST), DJUI_BUTTON_STYLE_NORMAL, djui_panel_host_create);
                djui_button_right_create(&rect1->base, DLANG(MAIN, JOIN), DJUI_BUTTON_STYLE_NORMAL, djui_panel_join_create);
                djui_cursor_input_controlled_center(&button1->base);

                struct DjuiRect* rect2 = djui_rect_container_create(body, DJUI_BUTTON_HEIGHT);
                if (logoShown) { djui_base_set_location(&rect2->base, 0, -30); }
                djui_button_left_create(&rect2->base, DLANG(MAIN, OPTIONS), DJUI_BUTTON_STYLE_NORMAL, djui_panel_options_create);
                djui_button_right_create(&rect2->base, DLANG(MAIN, QUIT), DJUI_BUTTON_STYLE_BACK, djui_panel_main_quit);
            } else {
                struct DjuiButton* button1 = djui_button_create(body, DLANG(MAIN, HOST), DJUI_BUTTON_STYLE_NORMAL, djui_panel_host_create);
                if (logoShown) { djui_base_set_location(&button1->base, 0, -30); }
                djui_cursor_input_controlled_center(&button1->base);

                struct DjuiButton* button2 = djui_button_create(body, DLANG(MAIN, JOIN), DJUI_BUTTON_STYLE_NORMAL, djui_panel_join_create);
                if (logoShown) { djui_base_set_location(&button2->base, 0, -30); }
                struct DjuiButton* button3 = djui_button_create(body, DLANG(MAIN, OPTIONS), DJUI_BUTTON_STYLE_NORMAL, djui_panel_options_create);
                if (logoShown) { djui_base_set_location(&button3->base, 0, -30); }
                struct DjuiButton* button4 = djui_button_create(body, DLANG(MAIN, QUIT), DJUI_BUTTON_STYLE_BACK, djui_panel_main_quit);
                if (logoShown) { djui_base_set_location(&button4->base, 0, -30); }
            }
        }

        // these two cannot co-exist for some reason
        if (gUpdateMessage) {
            struct DjuiText* message = djui_text_create(&panel->base, DLANG(NOTIF, UPDATE_AVAILABLE));
            djui_base_set_size_type(&message->base, DJUI_SVT_RELATIVE, DJUI_SVT_ABSOLUTE);
            djui_base_set_size(&message->base, 1.0f, 1.0f);
            djui_base_set_color(&message->base, 255, 255, 160, 255);
            djui_text_set_alignment(message, DJUI_HALIGN_CENTER, DJUI_VALIGN_BOTTOM);
        } else {
            char versionText[MAX_VERSION_LENGTH + 64] = { 0 };
            snprintf(versionText, sizeof(versionText), "%s (%s)",
                #ifdef COMPILE_TIME
                    get_version_with_build_date(),
                #else
                    get_version(),
                #endif
                get_build_id()
            );
            struct DjuiText* version = djui_text_create(&panel->base, versionText);
            djui_base_set_size_type(&version->base, DJUI_SVT_RELATIVE, DJUI_SVT_ABSOLUTE);
            djui_base_set_size(&version->base, 1.0f, 1.0f);
            djui_base_set_color(&version->base, 50, 50, 50, 255);
            djui_text_set_alignment(version, configExCoopTheme ? DJUI_HALIGN_CENTER : DJUI_HALIGN_RIGHT, DJUI_VALIGN_BOTTOM);
        }
    }

    djui_panel_add(caller, panel, NULL);
    gInteractableOverridePad = true;
    gDjuiPanelMainCreated = true;
}
