/*
 * Redivivus' own code, not recovered from any Blizzard binary.
 *
 * d2host: the dedicated server as a program. A thin host on the server library
 * (redivivus/server.h) with no realm: it logs every realm question and answers none, so no
 * join token is valid and no client gets into a game. A host that serves players (a realm
 * such as d2-dedicated-server) links the library the same way and fills in the callbacks.
 *
 * What it adds to the library is what a console program needs: the command line handed to
 * the engine as it is, Ctrl-C and the stop signals, and -exitafter <seconds>.
 *
 * Written in C on purpose: it uses nothing but the public header.
 */
#if defined(_WIN32)
#include <windows.h>
#else
#include <signal.h>
#include <string.h>
#include <sys/time.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "redivivus/server.h"
#include "../RealmLink.h"  /* d2rvs authored patch (rediv1330) */

static rd_server * gpServer = NULL;
static double gdExitAt = 0.0; /* seconds on the monotonic-enough clock below, 0: never */

static double NowSeconds(void) {
#if defined(_WIN32)
    return (double)GetTickCount() / 1000.0;
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
#endif
}

/* One timestamped line per message on stdout, flushed at once so a supervisor or a pipe
 * sees it as it happens. */
static void HostLogLine(const char * szMessage) {
    char szTime[32];
    const time_t tNow = time(NULL);
    const struct tm * pNow = localtime(&tNow);
    if (!pNow || !strftime(szTime, sizeof(szTime), "%Y-%m-%d %H:%M:%S", pNow)) {
        szTime[0] = '\0';
    }
    printf("%s d2host: %s\n", szTime, szMessage);
    fflush(stdout);
}

static void RD_CALL OnLog(void * pUser, int32_t nLevel, const char * szMessage) {
    (void)pUser;
    (void)nLevel;
    HostLogLine(szMessage);
}

/* The realm d2host does not have. validate_join refuses (the library logs the refusal);
 * the rest would only be reached after an admitted join. */
static int32_t RD_CALL NoRealmValidateJoin(void * pUser, const rd_join_request * pRequest, rd_join_grant * pGrant) {
    char szLine[128];
    (void)pUser;
    (void)pGrant;
    snprintf(szLine, sizeof(szLine), "realm: join token of %s refused, no realm issued it",
        pRequest->char_name ? pRequest->char_name : "?");
    HostLogLine(szLine);
    return 0;
}

/* ---------------------------------------------------------------------------------------
 * d2rvs authored patch (rediv1330): a one-character realm.
 *
 * Enough of a realm for one player to enter a game on this host: every join is admitted
 * under the account "rediv1330", the character comes from a .d2s file (D2HOST_CHAR), saves
 * go to D2HOST_SAVEDIR, and the host keeps one game open and writes its id, which the
 * client sends in its 0x68 logon, to D2HOST_TOKEN_FILE. The game is named rediv<n>, its
 * difficulty is D2HOST_DIFFICULTY and its expansion, hardcore and ladder flags are the
 * character's. Off unless D2HOST_CHAR is set: without it the host has no realm.
 * ------------------------------------------------------------------------------------- */
#if defined(_WIN32)
#define HOST_PATH_SEP "\\"
#define HostStrCaseCmp _stricmp
#else
#include <strings.h>
#define HOST_PATH_SEP "/"
#define HostStrCaseCmp strcasecmp
#endif

static uint8_t gaCharSave[RD_CHARACTER_SAVE_MAX];
static uint32_t gnCharSave = 0; /* 0: no character configured */
static char gszCharName[RD_CHAR_NAME_MAX];
static rd_game_id gnOpenGame = 0; /* the open game, 0 when none */
static double gdGameRetryAt = 0.0;
static unsigned gnGamesOpened = 0;

static int OneCharLoadFile(void) {
    char szLine[512];
    const char * szPath = getenv("D2HOST_CHAR");
    FILE * pFile;
    size_t nRead;
    uint32_t dwSignature = 0;
    if (!szPath || !*szPath) {
        return 0;
    }
    pFile = fopen(szPath, "rb");
    if (!pFile) {
        snprintf(szLine, sizeof(szLine), "realm: D2HOST_CHAR %s: cannot open", szPath);
        HostLogLine(szLine);
        return 0;
    }
    /* One byte more than a save may have, to tell a save that is too long. */
    nRead = fread(gaCharSave, 1, sizeof(gaCharSave), pFile);
    if (nRead == sizeof(gaCharSave) && fgetc(pFile) != EOF) {
        nRead = 0;
    }
    fclose(pFile);
    if (nRead >= 0x30) {
        memcpy(&dwSignature, gaCharSave, 4);
    }
    if (dwSignature != 0xaa55aa55u) {
        snprintf(szLine, sizeof(szLine), "realm: D2HOST_CHAR %s: not a usable .d2s (%u bytes)", szPath, (unsigned)nRead);
        HostLogLine(szLine);
        return 0;
    }
    gnCharSave = (uint32_t)nRead;
    memcpy(gszCharName, gaCharSave + 0x14, sizeof(gszCharName));
    gszCharName[sizeof(gszCharName) - 1] = '\0';
    snprintf(szLine, sizeof(szLine), "realm: character %s from %s, %u bytes, status 0x%02x, class %u", gszCharName, szPath,
        (unsigned)nRead, gaCharSave[0x24], gaCharSave[0x28]);
    HostLogLine(szLine);
    return 1;
}

