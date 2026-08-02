# LAN Server Discovery Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add a "Detect local servers" button to the Join menu that scans the LAN for sm64coopdx servers, lists them (hostname + IP + player count), and joins on tap.

**Architecture:** A new UDP probe/reply protocol (`PACKET_LAN_DISCOVER` / `PACKET_LAN_DISCOVER_RESPONSE`) layered on the existing socket system. The client scans its local subnet (parallel non-blocking probes to all 254 addresses), collects replies on a temporary socket over ~2 seconds, and lists results in a new DJUI panel. The server short-circuits unknown-sender probes in `network_receive` and replies directly via the NetworkSystem's raw send. Joining reuses the existing `network_init(NT_CLIENT)` path.

**Tech Stack:** C (sm64 decomp codebase), BSD sockets / Winsock (already abstracted in `socket_linux.c`/`socket_windows.c`), DJUI (in-game UI framework), `.ini` lang files.

**Spec:** `docs/superpowers/specs/2026-08-02-lan-server-discovery-design.md`

**Key codebase facts the implementer needs:**
- Packets are UDP. Packet type is the first byte (`p->buffer[0]`). `packet_init` + `packet_write` build a packet; `packet_read` reads fields; `packet_compress` serializes to a sendable buffer.
- `network_receive(u8 localIndex, void* addr, u8* data, u16 dataLength)` is the single entry point for all incoming packets. `localIndex == UNKNOWN_LOCAL_INDEX` means the sender isn't a known player. `addr` is the sender's `struct sockaddr_in6*`.
- To send a packet to an arbitrary address (not a registered player), build the packet, compress it, and call `gNetworkSystem->send(0, addr, buffer, len)` — the socket layer uses the passed `addr` when `localIndex == 0` and `addr != NULL`.
- `gNetworkSystem` is `extern struct NetworkSystem*` from `src/pc/network/network.h`.
- Lang strings: `DLANG(SECTION, KEY)` reads `[SECTION]` from `lang/*.ini`.

**Branch:** `feature/lan-discovery` (off `maniscat2/android`)

---

## File Structure

### New files
| File | Responsibility |
|---|---|
| `src/pc/network/lan/lan_discovery.h` | Public API: constants, results struct, scan lifecycle functions. |
| `src/pc/network/lan/lan_discovery.c` | Protocol implementation: subnet detection (per-OS), probe send, response receive, server-side reply builder. |
| `src/pc/djui/djui_panel_join_lan.h` | Public API: `djui_panel_join_lan_create`. |
| `src/pc/djui/djui_panel_join_lan.c` | UI panel: scan lifecycle driver, results list, join-on-tap. |

### Modified files
| File | Change |
|---|---|
| `src/pc/network/packets/packet.h` | Add two enum values. |
| `src/pc/network/packets/packet.c` | Add two dispatch cases (guarded no-ops). |
| `src/pc/network/network.c` | Server-side probe short-circuit in `network_receive`. |
| `src/pc/djui/djui_panel_join.c` | Add the new button + include. |
| `Makefile` | Add `src/pc/network/lan` to `SRC_DIRS` (line 501). |
| `Android.mk` | Add `src/pc/network/lan` to `SRC_DIRS` (line 73). |
| `lang/English.ini` | Add 3 strings to `[JOIN]` section. |

---

## Task 1: Add packet types and lang strings

**Files:**
- Modify: `src/pc/network/packets/packet.h` (enum, after line 79 `PACKET_MODERATOR`)
- Modify: `src/pc/network/packets/packet.c` (dispatch, after the `PACKET_MODERATOR` case)
- Modify: `lang/English.ini` (`[JOIN]` section, after line 304 `DIRECT`)

This task adds the "vocabulary" (packet enum values + UI strings) that later tasks reference. No behavior yet.

- [ ] **Step 1: Add the two packet types to the enum**

In `src/pc/network/packets/packet.h`, after line 79 (`PACKET_MODERATOR,`), before line 81 (`///`):

