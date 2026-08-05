#include "lan_discovery.h"
#include "../network.h"
#include "../socket/socket.h"
#include "pc/configfile.h"
#include "pc/debuglog.h"
#include "pc/utils/misc.h"
#include <string.h>
#include <stdio.h>

// Platform headers for sockets + interface enumeration.
#if defined(_WIN32)
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <iphlpapi.h>
  #include <wchar.h>
  #pragma comment(lib, "iphlpapi.lib")
#else
  #include <sys/types.h>
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <net/if.h>
  #include <ifaddrs.h>
  #include <unistd.h>
  #include <fcntl.h>
#endif

// ---- Server side: reply to a discovery probe --------------------------------

void lan_discovery_respond(void* addr) {
    LOG_INFO("LAN discover: server got probe, responding");
    if (addr == NULL) { LOG_ERROR("LAN discover: null addr"); return; }
    // Only a server should answer.
    if (gNetworkType != NT_SERVER) { LOG_ERROR("LAN discover: not a server (%d)", gNetworkType); return; }

    struct Packet p = { 0 };
    packet_init(&p, PACKET_LAN_DISCOVER_RESPONSE, false, PLMT_NONE);
    p.addr = addr; // send directly back to the prober

    u8 version = LAN_DISCOVER_PROTOCOL_VERSION;
    packet_write(&p, &version, sizeof(u8));

    u8 networkType = (u8)gNetworkType;
    packet_write(&p, &networkType, sizeof(u8));

    u8 playerCount = network_player_connected_count();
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
        int rc = gNetworkSystem->send(0, p.addr, buffer, len);
        LOG_INFO("LAN discover: server reply send rc=%d", rc);
    } else {
        LOG_ERROR("LAN discover: failed to build reply");
    }
}

// ---- Subnet detection -------------------------------------------------------
// Returns the host's primary non-loopback IPv4 address and netmask.

static bool get_local_subnet(struct in_addr* outAddr, struct in_addr* outMask) {
    if (outAddr == NULL || outMask == NULL) { return false; }

#if defined(_WIN32)
    // GAA_FLAG_INCLUDE_GATEWAYS lets us read FirstGatewayAddress, so we can prefer
    // the adapter that's actually connected to the LAN (the one with a default
    // route). A multi-adapter PC (e.g. 10GbE + Hyper-V virtual switch + ICS) would
    // otherwise scan whichever adapter GetAdaptersAddresses enumerates first, which
    // is frequently the wrong subnet.
    ULONG bufLen = 15000;
    PIP_ADAPTER_ADDRESSES adapters = malloc(bufLen);
    if (adapters == NULL) { return false; }
    ULONG flags = GAA_FLAG_INCLUDE_PREFIX | GAA_FLAG_INCLUDE_GATEWAYS;
    DWORD rc = GetAdaptersAddresses(AF_INET, flags, NULL, adapters, &bufLen);
    if (rc != ERROR_SUCCESS) { free(adapters); return false; }

    bool found = false;
    int bestScore = -1;
    for (PIP_ADAPTER_ADDRESSES a = adapters; a != NULL; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) { continue; }
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) { continue; }

        // Score this adapter. The adapter with a default gateway is the one
        // connected to the LAN the other devices are on; virtual adapters
        // (Hyper-V, VMWare, ICS) usually have no gateway and should lose.
        int score = 0;
        if (a->FirstGatewayAddress != NULL) { score += 10; }
        if (a->FriendlyName != NULL) {
            // demote common virtual adapter names
            if (wcsstr(a->FriendlyName, L"Hyper-V") || wcsstr(a->FriendlyName, L"Virtual")
                || wcsstr(a->FriendlyName, L"VMware") || wcsstr(a->FriendlyName, L"Loopback")) {
                score -= 5;
            }
        }

        for (PIP_ADAPTER_UNICAST_ADDRESS u = a->FirstUnicastAddress; u != NULL; u = u->Next) {
            struct sockaddr_in* sa = (struct sockaddr_in*)u->Address.lpSockaddr;
            if (sa->sin_family != AF_INET) { continue; }
            u8 prefix = u->OnLinkPrefixLength;
            if (prefix == 0 || prefix > 32) { continue; }
            if (score > bestScore) {
                bestScore = score;
                *outAddr = sa->sin_addr;
                outMask->s_addr = htonl(prefix == 32 ? 0xFFFFFFFFu : ~((1U << (32 - prefix)) - 1));
                found = true;
            }
        }
    }
    free(adapters);
    return found;
