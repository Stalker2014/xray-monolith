// mp: reduced replicator for the /mpworker role (Phase 2 vertical slice).
// Each remote client owns an avatar (CSE_ALifeCreatureActor, see mp_avatar_* in console_commands.cpp); its position is the
// client's interest centre. Sends Spawn + UPDATE for every living CSE_ALifeHumanStalker within g_mp_rep_radius of it,
// GE_DESTROY when it leaves (hysteresis), dies or is removed. Uses the engine's own record formats.
// ponytail: O(entities) scan per client per tick and stalkers only; the grid/known-bitset/type table of
// docs/research/phase2-replication-design.md section 1.2 step 4 replaces this when more classes are needed.
#include "stdafx.h"
#include "../xrCore/mp_systime.h"
#include "xrServer.h"
#include "mp_player.h"
#include "xrMessages.h"
#include "xrServer_Objects_ALife_All.h"
#include "level.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_graph_registry.h"
#include "alife_object_registry.h"
#include "Actor.h"
#include "ActorCondition.h"
#include "entity_alive.h"
#include "Hit.h"
#include "ai/stalker/ai_stalker.h"
#include "inventory.h"
#include "InventoryBox.h"
#include "eatable_item.h"
#include "WeaponAmmo.h"
#include "WeaponMagazined.h"
#include "Missile.h"
#include "CustomOutfit.h"
#include "torch.h"
#include "mp_validation.h"
#include "ai/monsters/basemonster/base_monster.h"
#include "ai/monsters/control_animation_base.h"
#include "stalker_movement_manager_smart_cover.h"
#include "stalker_animation_manager.h"
#include "../xrCDB/xr_area.h"
#include "../xrEngine/GameMtlLib.h"
#include "mp_persist.h"

float g_mp_rep_radius = 200.f;
int g_mp_rep_hz = 20; // NPC samples are ~100 ms apart: sampling at 20 Hz halves the age of the newest one on the mirror
int g_mp_spawn_per_tick = 24; // spawns sent to one client per replication tick: a join (hundreds of NPCs at once) cost the worker 100+ ms in one tick
float g_mp_max_speed = 10.f; // m/s, server-side clamp on avatar movement (xz)
float g_mp_teleport_limit = 50.f; // m, a request further than this from the avatar is rejected outright

int g_mp_spawn_budget = 64; // total spawns sent per replication pass over all clients (a respawn wave made every client spawn at once: 20-30 ms)
static int s_spawn_left; static u32 s_rep_spawns, s_rep_destroys;
int g_mp_respawn_per_tick = 1; // max avatar respawns (actor creation) per tick, console mp_respawn_per_tick
float g_mp_respawn_s = 5.f; // dead avatar waits this long, then respawns at the spawn point
float g_mp_fire_origin_slack = 4.f; // m, a shot origin further than this from the authoritative avatar position is rejected
float g_mp_fire_range_cap = 500.f;
int g_mp_fire_legacy = 0; // 1: accept M_MP_FIRE (bot tests); 0: players shoot with their weapons only (13.13)
int g_mp_fire_log = 0; // 1: log every shot that does not hit an avatar or NPC (what stopped it) // m, upper bound whatever the weapon table says
static xr_set<u16> s_mp_dead_avatars; // entity ids of avatars that are dead (replicated to the others as GE_DIE)
static struct mp_combat_stats_t { u32 fired, rate, bad, hit_npc, hit_av, hit_by_npc, hit_world, miss, kills_npc, kills_av, respawns, t; } s_cs;

bool mp_avatar_add(u32 pid, Fvector v, Fvector* out, u32 node_hint = u32(-1));
bool mp_avatar_move(u32 pid, Fvector v, Fvector* out, bool keep_y = false);
void mp_avatar_remove(u32 pid);
void mp_avatar_input(u16 eid, float model_yaw, float torso_yaw, float pitch, u16 mstate);
static int s_mp_corrections;

void xrServer::mp_AcceptRemote(IClient* CL)
{
	xrClientData* X = static_cast<xrClientData*>(CL);
	if (X->mp_remote) return; // already accepted (early connection-data request, see OnCL_Connected)
	X->mp_remote = TRUE;
	X->mp_active = FALSE;
	X->mp_known.clear();
	X->mp_dead.clear();
	X->mp_held.clear();
	Msg("[mp] remote client 0x%08x connected (%s)", CL->ID.value(), CL->m_cAddress.to_string().c_str());
	char empty[1] = "";
	SendConnectResult(CL, 1, 0, empty);
}

static void mp_send_destroy(xrServer* S, xrClientData* CL, u16 id)
{
	NET_Packet P;
	P.w_begin(M_EVENT);
	P.w_u32(Level().timeServer());
	P.w_u16(GE_DESTROY);
	P.w_u16(id);
	S->SendTo(CL->ID, P, net_flags(TRUE, TRUE));
}

static xr_vector<u16> s_mp_gone; // removed from the client in this pass: it needs a frame to destroy them before the same id spawns again

// Remove an entity from a client. What it holds goes first. A held item leaves its owner in the same event (stock GE_DESTROY_REJECT):
// the client refuses a bare GE_DESTROY while the item has a parent, and then the next spawn of that id fails.
static void mp_forget(xrServer* S, xrClientData* CL, u16 id)
{
	xr_vector<u16> kids;
	for (auto& h : CL->mp_held) if (h.second.parent == id) kids.push_back(h.first);
	for (u16 k : kids) mp_forget(S, CL, k);
	auto h = CL->mp_held.find(id);
	if (h == CL->mp_held.end()) mp_send_destroy(S, CL, id);
	else
	{
		NET_Packet P;
		P.w_begin(M_EVENT);
		P.w_u32(Level().timeServer());
		P.w_u16(GE_DESTROY_REJECT);
		P.w_u16(h->second.parent);
		P.w_u16(id);
		P.w_u8(1); // just before destroy
		S->SendTo(CL->ID, P, net_flags(TRUE, TRUE));
		CL->mp_held.erase(h);
	}
	CL->mp_known.erase(id);
	CL->mp_dead.erase(id);
	s_mp_gone.push_back(id);
	++s_rep_destroys;
}

// Spawn records do not say where an item is, the client puts it where a picked up one goes
static void mp_send_slot(xrServer* S, xrClientData* CL, u16 owner, u16 id, u16 slot)
{
	NET_Packet P;
	P.w_begin(M_EVENT);
	P.w_u32(Level().timeServer());
	P.w_u16(GEG_PLAYER_ITEM2SLOT);
	P.w_u16(owner);
	P.w_u16(id);
	P.w_u16(slot);
	P.w_u8(1); // do not activate
	S->SendTo(CL->ID, P, net_flags(TRUE, TRUE));
}

