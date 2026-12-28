// mp (server only): a player's whole character as one blob, to move it between level workers (docs/research/phase5-design.md D5-4, D5-5).
// It is made of what a snapshot holds of that player: the A-Life records of the avatar and its items (client_data included), the player's entries of the registries and
// mp_player's Lua state. Ids mean nothing on another worker: the avatar and its items get new ones there; everybody else is named by id and name together, and a
// reference to somebody who is not there is dropped, never pointed at a stranger. Main thread only.
#include "stdafx.h"
#include "mp_player.h"
#include "Level.h"
#include "map_manager.h"
#include "map_location.h"
#include "GameTask.h"
#include "ai_space.h"
#include "level_graph.h"
#include "game_graph.h"
#include "xrServer.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_graph_registry.h"
#include "alife_story_registry.h"
#include "alife_registry_container.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "xrServer_Objects_ALife_Items.h"
#include "script_engine.h"

namespace
{
const u32 MAGIC = 0x4843504d, VERSION = 1; // "MPCH"; then the crc of the rest

CALifeSimulator* sim() { return const_cast<CALifeSimulator*>(ai().get_alife()); }
CSE_ALifeDynamicObject* entity(u16 id) { return id == 0xffff ? nullptr : ai().alife().objects().object(id, true); }

template <class R> R& registry() { return ai().alife().registry((R*)nullptr); }

template <class R> void write_entry(u16 id, IWriter& w)
{
	const typename R::_data* d = registry<R>().object(id, true);
	w.w_u8(d != nullptr);
	if (d) save_data(*d, w);
}

template <class R> void read_entry(u16 id, IReader& r)
{
	if (!r.r_u8()) return;
	typename R::_data d;
	load_data(d, r);
	registry<R>().add(id, d);
}

void subtree(CSE_ALifeDynamicObject* o, xr_vector<CSE_ALifeDynamicObject*>& out)
{
	out.push_back(o);
	for (u16 c : o->children) if (CSE_ALifeDynamicObject* i = entity(c)) if (i->can_save()) subtree(i, out);
}
} // namespace

// The avatar is parked, or online right after CALifeStorageManager::prepare_objects_for_save (as in a snapshot): client_data has to be current
bool mp_player_export(u16 eid, xr_vector<u8>& blob)
{
	CSE_ALifeCreatureActor* a = smart_cast<CSE_ALifeCreatureActor*>(entity(eid));
	::luabind::functor<LPCSTR> lua;
	if (!a || !eid || !ai().script_engine().functor("mp_player.export_state", lua)) return false;
	xr_vector<CSE_ALifeDynamicObject*> own;
	subtree(a, own);

	xr_map<u16, shared_str> names; // of everybody the rest refers to
	auto ref = [&](u16 id) { if (CSE_ALifeDynamicObject* o = entity(id)) names[id] = o->name_replace(); return id; };
	CMemoryWriter w;

	u32 count = 0;
	CMemoryWriter objects;
	const_cast<CALifeObjectRegistry&>(ai().alife().objects()).save(objects, a, count);
	w.w_u32(count);
	w.w(objects.pointer(), objects.size());
	xr_string ids;
	for (CSE_ALifeDynamicObject* o : own)
	{
		string16 b;
		ids += itoa(o->ID, b, 10);
		ids += ",";
		if (CSE_ALifeItemPDA* p = smart_cast<CSE_ALifeItemPDA*>(o)) ref(p->m_original_owner);
	}

	write_entry<CInfoPortionRegistry>(eid, w);
	write_entry<CGameNewsRegistry>(eid, w);
	write_entry<CActorStatisticRegistry>(eid, w);

	CRelationRegistry& rel = registry<CRelationRegistry>();
	RELATION_DATA mine;
	if (const RELATION_DATA* d = rel.object(eid, true)) mine = *d;
	for (auto& kv : mine.personal) ref(kv.first);
	save_data(mine, w);
	PERSONAL_RELATION_MAP to_me; // what the others think of the player is in their data
	for (auto& kv : rel.objects())
	{
		auto it = kv.second.personal.find(eid);
		if (it != kv.second.personal.end()) to_me[ref(kv.first)] = it->second;
	}
	save_data(to_me, w);

	xr_vector<SLocationKey*> spots;
	for (SLocationKey& k : Level().MapManager().Locations()) if (k.owner == eid && k.location->Serializable()) spots.push_back(&k);
	std::sort(spots.begin(), spots.end(), [](SLocationKey* a, SLocationKey* b) { const int c = xr_strcmp(a->spot_type, b->spot_type); return c ? c < 0 : a->object_id < b->object_id; }); // the map manager orders them by address
	w.w_u32(u32(spots.size()));
	for (SLocationKey* k : spots)
	{
		w.w_stringZ(k->spot_type);
		w.w_u16(ref(k->object_id));
		k->location->save(w);
	}
	if (const vGameTasks* t = registry<CGameTaskRegistry>().object(eid, true)) for (const SGameTaskKey& k : *t) ref(k.game_task->m_map_object_id);
	write_entry<CGameTaskRegistry>(eid, w);

	LPCSTR state = lua((int)eid, ids.c_str());
	if (!state || !state[0]) return false;
	w.w_stringZ(state);

	CMemoryWriter head;
	head.w_u32(u32(names.size()));
	for (auto& kv : names) { head.w_u16(kv.first); head.w_stringZ(kv.second); }
	head.w(w.pointer(), w.size());

	const u32 top[3] = {MAGIC, VERSION, crc32(head.pointer(), head.size())};
	blob.resize(sizeof(top) + head.size());
	CopyMemory(blob.data(), top, sizeof(top));
	CopyMemory(blob.data() + sizeof(top), head.pointer(), head.size());
	Msg("[mp] transfer: avatar %u exported: %u items, %u spots, %u references, %u bytes", eid, count - 1, u32(spots.size()), u32(names.size()), u32(blob.size()));
	return true;
}

