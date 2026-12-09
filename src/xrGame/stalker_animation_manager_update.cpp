////////////////////////////////////////////////////////////////////////////
//	Module 		: stalker_animation_manager_update.cpp
//	Created 	: 25.02.2003
//  Modified 	: 13.12.2006
//	Author		: Dmitriy Iassenev
//	Description : Stalker animation manager update cycle
////////////////////////////////////////////////////////////////////////////

#include "pch_script.h"
#include "stalker_animation_manager.h"
#include "ai/stalker/ai_stalker.h"
#include "game_object_space.h"
#include "script_callback_ex.h"
#include "profiler.h"
#include "stalker_movement_manager_smart_cover.h"
#include "Inventory.h"
#include "weapon.h"

void CStalkerAnimationManager::play_delayed_callbacks()
{
	if (m_call_script_callback)
	{
		m_call_script_callback = false;
		object().callback(GameObject::eScriptAnimation)();
		return;
	}

	if (m_call_global_callback)
	{
		m_call_global_callback = false;
		if (m_global_callback)
			m_global_callback();
		return;
	}
}

IC bool CStalkerAnimationManager::script_callback() const
{
	if (script_animations().empty())
		return (false);

	return (object().callback(GameObject::eScriptAnimation));
}

IC bool CStalkerAnimationManager::need_update() const
{
	if (script_callback())
		return (true);

	return (non_script_need_update());
}

IC void CStalkerAnimationManager::update_tracks()
{
	if (!need_update())
		return;

	m_skeleton_animated->UpdateTracks();
}

#ifdef USE_HEAD_BONE_PART_FAKE
IC void CStalkerAnimationManager::play_script_impl()
{
	clear_unsafe_callbacks();
	global().reset();
	torso().reset();
	legs().reset();

	const CStalkerAnimationScript& selected = assign_script_animation();
	script().animation(selected.animation());
	if (selected.use_movement_controller())
	{
		script().target_matrix(selected.transform(object()));
		if (m_start_new_script_animation)
		{
			m_start_new_script_animation = false;
			if (selected.has_transform() && object().animation_movement())
				object().destroy_anim_mov_ctrl();
		}
	}

	script().play(
		m_skeleton_animated,
		script_play_callback,
		selected.use_movement_controller(),
		selected.local_animation(),
		false,
		m_script_bone_part_mask
	);

	head().animation(assign_head_animation());
	head().play(m_skeleton_animated, head_play_callback, false, false);
}
#else // USE_HEAD_BONE_PART_FAKE
IC	void CStalkerAnimationManager::play_script_impl			()
{
    clear_unsafe_callbacks	();
    global().reset			();
    head().reset			();
    torso().reset			();
    legs().reset			();

    const CStalkerAnimationScript	&selected = assign_script_animation();
    script().animation		(selected.animation());
    script().play			(
        m_skeleton_animated,
        script_play_callback,
        selected.use_movement_controller(),
        selected.local_animation(),
        false,
        m_script_bone_part_mask
        );
}
#endif // USE_HEAD_BONE_PART_FAKE

bool CStalkerAnimationManager::play_script()
{
	if (script_animations().empty())
	{
		m_start_new_script_animation = false;
		script().reset();
		return (false);
	}

	play_script_impl();

	return (true);
}

#ifdef USE_HEAD_BONE_PART_FAKE
IC void CStalkerAnimationManager::play_global_impl(const MotionID& animation, bool const& animation_movement_controller)
{
	torso().reset();
	legs().reset();

	global().animation(animation);
	global().play(
		m_skeleton_animated,
		global_play_callback,
		animation_movement_controller,
		true,
		false,
		m_script_bone_part_mask,
		true
	);

	if (m_global_modifier)
		m_global_modifier(global().blend());

	head().animation(assign_head_animation());
	head().play(m_skeleton_animated, head_play_callback, false, false);
}
#else // USE_HEAD_BONE_PART_FAKE
IC	void CStalkerAnimationManager::play_global_impl			(const MotionID &animation, bool const &animation_movement_controller)
{
    head().reset			();
    torso().reset			();
    legs().reset			();

    global().animation		(animation);
    global().play			(m_skeleton_animated,global_play_callback,false,false,false);
}
#endif // USE_HEAD_BONE_PART_FAKE

bool CStalkerAnimationManager::play_global()
{
	bool animation_movement_controller = false;
	const MotionID& global_animation = assign_global_animation(animation_movement_controller);
	if (!global_animation)
	{
		clear_unsafe_callbacks();
		global().reset();
		return (false);
	}

	play_global_impl(global_animation, animation_movement_controller);

	return (true);
}

IC void CStalkerAnimationManager::play_head()
{
	head().animation(assign_head_animation());
	head().play(m_skeleton_animated, head_play_callback, false, false);
}

IC void CStalkerAnimationManager::play_torso()
{
	torso().animation(assign_torso_animation());
	torso().play(m_skeleton_animated, torso_play_callback, false, false);
}