// Where an item of the client's own inventory is, its uses left and condition (protocol 13.18): once after its spawn, then when it changes. An item the
// client has just moved or used itself is left alone for a moment, then answered in any case: a refused move ends there.
static const u32 MP_ITEM_SETTLE_MS = 700;
static void mp_sync_item(xrServer* S, xrClientData* CL, u16 id, xrClientData::mp_held_t& h)
{
	if (h.asked && Device.dwTimeGlobal - h.asked < MP_ITEM_SETTLE_MS) return;
	CInventoryItem* ii = smart_cast<CInventoryItem*>(Level().Objects.net_Find(id));
	if (!ii) return;
	CEatableItem* eat = smart_cast<CEatableItem*>(ii);
	const u8 place = u8(ii->CurrPlace()), uses = eat ? eat->GetRemainingUses() : 0xff;
	const u16 slot = place == eItemPlaceSlot ? ii->CurrSlot() : 0xffff;
	const float cond = ii->GetCondition();
	if (h.place == place && h.slot == slot && h.uses == uses && _abs(h.cond - cond) < 0.005f && !h.asked) return;
	h.place = place; h.slot = slot; h.uses = uses; h.cond = cond; h.asked = 0;
	NET_Packet P;
	P.w_begin(M_EVENT);
	P.w_u32(Level().timeServer());
	P.w_u16(GE_MP_ITEM);
	P.w_u16(CL->mp_own_sent);
	P.w_u16(id);
	P.w_u8(place);
	P.w_u16(slot);
	P.w_u8(uses);
	P.w_float(cond);
	S->SendTo(CL->ID, P, net_flags(TRUE, TRUE));
}

// Replicated classes. The interest radius per class comes from g_mp_rep_radius (NPCs) / g_mp_avatar_radius / g_mp_item_radius.
enum { MPC_NONE, MPC_AVATAR, MPC_NPC, MPC_ITEM, MPC_CHILD, MPC_OWN, MPC_OPEN, MPC_BOX }; // MPC_OPEN: what is in the box or corpse the player has open, MPC_BOX: a box (13.18); MPC_OWN: an item in the client's own avatar (13.13); MPC_CHILD: what a replicated stalker (13.7) or another player's avatar (13.17) visibly carries, spawned with ID_Parent
float g_mp_avatar_radius = 300.f;
float g_mp_item_radius = 60.f;
int g_mp_item_every = 5; // items and corpses carry little state: send their UPDATE every Nth replication tick

static int mp_classify_base(CSE_Abstract* E)
{
	if (!E->owner || !E->net_Ready || E->s_flags.is(M_SPAWN_OBJECT_PHANTOM)) return MPC_NONE;
	if (CSE_ALifeCreatureAbstract* c = E->cast_creature_abstract())
	{
		if (smart_cast<CSE_ALifeCreatureActor*>(E))
			return E->s_flags.is(M_SPAWN_OBJECT_ASPLAYER) ? MPC_NONE : MPC_AVATAR; // ASPLAYER = the worker's ghost actor
		if (E->ID_Parent != 0xffff) return MPC_NONE;
		return (E->cast_human_abstract() || E->cast_monster_abstract()) ? MPC_NPC : MPC_NONE;
	}
	if (E->cast_inventory_item() && E->ID_Parent == 0xffff && smart_cast<CSE_ALifeItem*>(E)) return MPC_ITEM;
	if (E->ID_Parent == 0xffff && (smart_cast<CSE_ALifeInventoryBox*>(E) || smart_cast<CSE_ALifeTrader*>(E))) return MPC_BOX; // traders (Sidorovich) sit still too
	return MPC_NONE;
}

static xrServer* s_mp_srv = nullptr; // set by mp_ReplicateTo: classification helpers need ID_to_entity
static CSE_Abstract* server_ID_to_entity(u16 id) { return s_mp_srv->ID_to_entity(id); }

static xr_vector<std::pair<CSE_Abstract*, int>> s_mp_cands; // see below

struct mp_shown_t { u16 slot; bool upd; }; // slot on the worker (0xffff: a stalker's, not sent); upd: send its UPDATE records
static xr_map<u16, mp_shown_t> s_mp_shown; // the items others see on their owner, built with s_mp_cands

static void mp_show(CSE_Abstract* parent, PIItem it, u16 slot, bool upd)
{
	CSE_Abstract* c = it ? server_ID_to_entity(it->object().ID()) : nullptr;
	if (!c || c->ID_Parent != parent->ID || !c->owner || !c->net_Ready) return;
	s_mp_shown[c->ID] = mp_shown_t{slot, upd};
	s_mp_cands.push_back(std::make_pair(c, (int)MPC_CHILD));
}

// Stalker: the item in hand. Avatar: everything in its slots that the stock body shows. All weapons, not only the one in hand: the next one must
// exist on the client before the event that draws it.
static void mp_show_items(CSE_Abstract* parent)
{
	CObject* o = Level().Objects.net_Find(parent->ID);
	if (CAI_Stalker* s = smart_cast<CAI_Stalker*>(o))
	{
		if (s->g_Alive()) mp_show(parent, s->inventory().ActiveItem(), 0xffff, false);
	}
	else if (CActor* a = smart_cast<CActor*>(o))
	{
		CInventory& inv = a->inventory();
		for (u16 i = inv.FirstSlot(); i <= inv.LastSlot(); ++i)
			if (PIItem it = inv.ItemFromSlot(i))
			{
				CObject* io = &it->object();
				const bool weapon = !!smart_cast<CWeapon*>(io);
				if (weapon || smart_cast<CMissile*>(io) || smart_cast<CCustomOutfit*>(io) || smart_cast<CTorch*>(io))
					mp_show(parent, it, i, weapon && it == inv.ActiveItem()); // aim, fire mode, addons, ammo
			}
	}
}

// A living npc the player trades with: what the trade screen offers, its backpack
static bool mp_for_sale(u16 owner, u16 item)
{
	CEntityAlive* o = smart_cast<CEntityAlive*>(Level().Objects.net_Find(owner));
	if (!o || !o->g_Alive()) return true; // a box or a corpse: everything
	CInventoryItem* ii = smart_cast<CInventoryItem*>(Level().Objects.net_Find(item));
	return ii && ii->CurrPlace() == eItemPlaceRuck;
}

static int mp_classify(xrClientData* CL, CSE_Abstract* E)
{
	if (E->ID == CL->mp_avatar_eid) return MPC_NONE; // a client never gets its own avatar back
	if (E->ID_Parent == CL->mp_avatar_eid) // our own inventory, once we have our actor
		return CL->mp_own_sent == CL->mp_avatar_eid && E->owner && E->net_Ready && E->cast_inventory_item() ? MPC_OWN : MPC_NONE;
	if (E->ID_Parent != 0xffff && E->ID_Parent == CL->mp_open && !s_mp_shown.count(E->ID))
		return CL->mp_known.count(CL->mp_open) && E->owner && E->net_Ready && E->cast_inventory_item() && mp_for_sale(CL->mp_open, E->ID) ? MPC_OPEN : MPC_NONE;
	if (E->ID_Parent != 0xffff) // a held item: only while it shows and the client knows its owner
		return s_mp_shown.count(E->ID) && CL->mp_known.count(E->ID_Parent) ? MPC_CHILD : MPC_NONE;
	return mp_classify_base(E);
}

// Replicable entities, classified once per replication pass and shared by every client (the RTTI casts over all
// entities per client were the worker's tick cost with 20 clients). ponytail: still a linear pass per tick; the grid replaces it.

static float mp_class_radius(int c)
{
	if (c == MPC_CHILD || c == MPC_OWN || c == MPC_OPEN) return 1e9f; // follows its parent
	return c == MPC_AVATAR ? g_mp_avatar_radius : c == MPC_ITEM || c == MPC_BOX ? g_mp_item_radius : g_mp_rep_radius;
}

