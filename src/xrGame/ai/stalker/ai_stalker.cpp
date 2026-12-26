////////////////////////////////////////////////////////////////////////////
//	Module 		: ai_stalker.cpp
//	Created 	: 25.02.2003
//  Modified 	: 25.02.2003
//	Author		: Dmitriy Iassenev
//	Description : AI Behaviour for monster "Stalker"
////////////////////////////////////////////////////////////////////////////

#include "pch_script.h"
#include "ai_stalker.h"
#include "../../../xrCore/mp_systime.h"
#include "../ai_monsters_misc.h"
#include "../../weapon.h"
#include "../../hit.h"
#include "../../phdestroyable.h"
#include "../../CharacterPhysicsSupport.h"
#include "../../script_entity_action.h"
#include "../../game_level_cross_table.h"
#include "../../game_graph.h"
#include "../../inventory.h"
#include "../../artefact.h"
#include "../../phmovementcontrol.h"
#include "../../../xrServerEntities/xrserver_objects_alife_monsters.h"
#include "../../cover_evaluators.h"
#include "../../xrserver.h"
#include "../../xr_level_controller.h"
#include "../../../Include/xrRender/Kinematics.h"
#include "../../../xrServerEntities/character_info.h"
#include "../../actor.h"
#include "../../relation_registry.h"
#include "../../stalker_animation_manager.h"
#include "../../stalker_planner.h"
#include "../../script_game_object.h"
#include "../../detail_path_manager.h"
#include "../../agent_manager.h"
#include "../../agent_corpse_manager.h"
#include "../../object_handler_planner.h"
#include "../../object_handler_space.h"
#include "../../memory_manager.h"
#include "../../sight_manager.h"
#include "../../ai_object_location.h"
#include "../../stalker_movement_manager_smart_cover.h"
#include "../../entitycondition.h"
#include "../../../xrServerEntities/script_engine.h"
#include "ai_stalker_impl.h"
#include "../../sound_player.h"
#include "../../stalker_sound_data.h"
#include "../../stalker_sound_data_visitor.h"
#include "ai_stalker_space.h"
#include "../../mt_config.h"
#include "../../effectorshot.h"
#include "../../visual_memory_manager.h"
#include "../../enemy_manager.h"
#include "../../../xrServerEntities/alife_human_brain.h"
#include "profiler.h"
#include "../../BoneProtections.h"
#include "../../stalker_animation_names.h"
#include "../../stalker_decision_space.h"
#include "../../agent_member_manager.h"
#include "../../location_manager.h"
#include "smart_cover_animation_selector.h"
#include "smart_cover_animation_planner.h"
#include "smart_cover_planner_target_selector.h"
#include "../../../xrEngine/CameraBase.h"

#ifdef DEBUG
#	include "../../alife_simulator.h"
#	include "../../alife_object_registry.h"
#	include "../../level.h"
#	include "../../map_location.h"
#	include "../../map_manager.h"
#endif // DEBUG

using namespace StalkerSpace;

extern int g_AI_inactive_time;

// Console cvar g_ai_unlimited_ammo gates the stalker infinite-ammo path. Default 1 = vanilla.
int g_ai_unlimited_ammo = 1;

CAI_Stalker::CAI_Stalker() :
	m_sniper_update_rate(false),
	m_sniper_fire_mode(false),
	m_aim_min_speed(-1.f),
	m_aim_min_angle(-1.f),
	m_aim_max_angle(-1.f),
	m_aim_predict_time(-1.f),
	m_fire_queue_size_k(-1.f),
	m_fire_queue_interval_k(-1.f),
	m_take_items_enabled(true),
	m_death_sound_enabled(true),
	m_movement_hold(false)
{
	m_pPhysics_support = NULL;
	m_animation_manager = NULL;
	m_brain = NULL;
	m_sight_manager = NULL;
	m_weapon_shot_effector = NULL;
	m_sound_user_data_visitor = 0;
	m_movement_manager = 0;
	m_group_behaviour = true;
	m_boneHitProtection = NULL;
	m_power_fx_factor = flt_max;
	m_wounded = false;
#ifdef DEBUG
	m_debug_planner					= 0;
	m_dbg_hud_draw					= false;
#endif // DEBUG
	m_registered_in_combat_on_migration = false;

	m_anomaly_detect_start_time = 0;
	m_anomaly_detect_suppress_until = 0;

	// LookAtActor feature
	savedOrientation.set(0.f, 0.f, 0.f);
	dTimeFSeen = Device.dwTimeGlobal + 1000;
	dTimeNfSeen = Device.dwTimeGlobal + 1000;

#ifdef HOLDERCUSTOM_NEW
	m_holder = nullptr;
#endif
}

CAI_Stalker::~CAI_Stalker()
{
	xr_delete(m_pPhysics_support);
	xr_delete(m_animation_manager);
	xr_delete(m_brain);
	xr_delete(m_sight_manager);
	xr_delete(m_weapon_shot_effector);
	xr_delete(m_sound_user_data_visitor);
}

void CAI_Stalker::reinit()
{
	CObjectHandler::reinit(this);
	sight().reinit();
	CCustomMonster::reinit();
	animation().reinit();
	//	movement().reinit				();

	//загрузка спецевической звуковой схемы для сталкера согласно m_SpecificCharacter
	sound().sound_prefix(SpecificCharacter().sound_voice_prefix());

#ifdef DEBUG_MEMORY_MANAGER
	size_t								start = 0;
	if (g_bMEMO)
		start						= Memory.mem_usage();
#endif // DEBUG_MEMORY_MANAGER

	LoadSounds(*cNameSect());

#ifdef DEBUG_MEMORY_MANAGER
	if (g_bMEMO)
		Msg					("CAI_Stalker::LoadSounds() : %lld",Memory.mem_usage() - start);
#endif // DEBUG_MEMORY_MANAGER

	m_pPhysics_support->in_Init();

	m_best_item_to_kill = 0;
	m_best_item_value = 0.f;
	m_best_ammo = 0;
	m_best_found_item_to_kill = 0;
	m_best_found_ammo = 0;
	m_item_actuality = false;
	m_sell_info_actuality = false;

	m_ce_close = xr_new<CCoverEvaluatorCloseToEnemy>(&movement().restrictions());
	m_ce_far = xr_new<CCoverEvaluatorFarFromEnemy>(&movement().restrictions());
	m_ce_best = xr_new<CCoverEvaluatorBest>(&movement().restrictions());
	m_ce_angle = xr_new<CCoverEvaluatorAngle>(&movement().restrictions());
	m_ce_safe = xr_new<CCoverEvaluatorSafe>(&movement().restrictions());
	m_ce_ambush = xr_new<CCoverEvaluatorAmbush>(&movement().restrictions());

	m_ce_close->set_inertia(3000);
	m_ce_far->set_inertia(3000);
	m_ce_best->set_inertia(1000);
	m_ce_angle->set_inertia(5000);
	m_ce_safe->set_inertia(1000);
	m_ce_ambush->set_inertia(3000);

	m_can_kill_enemy = false;
	m_can_kill_member = false;
	m_pick_distance = 0.f;
	m_pick_frame_id = 0;

	m_weapon_shot_random_seed = s32(Level().timeServer_Async());

	m_best_cover = 0;
	m_best_cover_actual = false;
	m_best_cover_value = flt_max;

	m_throw_actual = false;
	m_computed_object_position = Fvector().set(flt_max,flt_max,flt_max);
	m_computed_object_direction = Fvector().set(flt_max,flt_max,flt_max);

	m_throw_target_position = Fvector().set(flt_max,flt_max,flt_max);
	m_throw_ignore_object = 0;

	m_throw_position = Fvector().set(flt_max,flt_max,flt_max);
	m_throw_velocity = Fvector().set(flt_max,flt_max,flt_max);

	m_throw_collide_position = Fvector().set(flt_max,flt_max,flt_max);
	m_throw_enabled = false;

	m_last_throw_time = 0;

	m_can_throw_grenades = true;
	m_throw_time_interval = 20000;

	brain().CStalkerPlanner::m_storage.set_property(StalkerDecisionSpace::eWorldPropertyCriticallyWounded, false);

	{
		m_critical_wound_weights.clear();
		//		LPCSTR							weights = pSettings->r_string(cNameSect(),"critical_wound_weights");
		LPCSTR weights = SpecificCharacter().critical_wound_weights();
		string16 temp;
		for (int i = 0, n = _GetItemCount(weights); i < n; ++i)
			m_critical_wound_weights.push_back((float)atof(_GetItem(weights, i, temp)));
	}

	m_update_rotation_on_frame = false;
}

