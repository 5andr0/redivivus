// d2rvs authored patch (rediv1330): realm link. See RealmLink.h.
//
// Ported from the vr1 game server (d2-dedicated-server at 2bc7bf2b):
//   apps/d2gs-native/store.zig   the store operations (heartbeat, queue, replies, events,
//                                 versioned character read, fenced character save)
//   apps/d2gs-native/realm.zig   the queue loop and the CREATEGAME / JOINGAME semantics
//   packages/realm-proto/protocol.zig   the packet layouts (PvPGN D2CS <-> D2GS header)
//   apps/realmd/fleet.zig         how the realm applies UPDATEGAMEINFO and CLOSEGAME
//
// Threads: the store thread owns the redis connection and never touches the server; the
// server thread (the realm callbacks and RealmLink_Tick) owns every game and character
// record. They meet in two locked queues.
#include "Redivivus/Server/RealmLink.h"

#if defined(_WIN32)

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "Source/D2Game/Game/Server.h"
#include "Redivivus/Server/ServerLog.h"

namespace Redivivus::Server::Realm {
namespace {


// protocol.zig
constexpr uint16_t kTypeCreateGame = 0x20;
constexpr uint16_t kTypeJoinGame = 0x21;
constexpr uint16_t kTypeUpdateGameInfo = 0x22;
constexpr uint16_t kTypeCloseGame = 0x23;
constexpr uint16_t kTypeAddrInfo = 0x24;
constexpr uint32_t kCreateOk = 0;
constexpr uint32_t kCreateFailed = 1;
constexpr uint32_t kCreateServerFull = 3;
constexpr uint32_t kGameInfoUpdate = 0;
constexpr uint32_t kGameInfoEnter = 1;
constexpr uint32_t kGameInfoLeave = 2;
constexpr uint32_t kGameInfoPresent = 3;
constexpr int kHeaderLen = 8;

// realm.zig
constexpr uint32_t kReplyTtlS = 30;
constexpr uint32_t kHeartbeatTtlS = 90;
constexpr uint32_t kEventCap = 4096;
constexpr uint32_t kEventTtlS = 3600;
constexpr DWORD kVouchMs = 60000;           // realmd seat_pending_s: a join's claim before the server confirms it
constexpr DWORD kPresentMs = 60000;          // well inside realmd seat_unreported_s (240 s)
constexpr DWORD kHeartbeatMs = 2000;
constexpr int kSaveMax = RD_CHARACTER_SAVE_MAX + 1;  // a stored save of this size or more is refused
constexpr int kMaxGames = RD_ENGINE_MAX_GAMES;
constexpr int kMaxChars = 64;
constexpr int kMaxMembers = 8;

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
struct Config {
    in_addr tRedisIp{};
    uint16_t nRedisPort = 6379;
    uint8_t aPublicIp[4] = {127, 0, 0, 1};
    uint16_t nPublicPort = 4000;
    uint32_t dwGsid = 0;
    uint32_t nJoinIdFirst = 40001;  // the four vr1 replicas use 1-9999 .. 30001-39999
    uint32_t nJoinIdLast = 49999;
    uint32_t nMaxGames = RD_ENGINE_MAX_GAMES;
    bool bAccept = false;           // D2HOST_REALM_ACCEPT=1: report real room; otherwise always full
    // Not v=1.14d by default: realmd places 1.14d characters on any v=1.14d server by load
    // (realm1300, FROM-realm1300-pool.md). A routed realm (REALMD_GS_ROUTE) ignores the label.
    std::string sLabels = "v=1.14d-rediv\nhost=redivivus";
};
Config gConfig;
bool gbStarted = false;

bool ParseHostPort(const char * szText, uint8_t aIp[4], uint16_t & nPort) {
    char szHost[256];
    const char * pColon = strrchr(szText, ':');
    size_t nHost = pColon ? (size_t)(pColon - szText) : strlen(szText);
    if (nHost == 0 || nHost >= sizeof(szHost)) {
        return false;
    }
    memcpy(szHost, szText, nHost);
    szHost[nHost] = 0;
    if (pColon) {
        const long n = strtol(pColon + 1, nullptr, 10);
        if (n <= 0 || n > 65535) {
            return false;
        }
        nPort = (uint16_t)n;
    }
    addrinfo tHints{};
    tHints.ai_family = AF_INET;
    tHints.ai_socktype = SOCK_STREAM;
    addrinfo * pResult = nullptr;
    if (getaddrinfo(szHost, nullptr, &tHints, &pResult) != 0 || !pResult) {
        return false;
    }
    const sockaddr_in * pIn = (const sockaddr_in *)pResult->ai_addr;
    memcpy(aIp, &pIn->sin_addr, 4);
    freeaddrinfo(pResult);
    return true;
}

// realm.zig identity: D2GS_GSID, else FNV-1a over the host name and the port.
uint32_t Identity() {
    if (const char * sz = getenv("D2HOST_GSID")) {
        char * pEnd = nullptr;
        const unsigned long v = strtoul(sz, &pEnd, 0);
        if (pEnd != sz && v) {
            return (uint32_t)v;
        }
    }
    uint32_t h = 2166136261u;
    char szName[256] = {};
    gethostname(szName, sizeof(szName) - 1);
    for (const char * p = szName; *p; ++p) {
        h = (h ^ (uint8_t)*p) * 16777619u;
    }
    const uint8_t aPort[2] = {(uint8_t)gConfig.nPublicPort, (uint8_t)(gConfig.nPublicPort >> 8)};
    for (uint8_t c : aPort) {
        h = (h ^ c) * 16777619u;
    }
    return h;
}

// ---------------------------------------------------------------------------
// RESP client (store.zig): one blocking connection with 2 s send/receive timeouts,
// used only by the store thread.
// ---------------------------------------------------------------------------
struct Reply {
    char cType = 0;       // '+', '-', ':', '$', '*', 0 on a transport failure
    long long nInt = 0;
    bool bNil = false;
    std::string sText;
};

class Resp {
public:
    struct Arg {
        const void * pData;
        size_t nSize;
        Arg(const char * sz) : pData(sz), nSize(strlen(sz)) {}
        Arg(const std::string & s) : pData(s.data()), nSize(s.size()) {}
        Arg(const void * p, size_t n) : pData(p), nSize(n) {}
    };