static bool mp_is_dead(CSE_Abstract* E)
{
	CSE_ALifeCreatureAbstract* c = E->cast_creature_abstract();
	if (c && smart_cast<CSE_ALifeCreatureActor*>(E)) return s_mp_dead_avatars.find(E->ID) != s_mp_dead_avatars.end(); // avatar: server-side state
	return c && !c->g_Alive();
}

// The server entity only holds the last exported sample (NPCs export at their shedule rate, up to 250 ms stale): publish the
// live object position instead, so mirrors interpolate fresh data.
static void mp_refresh(CSE_Abstract* E)
{
	if (CSE_ALifeItemAmmo* am = smart_cast<CSE_ALifeItemAmmo*>(E))
		if (CWeaponAmmo* o = smart_cast<CWeaponAmmo*>(Level().Objects.net_Find(E->ID))) am->a_elapsed = o->m_boxCurr;
	if (CSE_ALifeCreatureAbstract* cr = E->cast_creature_abstract())
	{
		if (smart_cast<CSE_ALifeCreatureActor*>(E)) return; // avatars: the entity is authoritative
		CObject* o = Level().Objects.net_Find(E->ID);
		if (!o) return;
		E->o_Position = o->Position();
		cr->timestamp = 0;
		// NPC positions only change when the object's shedule update runs (100..250 ms), not at the replication tick: sampling Position() at the
		// tick aliased against that cadence (10 Hz tick vs ~100 ms updates: a fast, fast, slow speed pattern on the mirror). Replicate the object's own
		// (time, position) sample instead, and its age in 'timestamp' (unused by the mirror otherwise) so the mirror stamps it with its true time.
		if (CCustomMonster* cm = smart_cast<CCustomMonster*>(o))
			if (!cm->NET.empty())
			{
				const CCustomMonster::net_update& n = cm->NET.back();
				const u32 now = Level().timeServer();
				if (n.dwTimeStamp <= now && now - n.dwTimeStamp < 1000)
				{
					E->o_Position = n.p_pos;
					cr->timestamp = now - n.dwTimeStamp;
				}
			}
	}
}

// mp: animation-driving inputs of the worker's live AI object, appended to the entity record (read at the end of
// CAI_Stalker/CBaseMonster::net_Import). The mirror runs the engine's own animation code from them.
static void mp_write_anim_inputs(NET_Packet& P, CSE_Abstract* E)
{
	if (smart_cast<CSE_ALifeHumanStalker*>(E))
	{
		CAI_Stalker* s = smart_cast<CAI_Stalker*>(Level().Objects.net_Find(E->ID));
		P.w_u8(s ? (u8)s->movement().body_state() : 0);
		P.w_u8(s ? (u8)s->movement().mental_state() : 0);
		P.w_u8(s ? (u8)s->movement().movement_type() : 0);
		P.w_float(s ? s->movement().head_orientation().current.yaw : 0.f); // sight/head direction: danger-mode legs/strafe pick the direction against it
		{ // script (campfire, guard, ...) and global (critical wound, panic) animation the worker plays, protocol 13.9
			MotionID sm, gm; bool hand = false;
			if (s) s->animation().mp_get_anim(sm, hand, gm);
			P.w_u8(u8((sm ? 1 : 0) | (gm ? 2 : 0) | (hand ? 4 : 0)));
			P.w_u16(sm.idx); P.w_u16(sm.slot); P.w_u16(gm.idx); P.w_u16(gm.slot);
		}
	}
	else if (smart_cast<CSE_ALifeMonsterBase*>(E) || smart_cast<CSE_ALifeMonsterZombie*>(E))
	{
		CBaseMonster* m = smart_cast<CBaseMonster*>(Level().Objects.net_Find(E->ID));
		P.w_u8(m ? (u8)m->anim().m_tAction : 0);
		P.w_u8(m ? m->mp_attack_seq : 0);
		P.w_u8(m ? (u8)m->anim().GetCurAnim() : 0xff); // the clip the worker plays (turn-in-place, specials), 0xff = none
		P.w_u8(m ? m->anim().cur_anim_info().index : 0);
		{ // clip speed scale the worker applies (physical speed vs authored linear velocity); 0 = natural. Without it the replica slides
			const float sp = m ? m->anim().cur_anim_info().speed._get_target() : -1.f;
			P.w_u8(sp < 0.f ? 0 : (u8)_min(255, _max(1, iFloor(sp * 50.f + 0.5f))));
		}
	}
}

static void mp_send_die(xrServer* S, xrClientData* CL, u16 id)
{
	NET_Packet P;
	P.w_begin(M_EVENT);
	P.w_u32(Level().timeServer());
	P.w_u16(GE_DIE);
	P.w_u16(id); // destination
	P.w_u16(id); // killer = itself (CEntity::OnEvent GE_DIE: u16 who, u32 cl)
	P.w_u32(0);
	S->SendTo(CL->ID, P, net_flags(TRUE, TRUE));
}