void CAI_Stalker::LoadSounds(LPCSTR section)
{
	LPCSTR head_bone_name = pSettings->r_string(section, "bone_head");
	sound().add(pSettings->r_string(section, "sound_death"), 100, SOUND_TYPE_MONSTER_DYING, 0,
	            u32(eStalkerSoundMaskDie), eStalkerSoundDie, head_bone_name, xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_anomaly_death"), 100, SOUND_TYPE_MONSTER_DYING, 0,
	            u32(eStalkerSoundMaskDieInAnomaly), eStalkerSoundDieInAnomaly, head_bone_name, 0);
	sound().add(pSettings->r_string(section, "sound_hit"), 100, SOUND_TYPE_MONSTER_INJURING, 1,
	            u32(eStalkerSoundMaskInjuring), eStalkerSoundInjuring, head_bone_name, xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_friendly_fire"), 100, SOUND_TYPE_MONSTER_INJURING, 1,
	            u32(eStalkerSoundMaskInjuringByFriend), eStalkerSoundInjuringByFriend, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_panic_human"), 100, SOUND_TYPE_MONSTER_TALKING, 2,
	            u32(eStalkerSoundMaskPanicHuman), eStalkerSoundPanicHuman, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_panic_monster"), 100, SOUND_TYPE_MONSTER_TALKING, 2,
	            u32(eStalkerSoundMaskPanicMonster), eStalkerSoundPanicMonster, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_grenade_alarm"), 100, SOUND_TYPE_MONSTER_TALKING, 3,
	            u32(eStalkerSoundMaskGrenadeAlarm), eStalkerSoundGrenadeAlarm, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_friendly_grenade_alarm"), 100, SOUND_TYPE_MONSTER_TALKING, 3,
	            u32(eStalkerSoundMaskFriendlyGrenadeAlarm), eStalkerSoundFriendlyGrenadeAlarm, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_tolls"), 100, SOUND_TYPE_MONSTER_TALKING, 4,
	            u32(eStalkerSoundMaskTolls), eStalkerSoundTolls, head_bone_name, xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_wounded"), 100, SOUND_TYPE_MONSTER_TALKING, 4,
	            u32(eStalkerSoundMaskWounded), eStalkerSoundWounded, head_bone_name, xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_alarm"), 100, SOUND_TYPE_MONSTER_TALKING, 5,
	            u32(eStalkerSoundMaskAlarm), eStalkerSoundAlarm, head_bone_name, xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_attack_no_allies"), 100, SOUND_TYPE_MONSTER_TALKING, 5,
	            u32(eStalkerSoundMaskAttackNoAllies), eStalkerSoundAttackNoAllies, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_attack_allies_single_enemy"), 100, SOUND_TYPE_MONSTER_TALKING, 5,
	            u32(eStalkerSoundMaskAttackAlliesSingleEnemy), eStalkerSoundAttackAlliesSingleEnemy, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_attack_allies_several_enemies"), 100, SOUND_TYPE_MONSTER_TALKING, 5,
	            u32(eStalkerSoundMaskAttackAlliesSeveralEnemies), eStalkerSoundAttackAlliesSeveralEnemies,
	            head_bone_name, xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_backup"), 100, SOUND_TYPE_MONSTER_TALKING, 5,
	            u32(eStalkerSoundMaskBackup), eStalkerSoundBackup, head_bone_name, xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_detour"), 100, SOUND_TYPE_MONSTER_TALKING, 5,
	            u32(eStalkerSoundMaskDetour), eStalkerSoundDetour, head_bone_name, xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_search1_no_allies"), 100, SOUND_TYPE_MONSTER_TALKING, 5,
	            u32(eStalkerSoundMaskSearch1NoAllies), eStalkerSoundSearch1NoAllies, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_search1_with_allies"), 100, SOUND_TYPE_MONSTER_TALKING, 5,
	            u32(eStalkerSoundMaskSearch1WithAllies), eStalkerSoundSearch1WithAllies, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_enemy_lost_no_allies"), 100, SOUND_TYPE_MONSTER_TALKING, 5,
	            u32(eStalkerSoundMaskEnemyLostNoAllies), eStalkerSoundEnemyLostNoAllies, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_enemy_lost_with_allies"), 100, SOUND_TYPE_MONSTER_TALKING, 5,
	            u32(eStalkerSoundMaskEnemyLostWithAllies), eStalkerSoundEnemyLostWithAllies, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_humming"), 100, SOUND_TYPE_MONSTER_TALKING, 6,
	            u32(eStalkerSoundMaskHumming), eStalkerSoundHumming, head_bone_name, 0);
	sound().add(pSettings->r_string(section, "sound_need_backup"), 100, SOUND_TYPE_MONSTER_TALKING, 4,
	            u32(eStalkerSoundMaskNeedBackup), eStalkerSoundNeedBackup, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_running_in_danger"), 100, SOUND_TYPE_MONSTER_TALKING, 6,
	            u32(eStalkerSoundMaskMovingInDanger), eStalkerSoundRunningInDanger, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	//	sound().add						(pSettings->r_string(section,"sound_walking_in_danger"),			100, SOUND_TYPE_MONSTER_TALKING,	6, u32(eStalkerSoundMaskMovingInDanger),			eStalkerSoundWalkingInDanger,			head_bone_name, xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_kill_wounded"), 100, SOUND_TYPE_MONSTER_TALKING, 5,
	            u32(eStalkerSoundMaskKillWounded), eStalkerSoundKillWounded, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_enemy_critically_wounded"), 100, SOUND_TYPE_MONSTER_TALKING, 4,
	            u32(eStalkerSoundMaskEnemyCriticallyWounded), eStalkerSoundEnemyCriticallyWounded, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_enemy_killed_or_wounded"), 100, SOUND_TYPE_MONSTER_TALKING, 4,
	            u32(eStalkerSoundMaskEnemyKilledOrWounded), eStalkerSoundEnemyKilledOrWounded, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
	sound().add(pSettings->r_string(section, "sound_throw_grenade"), 100, SOUND_TYPE_MONSTER_TALKING, 5,
	            u32(eStalkerSoundMaskKillWounded), eStalkerSoundThrowGrenade, head_bone_name,
	            xr_new<CStalkerSoundData>(this));
}

void CAI_Stalker::reload(LPCSTR section)
{
#ifdef DEBUG_MEMORY_MANAGER
	size_t									start = 0;
	if (g_bMEMO)
		start							= Memory.mem_usage();
#endif // DEBUG_MEMORY_MANAGER

	brain().setup(this);

#ifdef DEBUG_MEMORY_MANAGER
	if (g_bMEMO)
		Msg					("brain().setup() : %lld",Memory.mem_usage() - start);
#endif // DEBUG_MEMORY_MANAGER

	CCustomMonster::reload(section);
	if (!already_dead())
		CStepManager::reload(section);

	//	if (!already_dead())
	CObjectHandler::reload(section);

	if (!already_dead())
		sight().reload(section);

	if (!already_dead())
		movement().reload(section);

	m_disp_walk_stand = pSettings->r_float(section, "disp_walk_stand");
	m_disp_walk_crouch = pSettings->r_float(section, "disp_walk_crouch");
	m_disp_run_stand = pSettings->r_float(section, "disp_run_stand");
	m_disp_run_crouch = pSettings->r_float(section, "disp_run_crouch");
	m_disp_stand_stand = pSettings->r_float(section, "disp_stand_stand");
	m_disp_stand_crouch = pSettings->r_float(section, "disp_stand_crouch");
	m_disp_stand_stand_zoom = pSettings->r_float(section, "disp_stand_stand_zoom");
	m_disp_stand_crouch_zoom = pSettings->r_float(section, "disp_stand_crouch_zoom");

	m_can_select_weapon = true;

	LPCSTR queue_sect = pSettings->r_string(*cNameSect(), "fire_queue_section");
	if (xr_strcmp(queue_sect, "") && pSettings->section_exist(queue_sect))
	{
		m_pstl_min_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "pstl_min_queue_size_far", 1);
		m_pstl_max_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "pstl_max_queue_size_far", 1);
		m_pstl_min_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "pstl_min_queue_interval_far",
		                                               1000);
		m_pstl_max_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "pstl_max_queue_interval_far",
		                                               1250);

		m_pstl_min_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "pstl_min_queue_size_medium", 2);
		m_pstl_max_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "pstl_max_queue_size_medium", 4);
		m_pstl_min_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect,
		                                                  "pstl_min_queue_interval_medium", 750);
		m_pstl_max_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect,
		                                                  "pstl_max_queue_interval_medium", 1000);

		m_pstl_min_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "pstl_min_queue_size_close", 3);
		m_pstl_max_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "pstl_max_queue_size_close", 5);
		m_pstl_min_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "pstl_min_queue_interval_close",
		                                                 500);
		m_pstl_max_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "pstl_max_queue_interval_close",
		                                                 750);


		m_shtg_min_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "shtg_min_queue_size_far", 1);
		m_shtg_max_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "shtg_max_queue_size_far", 1);
		m_shtg_min_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "shtg_min_queue_interval_far",
		                                               1250);
		m_shtg_max_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "shtg_max_queue_interval_far",
		                                               1500);

		m_shtg_min_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "shtg_min_queue_size_medium", 1);
		m_shtg_max_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "shtg_max_queue_size_medium", 1);
		m_shtg_min_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect,
		                                                  "shtg_min_queue_interval_medium", 750);
		m_shtg_max_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect,
		                                                  "shtg_max_queue_interval_medium", 1250);

		m_shtg_min_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "shtg_min_queue_size_close", 1);
		m_shtg_max_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "shtg_max_queue_size_close", 1);
		m_shtg_min_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "shtg_min_queue_interval_close",
		                                                 500);
		m_shtg_max_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "shtg_max_queue_interval_close",
		                                                 1000);


		m_snp_min_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "snp_min_queue_size_far", 1);
		m_snp_max_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "snp_max_queue_size_far", 1);
		m_snp_min_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "snp_min_queue_interval_far", 3000);
		m_snp_max_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "snp_max_queue_interval_far", 4000);

		m_snp_min_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "snp_min_queue_size_medium", 1);
		m_snp_max_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "snp_max_queue_size_medium", 1);
		m_snp_min_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "snp_min_queue_interval_medium",
		                                                 3000);
		m_snp_max_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "snp_max_queue_interval_medium",
		                                                 4000);

		m_snp_min_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "snp_min_queue_size_close", 1);
		m_snp_max_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "snp_max_queue_size_close", 1);
		m_snp_min_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "snp_min_queue_interval_close",
		                                                3000);
		m_snp_max_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "snp_max_queue_interval_close",
		                                                4000);

		m_mchg_min_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "mchg_min_queue_size_far", 1);
		m_mchg_max_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "mchg_max_queue_size_far", 6);
		m_mchg_min_queue_interval_far =
			READ_IF_EXISTS(pSettings, r_u32, queue_sect, "mchg_min_queue_interval_far", 500);
		m_mchg_max_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "mchg_max_queue_interval_far",
		                                               1000);

		m_mchg_min_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "mchg_min_queue_size_medium", 4);
		m_mchg_max_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "mchg_max_queue_size_medium", 6);
		m_mchg_min_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect,
		                                                  "mchg_min_queue_interval_medium", 500);
		m_mchg_max_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect,
		                                                  "mchg_max_queue_interval_medium", 750);

		m_mchg_min_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "mchg_min_queue_size_close", 4);
		m_mchg_max_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "mchg_max_queue_size_close", 10);
		m_mchg_min_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "mchg_min_queue_interval_close",
		                                                 300);
		m_mchg_max_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "mchg_max_queue_interval_close",
		                                                 500);


		m_auto_min_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "auto_min_queue_size_far", 1);
		m_auto_max_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "auto_max_queue_size_far", 6);
		m_auto_min_queue_interval_far =
			READ_IF_EXISTS(pSettings, r_u32, queue_sect, "auto_min_queue_interval_far", 500);
		m_auto_max_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "auto_max_queue_interval_far",
		                                               1000);

		m_auto_min_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "auto_min_queue_size_medium", 4);
		m_auto_max_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "auto_max_queue_size_medium", 6);
		m_auto_min_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect,
		                                                  "auto_min_queue_interval_medium", 500);
		m_auto_max_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, queue_sect,
		                                                  "auto_max_queue_interval_medium", 750);

		m_auto_min_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "auto_min_queue_size_close", 4);
		m_auto_max_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "auto_max_queue_size_close", 10);
		m_auto_min_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "auto_min_queue_interval_close",
		                                                 300);
		m_auto_max_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, queue_sect, "auto_max_queue_interval_close",
		                                                 500);


		//		m_pstl_queue_fire_dist_close		= READ_IF_EXISTS(pSettings,r_float,queue_sect,"pstl_queue_fire_dist_close", 15.0f);
		m_pstl_queue_fire_dist_med = READ_IF_EXISTS(pSettings, r_float, queue_sect, "pstl_queue_fire_dist_med", 15.0f);
		m_pstl_queue_fire_dist_far = READ_IF_EXISTS(pSettings, r_float, queue_sect, "pstl_queue_fire_dist_far", 30.0f);
		//		m_shtg_queue_fire_dist_close		= READ_IF_EXISTS(pSettings,r_float,queue_sect,"shtg_queue_fire_dist_close", 15.0f);
		m_shtg_queue_fire_dist_med = READ_IF_EXISTS(pSettings, r_float, queue_sect, "shtg_queue_fire_dist_med", 15.0f);
		m_shtg_queue_fire_dist_far = READ_IF_EXISTS(pSettings, r_float, queue_sect, "shtg_queue_fire_dist_far", 30.0f);
		//		m_snp_queue_fire_dist_close			= READ_IF_EXISTS(pSettings,r_float,queue_sect,"snp_queue_fire_dist_close", 15.0f);
		m_snp_queue_fire_dist_med = READ_IF_EXISTS(pSettings, r_float, queue_sect, "snp_queue_fire_dist_med", 15.0f);
		m_snp_queue_fire_dist_far = READ_IF_EXISTS(pSettings, r_float, queue_sect, "snp_queue_fire_dist_far", 30.0f);
		//		m_mchg_queue_fire_dist_close			= READ_IF_EXISTS(pSettings,r_float,queue_sect,"mchg_queue_fire_dist_close", 15.0f);
		m_mchg_queue_fire_dist_med = READ_IF_EXISTS(pSettings, r_float, queue_sect, "mchg_queue_fire_dist_med", 15.0f);
		m_mchg_queue_fire_dist_far = READ_IF_EXISTS(pSettings, r_float, queue_sect, "mchg_queue_fire_dist_far", 30.0f);
		//		m_auto_queue_fire_dist_close		= READ_IF_EXISTS(pSettings,r_float,queue_sect,"auto_queue_fire_dist_close", 15.0f);
		m_auto_queue_fire_dist_med = READ_IF_EXISTS(pSettings, r_float, queue_sect, "auto_queue_fire_dist_med", 15.0f);
		m_auto_queue_fire_dist_far = READ_IF_EXISTS(pSettings, r_float, queue_sect, "auto_queue_fire_dist_far", 30.0f);
	}
	else
	{
		m_pstl_min_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "pstl_min_queue_size_far", 1);
		m_pstl_max_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "pstl_max_queue_size_far", 1);
		m_pstl_min_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "pstl_min_queue_interval_far",
		                                               1000);
		m_pstl_max_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "pstl_max_queue_interval_far",
		                                               1250);

		m_pstl_min_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "pstl_min_queue_size_medium", 2);
		m_pstl_max_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "pstl_max_queue_size_medium", 4);
		m_pstl_min_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                  "pstl_min_queue_interval_medium", 750);
		m_pstl_max_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                  "pstl_max_queue_interval_medium", 1000);

		m_pstl_min_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "pstl_min_queue_size_close", 3);
		m_pstl_max_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "pstl_max_queue_size_close", 5);
		m_pstl_min_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                 "pstl_min_queue_interval_close", 500);
		m_pstl_max_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                 "pstl_max_queue_interval_close", 750);


		m_shtg_min_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "shtg_min_queue_size_far", 1);
		m_shtg_max_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "shtg_max_queue_size_far", 1);
		m_shtg_min_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "shtg_min_queue_interval_far",
		                                               1250);
		m_shtg_max_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "shtg_max_queue_interval_far",
		                                               1500);

		m_shtg_min_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "shtg_min_queue_size_medium", 1);
		m_shtg_max_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "shtg_max_queue_size_medium", 1);
		m_shtg_min_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                  "shtg_min_queue_interval_medium", 750);
		m_shtg_max_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                  "shtg_max_queue_interval_medium", 1250);

		m_shtg_min_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "shtg_min_queue_size_close", 1);
		m_shtg_max_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "shtg_max_queue_size_close", 1);
		m_shtg_min_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                 "shtg_min_queue_interval_close", 500);
		m_shtg_max_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                 "shtg_max_queue_interval_close", 1000);


		m_snp_min_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "snp_min_queue_size_far", 1);
		m_snp_max_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "snp_max_queue_size_far", 1);
		m_snp_min_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "snp_min_queue_interval_far",
		                                              3000);
		m_snp_max_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "snp_max_queue_interval_far",
		                                              4000);

		m_snp_min_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "snp_min_queue_size_medium", 1);
		m_snp_max_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "snp_max_queue_size_medium", 1);
		m_snp_min_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                 "snp_min_queue_interval_medium", 3000);
		m_snp_max_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                 "snp_max_queue_interval_medium", 4000);

		m_snp_min_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "snp_min_queue_size_close", 1);
		m_snp_max_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "snp_max_queue_size_close", 1);
		m_snp_min_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "snp_min_queue_interval_close",
		                                                3000);
		m_snp_max_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "snp_max_queue_interval_close",
		                                                4000);

		m_mchg_min_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "mchg_min_queue_size_far", 1);
		m_mchg_max_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "mchg_max_queue_size_far", 6);
		m_mchg_min_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "mchg_min_queue_interval_far",
		                                               500);
		m_mchg_max_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "mchg_max_queue_interval_far",
		                                               1000);

		m_mchg_min_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "mchg_min_queue_size_medium", 4);
		m_mchg_max_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "mchg_max_queue_size_medium", 6);
		m_mchg_min_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                  "mchg_min_queue_interval_medium", 500);
		m_mchg_max_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                  "mchg_max_queue_interval_medium", 750);

		m_mchg_min_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "mchg_min_queue_size_close", 4);
		m_mchg_max_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "mchg_max_queue_size_close", 10);
		m_mchg_min_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                 "mchg_min_queue_interval_close", 300);
		m_mchg_max_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                 "mchg_max_queue_interval_close", 500);

		m_auto_min_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "auto_min_queue_size_far", 1);
		m_auto_max_queue_size_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "auto_max_queue_size_far", 6);
		m_auto_min_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "auto_min_queue_interval_far",
		                                               500);
		m_auto_max_queue_interval_far = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "auto_max_queue_interval_far",
		                                               1000);

		m_auto_min_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "auto_min_queue_size_medium", 4);
		m_auto_max_queue_size_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "auto_max_queue_size_medium", 6);
		m_auto_min_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                  "auto_min_queue_interval_medium", 500);
		m_auto_max_queue_interval_medium = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                  "auto_max_queue_interval_medium", 750);

		m_auto_min_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "auto_min_queue_size_close", 4);
		m_auto_max_queue_size_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(), "auto_max_queue_size_close", 10);
		m_auto_min_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                 "auto_min_queue_interval_close", 300);
		m_auto_max_queue_interval_close = READ_IF_EXISTS(pSettings, r_u32, *cNameSect(),
		                                                 "auto_max_queue_interval_close", 500);

		//		m_pstl_queue_fire_dist_close		= READ_IF_EXISTS(pSettings,r_float,*cNameSect(),"pstl_queue_fire_dist_close", 15.0f);
		m_pstl_queue_fire_dist_med =
			READ_IF_EXISTS(pSettings, r_float, *cNameSect(), "pstl_queue_fire_dist_med", 15.0f);
		m_pstl_queue_fire_dist_far =
			READ_IF_EXISTS(pSettings, r_float, *cNameSect(), "pstl_queue_fire_dist_far", 30.0f);
		//		m_shtg_queue_fire_dist_close		= READ_IF_EXISTS(pSettings,r_float,*cNameSect(),"shtg_queue_fire_dist_close", 15.0f);
		m_shtg_queue_fire_dist_med =
			READ_IF_EXISTS(pSettings, r_float, *cNameSect(), "shtg_queue_fire_dist_med", 15.0f);
		m_shtg_queue_fire_dist_far =
			READ_IF_EXISTS(pSettings, r_float, *cNameSect(), "shtg_queue_fire_dist_far", 30.0f);
		//		m_snp_queue_fire_dist_close			= READ_IF_EXISTS(pSettings,r_float,*cNameSect(),"snp_queue_fire_dist_close", 15.0f);
		m_snp_queue_fire_dist_med = READ_IF_EXISTS(pSettings, r_float, *cNameSect(), "snp_queue_fire_dist_med", 15.0f);
		m_snp_queue_fire_dist_far = READ_IF_EXISTS(pSettings, r_float, *cNameSect(), "snp_queue_fire_dist_far", 30.0f);
		//		m_mchg_queue_fire_dist_close			= READ_IF_EXISTS(pSettings,r_float,*cNameSect(),"mchg_queue_fire_dist_close", 15.0f);
		m_mchg_queue_fire_dist_med =
			READ_IF_EXISTS(pSettings, r_float, *cNameSect(), "mchg_queue_fire_dist_med", 15.0f);
		m_mchg_queue_fire_dist_far =
			READ_IF_EXISTS(pSettings, r_float, *cNameSect(), "mchg_queue_fire_dist_far", 30.0f);
		//		m_auto_queue_fire_dist_close		= READ_IF_EXISTS(pSettings,r_float,**cNameSect(),"auto_queue_fire_dist_close", 15.0f);
		m_auto_queue_fire_dist_med =
			READ_IF_EXISTS(pSettings, r_float, *cNameSect(), "auto_queue_fire_dist_med", 15.0f);
		m_auto_queue_fire_dist_far =
			READ_IF_EXISTS(pSettings, r_float, *cNameSect(), "auto_queue_fire_dist_far", 30.0f);
	}
	m_power_fx_factor = pSettings->r_float(section, "power_fx_factor");
}

