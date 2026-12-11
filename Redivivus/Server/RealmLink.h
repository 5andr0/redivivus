/*
 * d2rvs authored patch (rediv1330): realm link.
 *
 * The vr1 realm's game-server queue (d2-dedicated-server apps/d2gs-native/realm.zig and
 * store.zig at 2bc7bf2b) for this host, on the server library's realm callbacks: the server
 * publishes itself in the realm store (redis), takes CREATEGAME (0x20) and JOINGAME (0x21)
 * from its own queue, answers them on the reply keys, reports players and closed games on
 * the event list, and loads and saves characters in the realm store. Off unless
 * D2HOST_REDIS_ADDR is set. Windows only; elsewhere RealmLink_Configure answers 0.
 */
#ifndef REDIVIVUS_SERVER_REALM_LINK_H
#define REDIVIVUS_SERVER_REALM_LINK_H

#include <stdint.h>

#include "include/redivivus/server.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Reads the environment and fills the realm callbacks the link answers (joins, character
 * loads and saves, players, closed games). Returns 0 when no realm store is configured; the
 * host then keeps its other modes. nListenPort is the port the clients reach the server on,
 * unless D2HOST_GS_ADDR says otherwise. */
int32_t RealmLink_Configure(uint16_t nListenPort, rd_realm_callbacks * pRealm);

/* Starts the store thread. pServer creates the realm's games and answers its character
 * loads. Returns 0 when the thread did not start. */
int32_t RealmLink_Start(rd_server * pServer);

/* Once per server pass, from on_tick: runs queued creates and joins and reports player
 * counts and presence. */
void RealmLink_Tick(void);

/* After rd_server_run returned: reports what is still open as closed, flushes the last
 * events and saves, and stops the store thread. */
void RealmLink_Stop(void);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* REDIVIVUS_SERVER_REALM_LINK_H */