#else
    struct ifaddrs* ifap = NULL;
    if (getifaddrs(&ifap) != 0) { return false; }
    bool found = false;
    int bestScore = -1;
    for (struct ifaddrs* it = ifap; it != NULL; it = it->ifa_next) {
        if (it->ifa_addr == NULL) { continue; }
        if (it->ifa_addr->sa_family != AF_INET) { continue; }
        if (it->ifa_flags & IFF_LOOPBACK) { continue; }
        if ((it->ifa_flags & IFF_UP) == 0) { continue; }
        if (it->ifa_netmask == NULL) { continue; } // bionic can omit netmasks
        struct sockaddr_in* sa = (struct sockaddr_in*)it->ifa_addr;
        struct sockaddr_in* mask = (struct sockaddr_in*)it->ifa_netmask;
        // skip link-local 169.254.x.x
        if ((sa->sin_addr.s_addr & htonl(0xFFFF0000)) == htonl(0xA9FE0000)) { continue; }
        // Prefer Wi-Fi/Ethernet interfaces. On Android, getifaddrs() often lists
        // the cellular interface (rmnet/ccmni/wwan/...) first; probing that subnet
        // would never find the LAN the user is actually on.
        int score = 0;
        if (it->ifa_name != NULL) {
            if (strstr(it->ifa_name, "wlan") || strstr(it->ifa_name, "wifi")
                || strstr(it->ifa_name, "eth") || strstr(it->ifa_name, "en")) { score += 3; }
        }
        if (score > bestScore) {
            bestScore = score;
            *outAddr = sa->sin_addr;
            *outMask = mask->sin_addr;
            found = true;
        }
    }
    freeifaddrs(ifap);
    return found;
#endif
}

// ---- Client side: scan lifecycle --------------------------------------------
// Polled from network_update() each frame. Calls back into the panel when a
// new server is found (per-result) and when the scan finishes.

static SOCKET sScanSocket = INVALID_SOCKET;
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

// Set a socket non-blocking. Cross-platform helper for the temp scan socket.
static void set_nonblocking(SOCKET sock) {
#if defined(_WIN32)
    u_long mode = 1;
    ioctlsocket(sock, FIONBIO, &mode);
#else
    int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);
#endif
}

bool lan_discovery_scan_start(void) {
    if (sScanning) { lan_discovery_scan_stop(); }
    memset(sResults, 0, sizeof(sResults));

    struct in_addr localAddr, mask;
    if (!get_local_subnet(&localAddr, &mask)) {
        LOG_ERROR("LAN discover: no usable local interface");
        if (sOnFinish) { sOnFinish(); }
        return false;
    }
    {
        char ipStr[64] = { 0 };
        inet_ntop(AF_INET, &localAddr, ipStr, sizeof(ipStr));
        LOG_INFO("LAN discover: local subnet %s", ipStr);
    }

    // Open a non-blocking UDP socket on an ephemeral port. socket_initialize()
    // gives an AF_INET6 SOCK_DGRAM; set it non-blocking explicitly to be safe.
    sScanSocket = socket_initialize();
    if (sScanSocket == INVALID_SOCKET) {
        LOG_ERROR("LAN discover: could not create socket");
        if (sOnFinish) { sOnFinish(); }
        return false;
    }
    set_nonblocking(sScanSocket);

    // Build the probe packet once.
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

    // Send the probe to every host address in the subnet (network+1 .. broadcast-1).
    u32 net = localAddr.s_addr & mask.s_addr;
    u32 broad = net | ~mask.s_addr;
    u32 hostCount = ntohl(broad) - ntohl(net) - 1;
    if (hostCount > 4096) { // a /20 or bigger would flood (e.g. 65k+ sendto calls)
        LOG_ERROR("LAN discover: subnet too large (%u hosts), aborting scan", hostCount);
        lan_discovery_scan_stop();
        if (sOnFinish) { sOnFinish(); }
        return false;
    }
    u32 probeCount = 0;
    for (u32 ip = ntohl(net) + 1; ip < ntohl(broad); ip++) {
        struct sockaddr_in6 dest = { 0 };
        dest.sin6_family = AF_INET6;
        dest.sin6_port = htons(LAN_DISCOVER_PORT);
        // IPv4-mapped IPv6: ::ffff:a.b.c.d
        dest.sin6_addr.s6_addr[10] = 0xFF;
        dest.sin6_addr.s6_addr[11] = 0xFF;
        u32 hip = htonl(ip);
        memcpy(&dest.sin6_addr.s6_addr[12], &hip, sizeof(u32));
        sendto(sScanSocket, (char*)compBuffer, compLen, 0, (struct sockaddr*)&dest, sizeof(dest));
        probeCount++;
    }
    LOG_INFO("LAN discover: sent %u probes", probeCount);

    sScanStartTime = clock_elapsed_f64();
    sScanning = true;
    return true;
}

