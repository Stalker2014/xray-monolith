// mp: reduced replicator for the /mpworker role (Phase 2 vertical slice).
// Each remote client owns an avatar (CSE_ALifeCreatureActor, see mp_avatar_* in console_commands.cpp); its position is the
// client's interest centre. Sends Spawn + UPDATE for every living CSE_ALifeHumanStalker within g_mp_rep_radius of it,
// GE_DESTROY when it leaves (hysteresis), dies or is removed. Uses the engine's own record formats.
// ponytail: O(entities) scan per client per tick and stalkers only; the grid/known-bitset/type table of
// docs/research/phase2-replication-design.md section 1.2 step 4 replaces this when more classes are needed.
#include "stdafx.h"
#include "../xrCore/mp_systime.h"
#include "xrServer.h"
#include "xrMessages.h"
#include "xrServer_Objects_ALife_All.h"
#include "level.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_graph_registry.h"

float g_mp_rep_radius = 200.f;
int g_mp_rep_hz = 10;
float g_mp_max_speed = 10.f; // m/s, server-side clamp on avatar movement (xz)
float g_mp_teleport_limit = 50.f; // m, a request further than this from the avatar is rejected outright

bool mp_avatar_add(u32 pid, Fvector v, Fvector* out);
bool mp_avatar_move(u32 pid, Fvector v, Fvector* out);
void mp_avatar_remove(u32 pid);

void xrServer::mp_AcceptRemote(IClient* CL)
{
	xrClientData* X = static_cast<xrClientData*>(CL);
	if (X->mp_remote) return; // already accepted (early connection-data request, see OnCL_Connected)
	X->mp_remote = TRUE;
	X->mp_active = FALSE;
	X->mp_known.clear();
	X->mp_dead.clear();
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

// Replicated classes. The interest radius per class comes from g_mp_rep_radius (NPCs) / g_mp_avatar_radius / g_mp_item_radius.
enum { MPC_NONE, MPC_AVATAR, MPC_NPC, MPC_ITEM };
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
	return MPC_NONE;
}

static int mp_classify(xrClientData* CL, CSE_Abstract* E)
{
	if (E->ID == CL->mp_avatar_eid) return MPC_NONE; // a client never gets its own avatar back
	return mp_classify_base(E);
}

// Replicable entities, classified once per replication pass and shared by every client (the RTTI casts over all
// entities per client were the worker's tick cost with 20 clients). ponytail: still a linear pass per tick; the grid replaces it.
static xr_vector<std::pair<CSE_Abstract*, int>> s_mp_cands;

static float mp_class_radius(int c)
{
	return c == MPC_AVATAR ? g_mp_avatar_radius : c == MPC_ITEM ? g_mp_item_radius : g_mp_rep_radius;
}

static bool mp_is_dead(CSE_Abstract* E)
{
	CSE_ALifeCreatureAbstract* c = E->cast_creature_abstract();
	return c && !c->g_Alive();
}