    bool Command(std::initializer_list<Arg> tArgs, Reply & tOut) {
        tOut = Reply{};
        if (!Connect()) {
            return false;
        }
        std::string sOut = "*" + std::to_string(tArgs.size()) + "\r\n";
        for (const Arg & a : tArgs) {
            sOut += "$" + std::to_string(a.nSize) + "\r\n";
            sOut.append((const char *)a.pData, a.nSize);
            sOut += "\r\n";
        }
        if (!SendAll(sOut.data(), sOut.size()) || !ReadReply(tOut)) {
            Close();
            tOut = Reply{};
            return false;
        }
        return true;
    }

    void Close() {
        if (mSocket != INVALID_SOCKET) {
            closesocket(mSocket);
            mSocket = INVALID_SOCKET;
        }
        mBuffer.clear();
        mnRead = 0;
    }

private:
    bool Connect() {
        if (mSocket != INVALID_SOCKET) {
            return true;
        }
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) {
            return false;
        }
        DWORD dwTimeout = 2000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&dwTimeout, sizeof(dwTimeout));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&dwTimeout, sizeof(dwTimeout));
        BOOL bNoDelay = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&bNoDelay, sizeof(bNoDelay));
        sockaddr_in tAddr{};
        tAddr.sin_family = AF_INET;
        tAddr.sin_addr = gConfig.tRedisIp;
        tAddr.sin_port = htons(gConfig.nRedisPort);
        if (connect(s, (const sockaddr *)&tAddr, sizeof(tAddr)) != 0) {
            closesocket(s);
            return false;
        }
        mSocket = s;
        return true;
    }

    bool SendAll(const char * p, size_t n) {
        while (n) {
            const int k = send(mSocket, p, (int)(n > 0x10000 ? 0x10000 : n), 0);
            if (k <= 0) {
                return false;
            }
            p += k;
            n -= (size_t)k;
        }
        return true;
    }

    bool Fill() {
        char aChunk[4096];
        const int k = recv(mSocket, aChunk, sizeof(aChunk), 0);
        if (k <= 0) {
            return false;
        }
        if (mnRead > 0 && mnRead == mBuffer.size()) {
            mBuffer.clear();
            mnRead = 0;
        }
        mBuffer.append(aChunk, (size_t)k);
        return true;
    }

    bool ReadLine(std::string & sLine) {
        for (;;) {
            const size_t nEnd = mBuffer.find("\r\n", mnRead);
            if (nEnd != std::string::npos) {
                sLine.assign(mBuffer, mnRead, nEnd - mnRead);
                mnRead = nEnd + 2;
                return true;
            }
            if (!Fill()) {
                return false;
            }
        }
    }

    bool ReadBytes(size_t n, std::string & sOut) {
        while (mBuffer.size() - mnRead < n + 2) {
            if (!Fill()) {
                return false;
            }
        }
        sOut.assign(mBuffer, mnRead, n);
        mnRead += n + 2;
        return true;
    }

    bool ReadReply(Reply & tOut) {
        std::string sLine;
        if (!ReadLine(sLine) || sLine.empty()) {
            return false;
        }
        tOut.cType = sLine[0];
        const char * pRest = sLine.c_str() + 1;
        switch (tOut.cType) {
            case '+':
            case '-':
                tOut.sText = pRest;
                return true;
            case ':':
                tOut.nInt = strtoll(pRest, nullptr, 10);
                return true;
            case '$': {
                const long long n = strtoll(pRest, nullptr, 10);
                if (n < 0) {
                    tOut.bNil = true;
                    return true;
                }
                return ReadBytes((size_t)n, tOut.sText);
            }
            case '*': {
                // Not used by any command here; read and drop the elements.
                const long long n = strtoll(pRest, nullptr, 10);
                tOut.bNil = n < 0;
                for (long long i = 0; i < n; ++i) {
                    Reply tSkip;
                    if (!ReadReply(tSkip)) {
                        return false;
                    }
                }
                return true;
            }
            default:
                return false;
        }
    }

    SOCKET mSocket = INVALID_SOCKET;
    std::string mBuffer;
    size_t mnRead = 0;
};

Resp gRedis;  // store thread only

std::string Hex(uint32_t v) {
    char sz[16];
    snprintf(sz, sizeof(sz), "%lx", (unsigned long)v);
    return sz;
}

bool StoreOk(const Reply & r) {
    return r.cType == '+' || r.cType == ':' || (r.cType == '$' && !r.bNil);
}

// store.zig putHeartbeat: ip[4] port u16 maxgame u32 live u32 full u8, then labels.
bool PutHeartbeat(uint32_t nLive, bool bFull) {
    std::string v(15, '\0');
    memcpy(&v[0], gConfig.aPublicIp, 4);
    v[4] = (char)(gConfig.nPublicPort & 0xff);
    v[5] = (char)(gConfig.nPublicPort >> 8);
    memcpy(&v[6], &gConfig.nMaxGames, 4);
    memcpy(&v[10], &nLive, 4);
    v[14] = bFull ? 1 : 0;
    v += gConfig.sLabels.substr(0, 96);
    Reply r;
    if (!gRedis.Command({"SET", "realmd:gs:" + Hex(gConfig.dwGsid), v, "PX", std::to_string(kHeartbeatTtlS * 1000)}, r) || !StoreOk(r)) {
        return false;
    }
    return gRedis.Command({"SADD", "realmd:gs", Hex(gConfig.dwGsid)}, r);
}