void CAI_Stalker::Die(CObject* who)
{
	movement().on_death();

	if (!MP_MIRROR()) notify_on_wounded_or_killed(who); // mp: agent/corpse managers are worker state

	SelectAnimation(XFORM().k, movement().detail().direction(), movement().speed());

	if (m_death_sound_enabled)
	{
		//sound().set_sound_mask		((u32)eStalkerSoundMaskDie);
		if (is_special_killer(who))
			sound().play(eStalkerSoundDieInAnomaly);
		else
			sound().play(eStalkerSoundDie);
	}

	m_hammer_is_clutched = m_clutched_hammer_enabled && !CObjectHandler::planner()
	                                                     .m_storage.property(ObjectHandlerSpace::eWorldPropertyStrapped)
		&& !::Random.randI(0, 2);

	inherited::Die(who);
#ifdef HOLDERCUSTOM_NEW
	detach_Holder();
#endif

	//запретить использование слотов в инвенторе
	inventory().SetSlotsUseful(false);

	if (inventory().GetActiveSlot() == NO_ACTIVE_SLOT)
		return;

	CInventoryItem* active_item = inventory().ActiveItem();
	if (!active_item)
		return;

	CWeapon* weapon = smart_cast<CWeapon*>(active_item);
	if (!weapon)
		return;

	{
		TIItemContainer::iterator I = inventory().m_all.begin();
		TIItemContainer::iterator E = inventory().m_all.end();
		for (; I != E; ++I)
		{
			if (std::find(weapon->m_ammoTypes.begin(), weapon->m_ammoTypes.end(), (*I)->object().cNameSect()) == weapon
			                                                                                                     ->
			                                                                                                     m_ammoTypes
			                                                                                                     .end())
				continue;

			NET_Packet packet;
			u_EventGen(packet, GE_DESTROY, (*I)->object().ID());
			u_EventSend(packet);
		}
	}
}

