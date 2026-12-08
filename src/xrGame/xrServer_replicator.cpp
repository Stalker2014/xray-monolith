// mp: reduced replicator for the /mpworker role (Phase 2 vertical slice).
// Sends Spawn + UPDATE for every living CSE_ALifeHumanStalker within g_mp_rep_radius of the client's interest
// point, GE_DESTROY when it leaves (hysteresis), dies or is removed. Uses the engine's own record formats.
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

Fvector g_mp_interest = {0.f, 0.f, 0.f};
BOOL g_mp_interest_set = FALSE; // console: mp_interest x y z ; default = the worker's ghost actor
float g_mp_rep_radius = 200.f;
int g_mp_rep_hz = 10;

void xrServer::mp_AcceptRemote(IClient* CL)
{
	xrClientData* X = static_cast<xrClientData*>(CL);
	X->mp_remote = TRUE;
	X->mp_active = FALSE;
	X->mp_known.clear();
	Msg("[mp] remote client 0x%08x connected (%s)", CL->ID.value(), CL->m_cAddress.to_string().c_str());
	char empty[1] = "";
	SendConnectResult(CL, 1, 0, empty);
}

static bool mp_interest_point(Fvector& out)
{
	if (g_mp_interest_set)
	{
		out = g_mp_interest;
		return true;
	}
	if (ai().get_alife())
		if (CSE_ALifeCreatureActor* a = ai().alife().graph().actor())
		{
			out = a->o_Position;
			return true;
		}
	return false;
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

void xrServer::mp_ReplicateTo(xrClientData* CL)
{
	Fvector c;
	if (!mp_interest_point(c)) return;
	const float r = g_mp_rep_radius, r_keep = r + 20.f;

	// 1. destroy: gone from the world, dead, or out of range (with hysteresis)
	for (auto it = CL->mp_known.begin(); it != CL->mp_known.end();)
	{
		CSE_Abstract* E = ID_to_entity(it->first);
		bool keep = E && E == it->second && E->net_Ready && E->Net_Relevant() &&
			E->o_Position.distance_to(c) <= r_keep;
		if (keep)
		{
			++it;
			continue;
		}
		Msg("[mp] rep -> 0x%08x destroy id=%u%s", CL->ID.value(), it->first,
		    !E || E != it->second ? " (removed)" : (!E->Net_Relevant() ? " (dead)" : " (out of range)"));
		mp_send_destroy(this, CL, it->first);
		it = CL->mp_known.erase(it);
	}

	// 2. spawn new stalkers in range
	for (auto& kv : entities)
	{
		CSE_Abstract* E = kv.second;
		if (!E->owner || !E->net_Ready || E->ID_Parent != 0xffff) continue;
		if (E->s_flags.is(M_SPAWN_OBJECT_PHANTOM)) continue;
		if (!E->cast_human_abstract() || !E->Net_Relevant()) continue;
		if (CL->mp_known.find(E->ID) != CL->mp_known.end()) continue;
		if (E->o_Position.distance_to(c) > r) continue;

		Flags16 save = E->s_flags;
		E->s_flags.set(M_SPAWN_UPDATE, TRUE);
		NET_Packet P;
		E->Spawn_Write(P, FALSE); // FALSE: strips LOCAL/ASPLAYER, so the client creates a Remote() object
		E->UPDATE_Write(P);
		E->s_flags = save;
		SendTo(CL->ID, P, net_flags(TRUE, TRUE));
		CL->mp_known[E->ID] = E;
		Msg("[mp] rep -> 0x%08x spawn id=%u %s pos=(%.1f,%.1f,%.1f) bytes=%u", CL->ID.value(), E->ID,
		    E->name_replace(), E->o_Position.x, E->o_Position.y, E->o_Position.z, P.B.count);
	}

	// 3. updates (unreliable, state-complete records)
	static u32 s_last_log = 0; // ponytail: verification log, every 1.5 s; compare with '[mp] cl stalker' in the client log
	const bool log_now = Device.dwTimeGlobal - s_last_log >= 1500;
	if (log_now) s_last_log = Device.dwTimeGlobal;
	NET_Packet P;
	P.w_begin(M_UPDATE_OBJECTS);
	for (auto& kv : CL->mp_known)
	{
		CSE_Abstract* E = kv.second;
		if (log_now)
			Msg("[mp] sv stalker id=%u %s pos=(%.2f,%.2f,%.2f)", E->ID, E->name_replace(), E->o_Position.x, E->o_Position.y,
			    E->o_Position.z);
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
}

void xrServer::mp_Replicate()
{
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
	CL->mp_active = TRUE;
	Msg("[mp] client 0x%08x configured; replicating stalkers within %.0f m", CL->ID.value(), g_mp_rep_radius);
}
