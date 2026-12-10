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
void mp_player_migrate(u16 old_id, u16 new_id); // server only (mp_player_sv.cpp): re-key engine state of a respawned avatar
bool mp_story_campaign();       // story campaign switch (default OFF): cvar mp_story_campaign / -mp_story

struct mp_ctx_scope             // RAII: run engine code on behalf of a player
{
	u16 prev;
	explicit mp_ctx_scope(u16 id) : prev(mp_ctx_player()) { if (id != 0) mp_set_ctx_player(id); }
	~mp_ctx_scope() { mp_set_ctx_player(prev); }
};
