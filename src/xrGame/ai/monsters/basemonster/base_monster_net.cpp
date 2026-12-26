#include "stdafx.h"
#include "../../../../xrCore/mp_systime.h"
#include "base_monster.h"

#include "../../../ai_object_location.h"
#include "../../../game_graph.h"
#include "../../../ai_space.h"
#include "../../../hit.h"
#include "../../../PHDestroyable.h"
#include "../../../CharacterPhysicsSupport.h"

void CBaseMonster::net_Save(NET_Packet& P)
{
	inherited::net_Save(P);
	m_pPhysics_support->in_NetSave(P);
}

BOOL CBaseMonster::net_SaveRelevant()
{
	return (inherited::net_SaveRelevant() || BOOL(PPhysicsShell() != NULL));
}

void CBaseMonster::net_Export(NET_Packet& P)
{
	R_ASSERT(Local());

	// export last known packet
	R_ASSERT(!NET.empty());
	net_update& N = NET.back();
	P.w_float(GetfHealth());
	P.w_u32(N.dwTimeStamp);
	P.w_u8(0);
	P.w_vec3(N.p_pos);
	P.w_float /*w_angle8*/(N.o_model);
	P.w_float /*w_angle8*/(N.o_torso.yaw);
	P.w_float /*w_angle8*/(N.o_torso.pitch);
	P.w_float /*w_angle8*/(N.o_torso.roll);
	P.w_u8(u8(g_Team()));
	P.w_u8(u8(g_Squad()));
	P.w_u8(u8(g_Group()));

	GameGraph::_GRAPH_ID l_game_vertex_id = ai_location().game_vertex_id();
	P.w(&l_game_vertex_id, sizeof(l_game_vertex_id));
	P.w(&l_game_vertex_id, sizeof(l_game_vertex_id));
	//	P.w						(&m_fGoingSpeed,			sizeof(m_fGoingSpeed));
	//	P.w						(&m_fGoingSpeed,			sizeof(m_fGoingSpeed));
	float f1 = 0;
	if (ai().game_graph().valid_vertex_id(l_game_vertex_id))
	{
		f1 = Position().distance_to(ai().game_graph().vertex(l_game_vertex_id)->level_point());
		P.w(&f1, sizeof(f1));
		f1 = Position().distance_to(ai().game_graph().vertex(l_game_vertex_id)->level_point());
		P.w(&f1, sizeof(f1));
	}
	else
	{
		P.w(&f1, sizeof(f1));
		P.w(&f1, sizeof(f1));
	}
}

void mp_monster_anim_push(u16 id, u8 act, u8 seq, u8 motion, u8 idx, u8 spd);
void CBaseMonster::net_Import(NET_Packet& P)
{
	R_ASSERT(Remote());
	net_update N;

	u8 flags;

	float health;
	P.r_float(health);
	SetfHealth(health);

	P.r_u32(N.dwTimeStamp);
	const u32 svts = N.dwTimeStamp;
	if (MP_MIRROR()) N.dwTimeStamp = Level().timeServer() - _min(N.dwTimeStamp, 500u); // mp: arrival time minus the sample's age on the worker (= its true time), see g_mp_interp_delay
	P.r_u8(flags);
	P.r_vec3(N.p_pos);
	P.r_float /*r_angle8*/(N.o_model);
	P.r_float /*r_angle8*/(N.o_torso.yaw);
	P.r_float /*r_angle8*/(N.o_torso.pitch);
	P.r_float /*r_angle8*/(N.o_torso.roll);
	P.r_u8(); P.r_u8(); P.r_u8(); // mp: team, squad, group. A replica stays registered in those it spawned with; overwriting them made its death look in a squad that does not exist here (crash)

	GameGraph::_GRAPH_ID l_game_vertex_id = ai_location().game_vertex_id();
	P.r(&l_game_vertex_id, sizeof(l_game_vertex_id));
	P.r(&l_game_vertex_id, sizeof(l_game_vertex_id));

	{ extern int g_mp_animlog_id; extern u32 g_mp_animlog_until; if (MP_MIRROR() && ((int)ID() == g_mp_animlog_id || g_mp_animlog_id == -2) && Device.dwTimeGlobal < g_mp_animlog_until) Msg("[netin] id=%u t=%u srv=%u x=%.3f z=%.3f yaw=%.2f nq=%u", ID(), N.dwTimeStamp, svts, N.p_pos.x, N.p_pos.z, N.o_model, (u32)NET.size()); }
	if (NET.empty() || (NET.back().dwTimeStamp + (MP_MIRROR() ? 8u : 0u) < N.dwTimeStamp)) // mp: the same worker sample re-arrives with ~1 ms jitter
	{
		NET.push_back(N);
		NET_WasInterpolating = TRUE;
	}

	//	P.r						(&m_fGoingSpeed,			sizeof(m_fGoingSpeed));
	//	P.r						(&m_fGoingSpeed,			sizeof(m_fGoingSpeed));
	float f1 = 0;
	if (ai().game_graph().valid_vertex_id(l_game_vertex_id))
	{
		f1 = Position().distance_to(ai().game_graph().vertex(l_game_vertex_id)->level_point());
		P.r(&f1, sizeof(f1));
		f1 = Position().distance_to(ai().game_graph().vertex(l_game_vertex_id)->level_point());
		P.r(&f1, sizeof(f1));
	}
	else
	{
		P.r(&f1, sizeof(f1));
		P.r(&f1, sizeof(f1));
	}

	{ // mp: animation inputs appended by xrServer::mp_ReplicateTo (mp_write_anim_inputs), always present
		const u8 act = P.r_u8(), seq = P.r_u8(), motion = P.r_u8(), idx = P.r_u8(), spd = P.r_u8();
		mp_monster_anim_push(ID(), act, seq, motion, idx, spd);
	}

	setVisible(TRUE);
	setEnabled(TRUE);
}