void lan_discovery_scan_update(void) {
    if (!sScanning) { return; }

    // Drain any responses that arrived this frame.
    for (;;) {
        u8 data[PACKET_LENGTH + 1] = { 0 };
        socklen_t fromLen = sizeof(sScanFrom);
        int rc = recvfrom(sScanSocket, (char*)data, PACKET_LENGTH, 0,
                          (struct sockaddr*)&sScanFrom, &fromLen);
        if (rc <= 0) {
            if (rc < 0) { int e = SOCKET_LAST_ERROR; if (e != SOCKET_EWOULDBLOCK) { LOG_ERROR("LAN discover: recvfrom error %d", e); } }
            break; // EWOULDBLOCK or error: nothing more this frame
        }
        u16 dataLength = (u16)rc;
        LOG_INFO("LAN discover: got response datagram, len=%u", dataLength);

        struct Packet p = { .cursor = 3, .addr = &sScanFrom, .dataLength = dataLength };
        if (!packet_decompress(&p, data, dataLength)) { continue; }
        if (!packet_check_hash(&p)) { continue; }
        if (p.buffer[0] != PACKET_LAN_DISCOVER_RESPONSE) { continue; }
        // Defensive: the reply must at least hold the 4 scalar fields + hostname.
        if (p.dataLength < 4 + LAN_DISCOVER_HOSTNAME_LEN) { continue; }
        // Parse the fixed packet header (type + seq + flags + destination) so the
        // cursor lands on the payload at offset 5. Previously the payload was read
        // starting at offset 3 (the flags byte), so `version` never matched and
        // every response was silently dropped.
        packet_initial_read(&p);

        u8 version = 0, networkType = 0, playerCount = 0, maxPlayers = 0;
        char hostName[LAN_DISCOVER_HOSTNAME_LEN] = { 0 };
        packet_read(&p, &version, sizeof(u8));
        packet_read(&p, &networkType, sizeof(u8));
        packet_read(&p, &playerCount, sizeof(u8));
        packet_read(&p, &maxPlayers, sizeof(u8));
        packet_read(&p, hostName, LAN_DISCOVER_HOSTNAME_LEN);
        if (version != LAN_DISCOVER_PROTOCOL_VERSION) { continue; }

        // Extract the IPv4 string from the IPv4-mapped IPv6 source.
        char ip[64] = { 0 };
        struct in_addr v4 = { 0 };
        memcpy(&v4.s_addr, &sScanFrom.sin6_addr.s6_addr[12], sizeof(u32));
        inet_ntop(AF_INET, &v4, ip, sizeof(ip));
        if (result_already_have(ip)) { continue; }

        // Store and notify the panel.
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

    // Finish after timeout.
    f64 elapsed = clock_elapsed_f64() - sScanStartTime;
    if (elapsed * 1000.0 >= LAN_DISCOVER_TIMEOUT_MS) {
        lan_discovery_scan_stop();
        if (sOnFinish) { sOnFinish(); }
    }
}

void lan_discovery_scan_stop(void) {
    if (sScanSocket != INVALID_SOCKET) {
        socket_shutdown(sScanSocket);
        sScanSocket = INVALID_SOCKET;
    }
    sScanning = false;
}