void CAI_Stalker::Load(LPCSTR section)
{
	CCustomMonster::Load(section);
	CObjectHandler::Load(section);
	sight().Load(section);

	// skeleton physics
	m_pPhysics_support->in_Load(section);

	m_can_select_items = !!pSettings->r_bool(section, "can_select_items");
}

BOOL CAI_Stalker::net_Spawn(CSE_Abstract* DC)
{
#ifdef DEBUG_MEMORY_MANAGER
	size_t								start = 0;
	if (g_bMEMO)
		start						= Memory.mem_usage();
#endif // DEBUG_MEMORY_MANAGER

	CSE_Abstract* e = (CSE_Abstract*)(DC);
	CSE_ALifeHumanStalker* tpHuman = smart_cast<CSE_ALifeHumanStalker*>(e);
	R_ASSERT(tpHuman);


	//static bool first_time			= true;
	//if ( first_time ) {
	//	tpHuman->o_Position.z		-= 3.f;
	//	first_time					= false;
	//}

	m_group_behaviour = !!tpHuman->m_flags.test(CSE_ALifeObject::flGroupBehaviour);

	if (!CObjectHandler::net_Spawn(DC) || !inherited::net_Spawn(DC))
		return (FALSE);

	set_money(tpHuman->m_dwMoney, false);

#ifdef DEBUG_MEMORY_MANAGER
	size_t									_start = 0;
	if (g_bMEMO)
		_start							= Memory.mem_usage();
#endif // DEBUG_MEMORY_MANAGER

	animation().reload();

#ifdef DEBUG_MEMORY_MANAGER
	if (g_bMEMO)
		Msg					("CStalkerAnimationManager::reload() : %lld",Memory.mem_usage() - _start);
#endif // DEBUG_MEMORY_MANAGER

	movement().m_head.current.yaw = movement().m_head.target.yaw = movement().m_body.current.yaw = movement()
	                                                                                               .m_body.target.yaw =
		angle_normalize_signed(-tpHuman->o_torso.yaw);
	movement().m_body.current.pitch = movement().m_body.target.pitch = 0;

	if (ai().game_graph().valid_vertex_id(tpHuman->m_tGraphID))
		ai_location().game_vertex(tpHuman->m_tGraphID);

	if (ai().game_graph().valid_vertex_id(tpHuman->m_tNextGraphID) && movement().restrictions().accessible(
		ai().game_graph().vertex(
			     tpHuman->m_tNextGraphID)->
		     level_point()))
		movement().set_game_dest_vertex(tpHuman->m_tNextGraphID);

	R_ASSERT2(
		ai().get_game_graph() &&
		ai().get_level_graph() &&
		ai().get_cross_table() &&
		(ai().level_graph().level_id() != u32(-1)),
		"There is no AI-Map, level graph, cross table, or graph is not compiled into the game graph!"
	);

	setEnabled(TRUE);


	if (!Level().CurrentViewEntity() && !MP_MIRROR())
		Level().SetEntity(this);

	if (!g_Alive())
		sound().set_sound_mask(u32(eStalkerSoundMaskDie));

	//загрузить иммунитеты из модельки сталкера
	IKinematics* pKinematics = smart_cast<IKinematics*>(Visual());
	VERIFY(pKinematics);
	CInifile* ini = pKinematics->LL_UserData();
	if (ini)
	{
		if (ini->section_exist("immunities"))
		{
			LPCSTR imm_sect = ini->r_string("immunities", "immunities_sect");
			conditions().LoadImmunities(imm_sect, pSettings);
		}

		if (ini->line_exist("bone_protection", "bones_protection_sect"))
		{
			m_boneHitProtection = xr_new<SBoneProtections>();
			m_boneHitProtection->reload(ini->r_string("bone_protection", "bones_protection_sect"), pKinematics);
		}
	}

	//вычислить иммунета в зависимости от ранга
	static float novice_rank_immunity = pSettings->r_float("ranks_properties", "immunities_novice_k");
	static float expirienced_rank_immunity = pSettings->r_float("ranks_properties", "immunities_experienced_k");

	static float novice_rank_visibility = pSettings->r_float("ranks_properties", "visibility_novice_k");
	static float expirienced_rank_visibility = pSettings->r_float("ranks_properties", "visibility_experienced_k");

	static float novice_rank_dispersion = pSettings->r_float("ranks_properties", "dispersion_novice_k");
	static float expirienced_rank_dispersion = pSettings->r_float("ranks_properties", "dispersion_experienced_k");


	CHARACTER_RANK_VALUE rank = Rank();
	clamp(rank, 0, 100);
	float rank_k = float(rank) / 100.f;
	m_fRankImmunity = novice_rank_immunity + (expirienced_rank_immunity - novice_rank_immunity) * rank_k;
	m_fRankVisibility = novice_rank_visibility + (expirienced_rank_visibility - novice_rank_visibility) * rank_k;
	m_fRankDisperison = expirienced_rank_dispersion + (novice_rank_dispersion - expirienced_rank_dispersion) * (1 -
		rank_k);

	if (!fis_zero(SpecificCharacter().panic_threshold()))
		m_panic_threshold = SpecificCharacter().panic_threshold();

	sight().setup(CSightAction(SightManager::eSightTypeCurrentDirection));

#ifdef _DEBUG
	if (ai().get_alife() && !Level().MapManager().HasMapLocation("debug_stalker",ID())) {
		CMapLocation				*map_location = 
			Level().MapManager().AddMapLocation(
				"debug_stalker",
				ID()
			);

		map_location->SetHint		(cName());
	}
#endif // _DEBUG

#ifdef DEBUG_MEMORY_MANAGER
	if (g_bMEMO) {
		Msg							("CAI_Stalker::net_Spawn() : %lld",Memory.mem_usage() - start);
	}
#endif // DEBUG_MEMORY_MANAGER

	if (SpecificCharacter().terrain_sect().size())
	{
		movement().locations().Load(*SpecificCharacter().terrain_sect());
	}

	sight().update();
	Exec_Look(.001f);

	m_pPhysics_support->in_NetSpawn(e);

	// LookAtActor feature
	if (g_Alive())
	{
		IKinematics* k = smart_cast<IKinematics*>(Visual());
		if (k)
		{
			CBoneInstance* bone_head = &k->LL_GetBoneInstance(k->LL_BoneID("bip01_head"));
			bone_head->set_callback(bctCustom, BoneCallback, this);
		}
	}

	return (TRUE);
}