```c
    PACKET_MODERATOR,

    PACKET_LAN_DISCOVER,
    PACKET_LAN_DISCOVER_RESPONSE,

    ///
    PACKET_CUSTOM = 255,
```

- [ ] **Step 2: Add guarded dispatch cases in packet.c**

In `src/pc/network/packets/packet.c`, inside `packet_receive()`, add cases alongside the others (search for `case PACKET_MODERATOR:` to find the spot, add after it). These are no-ops here because discovery is handled earlier (in `network_receive`), but the case keeps the switch exhaustive and prevents an "unknown packet" log for any stray discovery packet that reaches this far:

```c
        case PACKET_LAN_DISCOVER:          break; // handled in network_receive
        case PACKET_LAN_DISCOVER_RESPONSE: break; // handled in lan_discovery.c
```

- [ ] **Step 3: Add the three lang strings**

In `lang/English.ini`, in the `[JOIN]` section, after the `DIRECT = "Direct Connection"` line (line 304), add:

```ini
DETECT_LOCAL_SERVERS = "Detect Local Servers"
SCANNING = "Scanning for local servers..."
NO_SERVERS_FOUND = "No local servers found."
```

- [ ] **Step 4: Commit**

```bash
git add src/pc/network/packets/packet.h src/pc/network/packets/packet.c lang/English.ini
git commit -m "feat(lan): add LAN discover packet types and lang strings"
```

---

## Task 2: Create `lan_discovery.h` with constants and the results struct

**Files:**
- Create: `src/pc/network/lan/lan_discovery.h`

This is the public API header that the panel (Task 6) and network.c (Task 4) will include. Pure declarations — no implementation yet.

- [ ] **Step 1: Create the header file**

```c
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
// Begin a scan: computes the local subnet, opens a temp socket, sends probes.
// Returns true if the scan started (false if no usable local interface).
bool lan_discovery_scan_start(void);

// Called every frame during a scan. Drains the temp socket and collects any
// PACKET_LAN_DISCOVER_RESPONSE packets that arrived. Returns true when the
// scan has finished (timeout elapsed).
bool lan_discovery_scan_update(void);

// Copy the collected results into the caller's array (up to maxResults).
// Returns the number of results written.
u32 lan_discovery_scan_results(struct LanServer* outResults, u32 maxResults);

// Stop and clean up the scan (close the temp socket). Safe to call when not scanning.
void lan_discovery_scan_stop(void);

#endif // LAN_DISCOVERY_H
```

- [ ] **Step 2: Commit**

```bash
git add src/pc/network/lan/lan_discovery.h
git commit -m "feat(lan): add lan_discovery public API header"
```

---

## Task 3: Implement `lan_discovery.c` — server reply + subnet detection

**Files:**
- Create: `src/pc/network/lan/lan_discovery.c`

This task implements the server-side `lan_discovery_respond` and the per-OS subnet detection. The client-side scan (send + receive) comes in the next task so each stays focused.

- [ ] **Step 1: Create the file with includes and the server reply**

```c
#include "lan_discovery.h"
#include "../network.h"
#include "../socket/socket.h"
#include "pc/configfile.h"
#include "pc/debuglog.h"
#include <string.h>
#include <stdio.h>

// ---- Server side: reply to a discovery probe --------------------------------

void lan_discovery_respond(void* addr) {
    if (addr == NULL) { return; }
    // Only a server should answer.
    if (gNetworkType != NT_SERVER) { return; }

    struct Packet p = { 0 };
    packet_init(&p, PACKET_LAN_DISCOVER_RESPONSE, false, PLMT_NONE);
    p.addr = addr; // send directly back to the prober

    u8 version = LAN_DISCOVER_PROTOCOL_VERSION;
    packet_write(&p, &version, sizeof(u8));

    u8 networkType = (u8)gNetworkType;
    packet_write(&p, &networkType, sizeof(u8));

    u8 playerCount = (u8)network_player_connected_count();
    packet_write(&p, &playerCount, sizeof(u8));

    u8 maxPlayers = (u8)configAmountOfPlayers;
    packet_write(&p, &maxPlayers, sizeof(u8));

    char hostName[LAN_DISCOVER_HOSTNAME_LEN] = { 0 };
    if (configPlayerName[0] != '\0') {
        snprintf(hostName, LAN_DISCOVER_HOSTNAME_LEN, "%s", configPlayerName);
    } else {
        snprintf(hostName, LAN_DISCOVER_HOSTNAME_LEN, "Server");
    }
    packet_write(&p, hostName, LAN_DISCOVER_HOSTNAME_LEN);

    // Serialize and send via the NetworkSystem abstraction, bypassing player
    // routing (localIndex 0 + explicit addr sends to addr).
    packet_set_flags(&p);
    u32 hash = packet_hash(&p);
    memcpy(&p.buffer[p.dataLength], &hash, sizeof(u32));
    u8* buffer = NULL;
    u32 len = 0;
    packet_compress(&p, &buffer, &len);
    if (buffer && len > 0) {
        gNetworkSystem->send(0, p.addr, buffer, len);
    }
}
```