// The server entity only holds the last exported sample (NPCs export at their shedule rate, up to 250 ms stale): publish the
// live object position instead, so mirrors interpolate fresh data.
static void mp_refresh(CSE_Abstract* E)
{
	if (E->cast_creature_abstract() && !smart_cast<CSE_ALifeCreatureActor*>(E)) // avatars: the entity is authoritative
		if (CObject* o = Level().Objects.net_Find(E->ID)) E->o_Position = o->Position();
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
	static u32 s_cands_frame = u32(-1); // candidates are built by the first client due in a frame
	if (s_cands_frame != Device.dwFrame)
	{
		s_cands_frame = Device.dwFrame;
		s_mp_cands.clear();
		for (auto& kv : entities)
			if (const int cls = mp_classify_base(kv.second)) s_mp_cands.push_back(std::make_pair(kv.second, cls));
	}
	const Fvector c = CL->mp_pos;
	const bool slow_tick = (CL->mp_tick++ % u32(_max(1, g_mp_item_every))) == 0;

	// 1. destroy: gone from the world, no longer replicable (e.g. an item picked up) or out of range (with hysteresis).
	// A creature that died stays known as a corpse (it got GE_DIE below) until it is removed or leaves range.
	for (auto it = CL->mp_known.begin(); it != CL->mp_known.end();)
	{
		CSE_Abstract* E = ID_to_entity(it->first);
		const int cls = E ? mp_classify(CL, E) : MPC_NONE;
		bool keep = E && E == it->second && cls != MPC_NONE && E->o_Position.distance_to(c) <= mp_class_radius(cls) + 20.f;
		if (keep)
		{
			++it;
			continue;
		}
		Msg("[mp] rep -> 0x%08x destroy id=%u%s", CL->ID.value(), it->first,
		    !E || E != it->second ? " (removed)" : (cls == MPC_NONE ? " (not replicable)" : " (out of range)"));
		mp_send_destroy(this, CL, it->first);
		CL->mp_dead.erase(it->first);
		it = CL->mp_known.erase(it);
	}

	// 2. spawn new entities in range. Living creatures only: a corpse is only replicated to clients that watched it die.
	for (const auto& cd : s_mp_cands)
	{
		CSE_Abstract* E = cd.first;
		const int cls = cd.second;
		if (E->ID == CL->mp_avatar_eid || CL->mp_known.find(E->ID) != CL->mp_known.end()) continue;
		if (cls != MPC_ITEM && mp_is_dead(E)) continue;
		if (E->o_Position.distance_to(c) > mp_class_radius(cls)) continue;

		mp_refresh(E);
		Flags16 save = E->s_flags;
		E->s_flags.set(M_SPAWN_UPDATE, TRUE);
		NET_Packet P;
		E->Spawn_Write(P, FALSE); // FALSE: strips LOCAL/ASPLAYER, so the client creates a Remote() object
		E->UPDATE_Write(P);
		E->s_flags = save;
		SendTo(CL->ID, P, net_flags(TRUE, TRUE));
		CL->mp_known[E->ID] = E;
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
		if (cls != MPC_ITEM && mp_is_dead(E) && CL->mp_dead.insert(E->ID).second)
		{
			mp_send_die(this, CL, E->ID);
			Msg("[mp] rep -> 0x%08x die id=%u %s", CL->ID.value(), E->ID, E->name_replace());
		}
		if (cls == MPC_ITEM && !slow_tick) continue;
		if (log_now && cls != MPC_ITEM)
			Msg("[mp] sv 0x%08x %s id=%u %s pos=(%.2f,%.2f,%.2f)", CL->ID.value(), cls == MPC_AVATAR ? "avatar-ent" : "stalker", E->ID,
			    E->name_replace(), E->o_Position.x, E->o_Position.y, E->o_Position.z);
		mp_refresh(E);
		u32 pos;
		P.w_u16(E->ID);
		P.w_chunk_open8(pos);
		E->UPDATE_Write(P);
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
	SendTo(CL->ID, A, net_flags(FALSE, TRUE));
	if (log_now)
		Msg("[mp] sv 0x%08x avatar pos=(%.2f,%.2f,%.2f) known=%u", CL->ID.value(), c.x, c.y, c.z, (u32)CL->mp_known.size());
}

// mp: one avatar per connected remote client: create on connect, apply (clamped) move requests, remove on disconnect.
// Runs on the main thread, outside the client iteration lock (spawning broadcasts to clients).
void xrServer::mp_UpdateAvatars()
{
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

	for (size_t i = 0; i < mp_avatar_pids.size();) // disconnected -> remove avatar
	{
		const u32 pid = mp_avatar_pids[i];
		bool alive = false;
		for (xrClientData* X : cls) alive |= X->ID.value() == pid;
		if (alive) { ++i; continue; }
		mp_avatar_remove(pid);
		mp_avatar_pids.erase(mp_avatar_pids.begin() + i);
	}

	const u32 now = Device.dwTimeGlobal;
	for (xrClientData* X : cls)
	{
		if (!X->mp_has_avatar)
		{
			if (!ai().get_alife() || !ai().alife().graph().actor()) continue;
			Fvector p = ai().alife().graph().actor()->o_Position; // spawn where the worker's ghost actor stands
			if (!mp_avatar_add(X->ID.value(), p, &X->mp_pos)) continue;
			X->mp_has_avatar = TRUE;
			X->mp_move_t = now;
			mp_avatar_pids.push_back(X->ID.value());
			if (auto* sim = const_cast<CALifeSimulator*>(ai().get_alife()))
			{
				auto av = sim->m_avatars.find(X->ID.value());
				if (av != sim->m_avatars.end()) X->mp_avatar_eid = av->second.id;
			}
			Msg("[mp] client 0x%08x avatar created at (%.1f,%.1f,%.1f)", X->ID.value(), X->mp_pos.x, X->mp_pos.y, X->mp_pos.z);
			continue;
		}
		if (!X->mp_req_set) continue;
		const Fvector req = X->mp_req;
		X->mp_req_set = FALSE;
		const float dt = _min(_max((now - X->mp_move_t) / 1000.f, 0.05f), 0.5f);
		Fvector d = {req.x - X->mp_pos.x, 0.f, req.z - X->mp_pos.z};
		const float dist = d.magnitude();
		if (!(dist == dist) || dist > g_mp_teleport_limit)
		{
			Msg("! [mp] client 0x%08x move rejected: %.1f m from avatar (limit %.0f)", X->ID.value(), dist, g_mp_teleport_limit);
			continue;
		}
		const float budget = g_mp_max_speed * dt;
		if (dist > budget)
		{
			Msg("[mp] client 0x%08x move clamped: asked %.1f m, allowed %.1f m (dt %.2f s)", X->ID.value(), dist, budget, dt);
			d.mul(budget / dist);
		}
		Fvector np = {X->mp_pos.x + d.x, X->mp_pos.y, X->mp_pos.z + d.z};
		if (dist > 0.01f && mp_avatar_move(X->ID.value(), np, &X->mp_pos)) X->mp_move_t = now;
	}
}

void xrServer::mp_Replicate()
{
	mp_scope _mp(MP_REP);
	mp_UpdateAvatars();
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
	CL->mp_active = TRUE;
	Msg("[mp] client 0x%08x configured; replicating stalkers within %.0f m of its avatar", CL->ID.value(), g_mp_rep_radius);
}
