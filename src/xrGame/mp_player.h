#pragma once
// mp: per-player context for engine managers and the Lua player API (docs/research/phase3-decisions.md).
// Main thread only. "Player" = a remote avatar (CALifeSimulator::m_avatars). The ghost actor (id 0, Actor()) is the legacy
// default owner: every function falls back to it when no avatar is involved, so one-player behaviour is unchanged.
// Shared by all flavours; a mirror has no simulator, so there are never avatars there.
class CActor;

#define MP_NO_PLAYER u16(0xffff)

u16 mp_ctx_player();            // current script context player (entity id) or MP_NO_PLAYER
void mp_set_ctx_player(u16 id); // set from Lua (mp_player.with) or scoped by the engine
void mp_player_ids(xr_vector<u16>& out); // entity ids of all avatars, ordered by client id
bool mp_is_avatar(u16 id);
u16 mp_player_of(u16 id);       // avatar that owns entity `id` (itself, or the root of its parent chain), else MP_NO_PLAYER
CActor* mp_actor_of(u16 owner); // online CActor of an owner id; the ghost (Actor()) for 0 / MP_NO_PLAYER; null if not online
CActor* mp_ctx_actor();         // mp_actor_of(mp_ctx_player())
void mp_player_drop(u16 id); // server only (mp_player_sv.cpp): forget what the registries hold of an avatar that is gone for good
void mp_player_release(u16 id); // server only (mp_player_sv.cpp): an offline avatar leaves this world with its items and all state
void mp_player_migrate(u16 old_id, u16 new_id); // server only (mp_player_sv.cpp): re-key engine state of a respawned avatar
// a character as a blob, between level workers (mp_transfer_sv.cpp, server only)
bool mp_player_export(u16 id, xr_vector<u8>& blob);
u16 mp_player_import(const void* blob, u32 size, u16 graph, u32 node, const Fvector& pos, const Fvector& angle, xr_string& error); // 0xffff: refused
bool mp_story_campaign();
class CObject;
CActor* mp_actor_near(const CObject* o); // online avatar actor nearest to `o` (monster abilities, box callbacks); the ghost when no avatar is online

// phase 3.3/3.4 hooks, set by mp_inventory_sv.cpp (server flavour only); null on a mirror. Lua: level.mp_inv_event / level.mp_trade / level.mp_val_*.
// mp_inv_event: runs one client inventory event through the same validation as a remote client's M_EVENT; returns "ok" or the reject reason.
extern const char* (*g_mp_inv_event_hook)(u16 avatar, const char* ev, u16 dest, u16 item, u16 extra, const char* sarg); // ev: take drop sell buy slot belt ruck eat activate_slot upgrade hit money destroy
// mp_trade: atomic swap of items (and money A->B) between two avatars: validated as a whole first, then performed. "ok" or the reason.
extern const char* (*g_mp_trade_hook)(u16 a, u16 b, const char* items_a, const char* items_b, int money_a_to_b);
// trade of an avatar with a living npc / trader at the stock prices; "ok" or the reason (lists are comma separated ids)
extern const char* (*g_mp_npc_trade_hook)(u16 avatar, u16 npc, const char* sell, const char* buy);
// a dialog of a player runs on the worker (mp_dialog_sv.cpp): a line the npc says, or with a caption an iconed message, goes to the player's client. Null: stock window
extern void (*g_mp_talk_line_hook)(const char* caption, const char* text, const char* texture, const char* templ);
// a script starts a talk (npc:run_talk_dialog): on the client of that player
extern void (*g_mp_run_talk_hook)(u16 avatar, u16 npc);
// a dialog script opens the trade screen: it opens on the client of that player. True: `avatar` is a remote player
extern bool (*g_mp_open_trade_hook)(u16 avatar, u16 npc);
extern int (*g_mp_val_count_hook)(int category, int what); // validation counters (category 0..3 = move,hit,packet,perm; what 0 violations, 1 kicks, 2 bans)       // story campaign switch (default OFF): cvar mp_story_campaign / -mp_story

struct mp_ctx_scope             // RAII: run engine code on behalf of a player
{
	u16 prev;
	explicit mp_ctx_scope(u16 id) : prev(mp_ctx_player()) { if (id != 0) mp_set_ctx_player(id); }
	~mp_ctx_scope() { mp_set_ctx_player(prev); }
};