void xrServer::mp_ReplicateTo(xrClientData* CL)
{
	if (!CL->mp_has_avatar) return;
	s_mp_srv = this;
	static u32 s_cands_frame = u32(-1); // candidates are built by the first client due in a frame
	if (s_cands_frame != Device.dwFrame)
	{
		s_cands_frame = Device.dwFrame;
		s_mp_cands.clear();
		s_mp_shown.clear();
		for (auto& kv : entities)
			if (const int cls = mp_classify_base(kv.second)) s_mp_cands.push_back(std::make_pair(kv.second, cls));
		const size_t n = s_mp_cands.size();
		for (size_t i = 0; i < n; ++i) // held items after all their possible owners (the parent is spawned first)
			if (s_mp_cands[i].second == MPC_NPC || s_mp_cands[i].second == MPC_AVATAR) mp_show_items(s_mp_cands[i].first);
	}
	const Fvector c = CL->mp_pos;
	s_mp_gone.clear();
	// a playing client gets its own avatar as a LOCAL | ASPLAYER object: the stock actor (camera, input, physics) runs on it there.
	// The entity changes on respawn: destroy the old one, spawn the new one.
	if (CL->mp_play && CL->mp_own_sent != CL->mp_avatar_eid && !CL->mp_dead_av)
		if (CSE_Abstract* E = ID_to_entity(CL->mp_avatar_eid))
		{
			if (CL->mp_own_sent != 0xffff) mp_forget(this, CL, CL->mp_own_sent);
			const Flags16 save = E->s_flags;
			E->s_flags.set(M_SPAWN_OBJECT_ASPLAYER, TRUE);
			E->s_flags.set(M_SPAWN_UPDATE, FALSE);
			NET_Packet P;
			E->Spawn_Write(P, TRUE);
			E->s_flags = save;
			SendTo(CL->ID, P, net_flags(TRUE, TRUE));
			CL->mp_own_sent = CL->mp_avatar_eid;
			Msg("[mp] rep -> 0x%08x own actor id=%u bytes=%u", CL->ID.value(), E->ID, P.B.count);
		}
	const bool slow_tick = ((CL->mp_tick++ + CL->ID.value()) % u32(_max(1, g_mp_item_every))) == 0; // staggered per client: not every client pays the item pass in the same tick

	if (CL->mp_open != 0xffff) // closed by walking away, or gone
	{
		CObject* o = Level().Objects.net_Find(CL->mp_open);
		if (!o || CL->mp_dead_av || o->Position().distance_to(c) > g_mp_pickup_range + 2.f) CL->mp_open = 0xffff;
	}

	// 1. destroy: gone from the world, no longer replicable (e.g. an item picked up) or out of range (with hysteresis).
	// A creature that died stays known as a corpse (it got GE_DIE below) until it is removed or leaves range.
	static xr_vector<u16> drop;
	drop.clear();
	for (auto& kv : CL->mp_known)
	{
		CSE_Abstract* E = ID_to_entity(kv.first);
		const int cls = E ? mp_classify(CL, E) : MPC_NONE;
		auto h = CL->mp_held.find(kv.first);
		const bool moved = E && E->ID_Parent != (h == CL->mp_held.end() ? 0xffff : h->second.parent); // changed hands (dropped, picked up): destroy, then spawn it again
		if (E && E == kv.second && cls != MPC_NONE && !moved && (cls == MPC_CHILD || cls == MPC_OWN || cls == MPC_OPEN || E->o_Position.distance_to(c) <= mp_class_radius(cls) + 20.f)) continue;
		Msg("[mp] rep -> 0x%08x destroy id=%u%s", CL->ID.value(), kv.first,
		    !E || E != kv.second ? " (removed)" : (moved ? " (changed hands)" : cls == MPC_NONE ? " (not replicable)" : " (out of range)"));
		drop.push_back(kv.first);
	}
	for (u16 id : drop) if (CL->mp_known.count(id)) mp_forget(this, CL, id); // not known any more: it went with its owner

	// 2. spawn new entities in range. Living creatures only: a corpse is only replicated to clients that watched it die.
	int spawned = 0;
	static xr_vector<std::pair<CSE_Abstract*, int>> own; // this client's inventory: spawned before anything else
	own.clear();
	if (CL->mp_own_sent == CL->mp_avatar_eid)
		if (CSE_Abstract* A = ID_to_entity(CL->mp_avatar_eid))
			for (u16 id : A->children)
				if (CSE_Abstract* E = ID_to_entity(id))
					if (mp_classify(CL, E) == MPC_OWN) own.push_back(std::make_pair(E, (int)MPC_OWN));
	if (CSE_Abstract* O = CL->mp_open != 0xffff ? ID_to_entity(CL->mp_open) : nullptr)
		for (u16 id : O->children)
			if (CSE_Abstract* E = ID_to_entity(id))
				if (mp_classify(CL, E) == MPC_OPEN) own.push_back(std::make_pair(E, (int)MPC_OPEN));
	for (int list = 0; list < 2; ++list)
	for (const auto& cd : list ? s_mp_cands : own)
	{
		CSE_Abstract* E = cd.first;
		const int cls = cd.second;
		if (E->ID == CL->mp_avatar_eid || CL->mp_known.find(E->ID) != CL->mp_known.end()) continue;
		if (std::find(s_mp_gone.begin(), s_mp_gone.end(), E->ID) != s_mp_gone.end()) continue; // next tick
		if (cls == MPC_CHILD)
		{
			if (CL->mp_known.find(E->ID_Parent) == CL->mp_known.end()) continue; // parent not (yet) on the client
		}
		else if (cls == MPC_OWN || cls == MPC_OPEN) {}
		else if (cls != MPC_ITEM && mp_is_dead(E)) continue;
		else if (E->o_Position.distance_to(c) > mp_class_radius(cls)) continue;
		if (spawned++ >= g_mp_spawn_per_tick || s_spawn_left <= 0) break; // the rest follows next tick (it is not in mp_known yet)
		--s_spawn_left; ++s_rep_spawns;

		mp_refresh(E);
		Flags16 save = E->s_flags;
		E->s_flags.set(M_SPAWN_UPDATE, TRUE);
		NET_Packet P;
		E->Spawn_Write(P, FALSE); // FALSE: strips LOCAL/ASPLAYER, so the client creates a Remote() object
		E->UPDATE_Write(P);
		mp_write_anim_inputs(P, E);
		E->s_flags = save;
		SendTo(CL->ID, P, net_flags(TRUE, TRUE));
		CL->mp_known[E->ID] = E;
		if (cls == MPC_CHILD || cls == MPC_OWN || cls == MPC_OPEN)
		{
			xrClientData::mp_held_t h;
			h.parent = E->ID_Parent;
			h.slot = 0xffff; // a CHILD's slot is sent below
			CL->mp_held[E->ID] = h;
			if (cls != MPC_CHILD) mp_sync_item(this, CL, E->ID, CL->mp_held[E->ID]);
		}
		Msg("[mp] rep -> 0x%08x spawn id=%u %s class=%d pos=(%.1f,%.1f,%.1f) bytes=%u", CL->ID.value(), E->ID,
		    E->name_replace(), cls, E->o_Position.x, E->o_Position.y, E->o_Position.z, P.B.count);
	}

	// 3. death events, then updates (unreliable, state-complete records)
	// ponytail: verification log, every 1.5 s per client; compare with '[mp] cl stalker' in the client log
	const bool log_now = Device.dwTimeGlobal - CL->mp_log_t >= 1500;
	if (log_now) CL->mp_log_t = Device.dwTimeGlobal;
	NET_Packet P;
	P.w_begin(M_UPDATE_OBJECTS);
	for (auto& kv : CL->mp_known)
	{
		CSE_Abstract* E = kv.second;
		const int cls = mp_classify(CL, E);
		if (cls == MPC_CHILD)
		{
			const mp_shown_t& s = s_mp_shown[E->ID];
			xrClientData::mp_held_t& h = CL->mp_held[E->ID];
			if (h.slot != s.slot) mp_send_slot(this, CL, h.parent, E->ID, h.slot = s.slot);
			if (!s.upd) continue; // follows its owner's hand bone, nothing to update
		}
		if (cls == MPC_BOX) continue; // never changes
		if ((cls == MPC_OWN || cls == MPC_OPEN) && slow_tick) mp_sync_item(this, CL, E->ID, CL->mp_held[E->ID]);
		if (cls == MPC_OPEN || (cls == MPC_OWN && !smart_cast<CSE_ALifeItemAmmo*>(E))) continue; // only box counts: CWeapon::net_Import would fight the state events
		if (cls != MPC_ITEM && cls != MPC_OWN && mp_is_dead(E) && CL->mp_dead.insert(E->ID).second)
		{
			mp_send_die(this, CL, E->ID);
			Msg("[mp] rep -> 0x%08x die id=%u %s", CL->ID.value(), E->ID, E->name_replace());
		}
		if (cls == MPC_AVATAR && mp_is_dead(E)) continue; // the client's own ragdoll from here on
		if (cls == MPC_ITEM && !slow_tick) continue;
		if (log_now && (cls == MPC_AVATAR || cls == MPC_NPC))
			Msg("[mp] sv 0x%08x %s id=%u %s pos=(%.2f,%.2f,%.2f)", CL->ID.value(), cls == MPC_AVATAR ? "avatar-ent" : "stalker", E->ID,
			    E->name_replace(), E->o_Position.x, E->o_Position.y, E->o_Position.z);
		mp_refresh(E);
		u32 pos;
		P.w_u16(E->ID);
		P.w_chunk_open8(pos);
		E->UPDATE_Write(P);
		mp_write_anim_inputs(P, E);
		u32 size = u32(P.w_tell() - pos) - sizeof(u8);
		P.w_chunk_close8(pos);
		if (size > 255) Msg("! [mp] update for %s is %u bytes (> 255 record limit)", E->name_replace(), size);
		if (P.w_tell() > 1000)
		{
			SendTo(CL->ID, P, net_flags(FALSE, TRUE));
			P.w_begin(M_UPDATE_OBJECTS);
		}
	}
	if (P.B.count > 2) SendTo(CL->ID, P, net_flags(FALSE, TRUE));

	// 4. echo the authoritative avatar position (the mirror camera follows it, and it rebases the client's walk)
	NET_Packet A;
	A.w_begin(M_MP_AVATAR);
	A.w_vec3(c);
	A.w_float(CL->mp_health);
	A.w_u8(CL->mp_dead_av ? 1 : 0);
	CActor* av = smart_cast<CActor*>(Level().Objects.net_Find(CL->mp_avatar_eid));
	A.w_u8(u8(!CL->mp_dead_av && av ? av->inventory().GetActiveSlot() : NO_ACTIVE_SLOT)); // weapon in hand (NO_ACTIVE_SLOT = 0)
	if (av && !CL->mp_dead_av) // 13.15
	{
		CActorCondition& cond = av->conditions();
		A.w_u16(av->ID());
		A.w_float(cond.GetRadiation());
		A.w_float(cond.GetPsyHealth());
		A.w_float(cond.GetSatiety());
		A.w_float(cond.m_mp_power_lost);
		A.w_u8(u8(av->mp_visibility_target() * 255.f));
		A.w_float(cond.BleedingSpeed());
		A.w_u32(av->get_money());
	}
	SendTo(CL->ID, A, net_flags(FALSE, TRUE));
	if (log_now)
		Msg("[mp] sv 0x%08x avatar pos=(%.2f,%.2f,%.2f) known=%u", CL->ID.value(), c.x, c.y, c.z, (u32)CL->mp_known.size());
}