void CAI_Stalker::net_Destroy()
{
#ifdef HOLDERCUSTOM_NEW
	detach_Holder();
#endif
	{ extern void mp_stalker_anim_forget(u16); mp_stalker_anim_forget(ID()); } // mp: prune the mirror animation queue
	inherited::net_Destroy();
	CInventoryOwner::net_Destroy();
	m_pPhysics_support->in_NetDestroy();

	Device.remove_from_seq_parallel(
		fastdelegate::FastDelegate0<>(
			this,
			&CAI_Stalker::update_object_handler
		)
	);

#ifdef DEBUG
	fastdelegate::FastDelegate0<>	f = fastdelegate::FastDelegate0<>(this,&CAI_Stalker::update_object_handler);
	xr_vector<fastdelegate::FastDelegate0<> >::const_iterator	I;
	I	= std::find(Device.seqParallel.begin(),Device.seqParallel.end(),f);
	VERIFY							(I == Device.seqParallel.end());
#endif // DEBUG

	xr_delete(m_ce_close);
	xr_delete(m_ce_far);
	xr_delete(m_ce_best);
	xr_delete(m_ce_angle);
	xr_delete(m_ce_safe);
	xr_delete(m_ce_ambush);
	xr_delete(m_boneHitProtection);
}

void CAI_Stalker::net_Save(NET_Packet& P)
{
	inherited::net_Save(P);
	m_pPhysics_support->in_NetSave(P);
}

BOOL CAI_Stalker::net_SaveRelevant()
{
	return (inherited::net_SaveRelevant() || BOOL(PPhysicsShell() != NULL));
}

void CAI_Stalker::net_Export(NET_Packet& P)
{
	R_ASSERT(Local());

	// export last known packet
	if (NET.empty()) {
		Msg("![CAI_Stalker::net_Export] net_update deque is empty for %s, section %s, id %d, crash", cName().c_str(), cNameSect().c_str(), ID());
		R_ASSERT(!NET.empty());
	}
	net_update& N = NET.back();
	//	P.w_float						(inventory().TotalWeight());
	//	P.w_u32							(m_dwMoney);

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


	float f1 = 0;
	GameGraph::_GRAPH_ID l_game_vertex_id = ai_location().game_vertex_id();
	P.w(&l_game_vertex_id, sizeof(l_game_vertex_id));
	P.w(&l_game_vertex_id, sizeof(l_game_vertex_id));
	//	P.w						(&f1,						sizeof(f1));
	//	P.w						(&f1,						sizeof(f1));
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

	P.w_stringZ(m_sStartDialog);
}

struct mp_st_in_t { u32 t; u8 body, mental, mtype; float head; MotionID sm, gm; bool hand; };
static xr_map<u16, xr_deque<mp_st_in_t>> s_mp_st_q; // pruned by mp_stalker_anim_forget (net_Destroy)
struct mp_anim_t { Fvector pos; u32 t; float speed; };
static xr_map<u16, mp_anim_t> s_mp_anim; // mirror: per-replica speed smoothing
static xr_map<u16, u32> s_mp_st_log;
void mp_stalker_anim_forget(u16 id)
{
	s_mp_st_q.erase(id);
	s_mp_anim.erase(id);
	s_mp_st_log.erase(id);
}
void mp_stalker_anim_push(u16 id, u8 b, u8 m, u8 t, float head, const MotionID& sm, const MotionID& gm, bool hand)
{
	auto& q = s_mp_st_q[id];
	q.push_back({Level().timeServer(), b, m, t, head, sm, gm, hand});
	while (q.size() > 16) q.pop_front();
}

void CAI_Stalker::net_Import(NET_Packet& P)
{
	R_ASSERT(Remote());
	net_update N;

	u8 flags;

	// mp: no money/weight prefix. CSE_ALifeHumanStalker::UPDATE_Write (the replicated record) starts at health; the
	// old 'P.r_float(); set_money(P.r_u32())' here read 8 bytes that are not there (phase2 design: format trap).
	float health;
	P.r_float(health);
	SetfHealth(health);
	//	fEntityHealth = health;

	P.r_u32(N.dwTimeStamp);
	if (MP_MIRROR()) N.dwTimeStamp = Level().timeServer() - _min(N.dwTimeStamp, 500u); // mp: arrival time minus the sample's age on the worker (= its true time), see g_mp_interp_delay
	P.r_u8(flags);
	P.r_vec3(N.p_pos);
	P.r_float /*r_angle8*/(N.o_model);
	P.r_float /*r_angle8*/(N.o_torso.yaw);
	P.r_float /*r_angle8*/(N.o_torso.pitch);
	P.r_float /*r_angle8*/(N.o_torso.roll);
	P.r_u8(); P.r_u8(); P.r_u8(); // mp: team, squad, group. A replica stays registered in those it spawned with; overwriting them made its death look in a squad that does not exist here (crash)


	GameGraph::_GRAPH_ID graph_vertex_id = movement().game_dest_vertex_id();
	P.r(&graph_vertex_id, sizeof(GameGraph::_GRAPH_ID));
	graph_vertex_id = ai_location().game_vertex_id();
	P.r(&graph_vertex_id, sizeof(GameGraph::_GRAPH_ID));

	if (NET.empty() || (NET.back().dwTimeStamp + (MP_MIRROR() ? 8u : 0u) < N.dwTimeStamp)) // mp: the same worker sample re-arrives with ~1 ms jitter
	{
		NET.push_back(N);
		NET_WasInterpolating = TRUE;
	}

	P.r_float();
	P.r_float();

	P.r_stringZ(m_sStartDialog);

	{ // mp: animation inputs appended by xrServer::mp_ReplicateTo (mp_write_anim_inputs), always present
		const u8 b = P.r_u8(), m = P.r_u8(), t = P.r_u8();
		const float head = P.r_float();
		const u8 af = P.r_u8();
		MotionID sm, gm;
		sm.idx = P.r_u16(); sm.slot = P.r_u16(); gm.idx = P.r_u16(); gm.slot = P.r_u16();
		if (!(af & 1)) sm = MotionID();
		if (!(af & 2)) gm = MotionID();
		mp_stalker_anim_push(ID(), b, m, t, head, sm, gm, (af & 4) != 0);
	}

	setVisible(TRUE);
	setEnabled(TRUE);
}

void CAI_Stalker::update_object_handler()
{
	if (!g_Alive())
		return;

	try
	{
		try
		{
			CObjectHandler::update();
		}
#ifdef DEBUG
		catch (::luabind::cast_failed &message) {
			Msg						("! Expression \"%s\" from ::luabind::object to %s",message.what(),message.info()->name());
			throw;
		}
#endif
		catch (std::exception& message)
		{
			Msg("! Expression \"%s\"", message.what());
			throw;
		}
		catch (...)
		{
			throw;
		}
	}
	catch (...)
	{
		CObjectHandler::set_goal(eObjectActionIdle);
		CObjectHandler::update();
	}
}

void CAI_Stalker::create_anim_mov_ctrl(CBlend* b, Fmatrix* start_pose, bool local_animation)
{
	inherited::create_anim_mov_ctrl(b, start_pose, local_animation);
}

void CAI_Stalker::destroy_anim_mov_ctrl()
{
	inherited::destroy_anim_mov_ctrl();

	if (!g_Alive())
		return;

	if (getDestroy())
		return;

	movement().m_head.current.yaw = movement().m_body.current.yaw;
	movement().m_head.current.pitch = movement().m_body.current.pitch;
	movement().m_head.target.yaw = movement().m_body.current.yaw;
	movement().m_head.target.pitch = movement().m_body.current.pitch;

	movement().cleanup_after_animation_selector();
	movement().update(0);
}

#if XRCORE_PROFILER == PROFILER_OPTICK
// Stalker client updates since the level last tagged the count
std::atomic<u32> g_prof_stalker_updates = 0;
#endif

int g_mp_animlog_id = -1; u32 g_mp_animlog_until = 0;
int g_mp_anim_fix = 1; // mp: mirror derives stalker legs animation state from interpolated speed (0 = stock, for before/after)