- [ ] **Step 2: Add subnet detection (cross-platform)**

Append to `lan_discovery.c`. This enumerates local network interfaces and returns the host's primary IPv4 address + netmask. Append after the server reply code:

```c
// ---- Subnet detection -------------------------------------------------------
// Returns the host's primary non-loopback IPv4 address and netmask.
// false if no suitable interface is found.

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#pragma comment(lib, "iphlpapi.lib")
#else
#include <sys/types.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>
#endif

bool lan_discovery_get_local_subnet(struct in_addr* outAddr, struct in_addr* outMask) {
    if (outAddr == NULL || outMask == NULL) { return false; }

#if defined(_WIN32)
    ULONG bufLen = 15000;
    PIP_ADAPTER_ADDRESSES adapters = malloc(bufLen);
    if (adapters == NULL) { return false; }
    DWORD rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, NULL, adapters, &bufLen);
    if (rc != ERROR_SUCCESS) { free(adapters); return false; }
    for (PIP_ADAPTER_ADDRESSES a = adapters; a != NULL; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) { continue; }
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) { continue; }
        for (PIP_ADAPTER_UNICAST_ADDRESS u = a->FirstUnicastAddress; u != NULL; u = u->Next) {
            struct sockaddr_in* sa = (struct sockaddr_in*)u->Address.lpSockaddr;
            if (sa->sin_family != AF_INET) { continue; }
            *outAddr = sa->sin_addr;
            // OnLinkPrefixLength is the prefix length (e.g. 24). Convert to a mask.
            u8 prefix = u->OnLinkPrefixLength;
            if (prefix == 0 || prefix > 32) { continue; }
            outMask->s_addr = htonl(prefix == 32 ? 0xFFFFFFFF : ~((1U << (32 - prefix)) - 1));
            free(adapters);
            return true;
        }
    }
    free(adapters);
    return false;
#else
    struct ifaddrs* ifap = NULL;
    if (getifaddrs(&ifap) != 0) { return false; }
    bool found = false;
    for (struct ifaddrs* it = ifap; it != NULL && !found; it = it->ifa_next) {
        if (it->ifa_addr == NULL) { continue; }
        if (it->ifa_addr->sa_family != AF_INET) { continue; }
        if (it->ifa_flags & IFF_LOOPBACK) { continue; }
        if ((it->ifa_flags & IFF_UP) == 0) { continue; }
        struct sockaddr_in* sa = (struct sockaddr_in*)it->ifa_addr;
        struct sockaddr_in* mask = (struct sockaddr_in*)it->ifa_netmask;
        // skip link-local 169.254.x.x
        if ((sa->sin_addr.s_addr & htonl(0xFFFF0000)) == htonl(0xA9FE0000)) { continue; }
        *outAddr = sa->sin_addr;
        *outMask = mask->sin_addr;
        found = true;
    }
    freeifaddrs(ifap);
    return found;
#endif
}
```

- [ ] **Step 3: Add the helper to the header**