// ---- mp combat: server-authoritative hitscan (docs/protocol.md 13.5) ----
// Weapon table: content/configs/mod_system_mp_weapons.ltx, section [mp_weapons], "<weapon section> = damage_hp, rounds_per_min, range_m".
static bool mp_weapon(const char* sect, float& dmg, float& rpm, float& range)
{
	if (!pSettings->line_exist("mp_weapons", sect)) return false;
	LPCSTR v = pSettings->r_string("mp_weapons", sect);
	return sscanf(v, "%f , %f , %f", &dmg, &rpm, &range) == 3 && dmg > 0.f && rpm > 0.f && range > 0.f;
}

// Nearest hit of the ray o + d*t (|d| = 1, t in [0, tmax]) on a vertical capsule (axis a0 .. a0 + (0,h,0), radius r). Returns t or -1.
static float mp_ray_capsule(const Fvector& o, const Fvector& d, float tmax, const Fvector& a0, float h, float r)
{
	Fvector w = {o.x - a0.x, o.y - a0.y, o.z - a0.z};
	const float b = d.y, dd = d.x * w.x + d.y * w.y + d.z * w.z, e = w.y, den = 1.f - b * b;
	float t = den > 1e-6f ? (b * e - dd) / den : 0.f;
	float sa = e + b * t;
	clamp(sa, 0.f, h);
	t = b * sa - dd;
	clamp(t, 0.f, tmax);
	sa = e + b * t;
	clamp(sa, 0.f, h);
	Fvector p = {o.x + d.x * t, o.y + d.y * t, o.z + d.z * t}, q = {a0.x, a0.y + sa, a0.z};
	const float dist = p.distance_to(q);
	if (dist > r) return -1.f;
	return _max(0.f, t - _sqrt(r * r - dist * dist));
}

static void mp_send_fx(xrServer* S, xrClientData* shooter, xr_vector<xrClientData*>& cls, const Fvector& o, const Fvector& end, u8 kind, u16 target, float dmg)
{
	NET_Packet P;
	P.w_begin(M_MP_FX);
	P.w_u16(shooter->mp_avatar_eid);
	P.w_vec3(o);
	P.w_vec3(end);
	P.w_u8(kind); // 0 miss (open air at range), 1 world, 2 npc, 3 avatar
	P.w_u16(target);
	P.w_float(dmg);
	for (xrClientData* C : cls)
		if (C == shooter || (C->mp_has_avatar && C->mp_pos.distance_to(o) <= g_mp_avatar_radius))
			S->SendTo(C->ID, P, net_flags(FALSE, TRUE));
}

// Avatar damage, shared by player fire and the NPC sync below: reduces mp_health and kills at 0 (dead set, respawn timer).
static void mp_damage_avatar(xrClientData* victim, float dmg, u32 now, const char* by, u16 who)
{
	const float before = victim->mp_health;
	victim->mp_health -= dmg;
	CActor* a = smart_cast<CActor*>(Level().Objects.net_Find(victim->mp_avatar_eid));
	if (victim->mp_health > 0.f)
	{
		if (a) a->SetfHealth(victim->mp_health / 100.f);
		return;
	}
	victim->mp_health = 0.f;
	victim->mp_dead_av = TRUE;
	victim->mp_death_t = now;
	s_mp_dead_avatars.insert(victim->mp_avatar_eid);
	s_cs.kills_av++;
	Msg("[mp] avatar 0x%08x KILLED by %s (health %.1f -> 0, respawn in %.0f s)", victim->ID.value(), by, before, g_mp_respawn_s);
	// one kind of death: a hit that empties the engine health in one go runs the stock one (scripts, weapon dropped, NPCs lose their target); so do several small ones
	if (a && a->g_Alive()) a->KillEntity(who != 0xffff ? who : a->ID());
}

