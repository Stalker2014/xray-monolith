// mp: offline per-class replication round trip (console `mp_rt_test`, driven by tools\mp-roundtrip.ps1 / ci-check.ps1).
// For every spawnable section whose server entity the replicator ships (avatar, stalker, monster, free item: same rules as
// mp_classify_base in xrServer_replicator.cpp) it does what the worker and the mirror do on the wire:
//   worker: Spawn_Write (M_SPAWN_UPDATE set) + UPDATE_Write        mirror: F_entity_Create, Spawn_Read, UPDATE_Read
// then re-serialises the replica and requires byte-identical packets. Needs the config database (pSettings) and the object
// factory, so it runs inside a worker process; it needs no client and no level objects.
#include "stdafx.h"
#include "xrServer_Objects_ALife_All.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "xrMessages.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"

namespace
{
	bool E_is_avatar(const char* c) { return !strcmp(c, "avatar"); }
	// same decision as mp_classify_base (xrServer_replicator.cpp), minus the runtime-only conditions (owner, net_Ready)
	const char* rt_class(CSE_Abstract* E)
	{
		if (E->cast_creature_abstract())
		{
			if (smart_cast<CSE_ALifeCreatureActor*>(E)) return "avatar";
			if (E->cast_human_abstract()) return "stalker";
			if (E->cast_monster_abstract()) return "monster";
			return nullptr;
		}
		if (E->cast_inventory_item() && smart_cast<CSE_ALifeItem*>(E)) return "item";
		return nullptr;
	}

	void rt_write(CSE_Abstract* E, NET_Packet& P)
	{
		E->s_flags.set(M_SPAWN_UPDATE, TRUE);
		E->Spawn_Write(P, FALSE);
		E->UPDATE_Write(P);
	}
}

void mp_roundtrip_run(const char* break_class)
{
	// negative control: `mp_rt_test <class>` deliberately corrupts the replica of that class (avatar|stalker|monster|item) so the test must FAIL
	const bool brk = break_class && *break_class;
	xr_map<xr_string, int> per_class, per_class_fail, per_class_norm;
	int tested = 0, failed = 0, shown = 0;
	// Sections to test: every section the A-Life has spawned in this level (all are constructible; an arbitrary ltx section with a
	// `class` line is not, e.g. config templates assert in the entity constructor) plus the avatar section.
	// ponytail: coverage = what the level spawned; a section that never occurs in l01_escape is not covered.
	xr_set<xr_string> uniq;
	uniq.insert("mp_avatar");
	if (ai().get_alife())
		for (auto& kv : ai().alife().objects().objects())
			if (kv.second) uniq.insert(kv.second->s_name.c_str());
	xr_vector<xr_string> names;
	for (const xr_string& u : uniq) names.push_back(u);

	for (const xr_string& name : names)
	{
		CSE_Abstract* a = F_entity_Create(name.c_str());
		if (!a) continue;
		const char* cls = rt_class(a);
		if (!cls)
		{
			F_entity_Destroy(a);
			continue;
		}
		++tested;
		++per_class[cls];

		// distinctive state so a field that is dropped (or swapped with another) shows up
		if (E_is_avatar(cls)) a->set_name_replace("mp_avatar_rt"); // the worker script patch (se_actor) keys on this name
		a->ID = 1234;
		a->ID_Parent = 0xffff;
		a->o_Position.set(12.5f, -3.25f, 77.75f);
		a->o_Angle.set(0.1f, 0.2f, 0.3f);
		if (CSE_ALifeCreatureAbstract* c = a->cast_creature_abstract())
		{
			c->set_health(0.625f);
			c->o_model = 1.5f;
			c->o_torso.yaw = 0.25f;
			c->o_torso.pitch = -0.125f;
		}

		// 1) worker packet P1 from a fresh entity, 2) mirror reads it (E2) and re-serialises P2, 3) a second read (E3) re-serialises P3.
		// FAIL: a reader that leaves bytes unread, a lost position/id, or P2 != P3 (the wire form is not a fixed point: a field is
		// dropped, reordered or re-derived on every hop). P1 != P2 is only counted (`norm`): the first read may fill defaults
		// (e.g. a random character profile), which is expected and not replication loss.
		NET_Packet p1, p2, p3;
		bool ok = true;
		const char* why = "";
		try
		{
			rt_write(a, p1);
			CSE_Abstract* b = F_entity_Create(a->s_name.c_str());
			CSE_Abstract* c = F_entity_Create(a->s_name.c_str());
			if (!b || !c)
			{
				ok = false;
				why = "factory returned null for the replica";
			}
			else
			{
				b->Spawn_Read(p1);
				if (b->s_flags.is(M_SPAWN_UPDATE)) b->UPDATE_Read(p1);
				if (brk && !xr_strcmp(break_class, cls)) b->o_Position.x += 1.f; // negative control: the replica of this class loses its position
				if (p1.r_pos != p1.B.count) { ok = false; why = "reader did not consume the whole packet (P1)"; }
				rt_write(b, p2);
				if (p1.B.count != p2.B.count || memcmp(p1.B.data, p2.B.data, p1.B.count) != 0) ++per_class_norm[cls];
				c->Spawn_Read(p2);
				if (c->s_flags.is(M_SPAWN_UPDATE)) c->UPDATE_Read(p2);
				if (ok && p2.r_pos != p2.B.count) { ok = false; why = "reader did not consume the whole packet (P2)"; }
				rt_write(c, p3);
				if (ok && (p2.B.count != p3.B.count || memcmp(p2.B.data, p3.B.data, p2.B.count) != 0)) { ok = false; why = "wire form is not a fixed point (P2 != P3)"; }
				if (ok && (!b->o_Position.similar(a->o_Position) || b->ID != a->ID)) { ok = false; why = "position or id lost"; }
			}
			if (b) F_entity_Destroy(b);
			if (c) F_entity_Destroy(c);
		}
		catch (...)
		{
			ok = false;
			why = "exception";
		}
		if (!ok)
		{
			++failed;
			++per_class_fail[cls];
			if (shown++ < 25) Msg("! [mp] rt-test FAIL %s (%s): %s (P1 %u, P2 %u, P3 %u bytes)", name.c_str(), cls, why, p1.B.count, p2.B.count, p3.B.count);
		}
		F_entity_Destroy(a);
	}
	for (auto& kv : per_class)
		Msg("[mp] rt-test class %-8s sections=%d failed=%d first-read-normalised=%d", kv.first.c_str(), kv.second, per_class_fail[kv.first], per_class_norm[kv.first]);
	Msg("[mp] rt-test RESULT %s tested=%d failed=%d", failed || !tested ? "FAIL" : "PASS", tested, failed);
}
