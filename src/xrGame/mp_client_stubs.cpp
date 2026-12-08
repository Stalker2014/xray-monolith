// Split client build only (MP_CLIENT_BUILD, see mp_client_exclude.props).
// Defines the server-only data and entry points that client-side code still references after the server TUs were removed.
// Every entry here is coupling debt: the referencing call site should be guarded with #if !MP_CLIENT_BUILD and the stub deleted.
// Count is tracked in docs/research/phase2.5-split-findings.md.
#include "stdafx.h"
#include "game_sv_base.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_graph_registry.h"
#include "alife_spawn_registry.h"
#include "alife_update_manager.h"
#include "alife_group_registry.h"
#include "alife_switch_manager.h"
#include "alife_schedule_registry.h"
#include "server_entity_wrapper.h"
#include "xrServer.h"
#if MP_CLIENT_BUILD
// --- data defined in xrServer_replicator.cpp / alife_* / game_sv_base.cpp, referenced by console_commands.cpp, Level_*.cpp ---
float g_mp_rep_radius = 0, g_mp_avatar_radius = 0, g_mp_item_radius = 0, g_mp_respawn_s = 0, g_mp_fire_origin_slack = 0, g_mp_fire_range_cap = 0;
float g_mp_max_speed = 0, g_mp_teleport_limit = 0;
int g_mp_fire_log = 0, g_mp_rep_hz = 0, g_mp_spawn_per_tick = 0;
BOOL duplicate_story_id_crash = 0;
LPCSTR map_ver_string = "ver=";
BOOL g_SV_Disable_Auth_Check = FALSE;
LPCSTR alife_section = "alife";
int g_dwEventDelay = 0;
int g_sv_adm_menu_ping_limit = 25;
// --- methods of removed classes, still called from shared code (all unreachable on a client) ---
CSE_Abstract* game_sv_GameState::get_entity_from_eid(u16) { return nullptr; }
namespace detail { bool object_exists_in_alife_registry(u32) { return false; } }
CSE_ALifeDynamicObject* CALifeObjectRegistry::get_object(IReader&) { return nullptr; }
const IReader* CALifeSimulator::get_config(shared_str) const { return nullptr; }
#define SV_ONLY R_ASSERT2(false, "server-only code reached in the client binary")
void CALifeGraphRegistry::add(CSE_ALifeDynamicObject*, u16, bool) { SV_ONLY; }
void CALifeGraphRegistry::remove(CSE_ALifeDynamicObject*, u16, bool) { SV_ONLY; }
void CALifeGraphRegistry::update(CSE_ALifeDynamicObject*) { SV_ONLY; }
void CALifeGraphRegistry::attach(CSE_Abstract&, CSE_ALifeInventoryItem*, u16, bool, bool) { SV_ONLY; }
CSE_Abstract* CALifeSimulatorBase::spawn_item(LPCSTR, const Fvector&, u32, u16, u16, bool) { SV_ONLY; return nullptr; }
void CALifeSimulatorBase::release(CSE_Abstract*, bool) { SV_ONLY; }
CSE_Abstract* CALifeSimulatorBase::create(CSE_ALifeGroupAbstract*, CSE_ALifeDynamicObject*) { SV_ONLY; return nullptr; }
void CALifeSimulatorBase::register_object(CSE_ALifeDynamicObject*, bool) { SV_ONLY; }
CSE_Abstract* xrServer::ID_to_entity(u16) { return nullptr; }
void xrServer::entity_Destroy(CSE_Abstract*&) { SV_ONLY; }
CSE_Abstract* xrServer::Process_spawn(NET_Packet&, ClientID, int, CSE_Abstract*) { SV_ONLY; return nullptr; }
void xrServer::SLS_Clear() {}
void xrServer::create_direct_client() { SV_ONLY; }
shared_str xrServer::level_version(const shared_str&) const { SV_ONLY; return shared_str(); }
void CALifeUpdateManager::set_process_time(int) {}
void CALifeUpdateManager::objects_per_update(const u32&) {}
void CALifeUpdateManager::jump_to_level(LPCSTR) const {}
void CALifeSpawnRegistry::save_spawn(IWriter&) {}
CSE_ALifeOnlineOfflineGroup& CALifeGroupRegistry::object(const u16&) const { SV_ONLY; return *(CSE_ALifeOnlineOfflineGroup*)nullptr; }
void CALifeSwitchManager::add_online(CSE_ALifeDynamicObject*, bool) { SV_ONLY; }
void CALifeSwitchManager::remove_online(CSE_ALifeDynamicObject*, bool) { SV_ONLY; }
void CALifeSwitchManager::switch_online(CSE_ALifeDynamicObject*) { SV_ONLY; }
void CALifeSwitchManager::switch_offline(CSE_ALifeDynamicObject*) { SV_ONLY; }
float CALifeSwitchManager::dist_to_anchors(const Fvector&) const { return flt_max; }
void CALifeScheduleRegistry::add(CSE_ALifeDynamicObject*) { SV_ONLY; }
void CALifeScheduleRegistry::remove(CSE_ALifeDynamicObject*, bool) { SV_ONLY; }
CServerEntityWrapper::~CServerEntityWrapper() {}
void CServerEntityWrapper::save(IWriter&) { SV_ONLY; }
void CServerEntityWrapper::load(IReader&) { SV_ONLY; }
#endif