void xrServer::mp_ProcessFire(xrClientData* X, const xrClientData::mp_fire_t& f, xr_vector<xrClientData*>& cls, u32 now)
{
	float dmg, rpm, range;
	s_cs.fired++;
	if (X->mp_dead_av || !mp_weapon(f.sect, dmg, rpm, range))
	{
		s_cs.bad++;
		Msg("! [mp] client 0x%08x fire rejected: %s", X->ID.value(), X->mp_dead_av ? "dead" : "unknown weapon section");
		if (!X->mp_dead_av) mp_val_violation(X, VC_HIT, "unknown weapon section"); // a shot while dead is a race with the death message, not a strike
		return;
	}
	Fvector d = f.d;
	const float len = d.magnitude();
	if (!(f.o.x == f.o.x && f.o.y == f.o.y && f.o.z == f.o.z && len == len) || fabsf(f.o.x) > 1e6f || fabsf(f.o.z) > 1e6f || fabsf(len - 1.f) > 0.1f ||
	    f.o.distance_to(X->mp_pos) > g_mp_fire_origin_slack)
	{
		s_cs.bad++;
		Msg("! [mp] client 0x%08x fire rejected: origin/direction invalid (|d|=%.2f, %.1f m from avatar)", X->ID.value(), len, f.o.distance_to(X->mp_pos));
		mp_val_violation(X, VC_HIT, "fire origin/direction invalid");
		return;
	}
	d.mul(1.f / len);
	if (now - X->mp_last_fire < u32(60000.f / rpm * 0.8f)) { s_cs.rate++; return; }
	X->mp_last_fire = now;
	range = _min(range, g_mp_fire_range_cap);

	// geometry + NPCs: avatar actor objects (online CActors) are skipped here, avatars are tested as capsules below
	xr_vector<CObject*> ign;
	if (g_actor) ign.push_back(g_actor); // the worker's ghost actor stands at the spawn point, ray origins can be inside it
	for (xrClientData* C : cls)
		if (C->mp_has_avatar)
			if (CObject* o = Level().Objects.net_Find(C->mp_avatar_eid)) ign.push_back(o);
	collide::rq_result R;
	BOOL got = FALSE;
	Fvector s0 = f.o;
	float left = range, acc = 0.f;
	LPCSTR mtl_name = "-";
	for (int i = 0; i < 8; ++i) // skip passable static materials (grass, bushes, wire fences) like real bullets do
	{
		got = Level().ObjectSpace.RayPick(s0, d, left, collide::rqtBoth, R, ign);
		if (!got || R.O) break;
		SGameMtl* mtl = GMLib.GetMaterialByIdx((Level().ObjectSpace.GetStaticTris() + R.element)->material);
		mtl_name = *mtl->m_Name;
		if (!mtl->Flags.is(SGameMtl::flPassable)) break;
		const float adv = R.range + 0.05f;
		s0.mad(d, adv);
		left -= adv;
		acc += adv;
		if (left <= 0.f) { got = FALSE; break; }
	}
	if (got) R.range += acc;
	float tw = got ? R.range : range + 1.f;
	xrClientData* victim = nullptr;
	float tv = range + 1.f;
	for (xrClientData* C : cls)
	{
		if (C == X || !C->mp_has_avatar || C->mp_dead_av) continue;
		Fvector a0 = {C->mp_pos.x, C->mp_pos.y - 0.2f, C->mp_pos.z};
		const float t = mp_ray_capsule(f.o, d, range, a0, 1.8f, 0.45f);
		if (t >= 0.f && t < tv) { tv = t; victim = C; }
	}
	CObject* shooter = Level().Objects.net_Find(X->mp_avatar_eid);
	if (victim && tv < tw)
	{
		const float before = victim->mp_health;
		s_cs.hit_av++;
		Fvector end = {f.o.x + d.x * tv, f.o.y + d.y * tv, f.o.z + d.z * tv};
		Msg("[mp] hit avatar 0x%08x by 0x%08x %s dmg=%.0f health %.0f -> %.0f t=%.1f", victim->ID.value(), X->ID.value(), f.sect, dmg, before, _max(before - dmg, 0.f), tv);
		char by[16];
		xr_sprintf(by, "0x%08x", X->ID.value());
		mp_damage_avatar(victim, dmg, now, by, X->mp_avatar_eid);
		mp_send_fx(this, X, cls, f.o, end, 3, victim->mp_avatar_eid, dmg);
		return;
	}
	Fvector end = {f.o.x + d.x * _min(tw, range), f.o.y + d.y * _min(tw, range), f.o.z + d.z * _min(tw, range)};
	CEntityAlive* ea = got && R.O ? smart_cast<CEntityAlive*>(R.O) : nullptr;
	// a respawned avatar's actor is not online for a few ticks: no shooter object, and the stalker/monster hit handlers dereference SHit::who
	// (found by audit of the respawn path, see the intermediate-build crash after avatar respawns, protocol 13.9)
	if (ea && ea->g_Alive() && !shooter) { s_cs.bad++; return; }
	if (ea && ea->g_Alive() && (smart_cast<CAI_Stalker*>(ea) || smart_cast<CBaseMonster*>(ea)))
	{
		SHit H;
		H.GenHeader(u16(GE_HIT), ea->ID());
		H.Time = Level().timeServer();
		H.whoID = X->mp_avatar_eid;
		H.weaponID = X->mp_avatar_eid; // no weapon object on the server: the avatar itself
		H.who = shooter;
		H.dir = d;
		H.power = dmg / 100.f; // entity health is 0..1
		H.boneID = R.element >= 0 ? u16(R.element) : BI_NONE;
		H.p_in_bone_space.set(0.f, 0.f, 0.f);
		H.impulse = 10.f;
		H.hit_type = ALife::eHitTypeFireWound;
		H.armor_piercing = 0.3f;
		H.add_wound = true;
		H.aim_bullet = false;
		const float before = ea->GetfHealth();
		ea->SetHitInfo(shooter, nullptr, s16(H.boneID), H.p_in_bone_space, d);
		ea->Hit(&H);
		s_cs.hit_npc++;
		const bool dead = !ea->g_Alive();
		if (dead) s_cs.kills_npc++;
		Msg("[mp] hit npc id=%u %s by 0x%08x %s dmg=%.0f bone=%d health %.2f -> %.2f t=%.1f%s", ea->ID(), ea->cNameSect().c_str(), X->ID.value(), f.sect, dmg,
		    R.element, before, ea->GetfHealth(), tw, dead ? " KILLED" : "");
		mp_send_fx(this, X, cls, f.o, end, 2, ea->ID(), dmg);
		return;
	}
	if (got) s_cs.hit_world++; else s_cs.miss++;
	if (g_mp_fire_log) Msg("[mp] shot 0x%08x %s: %s t=%.1f obj=%s", X->ID.value(), f.sect, got ? "blocked" : "open", tw, got && R.O ? R.O->cNameSect().c_str() : (got ? mtl_name : "-"));
	mp_send_fx(this, X, cls, f.o, end, got ? 1 : 0, 0xffff, 0.f);
}

static void mp_forget_avatar(u32 pid)
{
	CALifeSimulator* sim = const_cast<CALifeSimulator*>(ai().get_alife());
	if (!sim) return;
	auto it = sim->m_avatars.find(pid);
	if (it != sim->m_avatars.end()) s_mp_dead_avatars.erase(it->second.id);
}

static void mp_send_correction(xrServer* S, xrClientData* X, u32 now)
{
	NET_Packet P;
	P.w_begin(M_MP_CTRL);
	P.w_vec3(X->mp_pos);
	S->SendTo(X->ID, P, net_flags(TRUE, TRUE));
	X->mp_corr_t = now;
	Msg("[mp] client 0x%08x correction -> (%.2f,%.2f,%.2f) total=%d", X->ID.value(), X->mp_pos.x, X->mp_pos.y, X->mp_pos.z, ++s_mp_corrections);
}

// mp: one avatar per connected remote client: create on connect, apply (clamped) move requests, remove on disconnect.
// Runs on the main thread, outside the client iteration lock (spawning broadcasts to clients).
// mp: the scheduler spaces an object's updates by its distance to the camera (the worker's ghost actor), so NPCs 100+ m from the ghost but
// next to a remote avatar moved in 250-600 ms steps and mirrors saw them stair-step. Distance now = nearest remote avatar; inside the
// replication radius an object updates at its minimum interval, outside it falls back to the stock distance scale.
static xr_vector<Fvector> s_mp_av_pos;
int g_mp_sched_avatar = 1; // 0 = stock camera-distance scheduling (for before/after measurements)
static float mp_sched_scale(const Fvector& p)
{
	if (!g_mp_sched_avatar) return Device.vCameraPosition.distance_to(p) / 200.f;
	float d = Device.vCameraPosition.distance_to(p);
	for (const Fvector& a : s_mp_av_pos) d = _min(d, a.distance_to(p)); // ponytail: linear over avatars (<=64); a grid if profiling says so
	return d <= g_mp_rep_radius ? 0.f : d / 200.f;
}