void CAI_Stalker::UpdateCL()
{
#if XRCORE_PROFILER == PROFILER_OPTICK
	++g_prof_stalker_updates;
#endif
	if (MP_MIRROR())
	{
		// mp: replica. No object handler/sight/steps; CCustomMonster::UpdateCL interpolates NET and sets XFORM.
		// The movement manager is never run here, so its movement type / mental state (which pick the legs animation) stay
		// at their spawn defaults: derive them from the speed of the interpolated position instead.
		mp_anim_t& an = s_mp_anim[ID()];
		Fvector vel = {0, 0, 0};
		if (g_mp_anim_fix && an.t && g_Alive())
		{
			const float dt = float(Device.dwTimeGlobal - an.t) / 1000.f;
			if (dt > 0.001f)
			{
				vel.set(NET_Last.p_pos.x - an.pos.x, 0.f, NET_Last.p_pos.z - an.pos.z);
				vel.div(dt);
				an.speed = an.speed * 0.85f + vel.magnitude() * 0.15f; // smooth: per-frame deltas jitter
			}
			animation().mp_set_speed(an.speed);
			// the worker's own movement manager state (replicated input, delayed like the position interpolation), speed only as a fallback
			auto& q = s_mp_st_q[ID()];
			const u32 tq = Level().timeServer() - g_mp_interp_delay;
			while (q.size() > 1 && q[1].t <= tq) q.pop_front();
			if (!q.empty())
			{
				movement().mp_force_state((EBodyState)q.front().body, (EMentalState)q.front().mental, (EMovementType)q.front().mtype);
				animation().mp_set_anim(q.front().sm, q.front().hand, q.front().gm);
			}
			else
				movement().mp_force_state(eBodyStateStand, eMentalStateFree, an.speed > 3.2f ? eMovementTypeRun : an.speed > 0.4f ? eMovementTypeWalk : eMovementTypeStand);
			movement().m_body.current.yaw = movement().m_body.target.yaw = angle_normalize_signed(NET_Last.o_model);
			// head/sight yaw: danger-mode legs pick forward/back/strafe against it. Replicated (delayed like the position), smoothed over the wrap
			const float head = q.empty() ? NET_Last.o_model : q.front().head;
			movement().m_head.target.yaw = head;
			movement().m_head.current.yaw = an.t ? angle_normalize_signed(angle_lerp(movement().m_head.current.yaw, head, 1.f - expf(-dt * 12.f))) : head;
		}
		an.pos = NET_Last.p_pos;
		an.t = Device.dwTimeGlobal;
		const float vel_heading = vel.magnitude() > 0.4f ? atan2f(vel.x, vel.z) : 0.f;
		inherited::UpdateCL();
		if (g_Alive() && !animation_movement_controlled())
		{
			// mp: the replicated body yaw is the travel heading atan2(x, z) (same as for monsters, whose XFORM is rotateY(o_model)).
			// The stalker path left XFORM mirrored (getH == +o_model instead of -o_model): stalkers walked tail-first. Apply rotateY.
			const Fvector P = Position();
			XFORM().rotateY(NET_Last.o_model);
			XFORM().translate_over(P);
		}
		m_pPhysics_support->in_UpdateCL();
		{ // mp: the held weapon arrives as a child entity (spawned with ID_Parent, taken into the inventory by the stock ownership event); the
		  // object handler that would wield it does not run on a replica, so make it the active, visible item here (protocol 13.7)
			CInventory& inv = inventory();
			u16 want = NO_ACTIVE_SLOT;
			if (g_Alive())
				for (u16 i = 1; i <= LAST_SLOT && want == NO_ACTIVE_SLOT; ++i)
					if (PIItem it = inv.ItemFromSlot(i)) if (smart_cast<CWeapon*>(&it->object())) want = i;
			if (inv.GetActiveSlot() != want)
			{
				inv.SetActiveSlot(want);
				if (want != NO_ACTIVE_SLOT)
				{
					PIItem it = inv.ItemFromSlot(want);
					if (CHudItem* h = smart_cast<CHudItem*>(&it->object())) { h->OnActiveItem(); h->SwitchState(CHUDState::eIdle); } // stock activation (addons), no hud animation chain on a replica
					it->object().setVisible(TRUE);
					it->object().setEnabled(TRUE);
				}
			}
		}
		{ extern int g_mp_animlog_id; extern u32 g_mp_animlog_until; if (((int)ID() == g_mp_animlog_id || g_mp_animlog_id == -2) && Device.dwTimeGlobal < g_mp_animlog_until) animation().mp_log(); }

		u32& t = s_mp_st_log[ID()];
		if (Device.dwTimeGlobal - t >= 1000)
		{
			t = Device.dwTimeGlobal;
			Msg("[mp] cl stalker id=%u %s pos=(%.2f,%.2f,%.2f) health=%.2f alive=%d net_queue=%u ts=%u nt=%u body_yaw=%.2f vel_heading=%.2f speed=%.2f mtype=%d mental=%d legs_dir=%d facing=%.2f wpn=%s vis=%d slot=%d wstate=%d wsub=%d ammo=%d", ID(), cName().c_str(),
			    Position().x, Position().y, Position().z, GetfHealth(), g_Alive() ? 1 : 0, (u32)NET.size(), Level().timeServer(), NET.empty() ? 0u : NET.back().dwTimeStamp,
			    NET_Last.o_model, vel_heading, an.speed, (int)movement().movement_type(), (int)movement().mental_state(), (int)animation().legs_direction_dbg(), XFORM().k.getH(),
			    inventory().ActiveItem() ? inventory().ActiveItem()->object().cNameSect().c_str() : "-", inventory().ActiveItem() ? (int)inventory().ActiveItem()->object().getVisible() : -1, (int)(s16)inventory().GetActiveSlot(),
			    smart_cast<CWeapon*>(inventory().ActiveItem()) ? (int)smart_cast<CWeapon*>(inventory().ActiveItem())->GetState() : -1, smart_cast<CWeapon*>(inventory().ActiveItem()) ? (int)smart_cast<CWeapon*>(inventory().ActiveItem())->GetReloadState() : -1, smart_cast<CWeapon*>(inventory().ActiveItem()) ? smart_cast<CWeapon*>(inventory().ActiveItem())->GetAmmoElapsed() : -1);
		}
		return;
	}
	{
		{
			VERIFY2(PPhysicsShell()||getEnabled(), *cName());

			if (g_Alive())
			{
				if (g_mt_config.test(mtObjectHandler) && CObjectHandler::planner().initialized())
				{
					fastdelegate::FastDelegate0<> f = fastdelegate::FastDelegate0<>(
						this, &CAI_Stalker::update_object_handler);
#ifdef DEBUG
			xr_vector<fastdelegate::FastDelegate0<> >::const_iterator	I;
			I	= std::find(Device.seqParallel.begin(),Device.seqParallel.end(),f);
			VERIFY							(I == Device.seqParallel.end());
#endif
					Device.seqParallel.push_back(
						fastdelegate::FastDelegate0<>(this, &CAI_Stalker::update_object_handler));
				}
				else
				{
					{
						update_object_handler();
					}
				}

				if (
					(movement().speed(character_physics_support()->movement()) > EPS_L)
					&&
					(eMovementTypeStand != movement().movement_type())
					&&
					(eMentalStateDanger == movement().mental_state())
				)
				{
					if (
						(eBodyStateStand == movement().body_state())
						&&
						(eMovementTypeRun == movement().movement_type())
					)
					{
						sound().play(eStalkerSoundRunningInDanger);
					}
					else
					{
						//				sound().play	(eStalkerSoundWalkingInDanger);
					}
				}
			}

			{
				inherited::UpdateCL();
			}

			{
				m_pPhysics_support->in_UpdateCL();
			}

			if (g_Alive())
			{
				{
					VERIFY(!m_pPhysicsShell);
					try
					{
						sight().update();
					}
					catch (...)
					{
						sight().setup(CSightAction(SightManager::eSightTypeCurrentDirection));
						sight().update();
					}

					Exec_Look(client_update_fdelta());
				}

				{
					CStepManager::update(false);
				}

				{
					if (weapon_shot_effector().IsActive())
						weapon_shot_effector().Update();
				}
			}
#ifdef DEBUG
	debug_text	();
#endif
			{ extern int g_mp_animlog_id; extern u32 g_mp_animlog_until; if (g_Alive() && ((int)ID() == g_mp_animlog_id || g_mp_animlog_id == -2) && Device.dwTimeGlobal < g_mp_animlog_until) animation().mp_log(); } // mp: worker side of the A/B clip comparison
		}
	}
}

void CAI_Stalker::PHHit(SHit& H)
{
	m_pPhysics_support->in_Hit(H, false);
}

CPHDestroyable* CAI_Stalker::ph_destroyable()
{
	return smart_cast<CPHDestroyable*>(character_physics_support());
}

#include "../../enemy_manager.h"

BOOL NPCsLookAtActor = TRUE;
float NPCsLookAtActorMinDistance = 3.5f;
void CAI_Stalker::shedule_Update(u32 DT)
{
	// Optimization update
//	if (Device.dwFrame % 2) return;

	if (MP_MIRROR())
	{
		// mp: replica. No vision/memory/agent/Lua/Think: only the NET queue shrink and the non-AI base updates
		u32 dwTimeCL = Level().timeServer() - MP_NET_DELAY(NET_Latency);
		while ((NET.size() > 2) && (NET[1].dwTimeStamp < dwTimeCL)) NET.pop_front();
		inherited::inherited::shedule_Update(DT);
		return;
	}

	START_PROFILE("stalker", PROF_CAT(AI))
		START_PROFILE("stalker/schedule_update", PROF_CAT(AI))
			VERIFY2(getEnabled()||PPhysicsShell(), *cName());

			if (!CObjectHandler::planner().initialized())
			{
				START_PROFILE("stalker/client_update/object_handler", PROF_CAT(AI))
					update_object_handler();
				STOP_PROFILE
			}
			//	if (Position().distance_to(Level().CurrentEntity()->Position()) <= 50.f)
			//		Msg				("[%6d][SH][%s]",Device.dwTimeGlobal,*cName());
			// Queue shrink
			VERIFY(_valid(Position()));
			u32 dwTimeCL = Level().timeServer() - MP_NET_DELAY(NET_Latency);
			VERIFY(!NET.empty());
			while ((NET.size() > 2) && (NET[1].dwTimeStamp < dwTimeCL)) NET.pop_front();

			Fvector vNewPosition = Position();
			VERIFY(_valid(Position()));
			// *** general stuff
			float dt = float(DT) / 1000.f;

			if (g_Alive())
			{
				animation().play_delayed_callbacks();

				::luabind::functor<bool> funct;
				// a stalker can update before the actor is spawned
				float distance = Actor() ? Actor()->Position().distance_to(Position()) : flt_max;
				auto luaObject = lua_game_object();
				if (luaObject && distance < NPCsLookAtActorMinDistance && ai().script_engine().functor("_G.CNPCBeforeLookAtActor", funct))
				{
					LookAtActorLuaResult = funct(luaObject, distance);
				}

#ifndef USE_SCHEDULER_IN_AGENT_MANAGER
				// group may have no agent manager if this stalker is not registered in it (e.g. revived corpse)
				if (CAgentManager* manager = Level().seniority_holder().team(g_Team()).squad(g_Squad()).group(g_Group()).get_agent_manager())
					manager->update();
#endif // USE_SCHEDULER_IN_AGENT_MANAGER

				//		bool			check = !!memory().enemy().selected();
#if 0//def DEBUG
		memory().visual().check_visibles();
#endif
				if (false && g_mt_config.test(mtAiVision))
					Device.seqParallel.push_back(fastdelegate::FastDelegate0<>(this, &CCustomMonster::Exec_Visibility));
				else
				{
					START_PROFILE("stalker/schedule_update/vision", PROF_CAT(AI))
						Exec_Visibility();
					STOP_PROFILE
				}

				START_PROFILE("stalker/schedule_update/memory", PROF_CAT(AI))
					START_PROFILE("stalker/schedule_update/memory/process", PROF_CAT(AI))
						process_enemies();
					STOP_PROFILE

					START_PROFILE("stalker/schedule_update/memory/update", PROF_CAT(AI))
						memory().update(dt);
					STOP_PROFILE

				STOP_PROFILE
			}

			START_PROFILE("stalker/schedule_update/inherited", PROF_CAT(AI))
				inherited::inherited::shedule_Update(DT);
			STOP_PROFILE

			if (Remote())
			{
			}
			else
			{
				// here is monster AI call
				VERIFY(_valid(Position()));
				m_fTimeUpdateDelta = dt;
				Device.Statistic->AI_Think.Begin();
				if (GetScriptControl())
					ProcessScripts();
				else
#ifdef DEBUG
			if (Device.dwFrame > (spawn_time() + g_AI_inactive_time))
#endif
					Think();
				m_dwLastUpdateTime = Device.dwTimeGlobal;
				Device.Statistic->AI_Think.End();
				VERIFY(_valid(Position()));

				// Look and action streams
				float temp = conditions().health();
				if (temp > 0)
				{
					START_PROFILE("stalker/schedule_update/feel_touch", PROF_CAT(AI))
						Fvector C;
						float R;
						Center(C);
						R = Radius();
						feel_touch_update(C, R);
					STOP_PROFILE

					START_PROFILE("stalker/schedule_update/net_update", PROF_CAT(AI))
						net_update uNext;
						uNext.dwTimeStamp = Level().timeServer();
						uNext.o_model = movement().m_body.current.yaw;
						uNext.o_torso = movement().m_head.current;
						uNext.p_pos = vNewPosition;
						uNext.fHealth = GetfHealth();
						NET.push_back(uNext);
					STOP_PROFILE
				}
				else
				{
					START_PROFILE("stalker/schedule_update/net_update", PROF_CAT(AI))
						net_update uNext;
						uNext.dwTimeStamp = Level().timeServer();
						uNext.o_model = movement().m_body.current.yaw;
						uNext.o_torso = movement().m_head.current;
						uNext.p_pos = vNewPosition;
						uNext.fHealth = GetfHealth();
						NET.push_back(uNext);
					STOP_PROFILE
				}
			}
			VERIFY(_valid(Position()));

			START_PROFILE("stalker/schedule_update/inventory_owner", PROF_CAT(AI))
				UpdateInventoryOwner(DT);
			STOP_PROFILE

			//#ifdef DEBUG
			//	if (psAI_Flags.test(aiALife)) {
			//		smart_cast<CSE_ALifeHumanStalker*>(ai().alife().objects().object(ID()))->check_inventory_consistency();
			//	}
			//#endif

			START_PROFILE("stalker/schedule_update/physics", PROF_CAT(Physics))
				VERIFY(_valid(Position()));
				m_pPhysics_support->in_shedule_Update(DT);
				VERIFY(_valid(Position()));
			STOP_PROFILE
		STOP_PROFILE
	STOP_PROFILE
}

