// mp (server only): player state continuity across avatar respawn. A respawned avatar is a NEW entity (new id), but a player keeps
// info portions, tasks, statistics, news, goodwill and map-spot ownership. Everything the engine keys by entity id is re-keyed here;
// the Lua side (db.storage pstor) is moved by mp_player.on_respawn (content/scripts/mp_player.script).
#include "pch_script.h"
#include "mp_player.h"
#include "mp_persist.h"
#include "Level.h"
#include "map_manager.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_registry_container.h"
#include "alife_object_registry.h"
#include "script_engine.h"

template <class R>
static void mp_move_entry(u16 from, u16 to, const char* what)
{
	R& reg = ai().alife().registry((R*)nullptr);
	typename R::_data* src = reg.object(from, true);
	if (!src) return;
	typename R::_data moved = std::move(*src);
	src->clear(); // the old id keeps an empty entry: nothing may be deleted twice (tasks own their objects)
	typename R::_data* dst = reg.object(to, true);
	if (dst) *dst = std::move(moved);
	else reg.add(to, moved, true);
	(void)what;
}

template <class R>
static void mp_drop_entry(u16 id)
{
	R& reg = ai().alife().registry((R*)nullptr);
	typename R::_data* d = reg.object(id, true);
	if (!d) return;
	delete_data(*d);
	reg.remove(id);
}

// ids are used again: without this a new avatar could inherit infos, tasks and enemies of the one that had its id
void mp_player_drop(u16 id)
{
	mp_drop_entry<CInfoPortionRegistry>(id);
	mp_drop_entry<CGameNewsRegistry>(id);
	mp_drop_entry<CActorStatisticRegistry>(id);
	mp_drop_entry<CGameTaskRegistry>(id);
	mp_drop_entry<CRelationRegistry>(id);
	CRelationRegistry& rel = ai().alife().registry((CRelationRegistry*)nullptr);
	for (auto& kv : rel.objects()) const_cast<RELATION_DATA&>(kv.second).personal.erase(id);
	Locations& l = Level().MapManager().Locations();
	for (size_t i = l.size(); i-- > 0;) if (l[i].owner == id) { l[i].destroy(); l.erase(l.begin() + i); }
}

void mp_player_release(u16 id)
{
	CALifeSimulator* sim = const_cast<CALifeSimulator*>(ai().get_alife());
	Level().ForgetTaskManager(id);
	sim->m_parked.erase(id);
	sim->release(ai().alife().objects().object(id), true);
	mp_player_drop(id);
}

void mp_player_migrate(u16 old_id, u16 new_id)
{
	if (old_id == new_id || !ai().get_alife()) return;
	mp_move_entry<CInfoPortionRegistry>(old_id, new_id, "info");
	mp_move_entry<CGameNewsRegistry>(old_id, new_id, "news");
	mp_move_entry<CGameTaskRegistry>(old_id, new_id, "tasks");
	mp_move_entry<CActorStatisticRegistry>(old_id, new_id, "stats");
	mp_move_entry<CRelationRegistry>(old_id, new_id, "relations"); // the player's own data (community goodwill)
	// goodwill of every NPC towards the player lives in the NPC's data: personal[player id]
	CRelationRegistry& rel = ai().alife().registry((CRelationRegistry*)nullptr);
	xr_vector<u16> keys;
	for (auto& kv : rel.objects()) keys.push_back(kv.first);
	u32 moved_personal = 0;
	for (u16 k : keys)
	{
		RELATION_DATA* d = rel.object(k, true);
		if (!d) continue;
		auto it = d->personal.find(old_id);
		if (it == d->personal.end()) continue;
		d->personal[new_id] = it->second;
		d->personal.erase(old_id);
		++moved_personal;
	}
	Level().RekeyPlayer(old_id, new_id);
	mp_persist_rekey(old_id, new_id);
	Msg("[mp] player state moved %u -> %u (personal goodwill entries re-keyed: %u)", (u32)old_id, (u32)new_id, moved_personal);
	::luabind::functor<void> f;
	if (ai().script_engine().functor("mp_player.on_respawn", f)) f((int)old_id, (int)new_id);
}