void xrServer::mp_UpdateAvatars()
{
	mp_val_tick(this); // penalties (kick/ban) of earlier violations, before the client list is built
	int s_respawned_tick = 0;
	g_mp_sched_scale = &mp_sched_scale;
	xr_vector<xrClientData*> cls;
	struct F
	{
		xr_vector<xrClientData*>* v;
		void operator()(IClient* c)
		{
			xrClientData* X = static_cast<xrClientData*>(c);
			if (X->mp_remote && X->mp_active && X->flags.bConnected) v->push_back(X);
		}
	} f = {&cls};
	ForEachClientDoSender(f);

	s_mp_av_pos.clear();
	for (xrClientData* X : cls) if (X->mp_has_avatar) s_mp_av_pos.push_back(X->mp_pos);

	for (size_t i = 0; i < mp_avatar_pids.size();) // disconnected -> remove avatar
	{
		const u32 pid = mp_avatar_pids[i];
		bool alive = false;
		for (xrClientData* X : cls) alive |= X->ID.value() == pid;
		if (alive) { ++i; continue; }
		mp_forget_avatar(pid);
		if (!mp_persist_detach(pid)) mp_avatar_remove(pid);
		mp_avatar_pids.erase(mp_avatar_pids.begin() + i);
	}

	const u32 now = Device.dwTimeGlobal;
	for (xrClientData* X : cls)
	{
		if (!X->mp_has_avatar)
		{
			if (!ai().get_alife() || !ai().alife().graph().actor()) continue;
			string128 key;
			UdpClientKey(X->ID, key);
			float health = 1.f;
			const int back = mp_persist_attach(X->ID.value(), key, X->mp_avatar_eid, X->mp_pos, health);
			if (back == 2) continue;
			if (back)
			{
				X->mp_has_avatar = TRUE;
				X->mp_move_t = now;
				X->mp_health = health * 100.f;
				if (health <= 0.f) { X->mp_dead_av = TRUE; X->mp_death_t = now - u32(g_mp_respawn_s * 1000.f); } // left dead: the respawn below, next tick
				mp_avatar_pids.push_back(X->ID.value());
				continue;
			}
			Fvector p = ai().alife().graph().actor()->o_Position; // spawn where the worker's ghost actor stands
			if (!mp_avatar_add(X->ID.value(), p, &X->mp_pos, ai().alife().graph().actor()->m_tNodeID)) continue;
			X->mp_has_avatar = TRUE;
			X->mp_move_t = now;
			mp_avatar_pids.push_back(X->ID.value());
			if (auto* sim = const_cast<CALifeSimulator*>(ai().get_alife()))
			{
				auto av = sim->m_avatars.find(X->ID.value());
				if (av != sim->m_avatars.end()) X->mp_avatar_eid = av->second.id;
			}
			mp_persist_created(X->ID.value(), key, X->mp_avatar_eid);
			Msg("[mp] client 0x%08x avatar created at (%.1f,%.1f,%.1f)", X->ID.value(), X->mp_pos.x, X->mp_pos.y, X->mp_pos.z);
			continue;
		}
		// combat: respawn the dead, then the queued shots (taken under the lock, processed outside it)
		if (X->mp_dead_av && now - X->mp_death_t >= u32(g_mp_respawn_s * 1000.f) && s_respawned_tick < g_mp_respawn_per_tick)
		{
			++s_respawned_tick; // creating an avatar actor costs ~20 ms: bots dying together must not respawn in one tick
			const u64 rq0 = CPU::QPC();
			const u16 mp_old_eid = X->mp_avatar_eid; // the respawn creates a new entity: player state must follow (mp_player_migrate)
			mp_forget_avatar(X->ID.value());
			mp_avatar_remove(X->ID.value());
			const u64 rq1 = CPU::QPC();
			if (!ai().alife().graph().actor()) continue; // ghost actor gone (level change / shutdown): retry next tick, the avatar stays removed
			Fvector p = ai().alife().graph().actor()->o_Position;
			X->mp_dead_av = FALSE;
			X->mp_health = 100.f;
			X->mp_req_set = FALSE;
			X->mp_aim_set = FALSE;
			X->mp_budget = 0.f;
			X->mp_has_avatar = FALSE;
			if (mp_avatar_add(X->ID.value(), p, &X->mp_pos, ai().alife().graph().actor()->m_tNodeID))
			{
				{ const float k = 1000.f / float(CPU::qpc_freq); Msg("[mp] respawn cost remove=%.1f ms add=%.1f ms", float(rq1 - rq0) * k, float(CPU::QPC() - rq1) * k); }
				X->mp_has_avatar = TRUE;
				X->mp_move_t = now;
				auto av = const_cast<CALifeSimulator*>(ai().get_alife())->m_avatars.find(X->ID.value());
				if (av != const_cast<CALifeSimulator*>(ai().get_alife())->m_avatars.end()) X->mp_avatar_eid = av->second.id;
				s_cs.respawns++;
				if (mp_old_eid != 0xffff && mp_old_eid != X->mp_avatar_eid) mp_player_migrate(mp_old_eid, X->mp_avatar_eid);
				Msg("[mp] avatar 0x%08x RESPAWNED at (%.1f,%.1f,%.1f) new entity id=%u", X->ID.value(), X->mp_pos.x, X->mp_pos.y, X->mp_pos.z, X->mp_avatar_eid);
			}
			continue;
		}
		if (X->mp_aim_set) // the aim arrived before the fire press queued below (same reliable channel)
			if (CActor* a = smart_cast<CActor*>(Level().Objects.net_Find(X->mp_avatar_eid))) { a->m_mp_aim_o = X->mp_aim_o; a->m_mp_aim_d = X->mp_aim_d; }
		mp_val_drain(this, X); // queued inventory events of this client (validated, then run as the server client)
		xr_vector<xrClientData::mp_fire_t> shots;
		{
			xrCriticalSection::raii g(&X->mp_fire_cs);
			shots.swap(X->mp_fire_q);
		}
		if (g_mp_fire_legacy)
		for (const auto& sh : shots)
		{
			mp_ProcessFire(X, sh, cls, now);
		}
		if (!X->mp_dead_av)
		{
			// The avatar is an online CActor: bullets, bites, bleeding, food, medkits and its own recovery change the engine health as in single-player.
			// mp_health is its copy in HP (1.0 = 100 HP). A loss of half a point within a tick is a hit, less is bleeding, radiation or hunger.
			if (CActor* a = smart_cast<CActor*>(Level().Objects.net_Find(X->mp_avatar_eid)))
			{
				const float h = a->GetfHealth(), lost = X->mp_health - h * 100.f;
				if (h > 0.f && lost < 0.5f) X->mp_health = h * 100.f;
				else
				{
					const u16 who = a->conditions().GetWhoHitLastTimeID();
					const CObject* wo = who != 0xffff ? Level().Objects.net_Find(who) : nullptr;
					const float before = X->mp_health;
					s_cs.hit_by_npc++;
					char by[80];
					xr_sprintf(by, "%s id=%u", wo ? wo->cNameSect().c_str() : "env", who);
					Msg("[mp] avatar 0x%08x hurt by %s: health %.1f -> %.1f", X->ID.value(), by, before, _max(h * 100.f, 0.f));
					mp_damage_avatar(X, lost, now, by, who);
				}
			}
		}
		if (X->mp_dead_av) { X->mp_req_set = FALSE; continue; }
		if (!X->mp_req_set) continue;
		const Fvector req = X->mp_req;
		X->mp_req_set = FALSE;
		// a playing client's requests in flight when its actor was replaced (respawn) or right after a correction must not count against it
		if (X->mp_in_set && X->mp_in_eid != X->mp_avatar_eid) continue;
		if (X->mp_in_set) mp_avatar_input(X->mp_avatar_eid, X->mp_in_myaw, X->mp_in_tyaw, X->mp_in_pitch, X->mp_in_mstate);
		const bool strike = !X->mp_play || now - X->mp_corr_t > 1000;
		float dt = _min(_max((now - X->mp_move_t) / 1000.f, 0.05f), 0.5f);
		Fvector d = {req.x - X->mp_pos.x, 0.f, req.z - X->mp_pos.z};
		const float dist = d.magnitude();
		if (!(dist == dist) || dist > g_mp_teleport_limit)
		{
			Msg("! [mp] client 0x%08x move rejected: %.1f m from avatar (limit %.0f)", X->ID.value(), dist, g_mp_teleport_limit);
			if (strike) mp_val_violation(X, VC_MOVE, "teleport: move request beyond the limit");
			if (X->mp_play) mp_send_correction(this, X, now);
			continue;
		}
		float budget = g_mp_max_speed * dt;
		if (X->mp_in_set)
		{
			// a playing client sends ~25 Hz and the network bunches packets: accumulate the speed budget (up to 1 s of it) instead of per request
			X->mp_budget = _min(X->mp_budget + g_mp_max_speed * _min((now - X->mp_move_t) / 1000.f, 1.f), g_mp_max_speed * 0.5f);
			X->mp_move_t = now;
			budget = X->mp_budget;
		}
		const bool clamped = dist > budget;
		if (clamped)
		{
			Msg("[mp] client 0x%08x move clamped: asked %.1f m, allowed %.1f m (dt %.2f s)", X->ID.value(), dist, budget, dt);
			if (strike && dist > _max(3.f, 4.f * budget)) mp_val_violation(X, VC_MOVE, "speed: move request far beyond the allowed step"); // honest 6 m/s bots ask for 1.8 m at most (3 steps per tick); a tick stall is a rare single strike
			d.mul(budget / dist);
		}
		Fvector np = {X->mp_pos.x + d.x, X->mp_in_set ? req.y : X->mp_pos.y, X->mp_pos.z + d.z};
		if (X->mp_in_set) X->mp_budget -= _min(dist, budget);
		if ((dist > 0.01f || _abs(np.y - X->mp_pos.y) > 0.01f) && mp_avatar_move(X->ID.value(), np, &X->mp_pos, X->mp_in_set != 0)) X->mp_move_t = now;
		if (clamped && X->mp_play) mp_send_correction(this, X, now);
	}
}