// store.zig popRequest
bool PopRequest(std::string & sOut) {
    Reply r;
    if (!gRedis.Command({"LPOP", "realmd:gsq:" + Hex(gConfig.dwGsid)}, r) || r.cType != '$' || r.bNil) {
        return false;
    }
    sOut = std::move(r.sText);
    return true;
}

// store.zig putReply (one SET with PX in place of SET + PEXPIRE)
bool PutReply(uint32_t nSeq, const std::string & sPacket) {
    Reply r;
    return gRedis.Command({"SET", "realmd:gsreply:" + Hex(nSeq), sPacket, "PX", std::to_string(kReplyTtlS * 1000)}, r) && StoreOk(r);
}

// store.zig pushEvent
bool PushEvent(const std::string & sPacket) {
    Reply r;
    if (!gRedis.Command({"RPUSH", "realmd:gsev", sPacket}, r) || r.cType != ':') {
        return false;
    }
    gRedis.Command({"LTRIM", "realmd:gsev", "-" + std::to_string(kEventCap), "-1"}, r);
    gRedis.Command({"EXPIRE", "realmd:gsev", std::to_string(kEventTtlS)}, r);
    return true;
}

// store.zig getCharVersioned: the version FIRST, then the bytes.
bool GetCharVersioned(const std::string & sAccount, const std::string & sChar, std::string & sSave, uint64_t & nVer) {
    Reply r;
    nVer = 0;
    if (!gRedis.Command({"GET", "realmd:charver:" + sAccount + "/" + sChar}, r)) {
        return false;
    }
    if (r.cType == '$' && !r.bNil) {
        nVer = strtoull(r.sText.c_str(), nullptr, 10);
    }
    if (!gRedis.Command({"GET", "realmd:char:" + sAccount + ":" + sChar}, r) || r.cType != '$' || r.bNil) {
        return false;
    }
    if (r.sText.size() >= (size_t)kSaveMax || r.sText.size() < 0x30) {
        return false;
    }
    sSave = std::move(r.sText);
    return true;
}

// store.zig putCharFenced: the same script, so both servers agree on what a refusal means.
enum class SaveResult { Stored, Stale, Unavailable };
SaveResult PutCharFenced(const std::string & sAccount, const std::string & sChar, const std::string & sSave, uint64_t nExpect, uint64_t & nVerOut) {
    static const char * kScript =
        "local cur = tonumber(redis.call('GET', KEYS[2]) or '0')\n"
        "if cur ~= 0 and cur ~= tonumber(ARGV[1]) then return -(cur + 1) end\n"
        "redis.call('SET', KEYS[1], ARGV[4])\n"
        "redis.call('SADD', KEYS[3], ARGV[2])\n"
        "redis.call('SADD', KEYS[4], ARGV[3])\n"
        "return redis.call('INCR', KEYS[2])";
    Reply r;
    if (!gRedis.Command({"EVAL", kScript, "4", "realmd:char:" + sAccount + ":" + sChar, "realmd:charver:" + sAccount + "/" + sChar,
                         "realmd:chars:" + sAccount, "realmd:dirty", std::to_string(nExpect), sChar, sAccount + "/" + sChar, sSave},
            r) ||
        r.cType != ':') {
        return SaveResult::Unavailable;
    }
    if (r.nInt > 0) {
        nVerOut = (uint64_t)r.nInt;
        return SaveResult::Stored;
    }
    nVerOut = (uint64_t)(-r.nInt - 1);
    return SaveResult::Stale;
}

// ---------------------------------------------------------------------------
// The two queues between the threads.
// ---------------------------------------------------------------------------
enum class InKind { Create, Join, SaveDone };
struct InItem {
    InKind eKind;
    uint32_t nSeq = 0;
    std::string sBody;      // the request body after the header
    std::string sChar, sAccount;
    std::string sSave;      // Join: the character bytes ("" when the store has none)
    uint64_t nVer = 0;
    SaveResult eSave = SaveResult::Unavailable;
};

enum class OutKind { Reply, Event, Save };
struct OutItem {
    OutKind eKind;
    uint32_t nSeq = 0;
    std::string sPacket;    // Reply / Event; Save: the .d2s
    std::string sChar, sAccount;
    uint64_t nExpect = 0;
};

CRITICAL_SECTION gQueueLock;
std::deque<InItem> gInbox;
std::deque<OutItem> gOutbox;
HANDLE ghWake = nullptr;
HANDLE ghThread = nullptr;
volatile LONG gbStop = 0;
volatile LONG gnLive = 0;
volatile LONG gbFull = 1;
volatile LONG gbPublishNow = 1;

void PushIn(InItem && t) {
    EnterCriticalSection(&gQueueLock);
    gInbox.push_back(std::move(t));
    LeaveCriticalSection(&gQueueLock);
}

void PushOut(OutItem && t) {
    EnterCriticalSection(&gQueueLock);
    gOutbox.push_back(std::move(t));
    LeaveCriticalSection(&gQueueLock);
    SetEvent(ghWake);
}

uint32_t gnSeq = 0;  // our own packet numbering (engine thread)

std::string Header(uint16_t nType, uint16_t nSize, uint32_t nSeq) {
    std::string s(kHeaderLen, '\0');
    memcpy(&s[0], &nSize, 2);
    memcpy(&s[2], &nType, 2);
    memcpy(&s[4], &nSeq, 4);
    return s;
}

void PutU32(std::string & s, uint32_t v) {
    s.append((const char *)&v, 4);
}

std::string ReadCStr(const std::string & sBody, size_t & nOff) {
    const size_t nFrom = nOff;
    size_t i = nFrom;
    while (i < sBody.size() && sBody[i]) {
        ++i;
    }
    nOff = i < sBody.size() ? i + 1 : i;
    return sBody.substr(nFrom, i - nFrom);
}