float CAI_Stalker::Radius() const
{
	float R = inherited::Radius();
	CWeapon* W = smart_cast<CWeapon*>(inventory().ActiveItem());
	if (W) R += W->Radius();
	return R;
}

void CAI_Stalker::spawn_supplies()
{
	inherited::spawn_supplies();
	CObjectHandler::spawn_supplies();
}

void CAI_Stalker::Think()
{
	START_PROFILE("stalker/schedule_update/think", PROF_CAT(AI))
		u32 update_delta = Device.dwTimeGlobal - m_dwLastUpdateTime;

		START_PROFILE("stalker/schedule_update/think/brain", PROF_CAT(AI))
			//	try {
			//		try {
			brain().update(update_delta);
			//		}
#ifdef DEBUG
			//		catch (::luabind::cast_failed &message) {
			//			Msg						("! Expression \"%s\" from ::luabind::object to %s",message.what(),message.info()->name());
			//throw;
			//		}
#endif
			//		catch (std::exception &message) {
			//			Msg						("! Expression \"%s\"",message.what());
			//			throw;
			//		}
			//		catch (...) {
			//			Msg						("! unknown exception occured");
			//			throw;
			//		}
			//	}
			//	catch(...) {
#ifdef DEBUG
			//		Msg						("! Last action being executed : %s",brain().current_action().m_action_name);
#endif
			//		brain().setup			(this);
			//		brain().update			(update_delta);
			//	}
		STOP_PROFILE

		START_PROFILE("stalker/schedule_update/think/movement", PROF_CAT(Navigation))
			if (!g_Alive())
				return;

			//	try {
			movement().update(update_delta);
			//	}
#if 0//def DEBUG
	catch (::luabind::cast_failed &message) {
		Msg						("! Expression \"%s\" from ::luabind::object to %s",message.what(),message.info()->name());
		movement().initialize	();
		movement().update		(update_delta);
		throw;
	}
	catch (std::exception &message) {
		Msg						("! Expression \"%s\"",message.what());
		movement().initialize	();
		movement().update		(update_delta);
		throw;
	}
	catch (...) {
		Msg						("! unknown exception occured");
		movement().initialize	();
		movement().update		(update_delta);
		throw;
	}
#endif // DEBUG

		STOP_PROFILE
	STOP_PROFILE
}

void CAI_Stalker::SelectAnimation(const Fvector& view, const Fvector& move, float speed)
{
	if (!Device.Paused())
		animation().update();
}

const SRotation CAI_Stalker::Orientation() const
{
	return (movement().m_head.current);
}

const MonsterSpace::SBoneRotation& CAI_Stalker::head_orientation() const
{
	return (movement().head_orientation());
}

void CAI_Stalker::net_Relcase(CObject* O)
{
	inherited::net_Relcase(O);

	sight().remove_links(O);
	movement().remove_links(O);

	if (!g_Alive())
		return;

	agent_manager().remove_links(O);
	m_pPhysics_support->in_NetRelcase(O);
}

CMovementManager* CAI_Stalker::create_movement_manager()
{
	return (m_movement_manager = xr_new<stalker_movement_manager_smart_cover>(this));
}

CSound_UserDataVisitor* CAI_Stalker::create_sound_visitor()
{
	return (m_sound_user_data_visitor = xr_new<CStalkerSoundDataVisitor>(this));
}

CMemoryManager* CAI_Stalker::create_memory_manager()
{
	return (xr_new<CMemoryManager>(this, create_sound_visitor()));
}

DLL_Pure* CAI_Stalker::_construct()
{
#ifdef DEBUG_MEMORY_MANAGER
	size_t									start = 0;
	if (g_bMEMO)
		start							= Memory.mem_usage();
#endif // DEBUG_MEMORY_MANAGER

	m_pPhysics_support = xr_new<CCharacterPhysicsSupport>(CCharacterPhysicsSupport::etStalker, this);
	CCustomMonster::_construct();
	CObjectHandler::_construct();
	CStepManager::_construct();


	m_actor_relation_flags.zero();
	m_animation_manager = xr_new<CStalkerAnimationManager>(this);
	m_brain = xr_new<CStalkerPlanner>();
	m_sight_manager = xr_new<CSightManager>(this);
	m_weapon_shot_effector = xr_new<CWeaponShotEffector>();

#ifdef DEBUG_MEMORY_MANAGER
	if (g_bMEMO)
		Msg								("CAI_Stalker::_construct() : %lld",Memory.mem_usage() - start);
#endif // DEBUG_MEMORY_MANAGER

	return (this);
}

bool CAI_Stalker::use_center_to_aim() const
{
	return (!wounded() && (movement().body_state() != eBodyStateCrouch));
}

void CAI_Stalker::UpdateCamera()
{
	float new_range = eye_range, new_fov = eye_fov;
	Fvector temp = eye_matrix.k;
	if (g_Alive())
	{
		update_range_fov(new_range, new_fov, memory().visual().current_state().m_max_view_distance * eye_range,
		                 eye_fov);
		if (weapon_shot_effector().IsActive())
			temp = weapon_shot_effector_direction(temp);
	}

	g_pGameLevel->Cameras().Update(eye_matrix.c, temp, eye_matrix.j, new_fov, .75f, new_range, 0);
}

bool CAI_Stalker::can_attach(const CInventoryItem* inventory_item) const
{
	if (already_dead())
		return (false);

	return (CObjectHandler::can_attach(inventory_item));
}

void CAI_Stalker::save(NET_Packet& packet)
{
	inherited::save(packet);
	CInventoryOwner::save(packet);
	brain().save(packet);
}

void CAI_Stalker::load(IReader& packet)
{
	inherited::load(packet);
	CInventoryOwner::load(packet);
	brain().load(packet);
}

void CAI_Stalker::load_critical_wound_bones()
{
	fill_bones_body_parts("head", critical_wound_type_head);
	fill_bones_body_parts("torso", critical_wound_type_torso);
	fill_bones_body_parts("hand_left", critical_wound_type_hand_left);
	fill_bones_body_parts("hand_right", critical_wound_type_hand_right);
	fill_bones_body_parts("leg_left", critical_wound_type_leg_left);
	fill_bones_body_parts("leg_right", critical_wound_type_leg_right);
}

void CAI_Stalker::fill_bones_body_parts(LPCSTR bone_id, const ECriticalWoundType& wound_type)
{
	LPCSTR body_parts_section_id = pSettings->r_string(cNameSect(), "body_parts_section_id");
	VERIFY(body_parts_section_id);

	LPCSTR body_part_section_id = pSettings->r_string(body_parts_section_id, bone_id);
	VERIFY(body_part_section_id);

	IKinematics* kinematics = smart_cast<IKinematics*>(Visual());
	VERIFY(kinematics);

	CInifile::Sect& body_part_section = pSettings->r_section(body_part_section_id);
	CInifile::SectCIt I = body_part_section.Data.begin();
	CInifile::SectCIt E = body_part_section.Data.end();
	for (; I != E; ++I)
		m_bones_body_parts.insert(
			std::make_pair(
				kinematics->LL_BoneID((*I).first),
				u32(wound_type)
			)
		);
}

void CAI_Stalker::on_before_change_team()
{
	m_registered_in_combat_on_migration = agent_manager().member().registered_in_combat(this);
}

