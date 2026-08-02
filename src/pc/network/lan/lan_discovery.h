#ifndef LAN_DISCOVERY_H
#define LAN_DISCOVERY_H

#include <PR/ultratypes.h>
#include <stdbool.h>

// Bump when the probe/reply packet format changes so mismatched builds
// ignore each other instead of sending garbled data.
#define LAN_DISCOVER_PROTOCOL_VERSION 1
#define LAN_DISCOVER_PORT 7777
#define LAN_DISCOVER_TIMEOUT_MS 2000
#define LAN_DISCOVER_HOSTNAME_LEN 32
#define LAN_DISCOVER_MAX_RESULTS 16

// A discovered server. Populated by the scan, consumed by the UI.
struct LanServer {
    char ip[64];              // string form of the server's IPv4, e.g. "192.168.1.20"
    char hostName[LAN_DISCOVER_HOSTNAME_LEN];
    u8   playerCount;
    u8   maxPlayers;
    bool used;                // true if this slot holds a valid result
};

// ---- Server side (called from network_receive when a probe arrives) ---------
// Sends a PACKET_LAN_DISCOVER_RESPONSE back to addr. addr is a struct sockaddr_in6*.
void lan_discovery_respond(void* addr);

// ---- Client side (scan lifecycle) -------------------------------------------
// Called by the panel: register callbacks for results, then start the scan.
// The scan is polled from network_update() each frame.
void lan_discovery_set_callbacks(void (*onResult)(struct LanServer* server), void (*onFinish)(void));

// Begin a scan: computes the local subnet, opens a temp socket, sends probes.
// Returns true if the scan started (false if no usable local interface).
bool lan_discovery_scan_start(void);

// Called every frame from network_update(). Drains the temp socket, fires
// sOnResult for each new server and sOnFinish when the timeout elapses.
void lan_discovery_scan_update(void);

// Stop and clean up the scan (close the temp socket). Safe to call when not scanning.
void lan_discovery_scan_stop(void);

#endif // LAN_DISCOVERY_H