// ---------------------------------------------------------------------------
// Store thread: realm.zig `thread`.
// ---------------------------------------------------------------------------
DWORD WINAPI StoreThread(void *) {
    bool bAnnounced = false;
    bool bComplained = false;
    DWORD dwLastBeat = 0;
    while (!gbStop) {
        Reply tPing;
        if (!gRedis.Command({"PING"}, tPing)) {
            if (!bComplained) {
                bComplained = true;
                ServerLog("realm: cannot reach the realm store, retrying");
            }
            WaitForSingleObject(ghWake, 2000);
            continue;
        }
        if (bComplained) {
            ServerLog("realm: realm store reachable again");
        }
        bComplained = false;

        const DWORD dwNow = GetTickCount();
        if (InterlockedExchange(&gbPublishNow, 0) || dwNow - dwLastBeat >= kHeartbeatMs) {
            PutHeartbeat((uint32_t)gnLive, gbFull != 0);
            dwLastBeat = dwNow;
        }
        if (!bAnnounced) {
            // realm.zig announceBoot: a server that just started hosts nothing.
            std::string s = Header(kTypeAddrInfo, 24, ++gnSeq);
            PutU32(s, gConfig.nMaxGames);
            PutU32(s, gConfig.dwGsid);
            s.append((const char *)gConfig.aPublicIp, 4);
            s.append((const char *)&gConfig.nPublicPort, 2);
            s.append(2, '\0');
            PushEvent(s);
            bAnnounced = true;
            ServerLog("realm: published gsid 0x%lx as %u.%u.%u.%u:%u, %lu game(s), game ids %lu-%lu, %s",
                (unsigned long)gConfig.dwGsid, gConfig.aPublicIp[0], gConfig.aPublicIp[1], gConfig.aPublicIp[2], gConfig.aPublicIp[3],
                gConfig.nPublicPort, (unsigned long)gConfig.nMaxGames, (unsigned long)gConfig.nJoinIdFirst,
                (unsigned long)gConfig.nJoinIdLast, gConfig.bAccept ? "accepting games" : "reported full (D2HOST_REALM_ACCEPT unset)");
        }

        for (int nDrained = 0; nDrained < 8; ++nDrained) {
            std::string sPacket;
            if (!PopRequest(sPacket) || sPacket.size() < (size_t)kHeaderLen) {
                break;
            }
            uint16_t nSize, nType;
            uint32_t nSeq;
            memcpy(&nSize, &sPacket[0], 2);
            memcpy(&nType, &sPacket[2], 2);
            memcpy(&nSeq, &sPacket[4], 4);
            if (nSize > sPacket.size() || nSize < kHeaderLen) {
                continue;
            }
            InItem t;
            t.nSeq = nSeq;
            t.sBody = sPacket.substr(kHeaderLen, nSize - kHeaderLen);
            if (nType == kTypeCreateGame) {
                t.eKind = InKind::Create;
                PushIn(std::move(t));
            } else if (nType == kTypeJoinGame) {
                // JOINGAMEREQ: gameid, token, charname\0, account\0, guild\0. The only place the
                // account is stated, and the moment to fetch the save (realm.zig onJoinGame).
                t.eKind = InKind::Join;
                size_t nOff = 8;
                t.sChar = ReadCStr(t.sBody, nOff);
                t.sAccount = ReadCStr(t.sBody, nOff);
                if (!t.sChar.empty() && !t.sAccount.empty() && t.sChar.size() < 16 && t.sAccount.size() < 64) {
                    if (!GetCharVersioned(t.sAccount, t.sChar, t.sSave, t.nVer)) {
                        t.sSave.clear();
                    }
                }
                PushIn(std::move(t));
            }
        }

        for (;;) {
            EnterCriticalSection(&gQueueLock);
            if (gOutbox.empty()) {
                LeaveCriticalSection(&gQueueLock);
                break;
            }
            OutItem t = std::move(gOutbox.front());
            gOutbox.pop_front();
            LeaveCriticalSection(&gQueueLock);
            switch (t.eKind) {
                case OutKind::Reply:
                    if (!PutReply(t.nSeq, t.sPacket)) {
                        ServerLog("realm: reply %lx not stored", (unsigned long)t.nSeq);
                    }
                    break;
                case OutKind::Event:
                    if (!PushEvent(t.sPacket)) {
                        ServerLog("realm: event not stored");
                    }
                    break;
                case OutKind::Save: {
                    InItem tDone;
                    tDone.eKind = InKind::SaveDone;
                    tDone.sChar = t.sChar;
                    tDone.sAccount = t.sAccount;
                    tDone.eSave = PutCharFenced(t.sAccount, t.sChar, t.sPacket, t.nExpect, tDone.nVer);
                    ServerLog("realm: save %s/%s (%u bytes, fenced at v%llu): %s v%llu", t.sAccount.c_str(), t.sChar.c_str(),
                        (unsigned)t.sPacket.size(), (unsigned long long)t.nExpect,
                        tDone.eSave == SaveResult::Stored ? "stored" : tDone.eSave == SaveResult::Stale ? "REFUSED as stale, store at" : "DEFERRED, store did not answer",
                        (unsigned long long)tDone.nVer);
                    PushIn(std::move(tDone));
                    break;
                }
            }
        }
        WaitForSingleObject(ghWake, 20);
    }
    gRedis.Close();
    return 0;
}


// ---------------------------------------------------------------------------
// Server side (the server thread only).
// ---------------------------------------------------------------------------
rd_server * gpServer = nullptr;

