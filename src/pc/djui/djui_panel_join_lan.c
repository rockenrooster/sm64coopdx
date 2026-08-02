#include "djui_panel_join_lan.h"
#include "djui.h"
#include "djui_panel.h"
#include "djui_panel_menu.h"
#include "djui_lobby_entry.h"
#include "djui_panel_join_message.h"
#include "pc/network/lan/lan_discovery.h"
#include "pc/network/network.h"
#include "pc/network/socket/socket.h"
#include "pc/configfile.h"
#include "pc/utils/misc.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

// The paginated list + status text we mutate as results arrive.
static struct DjuiPaginated* sLanPaginated = NULL;
static struct DjuiFlowLayout* sLanLayout = NULL;
static struct DjuiText* sLanStatus = NULL;

// ---- join (on tap) ---------------------------------------------------------
// Reads the stashed IP string (heap copy) from the entry's tag.
static void lan_join_click(struct DjuiBase* caller) {
    const char* ip = (const char*)caller->tag;
    if (ip == NULL) { return; }
    network_reset_reconnect_and_rehost();
    snprintf(gGetHostName, MAX_CONFIG_STRING, "%s", ip);
    snprintf(configJoinIp, MAX_CONFIG_STRING, "%s", ip);
    configJoinPort = LAN_DISCOVER_PORT;
    network_set_system(NS_SOCKET);
    network_init(NT_CLIENT, false);
    djui_panel_join_message_create(caller);
}

// ---- callbacks fired by lan_discovery (via network_update) ------------------

static void lan_on_result(struct LanServer* server) {
    if (sLanLayout == NULL) { return; }
    // remove the "scanning"/"no servers" placeholder if present
    if (sLanStatus != NULL) {
        djui_base_destroy(&sLanStatus->base);
        sLanStatus = NULL;
    }
    char players[32];
    snprintf(players, sizeof(players), "%d/%d", server->playerCount, server->maxPlayers);
    struct DjuiLobbyEntry* entry = djui_lobby_entry_create(
        &sLanLayout->base, server->hostName, "LAN", players, server->ip,
        false, lan_join_click, NULL, NULL);
    // stash a heap copy of the IP in tag so the join callback can read it.
    // Lifetime: freed on panel destroy / refresh.
    char* ipCopy = malloc(64);
    if (ipCopy != NULL) {
        snprintf(ipCopy, 64, "%s", server->ip);
        entry->base.tag = (s64)ipCopy;
    }
    djui_paginated_update_page_buttons(sLanPaginated);
}

static void lan_on_finish(void) {
    if (sLanLayout == NULL) { return; }
    if (sLanStatus != NULL) {
        djui_base_destroy(&sLanStatus->base);
        sLanStatus = NULL;
    }
    if (sLanLayout->base.child == NULL) {
        // no results were added: show the empty message
        sLanStatus = djui_text_create(&sLanLayout->base, DLANG(JOIN, NO_SERVERS_FOUND));
        djui_base_set_size_type(&sLanStatus->base, DJUI_SVT_RELATIVE, DJUI_SVT_RELATIVE);
        djui_base_set_size(&sLanStatus->base, 1, 1);
        djui_text_set_alignment(sLanStatus, DJUI_HALIGN_CENTER, DJUI_VALIGN_CENTER);
        djui_text_set_drop_shadow(sLanStatus, 64, 64, 64, 100);
    }
    djui_paginated_update_page_buttons(sLanPaginated);
}

// ---- refresh / destroy / create --------------------------------------------

static void lan_free_stashed_ips(void) {
    // The child list is a singly-linked list of DjuiBaseChild wrappers.
    // Walk it and free any stashed IP strings stored in each child's tag.
    if (sLanLayout == NULL) { return; }
    struct DjuiBaseChild* c = sLanLayout->base.child;
    while (c != NULL) {
        if (c->base->tag != 0) { free((void*)c->base->tag); c->base->tag = 0; }
        c = c->next;
    }
}

static void djui_panel_join_lan_refresh(UNUSED struct DjuiBase* caller) {
    if (sLanLayout == NULL) { return; }
    lan_free_stashed_ips();
    djui_base_destroy_children(&sLanLayout->base);
    sLanStatus = djui_text_create(&sLanLayout->base, DLANG(JOIN, SCANNING));
    djui_base_set_size_type(&sLanStatus->base, DJUI_SVT_RELATIVE, DJUI_SVT_RELATIVE);
    djui_base_set_size(&sLanStatus->base, 1, 1);
    djui_text_set_alignment(sLanStatus, DJUI_HALIGN_CENTER, DJUI_VALIGN_CENTER);
    djui_paginated_update_page_buttons(sLanPaginated);
    lan_discovery_scan_start();
}

static void djui_panel_join_lan_destroy(UNUSED struct DjuiBase* caller) {
    lan_free_stashed_ips();
    lan_discovery_scan_stop();
    lan_discovery_set_callbacks(NULL, NULL);
    sLanPaginated = NULL;
    sLanLayout = NULL;
    sLanStatus = NULL;
}

void djui_panel_join_lan_create(struct DjuiBase* caller) {
    struct DjuiThreePanel* panel = djui_panel_menu_create(DLANG(JOIN, DETECT_LOCAL_SERVERS), true);
    struct DjuiBase* body = djui_three_panel_get_body(panel);
    {
        sLanPaginated = djui_paginated_create(body, 10);
        sLanLayout = sLanPaginated->layout;
        djui_flow_layout_set_margin(sLanLayout, 4);

        // initial "scanning" placeholder
        sLanStatus = djui_text_create(&sLanLayout->base, DLANG(JOIN, SCANNING));
        djui_base_set_size_type(&sLanStatus->base, DJUI_SVT_RELATIVE, DJUI_SVT_RELATIVE);
        djui_base_set_size(&sLanStatus->base, 1, 1);
        djui_text_set_alignment(sLanStatus, DJUI_HALIGN_CENTER, DJUI_VALIGN_CENTER);

        struct DjuiRect* rect = djui_rect_container_create(body, 64);
        struct DjuiButton* back = djui_button_create(&rect->base, DLANG(MENU, BACK), DJUI_BUTTON_STYLE_BACK, djui_panel_menu_back);
        djui_base_set_size(&back->base, 0.485f, 64);
        djui_base_set_alignment(&back->base, DJUI_HALIGN_LEFT, DJUI_VALIGN_TOP);
        struct DjuiButton* refresh = djui_button_create(&rect->base, DLANG(LOBBIES, REFRESH), DJUI_BUTTON_STYLE_NORMAL, djui_panel_join_lan_refresh);
        djui_base_set_size(&refresh->base, 0.485f, 64);
        djui_base_set_alignment(&refresh->base, DJUI_HALIGN_RIGHT, DJUI_VALIGN_TOP);
    }

    struct DjuiPanel* p = djui_panel_add(caller, panel, NULL);
    if (p) { p->on_panel_destroy = djui_panel_join_lan_destroy; }

    // register callbacks and kick off the scan
    lan_discovery_set_callbacks(lan_on_result, lan_on_finish);
    lan_discovery_scan_start();
}