static int32_t RD_CALL OneCharValidateJoin(void * pUser, const rd_join_request * pRequest, rd_join_grant * pGrant) {
    char szLine[128];
    (void)pUser;
    snprintf(szLine, sizeof(szLine), "realm: join token %u accepted", (unsigned)pRequest->game_id);
    HostLogLine(szLine);
    /* The account the save path reads back. */
    strcpy(pGrant->account_name, "rediv1330");
    return 1;
}

static void RD_CALL OneCharLoadCharacter(void * pUser, const rd_character_request * pRequest) {
    char szLine[160];
    const int bKnown = gnCharSave > 0 && pRequest->char_name && !HostStrCaseCmp(pRequest->char_name, gszCharName);
    (void)pUser;
    snprintf(szLine, sizeof(szLine), "realm: character %s requested by client %u: %s", pRequest->char_name ? pRequest->char_name : "?",
        (unsigned)pRequest->client_id, bKnown ? "serving D2HOST_CHAR" : "unknown, refusing");
    HostLogLine(szLine);
    if (bKnown) {
        rd_character_deliver(gpServer, pRequest->request_id, gaCharSave, gnCharSave);
    } else {
        rd_character_refuse(gpServer, pRequest->request_id);
    }
}

static void RD_CALL OneCharSaveCharacter(void * pUser, const rd_character_save * pSave) {
    char szLine[640];
    char szPath[512];
    const char * szDir = getenv("D2HOST_SAVEDIR");
    FILE * pFile;
    (void)pUser;
    if (!szDir || !*szDir || !pSave->char_name || !*pSave->char_name) {
        snprintf(szLine, sizeof(szLine), "realm: save of %s (account %s, %u bytes) not written%s",
            pSave->char_name ? pSave->char_name : "?", pSave->account_name ? pSave->account_name : "?", (unsigned)pSave->size,
            szDir && *szDir ? "" : " (no D2HOST_SAVEDIR)");
        HostLogLine(szLine);
        return;
    }
    snprintf(szPath, sizeof(szPath), "%s" HOST_PATH_SEP "%s.d2s", szDir, pSave->char_name);
    pFile = fopen(szPath, "wb");
    if (!pFile) {
        snprintf(szLine, sizeof(szLine), "realm: save of %s: cannot write %s", pSave->char_name, szPath);
        HostLogLine(szLine);
        return;
    }
    fwrite(pSave->data, 1, pSave->size, pFile);
    fclose(pFile);
    snprintf(szLine, sizeof(szLine), "realm: saved %s (%u bytes) to %s", pSave->char_name, (unsigned)pSave->size, szPath);
    HostLogLine(szLine);
}

static void RD_CALL OneCharGameClosed(void * pUser, const rd_game_closed * pGame) {
    (void)pUser;
    if (pGame->game_id == gnOpenGame) {
        gnOpenGame = 0;
    }
}

/* Keeps one game open: the engine destroys an empty game after its cleanup window, and the
 * host then opens a new one and writes its id. A failed create is retried every 5 s. */
static void OneCharEnsureGame(void) {
    char szLine[160];
    char szName[RD_GAME_NAME_MAX];
    rd_game_info tInfo;
    rd_game_params tParams;
    rd_game_id nGameId = 0;
    rd_result nResult;
    const uint8_t nStatus = gaCharSave[0x24];
    const char * szDifficulty = getenv("D2HOST_DIFFICULTY");
    const char * szTokenFile;
    if (gnOpenGame && rd_game_get(gpServer, gnOpenGame, &tInfo) == RD_OK) {
        return;
    }
    gnOpenGame = 0;
    if (gdGameRetryAt > 0.0 && NowSeconds() < gdGameRetryAt) {
        return;
    }
    gdGameRetryAt = NowSeconds() + 5.0;
    snprintf(szName, sizeof(szName), "rediv%u", ++gnGamesOpened);
    memset(&tParams, 0, sizeof(tParams));
    tParams.name = szName;
    tParams.difficulty = szDifficulty ? (uint32_t)atoi(szDifficulty) & 3 : 0;
    tParams.expansion = (nStatus & RD_STATUS_EXPANSION) ? 1 : 0;
    tParams.hardcore = (nStatus & RD_STATUS_HARDCORE) ? 1 : 0;
    tParams.ladder = (nStatus & RD_STATUS_LADDER) ? 1 : 0;
    nResult = rd_game_create(gpServer, &tParams, &nGameId);
    snprintf(szLine, sizeof(szLine), "realm: game %s %s, difficulty %u, token %u", szName,
        nResult == RD_OK ? "open" : rd_result_string(nResult), (unsigned)tParams.difficulty, (unsigned)nGameId);
    HostLogLine(szLine);
    if (nResult != RD_OK) {
        return;
    }
    gnOpenGame = nGameId;
    szTokenFile = getenv("D2HOST_TOKEN_FILE");
    if (szTokenFile && *szTokenFile) {
        FILE * pFile = fopen(szTokenFile, "w");
        if (pFile) {
            fprintf(pFile, "%u\n", (unsigned)nGameId);
            fclose(pFile);
        }
    }
}