struct HostedGame {
    bool bUsed = false;
    rd_game_id nGameId = 0;     // the server's game id (the engine's token, 1..1024)
    uint32_t nJoinId = 0;       // what the realm knows the game by
    char szName[RD_GAME_NAME_MAX] = {};
    int nLastClients = -1;
    char aMembers[kMaxMembers][RD_CHAR_NAME_MAX] = {};
    int nMembers = 0;
    DWORD dwLastPresent = 0;
};
HostedGame gaGames[kMaxGames];

struct CharRecord {
    bool bUsed = false;
    char szName[RD_CHAR_NAME_MAX] = {};
    char szAccount[64] = {};
    uint64_t nVer = 0;          // the store version these bytes came at; every save is fenced on it
    rd_game_id nGameId = 0;     // the game the realm placed it in
    uint32_t nJoinId = 0;
    DWORD dwVouchAt = 0;        // 0: no outstanding join
    std::string sSave;          // the bytes to deliver; cleared once delivered
    uint8_t nClass = 0, nLevel = 0;
    DWORD dwLastUse = 0;
};
CharRecord gaChars[kMaxChars];

uint16_t __fastcall MapJoinToken(uint16_t nToken) {
    const uint32_t nBase = gConfig.nJoinIdFirst - 1;
    if (nToken > nBase && nToken <= gConfig.nJoinIdLast && nToken - nBase <= 0x400) {
        return (uint16_t)(nToken - nBase);
    }
    return 0;  // a token this server never issued to the realm
}

HostedGame * GameByJoinId(uint32_t nJoinId) {
    for (HostedGame & g : gaGames) {
        if (g.bUsed && g.nJoinId == nJoinId) {
            return &g;
        }
    }
    return nullptr;
}

HostedGame * GameById(rd_game_id nGameId) {
    for (HostedGame & g : gaGames) {
        if (g.bUsed && g.nGameId == nGameId) {
            return &g;
        }
    }
    return nullptr;
}

CharRecord * CharByName(const char * szName, const char * szAccount = nullptr) {
    if (!szName) {
        return nullptr;
    }
    for (CharRecord & c : gaChars) {
        if (c.bUsed && !_stricmp(c.szName, szName) && (!szAccount || !*szAccount || !_stricmp(c.szAccount, szAccount))) {
            return &c;
        }
    }
    return nullptr;
}

uint32_t LiveGames() {
    uint32_t n = 0;
    for (const HostedGame & g : gaGames) {
        n += g.bUsed ? 1 : 0;
    }
    return n;
}

// Clients in the game now (joining ones too), or -1 when the server has no such game.
int ClientsIn(const HostedGame & g) {
    rd_game_info tInfo;
    return rd_game_get(gpServer, g.nGameId, &tInfo) == RD_OK ? (int)tInfo.players : -1;
}

void Publish() {
    const uint32_t nLive = LiveGames();
    InterlockedExchange(&gnLive, (LONG)nLive);
    InterlockedExchange(&gbFull, (!gConfig.bAccept || nLive >= gConfig.nMaxGames) ? 1 : 0);
    InterlockedExchange(&gbPublishNow, 1);
    SetEvent(ghWake);
}

void SendReply(uint16_t nType, uint32_t nSeq, uint32_t nResult, uint32_t nGameId) {
    OutItem t;
    t.eKind = OutKind::Reply;
    t.nSeq = nSeq;
    t.sPacket = Header(nType, 16, nSeq);  // the reply is keyed by the request's seq
    PutU32(t.sPacket, nResult);
    PutU32(t.sPacket, nGameId);
    PushOut(std::move(t));
}

// realm.zig sendPlayers, with a name and account for ENTER / LEAVE / PRESENT (fleet.zig apply).
void SendGameInfo(uint32_t nFlag, const HostedGame & g, uint32_t nPlayers, const CharRecord * pChar, const char * szName) {
    std::string sBody;
    PutU32(sBody, nFlag);
    PutU32(sBody, g.nJoinId);
    PutU32(sBody, nPlayers);
    PutU32(sBody, pChar ? pChar->nLevel : 0);
    PutU32(sBody, pChar ? pChar->nClass : 0);
    sBody += szName ? szName : "";
    sBody += '\0';
    if (pChar) {
        sBody += pChar->szAccount;
        sBody += '\0';
    }
    OutItem t;
    t.eKind = OutKind::Event;
    t.sPacket = Header(kTypeUpdateGameInfo, (uint16_t)(kHeaderLen + sBody.size()), ++gnSeq) + sBody;
    PushOut(std::move(t));
}

void SendCloseGame(uint32_t nJoinId) {
    OutItem t;
    t.eKind = OutKind::Event;
    t.sPacket = Header(kTypeCloseGame, 16, ++gnSeq);
    PutU32(t.sPacket, 0);
    PutU32(t.sPacket, nJoinId);
    PushOut(std::move(t));
}

