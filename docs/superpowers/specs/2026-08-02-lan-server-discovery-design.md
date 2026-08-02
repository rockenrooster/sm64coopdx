# LAN Server Discovery — Design

**Date:** 2026-08-02
**Status:** Approved (design phase)
**Target:** `rockenrooster/sm64coopdx` (fork of `ManIsCat2/sm64coopdx`), branch `feature/lan-discovery`
**Quality bar:** Upstream-quality code (no platform-gating, proper lang strings, follows existing conventions), but lands on the fork only.

## Goal

Add a "Detect local servers" button to the Join menu that scans the local network for sm64coopdx servers, lists them (hostname + IP + player count), and lets the user join with one tap.

## Non-goals (YAGNI)

- Internet/WAN server discovery (LAN only).
- Discovering servers running old builds that don't implement this protocol.
- Server-side filtering, passwords, or matchmaking.
- Bonjour/mDNS (overkill for the single-subnet use case).

## Background

The game uses **UDP** (connectionless datagrams) on the **default port 7777** (`DEFAULT_PORT` in `src/pc/configfile.h`). The existing socket layer (`src/pc/network/socket/socket.c`) is already UDP and already receives datagrams from unknown senders — `socket_receive()` assigns `localIndex = UNKNOWN_LOCAL_INDEX` when the source address isn't in the known-player table (`sAddr[]`). Unknown-sender packets are effectively dropped late in processing rather than rejected by the socket itself.

The join path (`djui_panel_join_direct_do_join`) sets `configJoinIp`/`configJoinPort` and calls `network_init(NT_CLIENT, false)`. The discovery feature reuses this — it only needs to populate the IP, not invent a new join mechanism.

## Discovery protocol

A new probe/reply pair using two new packet types. Versioned for forward compatibility.

### Packet types

Added to `enum PacketType` in `src/pc/network/packets/packet.h`:

```c
PACKET_LAN_DISCOVER,           // client → server (probe)
PACKET_LAN_DISCOVER_RESPONSE,  // server → client (reply)
```

### `PACKET_LAN_DISCOVER` (probe)

| Field | Type | Value |
|---|---|---|
| protocolVersion | u8 | `1` (current) |

Sent by the client to every address in its local subnet on port 7777. Minimal — "is anyone there?".

### `PACKET_LAN_DISCOVER_RESPONSE` (reply)

| Field | Type | Value |
|---|---|---|
| protocolVersion | u8 | `1` (must match the probe) |
| networkType | u8 | `NT_SERVER` |
| playerCount | u8 | current connected players |
| maxPlayers | u8 | configured player limit (`configAmountOfPlayers`) |
| hostName | char[32] | `configPlayerName`, null-terminated (fallback `"Server"` if empty) |

The server only replies if the probe's `protocolVersion` matches its own. Mismatched probes are silently dropped (graceful degradation against future builds).

### Constants

```c
#define LAN_DISCOVER_PROTOCOL_VERSION 1
#define LAN_DISCOVER_PORT DEFAULT_PORT  // 7777
#define LAN_DISCOVER_TIMEOUT_MS 2000    // how long the client listens for replies
#define LAN_DISCOVER_HOSTNAME_LEN 32
```

## Data flow

### Client side (scanning)

The scan runs **asynchronously within the game loop** — it must not block the UI. It uses a **separate temporary socket**, not `sCurSocket` (which is bound and consumed by the game loop's receive path).

1. User opens the "Detect local servers" panel → scan starts.
2. `lan_discovery` module computes the local subnet from the host's IP + netmask (e.g. own IP `192.168.1.50`, netmask `255.255.255.0` → scan `192.168.1.1`–`192.168.1.254`).
3. Creates a temporary non-blocking UDP socket.
4. Sends one `PACKET_LAN_DISCOVER` probe to each address:`LAN_DISCOVER_PORT` in the subnet (parallel, non-blocking sends).
5. Each frame, the panel's update callback does non-blocking `recvfrom` on the temp socket, collecting `PACKET_LAN_DISCOVER_RESPONSE` packets into a results list. Dedupes by source IP.
6. After `LAN_DISCOVER_TIMEOUT_MS` (counted in frames), closes the temp socket and renders the final list.

### Server side (answering)

Implemented as a short-circuit in the receive path, not a registered-player packet handler.

1. In `network_receive()` (`src/pc/network/network.c`), when `localIndex == UNKNOWN_LOCAL_INDEX`, peek at the packet type.
2. If it's `PACKET_LAN_DISCOVER`:
   - Read `protocolVersion`. If it doesn't match `LAN_DISCOVER_PROTOCOL_VERSION`, drop silently.
   - Build a `PACKET_LAN_DISCOVER_RESPONSE` with this server's `networkType`, `playerCount`, `maxPlayers`, and `configPlayerName`.
   - Send it directly back to the probe's source address via raw `sendto` on `sCurSocket` (bypassing the player-routing system — the sender isn't a registered player).
   - Return early — do **not** run normal packet processing for this datagram.
3. All other unknown-sender packets: unchanged (effectively dropped).

The server needs access to the sender's address to reply. The receive path already has `rxAddr` available (`socket_receive` fills it), so it's threaded through to the short-circuit.

### Join (on tap)

Reuses the existing join path verbatim:
1. Set `configJoinIp` to the chosen server's IP string.
2. Set `configJoinPort` to `LAN_DISCOVER_PORT` (7777).
3. Call the existing `network_init(NT_CLIENT, false)` + `djui_panel_join_message_create` flow (same as `djui_panel_join_direct_do_join`).

