#pragma once
#include "xr_level_controller.h"
// mp (server only): validation categories (move, hit, packet, permission) with an off/kick/ban penalty each, per-client strike counters,
// and the server-authoritative inventory event path. docs/research/phase3-decisions.md (D3.3, D3.4), docs/protocol.md 13.10.
// A request that fails validation is always rejected; the setting only decides what happens to the sender after `mp_val_strikes` strikes in
// `mp_val_window` seconds: 0 = nothing (counted and logged), 1 = kick, 2 = ban.
class xrServer;
struct xrClientData;
class NET_Packet;

// GE_INV_ACTION commands a playing client may send: used by the client (CInventory::SendActionEvent) and by the worker's validator
inline bool mp_inv_action_allowed(u16 cmd)
{
	return (cmd >= kWPN_1 && cmd <= kWPN_6) || cmd == kWPN_NEXT || cmd == kWPN_FIRE || cmd == kWPN_ZOOM || cmd == kWPN_RELOAD || cmd == kWPN_FUNC ||
		cmd == kWPN_FIREMODE_NEXT || cmd == kWPN_FIREMODE_PREV;
}

enum { VC_MOVE, VC_HIT, VC_PACKET, VC_PERM, VC_N };

extern int g_mp_val_mode[VC_N];   // console mp_val_move / mp_val_hit / mp_val_packet / mp_val_perm, [mp_validation] in axr_options.ltx
extern int g_mp_val_strikes;      // strikes before the penalty (default 5)
extern int g_mp_val_window;       // seconds a strike counts (default 30)
extern int g_mp_val_ban_s;        // ban length for mode 2 (default 3600)
extern float g_mp_pickup_range;   // m, avatar to item for take / container access
extern float g_mp_trade_range;    // m, avatar to avatar for mp_trade
extern float g_mp_weight_factor;  // hard cap on carried weight = factor * MaxCarryWeight (the stock game lets the actor take anything and just slows down)

bool mp_val_gate(xrServer* S, xrClientData* CL, u16 type);              // net thread: may a remote client send this message type? counts and strikes if not
void mp_val_queue_event(xrClientData* CL, u16 type, NET_Packet& P);      // net thread: keep an M_EVENT / M_MP_TRADE of a remote client for the main thread
void mp_val_violation(xrClientData* CL, int cat, const char* why);      // any thread: one strike
void mp_val_tick(xrServer* S);                                           // main thread, before the client list is built: apply kicks and bans
void mp_val_drain(xrServer* S, xrClientData* CL);                        // main thread: validate and execute the queued events of one client
void mp_talk_msg(xrServer* S, xrClientData* CL, NET_Packet& P);              // main thread: one M_MP_TALK of a client (mp_dialog_sv.cpp)
void mp_talk_tick(xrServer* S, xrClientData* CL);                        // main thread, every pass: end a dialog that cannot go on
void mp_val_load_ini();                                                  // [mp_validation] of axr_options.ltx