void OnCreateGame(const InItem & t) {
    uint32_t nResult = kCreateFailed;
    uint32_t nJoinId = 0;
    std::string sName, sDesc;
    if (t.sBody.size() >= 4) {
        size_t nOff = 4;
        sName = ReadCStr(t.sBody, nOff);
        ReadCStr(t.sBody, nOff);  // password: the realm already matched it
        sDesc = ReadCStr(t.sBody, nOff);
        bool bNameHere = false;
        for (const HostedGame & g : gaGames) {
            bNameHere |= g.bUsed && !_stricmp(g.szName, sName.c_str());
        }
        HostedGame * pFree = nullptr;
        for (HostedGame & g : gaGames) {
            if (!g.bUsed) {
                pFree = &g;
                break;
            }
        }
        if (bNameHere || LiveGames() >= gConfig.nMaxGames || !pFree) {
            // Same name: the other client lost the create race, and the realm turns this
            // refusal into a join (realm.zig admit).
            nResult = kCreateServerFull;
        } else {
            char szName[RD_GAME_NAME_MAX] = {}, szDesc[RD_GAME_DESC_MAX] = {};
            strncpy(szName, sName.c_str(), sizeof(szName) - 1);
            strncpy(szDesc, sDesc.c_str(), sizeof(szDesc) - 1);
            // ladder, expansion, difficulty, hardcore (realm.zig gameFlags); the library sets
            // the engine's flags from them.
            const uint8_t * b = (const uint8_t *)t.sBody.data();
            rd_game_params tParams;
            memset(&tParams, 0, sizeof(tParams));
            tParams.name = szName;
            tParams.description = szDesc;
            tParams.difficulty = b[2];
            tParams.expansion = b[1] ? 1 : 0;
            tParams.hardcore = b[3] ? 1 : 0;
            tParams.ladder = b[0] ? 1 : 0;
            rd_game_id nGameId = 0;
            rd_result nCreate = rd_game_create(gpServer, &tParams, &nGameId);
            if (nCreate == RD_OK && gConfig.nJoinIdFirst - 1 + nGameId > gConfig.nJoinIdLast) {
                rd_game_close(gpServer, nGameId);  // an id the realm's range cannot carry
                nCreate = RD_ERR_FULL;
            }
            if (nCreate == RD_OK) {
                *pFree = HostedGame{};
                pFree->bUsed = true;
                pFree->nGameId = nGameId;
                pFree->nJoinId = gConfig.nJoinIdFirst - 1 + nGameId;
                strncpy(pFree->szName, szName, sizeof(pFree->szName) - 1);
                nResult = kCreateOk;
                nJoinId = pFree->nJoinId;
            }
            ServerLog("realm: CREATEGAME \"%s\" difficulty %u%s%s%s -> %s, engine token %u, game id %lu", sName.c_str(),
                (unsigned)tParams.difficulty, tParams.expansion ? " expansion" : "", tParams.hardcore ? " hardcore" : "",
                tParams.ladder ? " ladder" : "", rd_result_string(nCreate), (unsigned)nGameId, (unsigned long)nJoinId);
        }
    }
    SendReply(kTypeCreateGame, t.nSeq, nResult, nJoinId);
    ServerLog("realm: CREATEGAME \"%s\" result %lu game id %lu", sName.c_str(), (unsigned long)nResult, (unsigned long)nJoinId);
    Publish();
}

void OnJoinGame(const InItem & t) {
    uint32_t nJoinId = 0;
    if (t.sBody.size() >= 4) {
        memcpy(&nJoinId, t.sBody.data(), 4);
    }
    HostedGame * pGame = GameByJoinId(nJoinId);
    bool bSeated = false;
    if (pGame && !t.sSave.empty()) {
        CharRecord * pChar = CharByName(t.sChar.c_str(), t.sAccount.c_str());
        if (!pChar) {
            CharRecord * pOldest = nullptr;
            for (CharRecord & c : gaChars) {
                if (!c.bUsed) {
                    pChar = &c;
                    break;
                }
                if (!pOldest || (int32_t)(c.dwLastUse - pOldest->dwLastUse) < 0) {
                    pOldest = &c;
                }
            }
            if (!pChar) {
                pChar = pOldest;
            }
        }
        *pChar = CharRecord{};
        pChar->bUsed = true;
        strncpy(pChar->szName, t.sChar.c_str(), sizeof(pChar->szName) - 1);
        strncpy(pChar->szAccount, t.sAccount.c_str(), sizeof(pChar->szAccount) - 1);
        pChar->nVer = t.nVer;
        pChar->nGameId = pGame->nGameId;
        pChar->nJoinId = nJoinId;
        pChar->dwVouchAt = GetTickCount();
        pChar->dwLastUse = pChar->dwVouchAt;
        pChar->sSave = t.sSave;
        pChar->nClass = (uint8_t)t.sSave[0x28];
        pChar->nLevel = (uint8_t)t.sSave[0x2B];
        bSeated = true;
    }
    ServerLog("realm: JOINGAMEREQ game id %lu char \"%s\" account \"%s\": game %s, save %s (%u bytes, v%llu) -> %s", (unsigned long)nJoinId,
        t.sChar.c_str(), t.sAccount.c_str(), pGame ? "known" : "UNKNOWN", t.sSave.empty() ? "MISSING" : "loaded", (unsigned)t.sSave.size(),
        (unsigned long long)t.nVer, bSeated ? "ok" : "refused");
    SendReply(kTypeJoinGame, t.nSeq, bSeated ? 0 : 1, nJoinId);
}

void OnSaveDone(const InItem & t) {
    CharRecord * pChar = CharByName(t.sChar.c_str(), t.sAccount.c_str());
    if (!pChar) {
        return;
    }
    if (t.eSave == SaveResult::Stored) {
        pChar->nVer = t.nVer;
    }
    // Stale: the store moved on and our copy is the old one. The next save the engine makes
    // is built from live state and stays fenced at the version we loaded (store.zig).
}