static int gbRealmLink = 0; /* d2rvs authored patch (rediv1330): RealmLink.h answers the realm */

/* d2rvs authored patch (rediv1330): D2HOST_STOP_FILE=<path> stops the host like Ctrl-C when
 * that file appears (a detached or service host has no console to signal). Checked once a
 * second. */
static int StopFileFound(void) {
    static double dNextCheck = 0.0;
    const char * szStopFile = getenv("D2HOST_STOP_FILE");
    FILE * pFile;
    if (!szStopFile || !*szStopFile || NowSeconds() < dNextCheck) {
        return 0;
    }
    dNextCheck = NowSeconds() + 1.0;
    pFile = fopen(szStopFile, "rb");
    if (!pFile) {
        return 0;
    }
    fclose(pFile);
    HostLogLine("stop file found");
    return 1;
}

static int32_t RD_CALL OnTick(void * pUser) {
    (void)pUser;
    if (gdExitAt > 0.0 && NowSeconds() >= gdExitAt) {
        HostLogLine("-exitafter reached");
        return 1;
    }
    if (StopFileFound()) {
        return 1;
    }
    if (gbRealmLink) {
        RealmLink_Tick();
    } else if (gnCharSave) {
        OneCharEnsureGame();  /* d2rvs authored patch (rediv1330) */
    }
    return 0;
}

#if defined(_WIN32)
/* Ctrl-C, Ctrl-Break, closing the console, logoff and shutdown all ask the server to finish
 * its pass and leave. */
static BOOL WINAPI ConsoleCtrlHandler(DWORD dwCtrlType) {
    switch (dwCtrlType) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            rd_server_request_stop(gpServer);
            return TRUE;
        default:
            return FALSE;
    }
}

/* The raw command line minus the program name, as WinMain's lpCmdLine would be. */
static const char * RawCommandLine(void) {
    const char * szCmdLine = GetCommandLineA();
    if (*szCmdLine == '"') {
        szCmdLine = strchr(szCmdLine + 1, '"');
        return szCmdLine ? szCmdLine + 1 : "";
    }
    while (*szCmdLine && *szCmdLine != ' ' && *szCmdLine != '\t') {
        szCmdLine++;
    }
    return szCmdLine;
}
#else
/* SIGINT, SIGTERM and SIGHUP ask the same, as the console's events do on Windows. */
static void OnStopSignal(int nSignal) {
    (void)nSignal;
    rd_server_request_stop(gpServer);
}

static void SetStopSignals(int bOn) {
    static const int kSignals[] = {SIGINT, SIGTERM, SIGHUP};
    struct sigaction tAction;
    size_t i;
    memset(&tAction, 0, sizeof(tAction));
    tAction.sa_handler = bOn ? &OnStopSignal : SIG_DFL;
    sigemptyset(&tAction.sa_mask);
    for (i = 0; i < sizeof(kSignals) / sizeof(kSignals[0]); i++) {
        sigaction(kSignals[i], &tAction, NULL);
    }
}
#endif