The subnet helper isn't part of the public API (only `lan_discovery.c` uses it during the scan), so declare it as `static` in the `.c` file instead. **Edit `lan_discovery.c` Step 2's function signature** from:
```c
bool lan_discovery_get_local_subnet(struct in_addr* outAddr, struct in_addr* outMask) {
```
to:
```c
static bool get_local_subnet(struct in_addr* outAddr, struct in_addr* outMask) {
```
(Remove the `lan_discovery_` prefix and make it `static`. This is the single implementation of subnet detection used by the scan in Task 4.)

- [ ] **Step 4: Commit**

```bash
git add src/pc/network/lan/lan_discovery.c
git commit -m "feat(lan): implement server discovery reply and subnet detection"
```

---

## Task 4: Implement the client scan lifecycle in `lan_discovery.c`

**Files:**
- Modify: `src/pc/network/lan/lan_discovery.c` (append scan functions)

This adds the client-side scan. **Design note:** the scan is polled from `network_update()` (Task 5), which already runs every frame in the game loop (`produce_one_frame` in `pc_main.c:391`). This mirrors how CoopNet async queries work — no per-frame UI hook is needed, and the panel doesn't drive the scan; the network layer does, and calls back into the panel when results arrive or the scan completes. Append to the file.

- [ ] **Step 1: Add scan state, callback pointers, and the start function**

Append to `lan_discovery.c`:

```c
// ---- Client side: scan lifecycle --------------------------------------------
// Polled from network_update() each frame. Calls back into the panel when a
// new server is found (per-result) and when the scan finishes.
#include <time.h>

static SOCKET sScanSocket = -1;
static struct sockaddr_in6 sScanFrom = { 0 };
static struct LanServer sResults[LAN_DISCOVER_MAX_RESULTS] = { 0 };
static f64 sScanStartTime = 0;
static bool sScanning = false;

// Callbacks set by the panel. May be NULL.
static void (*sOnResult)(struct LanServer* server) = NULL;
static void (*sOnFinish)(void) = NULL;

void lan_discovery_set_callbacks(void (*onResult)(struct LanServer*), void (*onFinish)(void)) {
    sOnResult = onResult;
    sOnFinish = onFinish;
}

static bool result_already_have(const char* ip) {
    for (u32 i = 0; i < LAN_DISCOVER_MAX_RESULTS; i++) {
        if (sResults[i].used && strcmp(sResults[i].ip, ip) == 0) { return true; }
    }
    return false;
}

bool lan_discovery_scan_start(void) {
    if (sScanning) { lan_discovery_scan_stop(); }
    memset(sResults, 0, sizeof(sResults));

    struct in_addr localAddr, mask;
    if (!get_local_subnet(&localAddr, &mask)) {
        LOG_ERROR("LAN discover: no usable local interface");
        // signal finish so the panel shows the empty state
        if (sOnFinish) { sOnFinish(); }
        return false;
    }

    sScanSocket = socket_initialize();
    if (sScanSocket == INVALID_SOCKET) {
        LOG_ERROR("LAN discover: could not create socket");
        if (sOnFinish) { sOnFinish(); }
        return false;
    }
    // socket_initialize() returns a non-blocking AF_INET6 SOCK_DGRAM (see
    // socket_linux.c / socket_windows.c which set O_NONBLOCK / FIONBIO).

    // build the probe packet once
    struct Packet p = { 0 };
    packet_init(&p, PACKET_LAN_DISCOVER, false, PLMT_NONE);
    u8 version = LAN_DISCOVER_PROTOCOL_VERSION;
    packet_write(&p, &version, sizeof(u8));
    packet_set_flags(&p);
    u32 hash = packet_hash(&p);
    memcpy(&p.buffer[p.dataLength], &hash, sizeof(u32));
    u8* compBuffer = NULL;
    u32 compLen = 0;
    packet_compress(&p, &compBuffer, &compLen);
    if (!compBuffer || compLen == 0) {
        LOG_ERROR("LAN discover: failed to build probe");
        lan_discovery_scan_stop();
        if (sOnFinish) { sOnFinish(); }
        return false;
    }

    // send the probe to every address in the subnet (network+1 .. broadcast-1)
    u32 net = localAddr.s_addr & mask.s_addr;
    u32 broad = net | ~mask.s_addr;
    for (u32 ip = ntohl(net) + 1; ip < ntohl(broad); ip++) {
        struct sockaddr_in6 dest = { 0 };
        dest.sin6_family = AF_INET6;
        dest.sin6_port = htons(LAN_DISCOVER_PORT);
        // IPv4-mapped IPv6: ::ffff:a.b.c.d
        dest.sin6_addr.s6_addr[10] = 0xFF;
        dest.sin6_addr.s6_addr[11] = 0xFF;
        u32 hip = htonl(ip);
        memcpy(&dest.sin6_addr.s6_addr[12], &hip, sizeof(u32));
        socket_send(sScanSocket, &dest, compBuffer, compLen);
    }

    sScanStartTime = clock_elapsed_f64();
    sScanning = true;
    return true;
}
```