No new join logic.

## UI

### Join menu (`djui_panel_join_create`)

Add a fourth button between DIRECT and BACK:

```
PUBLIC LOBBIES
PRIVATE LOBBIES
DIRECT
DETECT LOCAL SERVERS   ← new
BACK
```

Only when `COOPNET` is defined (the button list is inside the `#else` branch that shows the menu; without COOPNET, join goes straight to direct and there's no menu to extend). For the non-COOPNET case, the discovery can be added to the direct panel as a secondary entry point — but that's out of scope for v1 unless trivial.

### New panel: `djui_panel_join_lan`

Files: `src/pc/djui/djui_panel_join_lan.c/.h`

States:
- **Scanning:** title "DETECT LOCAL SERVERS", body shows "SCANNING..." text. Runs the scan lifecycle above.
- **Results:** scrollable list of `djui_lobby_entry_create` rows (same component used by PUBLIC LOBBIES), each showing hostname / IP / player count. Tapping a row joins.
- **Empty:** "NO_SERVERS_FOUND" text + a REFRESH button.
- **Always:** a REFRESH button at the bottom (re-runs the scan) and BACK.

Reuses `djui_panel_menu_create` (panel scaffold), `djui_lobby_entry_create` (list rows), `djui_panel_menu_back` (back nav).

## Files

### New

| File | Purpose |
|---|---|
| `src/pc/network/lan/lan_discovery.c/.h` | Protocol: probe/reply send+receive, subnet computation, per-OS interface enumeration, response collection. |
| `src/pc/djui/djui_panel_join_lan.c/.h` | The UI panel. |

### Modified

| File | Change |
|---|---|
| `src/pc/network/packets/packet.h` | Add `PACKET_LAN_DISCOVER`, `PACKET_LAN_DISCOVER_RESPONSE` to enum. |
| `src/pc/network/packets/packet.c` | Add dispatch cases for the new types (guarded; discovery is handled earlier, but the enum + case keeps the packet system consistent and prevents the "unknown packet" warning). |
| `src/pc/network/network.c` | Server-side short-circuit: in `network_receive`, handle `UNKNOWN_LOCAL_INDEX` + discover probe → reply directly, return early. |
| `src/pc/djui/djui_panel_join.c` | Add the "DETECT LOCAL SERVERS" button + include. |
| `src/pc/network/lan/lan_discovery.c` (build integration) | Add `src/pc/network/lan` to `SRC_DIRS` in `Makefile` and the Android `Android.mk`. |
| `lang/*.ini` (all) | Add to `[JOIN]` section: `DETECT_LOCAL_SERVERS`, `SCANNING`, `NO_SERVERS_FOUND`. English values provided; other languages get English as a placeholder (native translation out of scope for v1). |

### Build integration

The `lan/` directory must be added to:
- `Makefile` `SRC_DIRS` (for desktop builds).
- `platform/app/jni/Android.mk` (for the Android build).

## Platform specifics

Subnet detection requires enumerating local network interfaces:

- **Linux / Android / macOS:** `getifaddrs()` — iterate interfaces, pick IPv4 non-loopback, read address + netmask.
- **Windows:** `GetAdaptersAddresses()` (IP Helper API) — same selection logic.

These are isolated in small static functions within `lan_discovery.c`, behind a single cross-platform entry point:

```c
// Returns the host's primary IPv4 address and netmask.
// Returns false if no suitable interface is found.
bool lan_discover_get_local_subnet(struct in_addr* outAddr, struct in_addr* outMask);
```

Skips loopback (127.x), link-local (169.254.x), and non-IPv4 addresses. If multiple non-loopback interfaces exist, picks the first — sufficient for the common single-LAN case.

## Error handling

| Situation | Behavior |
|---|---|
| No local subnet found (no suitable interface) | Panel shows "NO_NETWORK" message + BACK. |
| Scan sends probes, gets zero replies | Panel shows "NO_SERVERS_FOUND" + REFRESH. |
| Probe reaches a server running an old build (no protocol) | No reply — server doesn't recognize the packet type and drops it (existing behavior for unknown packets). Client lists it as not found. Expected. |
| Probe `protocolVersion` mismatch | Server drops silently. Client never sees a reply. |
| Temp socket creation fails | Panel shows a generic error + BACK. |
| Port 7777 already in use locally (e.g. user is also hosting) | Scan socket binds to an ephemeral port (outgoing-only, doesn't bind to 7777), so no conflict. |

## Testing

Manual test plan (no automated network test framework exists in this project):

1. **Host on desktop** (`--server 7777`), **scan from Android** → server appears in list, tap to join, game connects.
2. **Host on desktop, scan from desktop** → same.
3. **No server running** → "NO_SERVERS_FOUND" after timeout.
4. **Two servers on LAN** → both appear in the list; can join either.
5. **Old build hosting, new build scanning** → server doesn't appear (graceful, no crash).
6. **Disconnect Wi-Fi mid-scan** → scan completes with no/false results, no hang.
7. Verify scanning doesn't freeze the UI (animation/cursor stays responsive).

## Scope summary

- 2 new files (lan_discovery + panel), ~6 modified files.
- ~2 new packet types, 1 protocol version, 3 lang strings.
- No external dependencies. No new Android permissions (subnet scan uses standard UDP sockets).
- Both host and client must run the updated build for discovery to work (documented limitation).

## Open questions for implementation

(none remaining — all resolved during design)
