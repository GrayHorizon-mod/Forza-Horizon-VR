// The game's "Data Out" telemetry, received on a UDP port of our own (all three mods, 2026-10-09).
//
// In the game: Settings > HUD and gameplay > Data Out ON, IP 127.0.0.1, port = the ini's telemetry_port.
// Whoever listened to Data Out before (SimHub, a motion rig, a dash app) keeps working: every packet is passed on
// unchanged to the ini's telemetry_forward (ip:port).
// No hook: the earlier method copied the packets inside ws2_32 sendto (MinHook) - fine in FH5, a crash in FH6
// (2026-10-03 10:21), never tried in FH4. GrayHorizon, 2026-10-09: back to the UDP packets, the same in FH4 / FH5 / FH6.
// Packet layout (Forza docs, "Dash" format 324 bytes; FH4 sends 324, older formats 311 / 232):
// 0 IsRaceOn s32, 4 TimestampMS u32, 56/60/64 Yaw/Pitch/Roll f32 (radians), 212 CarOrdinal s32, 216 CarClass,
// 220 CarPerformanceIndex, 244/248/252 Position.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cmath>

#include "xrshared.h"

#pragma comment(lib, "ws2_32.lib")

void FxLog(const char* fmt, ...);   // camhook.cpp

namespace {

SRWLOCK g_lock = SRWLOCK_INIT;
Telemetry g_tel;
volatile LONG g_packets, g_otherSends, g_forwarded;
int g_port;
sockaddr_in g_fwd;
bool g_haveFwd;

void Take(const char* p, size_t len)
{
    if (len != 324 && len != 311 && len != 232) {
        InterlockedIncrement(&g_otherSends);
        return;
    }
    Telemetry t{};
    int32_t i;
    memcpy(&i, p + 0, 4); t.raceOn = i != 0;
    memcpy(&t.timestampMs, p + 4, 4);
    memcpy(&t.yaw, p + 56, 4);
    memcpy(&t.pitch, p + 60, 4);
    memcpy(&t.roll, p + 64, 4);
    memcpy(&t.carOrdinal, p + 212, 4);
    memcpy(&t.carClass, p + 216, 4);
    memcpy(&t.carPI, p + 220, 4);
    if (len >= 256) memcpy(t.pos, p + 244, 12);
    // something else of the same size: a real packet has a sane car (or is all zero in menus)
    bool zero = !t.raceOn && !t.carOrdinal;
    if (!zero && (t.carOrdinal <= 0 || t.carOrdinal > 99999 || t.carClass < 0 || t.carClass > 7 || t.carPI < 0 ||
                  t.carPI > 999 || !(fabsf(t.yaw) <= 3.15f) || !(fabsf(t.pitch) <= 3.15f) || !(fabsf(t.roll) <= 3.15f))) {
        InterlockedIncrement(&g_otherSends);
        return;
    }
    t.tick = GetTickCount64();
    AcquireSRWLockExclusive(&g_lock);
    g_tel = t;
    ReleaseSRWLockExclusive(&g_lock);
    InterlockedIncrement(&g_packets);
}

DWORD WINAPI Listen(void*)
{
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd)) {
        FxLog("telemetry: Winsock did not start - no Data Out");
        return 0;
    }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in me{};
    me.sin_family = AF_INET;
    me.sin_port = htons(u_short(g_port));
    me.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   // this PC only: no firewall question for the game
    if (s == INVALID_SOCKET || bind(s, reinterpret_cast<sockaddr*>(&me), sizeof(me))) {
        FxLog("telemetry: UDP port %d could not be opened (error %d) - is another program listening on it? Give the mod a "
              "port of its own (telemetry_port) and let it pass the packets on (telemetry_forward). Cars are told apart by "
              "the seat position until then.", g_port, WSAGetLastError());
        if (s != INVALID_SOCKET) closesocket(s);
        return 0;
    }
    SOCKET out = g_haveFwd ? socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP) : INVALID_SOCKET;
    char fwd[64] = "nowhere";
    if (g_haveFwd) {
        char ip[32] = "";
        inet_ntop(AF_INET, &g_fwd.sin_addr, ip, sizeof(ip));
        sprintf_s(fwd, "%s:%d", ip, int(ntohs(g_fwd.sin_port)));
    }
    FxLog("telemetry: listening for Data Out on 127.0.0.1:%d, packets passed on to %s", g_port, fwd);
    DWORD tmo = 500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    static char buf[2048];
    for (;;) {
        int n = recv(s, buf, sizeof(buf), 0);
        if (n <= 0) {
            int e = WSAGetLastError();
            if (n < 0 && e != WSAETIMEDOUT && e != WSAEMSGSIZE && e != WSAECONNRESET) Sleep(100);
            continue;
        }
        // A loop (the program we pass packets on to sends them back to us) would multiply every packet without end:
        // the games send a few hundred a second at most. Over 2000 in a second: passing on stops for good.
        {
            static ULONGLONG sec;
            static int inSec;
            ULONGLONG now = GetTickCount64() / 1000;
            if (now != sec) sec = now, inSec = 0;
            if (++inSec > 2000 && out != INVALID_SOCKET) {
                closesocket(out);
                out = INVALID_SOCKET;
                FxLog("telemetry: over 2000 packets in a second - the program at telemetry_forward seems to send them back "
                      "here (a loop). Packets are no longer passed on; take one of the two redirections out.");
            }
        }
        // first of all on to the next listener: it should not wait for us
        if (out != INVALID_SOCKET && sendto(out, buf, n, 0, reinterpret_cast<sockaddr*>(&g_fwd), sizeof(g_fwd)) == n)
            InterlockedIncrement(&g_forwarded);
        Take(buf, size_t(n));
    }
}

}  // namespace

// port 0 = off. forward: "ip:port", empty = packets are not passed on.
void TelemetryStart(int port, const char* forward)
{
    static bool done;
    if (done || port <= 0 || port > 65535) return;
    done = true;
    g_port = port;
    char ip[64] = "";
    int fp = 0;
    if (forward && sscanf_s(forward, " %63[^: ] : %d", ip, unsigned(sizeof(ip)), &fp) == 2 && fp > 0 && fp < 65536 && fp != port) {
        g_fwd.sin_family = AF_INET;
        g_fwd.sin_port = htons(u_short(fp));
        g_haveFwd = inet_pton(AF_INET, ip, &g_fwd.sin_addr) == 1;
    }
    if (forward && forward[0] && !g_haveFwd)
        FxLog("telemetry: telemetry_forward '%s' is not understood (wanted: ip:port, another port than telemetry_port) - "
              "packets are NOT passed on", forward);
    CloseHandle(CreateThread(nullptr, 0, Listen, nullptr, 0, nullptr));
}

void TelemetryProbe() {}   // (was: a watch on ws2_32's sendto for the hook method)

// The latest packet, if one arrived within maxAgeMs.
bool TelemetryGet(Telemetry* out, ULONGLONG maxAgeMs)
{
    AcquireSRWLockShared(&g_lock);
    Telemetry t = g_tel;
    ReleaseSRWLockShared(&g_lock);
    if (!t.tick || GetTickCount64() - t.tick > maxAgeMs) return false;
    *out = t;
    return true;
}

// Packets since the last call; otherSends = datagrams that were not Data Out; forwarded = passed on.
void TelemetryStats(LONG* packets, LONG* otherSends)
{
    *packets = InterlockedExchange(&g_packets, 0);
    *otherSends = InterlockedExchange(&g_otherSends, 0);
}

LONG TelemetryForwarded() { return InterlockedExchange(&g_forwarded, 0); }
int TelemetryPort() { return g_port; }
