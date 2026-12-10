// mp: per-player context (see mp_player.h). Compiled into every flavour; null-safe where the simulator does not exist.
#include "stdafx.h"
#include "mp_player.h"
#include "Level.h"
#include "Actor.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife.h"

static u16 s_ctx_player = MP_NO_PLAYER;
int g_mp_story_campaign = 0; // console: mp_story_campaign 0|1 (default OFF = freeplay: the story is gated, never deleted)

u16 mp_ctx_player() { return s_ctx_player; }
void mp_set_ctx_player(u16 id) { s_ctx_player = id; }

void mp_player_ids(xr_vector<u16>& out)
{
	out.clear();
	const CALifeSimulator* sim = ai().get_alife();
	if (!sim) return;
	for (auto& kv : sim->m_avatars) out.push_back((u16)kv.second.id);
}

bool mp_is_avatar(u16 id)
{
	const CALifeSimulator* sim = ai().get_alife();
	return sim && id != MP_NO_PLAYER && sim->is_avatar(id);
}

u16 mp_player_of(u16 id)
{
	if (id == MP_NO_PLAYER) return MP_NO_PLAYER;
	if (mp_is_avatar(id)) return id;
	if (!ai().get_alife()) return MP_NO_PLAYER;
	for (int depth = 0; depth < 8; ++depth) // inventory chains are shallow (item -> box/backpack -> owner)
	{
		CSE_ALifeDynamicObject* o = ai().alife().objects().object(id, true);
		if (!o || o->ID_Parent == 0xffff) return MP_NO_PLAYER;
		id = o->ID_Parent;
		if (mp_is_avatar(id)) return id;
	}
	return MP_NO_PLAYER;
}

CActor* mp_actor_of(u16 owner)
{
	if (owner == 0 || owner == MP_NO_PLAYER) return g_actor ? Actor() : nullptr;
	return smart_cast<CActor*>(Level().Objects.net_Find(owner));
}

CActor* mp_ctx_actor() { return mp_actor_of(s_ctx_player); }

bool mp_story_campaign() { return g_mp_story_campaign != 0 || strstr(Core.Params, "-mp_story") != nullptr; }