- [ ] **Step 2: Add the per-frame update (called from network_update) and stop**

Append to `lan_discovery.c`. This is what Task 5 wires into `network_update()`:

```c
void lan_discovery_scan_update(void) {
    if (!sScanning) { return; }

    // drain any responses that arrived this frame
    for (;;) {
        u8 data[PACKET_LENGTH + 1] = { 0 };
        u16 dataLength = 0;
        u8 localIndex = UNKNOWN_LOCAL_INDEX;
        int rc = socket_receive(sScanSocket, &sScanFrom, data, PACKET_LENGTH + 1, &dataLength, &localIndex);
        if (rc != NO_ERROR) { break; } // EWOULDBLOCK or error: nothing more this frame

        struct Packet p = { .cursor = 3, .addr = &sScanFrom, .dataLength = dataLength };
        if (!packet_decompress(&p, data, dataLength)) { continue; }
        if (!packet_check_hash(&p)) { continue; }
        if (p.buffer[0] != PACKET_LAN_DISCOVER_RESPONSE) { continue; }

        u8 version = 0, networkType = 0, playerCount = 0, maxPlayers = 0;
        char hostName[LAN_DISCOVER_HOSTNAME_LEN] = { 0 };
        packet_read(&p, &version, sizeof(u8));
        packet_read(&p, &networkType, sizeof(u8));
        packet_read(&p, &playerCount, sizeof(u8));
        packet_read(&p, &maxPlayers, sizeof(u8));
        packet_read(&p, hostName, LAN_DISCOVER_HOSTNAME_LEN);
        if (version != LAN_DISCOVER_PROTOCOL_VERSION) { continue; }

        // extract the IPv4 string from the IPv4-mapped IPv6 source
        char ip[64] = { 0 };
        struct in_addr v4 = { 0 };
        memcpy(&v4.s_addr, &sScanFrom.sin6_addr.s6_addr[12], sizeof(u32));
        inet_ntop(AF_INET, &v4, ip, sizeof(ip));
        if (result_already_have(ip)) { continue; }

        // store and notify the panel
        for (u32 i = 0; i < LAN_DISCOVER_MAX_RESULTS; i++) {
            if (!sResults[i].used) {
                snprintf(sResults[i].ip, sizeof(sResults[i].ip), "%s", ip);
                snprintf(sResults[i].hostName, LAN_DISCOVER_HOSTNAME_LEN, "%s", hostName);
                sResults[i].playerCount = playerCount;
                sResults[i].maxPlayers = maxPlayers;
                sResults[i].used = true;
                if (sOnResult) { sOnResult(&sResults[i]); }
                break;
            }
        }
    }

    // finish after timeout
    f64 elapsed = clock_elapsed_f64() - sScanStartTime;
    if (elapsed * 1000.0 >= LAN_DISCOVER_TIMEOUT_MS) {
        lan_discovery_scan_stop();
        if (sOnFinish) { sOnFinish(); }
    }
}

void lan_discovery_scan_stop(void) {
    if (sScanSocket != -1 && sScanSocket != INVALID_SOCKET) {
        socket_shutdown(sScanSocket);
        sScanSocket = -1;
    }
    sScanning = false;
}
```