void CStalkerAnimationManager::play_legs()
{
	float speed = 0.f;
	bool first_time = !legs().animation();
	bool result = legs().animation(assign_legs_animation());

	if (!first_time && !result && legs().blend())
	{
		float amount = legs().blend()->blendAmount;
		m_previous_speed = (m_target_speed - m_previous_speed) * amount + m_previous_speed;
	}

	legs().play(m_skeleton_animated, legs_play_callback, false, false, !fis_zero(m_target_speed));

	if (result && legs().blend())
	{
		float amount = legs().blend()->blendAmount;
		speed = (m_target_speed - m_previous_speed) * amount + m_previous_speed;
	}

	if (fis_zero(speed))
		return;

	if (!legs().blend())
		return;

	object().movement().setup_speed_from_animation(speed);
}

void CStalkerAnimationManager::update_impl()
{
	if (!object().g_Alive())
		return;

	update_tracks();
	play_delayed_callbacks();
#ifdef HOLDERCUSTOM_NEW
	if (object().Holder())
		return;
#endif

	if (play_script())
		return;

	if (play_global())
		return;

	play_head();
	play_torso();
	play_legs();

	torso().synchronize(m_skeleton_animated, m_legs);
}

void CStalkerAnimationManager::update()
{
	START_PROFILE("stalker/client_update/animations", PROF_CAT(Animation))
		try
		{
			update_impl();
		}
		catch (...)
		{
			Msg("! error in stalker [%s], profile [%s] with visual [%s]",
				object().cNameSect().c_str(),
				object().cast_inventory_owner()->CharacterInfo().GetSpecificCharacterId().c_str(),
				object().cNameVisual().c_str());

			for (auto& invItem : m_object->cast_inventory_owner()->m_inventory->m_all)
			{
				Msg("# Inventory item: [%s] - %s", invItem->m_section_id.c_str(), invItem->m_name.c_str());
			}

			/* avo: prevent game from crashing */
			global().reset();
			head().reset();
			torso().reset();
			legs().reset();
			return;
			//throw;
			/* avo: end */
		}
	STOP_PROFILE
}

// mp: per-render-frame animation dump for the mirror (console: mp_animlog <id> <seconds>)
#include "../Include/xrRender/Kinematics.h"
#include "CharacterPhysicsSupport.h"
#include "PHMovementControl.h"
void CStalkerAnimationManager::mp_log() const
{
	CAI_Stalker& o = object();
	IKinematics* k = smart_cast<IKinematics*>(o.Visual());
	static u16 bl = 0, br = 0; static IKinematics* kk = 0;
	if (kk != k) { kk = k; bl = k->LL_BoneID("bip01_l_foot"); br = k->LL_BoneID("bip01_r_foot"); }
	Fvector fl, fr;
	o.XFORM().transform_tiny(fl, k->LL_GetTransform(bl).c);
	o.XFORM().transform_tiny(fr, k->LL_GetTransform(br).c);
	auto b = [](const CStalkerAnimationPair& p, char* out) {
		CBlend* c = p.blend();
		if (!p.animation().valid() || !c) { sprintf(out, "-"); return; }
		sprintf(out, "%u/%u t=%.3f/%.3f spd=%.2f w=%.2f", (u32)p.animation().slot, (u32)p.animation().idx, c->timeCurrent, c->timeTotal, c->speed, c->blendAmount);
	};
	char l[96], t[96], h[96], g[96];
	b(m_legs, l); b(m_torso, t); b(m_head, h); b(m_global, g);
	stalker_movement_manager_smart_cover& m = o.movement();
	CWeapon* wp = smart_cast<CWeapon*>(o.inventory().ActiveItem());
	Msg("[animlog] id=%u t=%u wst=%d wsub=%d ammo=%d f=%u dt=%.4f legs[%s] torso[%s] head[%s] glob[%s] standing=%d phys_spd=%.2f mspeed=%.2f tgt=%.2f mt=%d bs=%d ms=%d dir=%d pos=(%.3f,%.3f) footL=(%.3f,%.3f,%.3f) footR=(%.3f,%.3f,%.3f) ymod=%.2f",
	    o.ID(), Device.dwTimeGlobal, wp ? (int)wp->GetState() : -1, wp ? (int)wp->GetReloadState() : -1, wp ? wp->GetAmmoElapsed() : -1, Device.dwFrame, Device.fTimeDelta, l, t, h, g, (int)standing(), m.speed(o.character_physics_support()->movement()), m.speed(), m_target_speed,
	    (int)m.movement_type(), (int)m.body_state(), (int)m.mental_state(), (int)m_current_direction, o.Position().x, o.Position().z, fl.x, fl.y, fl.z, fr.x, fr.y, fr.z, 0.f);
	{ static u32 ft; if (Device.dwTimeGlobal - ft > 1000) { ft = Device.dwTimeGlobal; FlushLog(); } }
}