// Player counts and presence of the hosted games; entering, leaving and closing come from
// the callbacks below.
void WatchGames() {
    static DWORD dwLast = 0;
    const DWORD dwNow = GetTickCount();
    if (dwNow - dwLast < 200) {
        return;
    }
    dwLast = dwNow;
    for (HostedGame & g : gaGames) {
        if (!g.bUsed) {
            continue;
        }
        const int nClients = ClientsIn(g);
        if (nClients < 0) {
            continue;  // closing: on_game_close reports it
        }
        if (nClients != g.nLastClients) {
            g.nLastClients = nClients;
            SendGameInfo(kGameInfoUpdate, g, (uint32_t)nClients, nullptr, "");
        }
        if (dwNow - g.dwLastPresent >= kPresentMs) {
            g.dwLastPresent = dwNow;
            for (int i = 0; i < g.nMembers; ++i) {
                SendGameInfo(kGameInfoPresent, g, (uint32_t)nClients, CharByName(g.aMembers[i]), g.aMembers[i]);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// The realm callbacks.
// ---------------------------------------------------------------------------

int32_t RD_CALL ValidateJoin(void *, const rd_join_request * pRequest, rd_join_grant * pGrant) {
    const char * szCharName = pRequest->char_name;
    CharRecord * pChar = CharByName(szCharName);
    const DWORD dwNow = GetTickCount();
    const bool bValid = pChar && pChar->dwVouchAt && dwNow - pChar->dwVouchAt < kVouchMs && pChar->nGameId == pRequest->game_id;
    ServerLog("realm: join of %s with game token %u: %s", szCharName ? szCharName : "?", (unsigned)pRequest->game_id,
        bValid ? "realm-issued" : pChar ? "not the game the realm placed it in, or expired" : "no realm join, refused");
    if (!bValid) {
        return 0;
    }
    pChar->dwVouchAt = 0;  // single use
    strncpy(pGrant->account_name, pChar->szAccount, sizeof(pGrant->account_name) - 1);
    return 1;
}

void RD_CALL LoadCharacter(void *, const rd_character_request * pRequest) {
    CharRecord * pChar = CharByName(pRequest->char_name, pRequest->account_name);
    const bool bKnown = pChar && !pChar->sSave.empty();
    ServerLog("realm: character %s (account %s) requested by client %lu: %s", pRequest->char_name ? pRequest->char_name : "?",
        pRequest->account_name ? pRequest->account_name : "?", (unsigned long)pRequest->client_id,
        bKnown ? "from the realm store" : "no save loaded, refusing");
    if (!bKnown) {
        rd_character_refuse(gpServer, pRequest->request_id);
        return;
    }
    const rd_result nResult = rd_character_deliver(gpServer, pRequest->request_id, (const uint8_t *)pChar->sSave.data(),
        (uint32_t)pChar->sSave.size());
    ServerLog("realm: %s/%s delivered to client %lu (%u bytes, v%llu): %s", pChar->szAccount, pChar->szName,
        (unsigned long)pRequest->client_id, (unsigned)pChar->sSave.size(), (unsigned long long)pChar->nVer, rd_result_string(nResult));
    pChar->sSave.clear();
    pChar->dwLastUse = GetTickCount();
}

void RD_CALL SaveCharacter(void *, const rd_character_save * pSave) {
    CharRecord * pChar = CharByName(pSave->char_name, pSave->account_name);
    if (pSave->size <= 0x30 || !pChar) {
        ServerLog("realm: save of %s (account %s, %u bytes) not stored: %s", pSave->char_name ? pSave->char_name : "?",
            pSave->account_name ? pSave->account_name : "?", (unsigned)pSave->size, pChar ? "too short" : "no realm record");
        return;
    }
    pChar->dwLastUse = GetTickCount();
    pChar->nLevel = pSave->data[0x2B];
    OutItem t;
    t.eKind = OutKind::Save;
    t.sChar = pChar->szName;
    t.sAccount = pChar->szAccount;
    t.nExpect = pChar->nVer;
    t.sPacket.assign((const char *)pSave->data, pSave->size);
    PushOut(std::move(t));
}

void RD_CALL PlayerEnter(void *, const rd_player_info * pPlayer) {
    HostedGame * g = GameById(pPlayer->game_id);
    if (!g || !pPlayer->char_name) {
        return;
    }
    bool bWas = false;
    for (int i = 0; i < g->nMembers; ++i) {
        bWas |= !_stricmp(g->aMembers[i], pPlayer->char_name);
    }
    if (!bWas && g->nMembers < kMaxMembers) {
        strncpy(g->aMembers[g->nMembers], pPlayer->char_name, RD_CHAR_NAME_MAX - 1);
        ++g->nMembers;
    }
    const int nClients = ClientsIn(*g);
    SendGameInfo(kGameInfoEnter, *g, nClients < 0 ? 0 : (uint32_t)nClients, CharByName(pPlayer->char_name), pPlayer->char_name);
    ServerLog("realm: %s entered game %lu", pPlayer->char_name, (unsigned long)g->nJoinId);
}

// A leave is reported for every client that leaves, entered or not, so the realm frees the
// seat of a join that failed while loading as well. The engine's last save of the character
// was handed to SaveCharacter before this, so it is queued ahead of the LEAVE.
void RD_CALL PlayerLeave(void *, const rd_player_info * pPlayer) {
    HostedGame * g = GameById(pPlayer->game_id);
    if (!g || !pPlayer->char_name) {
        return;
    }
    for (int i = 0; i < g->nMembers; ++i) {
        if (!_stricmp(g->aMembers[i], pPlayer->char_name)) {
            memmove(g->aMembers[i], g->aMembers[i + 1], (size_t)(g->nMembers - i - 1) * sizeof(g->aMembers[0]));
            --g->nMembers;
            memset(g->aMembers[g->nMembers], 0, sizeof(g->aMembers[0]));
            break;
        }
    }
    const int nClients = ClientsIn(*g);
    SendGameInfo(kGameInfoLeave, *g, nClients < 0 ? 0 : (uint32_t)nClients, CharByName(pPlayer->char_name), pPlayer->char_name);
    ServerLog("realm: %s left game %lu", pPlayer->char_name, (unsigned long)g->nJoinId);
}

void RD_CALL GameClosed(void *, const rd_game_closed * pClosed) {
    HostedGame * g = GameById(pClosed->game_id);
    if (!g) {
        return;
    }
    for (int i = 0; i < g->nMembers; ++i) {
        SendGameInfo(kGameInfoLeave, *g, 0, CharByName(g->aMembers[i]), g->aMembers[i]);
    }
    SendCloseGame(g->nJoinId);
    ServerLog("realm: game %lu (\"%s\", token %u) closed by the engine, CLOSEGAME sent", (unsigned long)g->nJoinId, g->szName,
        (unsigned)g->nGameId);
    *g = HostedGame{};
    Publish();
}

}  // namespace
}  // namespace Redivivus::Server::Realm

using namespace Redivivus::Server;
using namespace Redivivus::Server::Realm;

extern "C" int32_t RealmLink_Configure(uint16_t nListenPort, rd_realm_callbacks * pRealm) {
    const char * szRedis = getenv("D2HOST_REDIS_ADDR");
    if (!szRedis || !*szRedis || !pRealm) {
        return 0;
    }
    WSADATA tWsa;
    WSAStartup(MAKEWORD(2, 2), &tWsa);
    uint8_t aRedisIp[4];
    if (!ParseHostPort(szRedis, aRedisIp, gConfig.nRedisPort)) {
        ServerLog("realm: D2HOST_REDIS_ADDR=%s is not host:port", szRedis);
        return 0;
    }
    memcpy(&gConfig.tRedisIp, aRedisIp, 4);
    gConfig.nPublicPort = nListenPort ? nListenPort : 4000;
    if (const char * sz = getenv("D2HOST_GS_ADDR")) {
        if (!ParseHostPort(sz, gConfig.aPublicIp, gConfig.nPublicPort)) {
            ServerLog("realm: D2HOST_GS_ADDR=%s is not host:port", sz);
            return 0;
        }
    }
    if (const char * sz = getenv("D2HOST_GAME_IDS")) {
        unsigned long nFirst = 0, nLast = 0;
        if (sscanf(sz, "%lu-%lu", &nFirst, &nLast) == 2 && nFirst >= 1 && nLast >= nFirst && nLast <= 65535) {
            gConfig.nJoinIdFirst = (uint32_t)nFirst;
            gConfig.nJoinIdLast = (uint32_t)nLast;
        } else {
            ServerLog("realm: D2HOST_GAME_IDS=%s is not first-last; using %lu-%lu", sz, (unsigned long)gConfig.nJoinIdFirst,
                (unsigned long)gConfig.nJoinIdLast);
        }
    }
    if (const char * sz = getenv("D2HOST_MAX_GAMES")) {
        const long n = strtol(sz, nullptr, 10);
        gConfig.nMaxGames = (uint32_t)(n < 1 ? 1 : n > kMaxGames ? kMaxGames : n);
    }
    if (const char * sz = getenv("D2HOST_LABELS")) {
        gConfig.sLabels = sz;
        for (char & c : gConfig.sLabels) {
            if (c == ',') c = '\n';
        }
    }
    const char * szAccept = getenv("D2HOST_REALM_ACCEPT");
    gConfig.bAccept = szAccept && !strcmp(szAccept, "1");
    gConfig.dwGsid = Identity();

    pRealm->validate_join = &ValidateJoin;
    pRealm->load_character = &LoadCharacter;
    pRealm->save_character = &SaveCharacter;
    pRealm->on_player_enter = &PlayerEnter;
    pRealm->on_player_leave = &PlayerLeave;
    pRealm->on_game_close = &GameClosed;
    return 1;
}

extern "C" int32_t RealmLink_Start(rd_server * pServer) {
    gpServer = pServer;
    D2Game::GAME::Server::SERVER_SetJoinTokenMap(&MapJoinToken);
    InitializeCriticalSection(&gQueueLock);
    ghWake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    Publish();
    ghThread = CreateThread(nullptr, 0, &StoreThread, nullptr, 0, nullptr);
    gbStarted = ghThread != nullptr;
    ServerLog("realm: link to the realm store at %s, gsid 0x%lx, %s", getenv("D2HOST_REDIS_ADDR"), (unsigned long)gConfig.dwGsid,
        gbStarted ? "store thread up" : "store thread NOT started");
    return gbStarted ? 1 : 0;
}

extern "C" void RealmLink_Tick(void) {
    if (!gbStarted) {
        return;
    }
    for (;;) {
        EnterCriticalSection(&gQueueLock);
        if (gInbox.empty()) {
            LeaveCriticalSection(&gQueueLock);
            break;
        }
        Realm::InItem t = std::move(gInbox.front());
        gInbox.pop_front();
        LeaveCriticalSection(&gQueueLock);
        switch (t.eKind) {
            case InKind::Create: OnCreateGame(t); break;
            case InKind::Join: OnJoinGame(t); break;
            case InKind::SaveDone: OnSaveDone(t); break;
        }
    }
    WatchGames();
}

extern "C" void RealmLink_Stop(void) {
    if (!gbStarted) {
        return;
    }
    // The server closed its games on the way out; anything still listed is gone with the
    // host, and the next start's ADDRINFO tells the realm so.
    for (HostedGame & g : gaGames) {
        if (g.bUsed) {
            SendCloseGame(g.nJoinId);
            g = HostedGame{};
        }
    }
    InterlockedExchange(&gbFull, 1);
    InterlockedExchange(&gbPublishNow, 1);
    SetEvent(ghWake);
    // Let the thread flush the closes, the last saves and the full heartbeat.
    for (int i = 0; i < 100; ++i) {
        EnterCriticalSection(&gQueueLock);
        const bool bEmpty = gOutbox.empty();
        LeaveCriticalSection(&gQueueLock);
        if (bEmpty && !gbPublishNow) {
            break;
        }
        Sleep(50);
    }
    InterlockedExchange(&gbStop, 1);
    SetEvent(ghWake);
    WaitForSingleObject(ghThread, 5000);
    gbStarted = false;
}

#else  // !_WIN32: the link is written against Winsock and Win32 threads

extern "C" int32_t RealmLink_Configure(uint16_t, rd_realm_callbacks *) {
    return 0;
}

extern "C" int32_t RealmLink_Start(rd_server *) {
    return 0;
}

extern "C" void RealmLink_Tick(void) {}

extern "C" void RealmLink_Stop(void) {}

#endif