int main(int argc, char ** argv) {
    rd_server_config tConfig;
    rd_realm_callbacks tRealm;
    rd_result nResult;
    char * szArgs;
    size_t nArgsSize = 1;
    const char * pExit;
    int i;

#if defined(_WIN32)
    const char * szRaw = RawCommandLine();
    (void)argc;
    (void)argv;
    nArgsSize += strlen(szRaw);
    szArgs = (char *)malloc(nArgsSize);
    if (!szArgs) {
        return 1;
    }
    memcpy(szArgs, szRaw, nArgsSize);
#else
    for (i = 1; i < argc; i++) {
        nArgsSize += strlen(argv[i]) + 1;
    }
    szArgs = (char *)malloc(nArgsSize);
    if (!szArgs) {
        return 1;
    }
    szArgs[0] = '\0';
    for (i = 1; i < argc; i++) {
        strcat(szArgs, " ");
        strcat(szArgs, argv[i]);
    }
#endif
    (void)i;

    {
        char szLine[1100];
        snprintf(szLine, sizeof(szLine), "Redivivus dedicated server, command line:%s -server", szArgs);
        HostLogLine(szLine);
    }

    /* -exitafter <seconds>: stop on a timer (the tests use it). */
    pExit = strstr(szArgs, "-exitafter");
    if (pExit) {
        const long nSeconds = strtol(pExit + strlen("-exitafter"), NULL, 10);
        if (nSeconds > 0) {
            gdExitAt = NowSeconds() + (double)nSeconds;
        }
    }

    rd_server_config_init(&tConfig);
    tConfig.engine_args = szArgs;
    tConfig.log = &OnLog;
    /* d2rvs authored patch (rediv1330): D2HOST_PORT=<port> listens there instead of on 4000,
     * so the host can run beside a game server that already holds 4000. */
    {
        const char * szPort = getenv("D2HOST_PORT");
        const long nPort = szPort ? strtol(szPort, NULL, 10) : 0;
        if (nPort > 0 && nPort < 65536) {
            tConfig.listen_port = (uint16_t)nPort;
        }
    }
    memset(&tRealm, 0, sizeof(tRealm));
    tRealm.validate_join = &NoRealmValidateJoin;
    tRealm.on_tick = &OnTick;
    if (RealmLink_Configure(tConfig.listen_port, &tRealm)) {  /* d2rvs authored patch (rediv1330) */
        gbRealmLink = 1;
        /* The realm's game edge greets the client with its own 0xAF00 and drops the server's,
         * so the stream after it is raw. Every client arrives from the edge's address, so the
         * per-address limit is raised (the client's open host sets 8). */
        tConfig.raw_stream = 1;
        tConfig.connections_per_ip = 64;
        /* A realm game leaves the realm's list when the engine collects it. The vr1 d2gs
         * collects a game that has had a player as soon as it is empty; the engine waits up to
         * 300 s (D2HOST_EMPTY_GAME_MS, Source/D2Game/Game/Server.cpp QSERVER_DispatchAndCleanup). */
        if (!getenv("D2HOST_EMPTY_GAME_MS")) {
#if defined(_WIN32)
            _putenv("D2HOST_EMPTY_GAME_MS=0");
#else
            setenv("D2HOST_EMPTY_GAME_MS", "0", 0);
#endif
        }
    } else if (OneCharLoadFile()) {  /* d2rvs authored patch (rediv1330) */
        tRealm.validate_join = &OneCharValidateJoin;
        tRealm.load_character = &OneCharLoadCharacter;
        tRealm.save_character = &OneCharSaveCharacter;
        tRealm.on_game_close = &OneCharGameClosed;
    }
    /* d2rvs authored patch (rediv1330): D2HOST_NOCOMPRESS=1 (or 0) sends the stream raw (or
     * compressed) in any mode; D2HOST_PER_IP=<n> sets the connections one address may hold. */
    {
        const char * szNoCompress = getenv("D2HOST_NOCOMPRESS");
        const char * szPerIp = getenv("D2HOST_PER_IP");
        if (szNoCompress && *szNoCompress) {
            tConfig.raw_stream = szNoCompress[0] == '1' ? 1 : 0;
        }
        if (szPerIp && *szPerIp) {
            tConfig.connections_per_ip = (int32_t)strtol(szPerIp, NULL, 10);
        }
    }

    nResult = rd_server_create(&tConfig, &tRealm, &gpServer);
    if (nResult != RD_OK) {
        fprintf(stderr, "d2host: %s\n", rd_result_string(nResult));
        free(szArgs);
        return 1;
    }
    if (gbRealmLink && !RealmLink_Start(gpServer)) {  /* d2rvs authored patch (rediv1330) */
        rd_server_destroy(gpServer);
        free(szArgs);
        return 1;
    }
#if defined(_WIN32)
    SetConsoleCtrlHandler(&ConsoleCtrlHandler, TRUE);
#else
    SetStopSignals(1);
#endif
    nResult = rd_server_run(gpServer);
#if defined(_WIN32)
    SetConsoleCtrlHandler(&ConsoleCtrlHandler, FALSE);
#else
    SetStopSignals(0);
#endif
    if (gbRealmLink) {
        RealmLink_Stop();  /* d2rvs authored patch (rediv1330): after the shutdown saves */
    }
    rd_server_destroy(gpServer);
    free(szArgs);
    if (nResult != RD_OK) {
        char szLine[128];
        snprintf(szLine, sizeof(szLine), "stopped: %s", rd_result_string(nResult));
        HostLogLine(szLine);
        return 1;
    }
    HostLogLine("stopped");
    return 0;
}