// The character appears at the given place, parked: offline until its player comes. 0xffff: refused, `error` says why, and nothing has changed here
u16 mp_player_import(const void* blob, u32 size, u16 graph, u32 node, const Fvector& pos, const Fvector& angle, xr_string& error)
{
	const u32* top = (const u32*)blob;
	if (size < 4 * sizeof(u32) || top[0] != MAGIC) { error = "not a character"; return 0xffff; }
	if (top[1] != VERSION) { error = "another version"; return 0xffff; }
	if (top[2] != crc32(top + 3, size - 3 * sizeof(u32))) { error = "damaged"; return 0xffff; }
	const CGameGraph& g = ai().game_graph();
	if (!g.valid_vertex_id(graph) || g.vertex(graph)->level_id() != ai().alife().graph().level().level_id() || !ai().level_graph().valid_vertex_id(node)) { error = "the place is not on this level"; return 0xffff; }
	::luabind::functor<void> lua;
	if (!ai().script_engine().functor("mp_player.import_state", lua)) { error = "no mp_player.import_state"; return 0xffff; }

	IReader r((void*)(top + 3), int(size - 3 * sizeof(u32)));
	xr_map<u16, shared_str> names;
	for (u32 n = r.r_u32(); n; --n) { const u16 id = r.r_u16(); r.r_stringZ(names[id]); }

	// all objects are read before the first one is registered: a section this server does not have refuses the whole character
	xr_vector<CSE_ALifeDynamicObject*> own;
	xr_map<u16, u16> ids; // old -> new
	for (u32 n = r.r_u32(); n && error.empty(); --n)
	{
		CSE_ALifeDynamicObject* o = CALifeObjectRegistry::get_object(r);
		if (!o) { error = "unknown section"; break; }
		if (own.empty() ? !smart_cast<CSE_ALifeCreatureActor*>(o) : ids.find(o->ID_Parent) == ids.end()) error = "an item without its owner";
		own.push_back(o);
		ids[o->ID] = 0xffff;
	}
	if (own.empty() && error.empty()) error = "empty";
	if (!error.empty())
	{
		for (CSE_ALifeDynamicObject* o : own) { CSE_Abstract* e = o; F_entity_Destroy(e); }
		return 0xffff;
	}

	for (CSE_ALifeDynamicObject* o : own) o->ID = ids[o->ID] = sim()->server().PerformIDgen(0xffff);
	const u16 eid = own.front()->ID;
	u32 lost = 0;
	auto resolve = [&](u16 id, const char* what) -> u16
	{
		if (id == 0xffff) return id;
		auto i = ids.find(id);
		if (i != ids.end()) return i->second;
		auto n = names.find(id);
		CSE_ALifeDynamicObject* o = entity(id);
		if (n != names.end() && o && !xr_strcmp(n->second.c_str(), o->name_replace())) return id;
		++lost;
		Msg("[mp] transfer: avatar %u: %s of %u [%s] dropped, not on this worker", eid, what, id, n != names.end() ? n->second.c_str() : "?");
		return 0xffff;
	};

	Level().ForgetTaskManager(eid);
	mp_player_drop(eid); // ids are used again
	sim()->m_parked.insert(eid);
	for (CSE_ALifeDynamicObject* o : own)
	{
		o->m_tGraphID = graph;
		o->m_tNodeID = node;
		o->o_Position = pos;
		if (CSE_ALifeCreatureActor* a = smart_cast<CSE_ALifeCreatureActor*>(o)) // what CALifeUpdateManager::change_level does
		{
			a->o_Angle = angle;
			a->o_torso.yaw = angle.y;
			a->o_torso.pitch = angle.x;
			a->o_torso.roll = 0.f;
			a->m_holderID = 0xffff;
			a->set_killer_id(0xffff);
		}
		else o->ID_Parent = ids[o->ID_Parent];
		if (CSE_ALifeItemPDA* p = smart_cast<CSE_ALifeItemPDA*>(o)) p->m_original_owner = resolve(p->m_original_owner, "PDA owner");
		// a unique item: this worker's copy of the level it was found on may still have it
		if (CSE_ALifeDynamicObject* twin = o->m_story_id == INVALID_STORY_ID ? nullptr : ai().alife().story_objects().object(o->m_story_id, true))
		{
			CSE_ALifeDynamicObject* root = twin;
			while (CSE_ALifeDynamicObject* up = entity(root->ID_Parent)) root = up;
			const bool keep = root->m_bOnline || smart_cast<CSE_ALifeCreatureActor*>(root);
			Msg("[mp] transfer: unique item %s (story id %u) is here already as %u: %s", *o->s_name, o->m_story_id, twin->ID, keep ? "in use, the new one is an ordinary item" : "removed");
			if (keep) o->m_story_id = INVALID_STORY_ID;
			else sim()->release(twin, true);
		}
		sim()->register_object(o, true);
	}

	read_entry<CInfoPortionRegistry>(eid, r);
	read_entry<CGameNewsRegistry>(eid, r);
	read_entry<CActorStatisticRegistry>(eid, r);

	CRelationRegistry& rel = registry<CRelationRegistry>();
	RELATION_DATA theirs, mine;
	load_data(theirs, r);
	mine.communities = theirs.communities;
	for (auto& kv : theirs.personal) { const u16 id = resolve(kv.first, "goodwill to"); if (id != 0xffff) mine.personal[id] = kv.second; }
	rel.add(eid, mine);
	PERSONAL_RELATION_MAP to_me;
	load_data(to_me, r);
	for (auto& kv : to_me)
	{
		const u16 id = resolve(kv.first, "goodwill");
		if (id == 0xffff) continue;
		RELATION_DATA none;
		rel.add(id, none, true); // keeps the entry there is
		rel.object(id)->personal[eid] = kv.second;
	}

	mp_ctx_scope ctx(eid); // a task finds its spot among those of its owner: spots first
	for (u32 n = r.r_u32(); n; --n)
	{
		SLocationKey k;
		r.r_stringZ(k.spot_type);
		k.object_id = resolve(r.r_u16(), "map spot");
		if (k.object_id == 0xffff) { r.skip_stringZ(); r.r_u32(); r.skip_stringZ(); continue; } // CMapLocation::save
		k.owner = eid;
		k.location = xr_new<CMapLocation>(*k.spot_type, k.object_id);
		k.location->load(r);
		Level().MapManager().Locations().push_back(k);
	}
	read_entry<CGameTaskRegistry>(eid, r);
	if (vGameTasks* t = registry<CGameTaskRegistry>().object(eid, true)) for (SGameTaskKey& k : *t) k.game_task->m_map_object_id = resolve(k.game_task->m_map_object_id, "task target");

	xr_string state, map;
	r.r_stringZ(state);
	for (auto& kv : ids) { string64 b; xr_sprintf(b, "%u=%u,", u32(kv.first), u32(kv.second)); map += b; }
	lua((int)eid, state.c_str(), map.c_str());
	Msg("[mp] transfer: avatar imported as %u: %u items, %u references dropped, ids %s", eid, u32(own.size()) - 1, lost, map.c_str());
	return eid;
}