void CAI_Stalker::on_after_change_team()
{
	if (!m_registered_in_combat_on_migration)
		return;

	agent_manager().member().register_in_combat(this);
}

float CAI_Stalker::shedule_Scale()
{
	if (!sniper_update_rate())
		return (inherited::shedule_Scale());

	return (0.f);
}

void CAI_Stalker::aim_bone_id(shared_str const& bone_id)
{
	//	IKinematics				*kinematics = smart_cast<IKinematics*>(Visual());
	//	VERIFY2					(kinematics->LL_BoneID(bone_id) != BI_NONE, make_string("Cannot find bone %s",bone_id));
	m_aim_bone_id = bone_id;
}

shared_str const& CAI_Stalker::aim_bone_id() const
{
	return (m_aim_bone_id);
}

void aim_target(shared_str const& aim_bone_id, Fvector& result, const CGameObject* object)
{
	IKinematics* kinematics = smart_cast<IKinematics*>(object->Visual());
	VERIFY(kinematics);

	u16 bone_id = kinematics->LL_BoneID(aim_bone_id);
	VERIFY2(bone_id != BI_NONE, make_string("Cannot find bone %s",bone_id));

	Fmatrix const& bone_matrix = kinematics->LL_GetTransform(bone_id);
	Fmatrix final;
	final.mul_43(object->XFORM(), bone_matrix);
	result = final.c;
}

void CAI_Stalker::aim_target(Fvector& result, const CGameObject* object)
{
	VERIFY(m_aim_bone_id.size());

	::aim_target(m_aim_bone_id, result, object);
}

BOOL CAI_Stalker::AlwaysTheCrow()
{
	VERIFY(character_physics_support ());
	return (character_physics_support()->interactive_motion());
}

smart_cover::cover const* CAI_Stalker::get_current_smart_cover()
{
	if (movement().current_params().cover_id() != movement().target_params().cover_id())
		return 0;

	return movement().current_params().cover();
}

smart_cover::loophole const* CAI_Stalker::get_current_loophole()
{
	if (movement().current_params().cover_id() != movement().target_params().cover_id())
		return 0;

	if (movement().current_params().cover_loophole_id() != movement().target_params().cover_loophole_id())
		return 0;

	return movement().current_params().cover_loophole();
}

bool CAI_Stalker::can_fire_right_now()
{
	if (!ready_to_kill())
		return (false);

	VERIFY(best_weapon());
	CWeapon& best_weapon = smart_cast<CWeapon&>(*this->best_weapon());
	return best_weapon.GetAmmoElapsed() > 0;
}

bool CAI_Stalker::unlimited_ammo()
{
	return g_ai_unlimited_ammo && infinite_ammo() && CObjectHandler::planner().object().g_Alive();
}

void CAI_Stalker::ResetBoneProtections(LPCSTR imm_sect, LPCSTR bone_sect)
{
	IKinematics* pKinematics = renderable.visual->dcast_PKinematics();
	CInifile* ini = pKinematics->LL_UserData();
	conditions().LoadImmunities(
		(ini && ini->section_exist("immunities") && ini->line_exist("immunities", "immunities_sect"))
			? ini->r_string("immunities", "immunities_sect")
			: (imm_sect ? imm_sect : "stalker_immunities"), pSettings);

	m_boneHitProtection->reload(
		(ini && ini->section_exist("bone_protection") && ini->line_exist("bone_protection", "bones_protection_sect"))
			? ini->r_string("bone_protection", "bones_protection_sect")
			: (bone_sect ? bone_sect : "stalker_damage"), pKinematics);
}

void CAI_Stalker::ChangeVisual(shared_str NewVisual)
{
	if (!NewVisual.size()) return;
	if (cNameVisual().size())
	{
		if (cNameVisual() == NewVisual) return;
	}

	cNameVisual_set(NewVisual);

	IKinematicsAnimated* V = smart_cast<IKinematicsAnimated*>(Visual());
	if (V)
	{
		if (!g_Alive())
		{
			m_pPhysics_support->in_Die(false);
		}
		else
		{
			CStepManager::reload(cNameSect_str());
		}

		CDamageManager::reload(cNameSect_str(), "damage", pSettings);
		ResetBoneProtections(NULL, NULL);
		reattach_items();
		m_pPhysics_support->in_ChangeVisual();
		animation().reload();
		movement().reload(cNameSect_str());
	}

	Visual()->dcast_PKinematics()->CalculateBones_Invalidate();
	Visual()->dcast_PKinematics()->CalculateBones(TRUE);
};

void CAI_Stalker::BoneCallback(CBoneInstance* B)
{
	CAI_Stalker* self = static_cast<CAI_Stalker*>(B->callback_param());
	self->LookAtActor(B);
	//R_ASSERT2(_valid(B->mTransform), "CAI_Stalker::BoneCallback");
}

void CAI_Stalker::AdjustHeadOrientation(float targetPitch, float targetYaw, float targetRoll)
{
	savedOrientation.x = angle_inertion(savedOrientation.x, targetPitch, angle_difference(savedOrientation.x, targetPitch), PI_MUL_2, Device.fTimeDelta);
	savedOrientation.y = angle_inertion(savedOrientation.y, targetYaw, angle_difference(savedOrientation.y, targetYaw), PI_MUL_2, Device.fTimeDelta);
	savedOrientation.z = angle_inertion(savedOrientation.z, targetRoll, angle_difference(savedOrientation.z, targetRoll), PI_MUL_2, Device.fTimeDelta);
};

void CAI_Stalker::LookAtActorSoftReset(CBoneInstance* headBone)
{
	AdjustHeadOrientation(0.f, 0.f, 0.f);
	Fmatrix M;
	M.setHPB(VPUSH(savedOrientation));
	headBone->mTransform.mulB_43(M);
}

void CAI_Stalker::LookAtActor(CBoneInstance* headBone) {
	if (!g_Alive()) return;
	if (!Actor()) return;
	if (wounded()) return;
	if (!_valid(headBone->mTransform)) return;

	// soft reset if cvar is disabled
	if (!NPCsLookAtActor)
		return LookAtActorSoftReset(headBone);

	// soft reset if far enough
	float distance = Actor()->Position().distance_to(Position());
	if (distance > NPCsLookAtActorMinDistance)
		return LookAtActorSoftReset(headBone);

	// soft reset if can't see actor
	if (!memory().visual().visible_right_now(Actor()))
		return LookAtActorSoftReset(headBone);

	// soft reset if lua callback returned false
	if (!LookAtActorLuaResult)
		return LookAtActorSoftReset(headBone);

	Fmatrix actorHead;
	smart_cast<IKinematics*>(Actor()->Visual())->Bone_GetAnimPos(actorHead, u16(Actor()->m_head), u8(-1), false);
	actorHead.mulA_43(Actor()->XFORM());

	Fmatrix myHead = headBone->mTransform;
	myHead.mulA_43(XFORM());
	myHead.c.mad(myHead.i, .15f);

	Fvector dir, cam_pos = Actor()->HUDview() ? Actor()->cam_FirstEye()->Position() : actorHead.c;
	dir.sub(cam_pos, myHead.c).normalize();

	Fmatrix target_matrix;
	target_matrix.identity();
	target_matrix.k.set(dir);
	Fvector::generate_orthonormal_basis_normalized(target_matrix.k, target_matrix.i, target_matrix.j);
	target_matrix.j.invert();
	target_matrix.mulA_43(Fmatrix(headBone->mTransform).mulA_43(XFORM()).invert());

	float yaw, pitch, roll;
	target_matrix.getHPB(pitch, yaw, roll);

	clamp(pitch, -0.75f, 0.7f);
	clamp(yaw, -1.0f, 1.0f);
	clamp(roll, -0.4f, 0.4f);

	bool inRange = (pitch > -0.7f && pitch < 0.65f) && (yaw > -0.9f && yaw < 0.9f) && (roll > -0.35f && roll < 0.35f);
	if (inRange && dTimeNfSeen < Device.dwTimeGlobal)
	{
		dTimeFSeen = Device.dwTimeGlobal + 1000;
		AdjustHeadOrientation(pitch, yaw, roll);
	}

	bool outOfRange = !(pitch > -0.75f && pitch < 0.7f) && !(yaw > -1.2f && yaw < 1.2f) && !(roll > -0.5f && roll < 0.5f);
	if (outOfRange && dTimeFSeen < Device.dwTimeGlobal)
	{
		dTimeNfSeen = Device.dwTimeGlobal + 1000;
		AdjustHeadOrientation(0.f, 0.f, 0.f);
	}

	Fmatrix M;
	M.setHPB(VPUSH(savedOrientation));
	headBone->mTransform.mulB_43(M);
}

#ifdef HOLDERCUSTOM_NEW
bool CAI_Stalker::attach_Holder(CHolderCustom *holder)
{
	if (holder == NULL)
		return false;
	if (m_holder)
		return false;

#ifdef STATIONARYMGUN_NEW
	CWeaponStatMgun *stm = smart_cast<CWeaponStatMgun *>(holder);
	if (stm)
	{
		if (stm->attach_Actor(cast_game_object()))
		{
			m_holder = holder;

			animation().clear_script_animations();
			movement().set_movement_type(eMovementTypeStand);
			movement().set_mental_state(eMentalStateFree);
			movement().set_body_state(eBodyStateStand);
			stm->UpdateAnimation();
			return true;
		}
		return false;
	}
#endif

	return false;
}

void CAI_Stalker::detach_Holder()
{
	if (m_holder == nullptr)
		return;

#ifdef STATIONARYMGUN_NEW
	CWeaponStatMgun *stm = smart_cast<CWeaponStatMgun *>(m_holder);
	if (stm)
	{
		ForceTransform(Fmatrix().set(XFORM()).translate_over(stm->ExitPosition()));
	}
#endif

	m_holder->detach_Actor();
	m_holder = nullptr;
}

bool CAI_Stalker::use_HolderEx(CHolderCustom *object)
{
	if (object)
	{
		return attach_Holder(object);
	}
	detach_Holder();
	return true;
}
#endif