- [ ] **Step 3: Add includes at the top of the file**

At the top of `lan_discovery.c` (alongside Task 3's includes), add the platform headers for `inet_ntop`. The packet/socket helpers come from `../network.h` and `../socket/socket.h`:

```c
#if defined(_WIN32)
  // ws2tcpip.h (inet_ntop) already pulled in by the subnet block in Task 3
#else
  #include <arpa/inet.h>
#endif
```

Confirm `SOCKET`, `INVALID_SOCKET`, `clock_elapsed_f64` are visible. They're used pervasively in the existing `socket.c`/`network.c` via the socket headers — if the compiler complains, include `../socket/socket_linux.h`/`socket_windows.h` (already selected by `socket.h`).

- [ ] **Step 4: Update the header to match the new API**

In `src/pc/network/lan/lan_discovery.h`, replace the client-side API block (the four functions declared in Task 2) with the callback-driven version:

```c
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
```

(Removes `lan_discovery_scan_results` — no longer needed since results stream via the callback.)

- [ ] **Step 5: Commit**

```bash
git add src/pc/network/lan/lan_discovery.c src/pc/network/lan/lan_discovery.h
git commit -m "feat(lan): implement callback-driven client scan lifecycle"
```

---

## Task 5: Wire discovery into `network.c` (server reply + client polling)

**Files:**
- Modify: `src/pc/network/network.c`

Two edits: the server-side short-circuit in `network_receive` (answer probes), and a one-line poll in `network_update` (drive the client scan each frame).

- [ ] **Step 1: Add the include at the top of network.c**

After the existing includes near the top of `src/pc/network/network.c`, add:
```c
#include "lan/lan_discovery.h"
```

- [ ] **Step 2: Insert the server short-circuit in network_receive**

In `network_receive()`, the function currently ends with:
```c
    network_remember_debug_packet(p.buffer[0], false);

    // execute packet
    packet_receive(&p);
}
```

Insert the discovery check between those two lines:
```c
    network_remember_debug_packet(p.buffer[0], false);

    // Discovery probes arrive from unknown senders (not registered players).
    // Answer them directly and skip normal packet processing.
    if (localIndex == UNKNOWN_LOCAL_INDEX && p.buffer[0] == PACKET_LAN_DISCOVER) {
        lan_discovery_respond(p.addr);
        return;
    }

    // execute packet
    packet_receive(&p);
}
```

- [ ] **Step 3: Add the client-side scan poll in network_update**

In `network_update()` (around line 562), add the scan poll near the top so it runs every frame regardless of `gNetworkType` (discovery happens before any network is initialized). After `network_reconnect_update();` (line 568), add:
```c
    network_rehost_update();
    network_reconnect_update();

    // drive the LAN discovery scan (no-op when not scanning)
    lan_discovery_scan_update();
```

- [ ] **Step 4: Build the Android APK to verify it compiles**

Run: `.\build.ps1`
Expected: BUILD SUCCESSFUL. (This is the first task that wires things together end-to-end at the network layer.)

- [ ] **Step 5: Commit**

```bash
git add src/pc/network/network.c
git commit -m "feat(lan): server answers probes + client scan polled in network_update"
```

---

## Task 6: Create the Join LAN panel UI

**Files:**
- Create: `src/pc/djui/djui_panel_join_lan.h`
- Create: `src/pc/djui/djui_panel_join_lan.c`

The panel registers callbacks with `lan_discovery` and renders results as they stream in. Model it on `djui_panel_join_lobbies.c`, which uses the same callback-driven async pattern: the network layer calls `djui_panel_join_query` per result and `djui_panel_join_query_finish` when done, and the panel just adds rows in those callbacks.

**Key difference from lobbies:** we can't capture a row index in a `DjuiBase` callback directly, but `djui_lobby_entry_create` entries are `DjuiBase`-derived — we store the chosen IP on the entry's `tag` field (an `s64`), exactly like `djui_panel_join_lobbies.c:130` does with the lobby ID.

- [ ] **Step 1: Create the header**

```c
#ifndef DJUI_PANEL_JOIN_LAN_H
#define DJUI_PANEL_JOIN_LAN_H
struct DjuiBase;
void djui_panel_join_lan_create(struct DjuiBase* caller);
#endif
```

- [ ] **Step 2: Create the panel implementation**

```c
#include "djui_panel_join_lan.h"
#include "djui.h"
#include "djui_panel.h"
#include "djui_panel_menu.h"
#include "djui_lobby_entry.h"
#include "djui_panel_join_message.h"
#include "pc/network/lan/lan_discovery.h"
#include "pc/network/network.h"
#include "pc/configfile.h"
#include "pc/utils/misc.h"

// The paginated list + status text we mutate as results arrive.
static struct DjuiPaginated* sLanPaginated = NULL;
static struct DjuiFlowLayout* sLanLayout = NULL;
static struct DjuiText* sLanStatus = NULL;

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
    // stash a heap copy of the IP in tag (pointer cast) so the join callback can read it.
    // (Lifetime: freed on panel destroy / refresh. Safe because join happens while panel is open.)
    char* ipCopy = malloc(64);
    snprintf(ipCopy, 64, "%s", server->ip);
    entry->base.tag = (s64)ipCopy;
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

// ---- join (on tap) ---------------------------------------------------------
// djui_lobby_entry_create's on_click is wired per-entry below; we use a single
// handler that reads the entry's tag (the IP string).

static void lan_join_click(struct DjuiBase* caller) {
    const char* ip = (const char*)caller->tag;
    if (ip == NULL) { return; }
    snprintf(configJoinIp, MAX_CONFIG_STRING, "%s", ip);
    configJoinPort = LAN_DISCOVER_PORT;
    network_set_system(NS_SOCKET);
    network_init(NT_CLIENT, false);
    djui_panel_join_message_create(caller);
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

    panel->base.on_panel_destroy = djui_panel_join_lan_destroy;
    djui_panel_add(caller, panel, NULL);

    // register callbacks and kick off the scan
    lan_discovery_set_callbacks(lan_on_result, lan_on_finish);
    lan_discovery_scan_start();
}
```

**Note on `djui_lobby_entry_create`'s on_click:** the lobbies panel wires the click differently per platform (`djui_panel_select_lobby` on touch, `djui_panel_join_lobby` otherwise). For LAN we pass `NULL` to `djui_lobby_entry_create` and instead set the click via the entry's own hook — **verify how `DjuiLobbyEntry` routes clicks** by reading `src/pc/djui/djui_lobby_entry.c` during implementation; if `djui_lobby_entry_create` requires a non-NULL `on_click`, pass `lan_join_click` directly as that parameter instead of using a separate wiring step.

- [ ] **Step 3: Commit**

```bash
git add src/pc/djui/djui_panel_join_lan.h src/pc/djui/djui_panel_join_lan.c
git commit -m "feat(lan): add Join LAN panel UI (callback-driven scan results)"
```

---

## Task 7: Wire the "Detect Local Servers" button into the Join menu

**Files:**
- Modify: `src/pc/djui/djui_panel_join.c`

Add the button to the Join menu and include the new panel header.

- [ ] **Step 1: Add the include**

In `src/pc/djui/djui_panel_join.c`, after line 6 (`#include "djui_panel_join_direct.h"`), add:
```c
#include "djui_panel_join_lan.h"
```

- [ ] **Step 2: Add the button**

In `djui_panel_join_create`, after line 26 (the DIRECT button):
```c
        djui_button_create(body, DLANG(JOIN, DIRECT), DJUI_BUTTON_STYLE_NORMAL, djui_panel_join_direct_create);
        djui_button_create(body, DLANG(JOIN, DETECT_LOCAL_SERVERS), DJUI_BUTTON_STYLE_NORMAL, djui_panel_join_lan_create);
        djui_button_create(body, DLANG(MENU, BACK), DJUI_BUTTON_STYLE_BACK, djui_panel_menu_back);
```

- [ ] **Step 3: Commit**

```bash
git add src/pc/djui/djui_panel_join.c
git commit -m "feat(lan): add Detect Local Servers button to Join menu"
```

---

## Task 8: Add build integration (Makefile + Android.mk)

**Files:**
- Modify: `Makefile` (line 501, `SRC_DIRS`)
- Modify: `Android.mk` (line 73, `SRC_DIRS`)

Without this, the new `.c` files won't compile.

- [ ] **Step 1: Add the dir to the desktop Makefile**

In `Makefile` line 501, the `SRC_DIRS += ...` line, insert `src/pc/network/lan` right after `src/pc/network/coopnet`:
```makefile
SRC_DIRS += src/pc src/pc/gfx src/pc/audio src/pc/controller src/pc/fs src/pc/fs/packtypes src/pc/mods src/pc/dev src/pc/network src/pc/network/packets src/pc/network/socket src/pc/network/coopnet src/pc/network/lan src/pc/utils src/pc/utils/miniz src/pc/djui src/pc/lua src/pc/lua/utils src/pc/os
```

- [ ] **Step 2: Add the dir to Android.mk**

In `Android.mk` line 73, the `SRC_DIRS := ...` line, insert `src/pc/network/lan` right after `src/pc/network/coopnet`:
```makefile
SRC_DIRS := src src/engine src/game src/audio src/menu src/buffers actors levels bin bin/$(VERSION) data assets sound src/pc src/pc/gfx src/pc/audio src/pc/controller src/pc/fs src/pc/mods src/pc/dev src/pc/network src/pc/network/packets src/pc/network/socket src/pc/network/coopnet src/pc/network/lan src/pc/utils src/pc/utils/miniz src/pc/djui src/pc/lua src/pc/lua/utils src/pc/mumble include/android_execinfo
```

- [ ] **Step 3: Build the APK and verify it compiles**

Run: `.\build.ps1`
Expected: BUILD SUCCESSFUL. The new files compile and are linked in.

- [ ] **Step 4: Commit**

```bash
git add Makefile Android.mk
git commit -m "build(lan): include lan_discovery sources in Makefile and Android.mk"
```

---

## Task 9: Manual end-to-end test

**No automated network tests exist in this project** — verification is manual.

- [ ] **Step 1: Host a server (desktop, default port)**

On the desktop build, launch with: `--server 7777`
(Or via the menu: Host > Host, socket, port 7777.)

- [ ] **Step 2: Install the fresh APK and scan**

```
.\build.ps1
.\install.ps1
```
On the Android device: open the app → (since auto-host is on, temporarily disable it by launching the desktop build on Android is not possible — instead, since this is on the feature branch without the auto-host tweak, the main menu is reachable). Tap **Join → Detect Local Servers**.

Expected: "Scanning..." for ~2s, then the desktop server appears in the list with its hostname, IP, and player count.

- [ ] **Step 3: Tap the server to join**

Tap the discovered server row.
Expected: the join-message panel appears and the client connects to the desktop server.

- [ ] **Step 4: Test the empty case**

Shut down the desktop server. Tap **Join → Detect Local Servers → REFRESH**.
Expected: "No local servers found." after the timeout.

- [ ] **Step 5: Test cross-version resilience**

Host with an OLD build (no LAN discovery code) on the desktop, scan from the new Android build.
Expected: the old server does NOT appear (it doesn't answer probes). No crash, no hang. Graceful.

- [ ] **Step 6: Test two servers**

Host two desktop servers (different machines, or two builds with different ports isn't applicable — same port 7777 on two machines). Scan.
Expected: both appear in the list; can join either.

- [ ] **Step 7: Verify UI responsiveness during scan**

During the 2-second scan, move the cursor / check the panel still animates.
Expected: no freeze (scan is non-blocking, driven per-frame).

If all pass, the feature is complete. Commit any fixups and push the branch.

```bash
git push -u fork feature/lan-discovery
```