void xrServer::mp_ForwardEvent(u16 dest, NET_Packet& P, u32 flags, bool own)
{
	struct F
	{
		xrServer* S; u16 dest; NET_Packet* P; u32 flags; bool own;
		void operator()(IClient* c)
		{
			xrClientData* CL = static_cast<xrClientData*>(c);
			if (!CL->mp_remote || !CL->mp_active || !CL->flags.bConnected) return;
			if (CL->mp_known.find(dest) != CL->mp_known.end() || (own && CL->mp_own_sent == dest)) S->SendTo(CL->ID, *P, flags);
		}
	} f = {this, dest, &P, flags, own};
	ForEachClientDoSender(f);
}

void xrServer::mp_Replicate()
{
	mp_scope _mp(MP_REP);
	const u64 q0 = CPU::QPC();
	mp_UpdateAvatars();
	const u64 q1 = CPU::QPC();
	s_spawn_left = g_mp_spawn_budget; s_rep_spawns = s_rep_destroys = 0;
	static u32 s_last_fired = 0;
	if (s_cs.fired != s_last_fired && Device.dwTimeGlobal - s_cs.t >= 5000)
	{
		s_cs.t = Device.dwTimeGlobal;
		s_last_fired = s_cs.fired;
		Msg("[mp] combat shots=%u rate_limited=%u rejected=%u hit_npc=%u hit_avatar=%u hit_by_npc=%u hit_world=%u miss=%u kills_npc=%u kills_avatar=%u respawns=%u", s_cs.fired, s_cs.rate,
		    s_cs.bad, s_cs.hit_npc, s_cs.hit_av, s_cs.hit_by_npc, s_cs.hit_world, s_cs.miss, s_cs.kills_npc, s_cs.kills_av, s_cs.respawns);
	}
	const u32 now = Device.dwTimeGlobal, period = 1000 / u32(_max(1, g_mp_rep_hz));
	struct F
	{
		xrServer* S;
		u32 now, period;
		void operator()(IClient* c)
		{
			xrClientData* CL = static_cast<xrClientData*>(c);
			if (!CL->mp_remote || !CL->mp_active || !CL->flags.bConnected) return;
			if (now - CL->mp_last_rep < period) return;
			CL->mp_last_rep = now;
			S->mp_ReplicateTo(CL);
		}
	} f = {this, now, period};
	ForEachClientDoSender(f);
	{ const float k = 1000.f / float(CPU::qpc_freq), a = float(q1 - q0) * k, r = float(CPU::QPC() - q1) * k; if (a + r > 10.f) Msg("[mp] slow rep %.1f ms: avatars=%.1f replicate=%.1f spawns=%u destroys=%u", a + r, a, r, s_rep_spawns, s_rep_destroys); }
}

// mp: client asked for its connection data. The mirror gets game type, a player-less game state (+ game time)
// and the config-finished signal; entities follow from mp_Replicate (no connect-time mass spawn).
void xrServer::mp_OnRemoteConnected(xrClientData* CL)
{
	Export_game_type(CL);

	NET_Packet P;
	P.w_begin(M_SV_CONFIG_GAME);
	P.w_clientID(CL->ID);
	P.w_s32(game->Type());
	P.w_u16(game->Phase());
	P.w_s32(0); // round
	P.w_u32(0); // start time
	P.w_u8(0);
	P.w_u8(0);
	P.w_u8(0);
	P.w_u16(0); // players: none, the stock export dereferences xrClientData::ps which a mirror does not have
	game->net_Export_GameTime(P);
	SendTo(CL->ID, P, net_flags(TRUE, TRUE));

	SendConfigFinished(CL->ID);
	CL->mp_known.clear();
	CL->mp_dead.clear();
	CL->mp_held.clear();
	CL->mp_active = TRUE;
	Msg("[mp] client 0x%08x configured; replicating stalkers within %.0f m of its avatar", CL->ID.value(), g_mp_rep_radius);
}
