////////////////////////////////////////////////////////////////////////////
//	Module 		: alife_switch_manager.h
//	Created 	: 25.12.2002
//  Modified 	: 12.05.2004
//	Author		: Dmitriy Iassenev
//	Description : ALife Simulator switch manager
////////////////////////////////////////////////////////////////////////////

#pragma once

#include "alife_simulator_base.h"

class CALifeSwitchManager : public virtual CALifeSimulatorBase, CRandom
{
protected:
	typedef CALifeSimulatorBase inherited;
	typedef ALife::OBJECT_VECTOR OBJECT_VECTOR;

protected:
	float m_switch_distance;
	float m_switch_factor;
	float m_online_distance;
	float m_offline_distance;

private:
	OBJECT_VECTOR m_saved_chidren;

protected:
	bool synchronize_location(CSE_ALifeDynamicObject* object);

public:
	void try_switch_online(CSE_ALifeDynamicObject* object);
	void try_switch_offline(CSE_ALifeDynamicObject* object);
	void switch_online(CSE_ALifeDynamicObject* object);
	void switch_offline(CSE_ALifeDynamicObject* object);
	void remove_online(CSE_ALifeDynamicObject* object, bool update_registries = true);
	void add_online(CSE_ALifeDynamicObject* object, bool update_registries = true);

public:
	IC CALifeSwitchManager(xrServer* server, LPCSTR section);
	virtual ~CALifeSwitchManager();
	void switch_object(CSE_ALifeDynamicObject* object);
	IC float online_distance() const;
	IC float offline_distance() const;
	IC float switch_distance() const;
	IC void set_switch_distance(float switch_distance);
	IC void set_switch_factor(float switch_factor);

	// mp: headless anchors replace the actor as the online/offline reference. Empty list = actor position.
	xr_vector<Fvector> m_anchors;
	float dist_to_anchors(const Fvector& pos) const;
	void set_anchors(const xr_vector<Fvector>& a) { m_anchors = a; }

	// mp: remote player avatars (second CSE_ALifeCreatureActor each). Their positions are also anchors; the ghost
	// actor is only the reference while there are neither avatars nor explicit anchors.
	struct mp_avatar_t { ALife::_OBJECT_ID id; Fvector pos; };
	xr_map<u32, mp_avatar_t> m_avatars; // player id -> avatar
	xr_set<ALife::_OBJECT_ID> m_parked; // avatars of players who are away (mp_persist_sv.cpp): offline until the player is back
	bool m_parking = false; // one of them is going offline: client_data is kept
	bool is_avatar(ALife::_OBJECT_ID id) const
	{
		for (auto& kv : m_avatars) if (kv.second.id == id) return true;
		return false;
	}
};

#include "alife_switch_manager_inline.h"
