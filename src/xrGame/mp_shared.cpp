// Code and data that every flavour needs but that used to sit in server-only translation units
// (alife_simulator.cpp, alife_object_registry.cpp, game_sv_*.cpp, xrServer_*.cpp). Compiled into the combined, client and server builds.
// Keep this file free of simulator logic: it must link without any of the excluded A-Life/xrServer objects.
#include "stdafx.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "ai_space.h"
#include "ai_debug.h"
#include "script_engine.h"
#include "MainMenu.h"
#include "object_factory.h"
#ifdef DEBUG
#	include "moving_objects.h"
#endif // DEBUG

// --- data ---
LPCSTR alife_section = "alife";         // config section of the A-Life settings (autosave, saved games read it on the client too)
LPCSTR map_ver_string = "ver=";         // "/ver=<v>" server-option key parsed by Level_network_messages.cpp
BOOL g_SV_Disable_Auth_Check = FALSE;   // read by CLevel::Send; cvar registered by the server admin commands
int g_dwEventDelay = 0;                 // NET_Event timestamp offset (NET_Queue.h)
int g_sv_adm_menu_ping_limit = 25;      // admin players menu (UIMPPlayersAdm.cpp); cvar in console_commands_mp.cpp

// --- functions (null-safe: on a mirror ai().get_alife() is null) ---
extern void destroy_lua_wpn_params();

// Every level load starts with a new Lua state. Single-player and the worker: CALifeSimulator's constructor; a client: CLevel::net_start2, the same moment.
void restart_all()
{
	PROF_EVENT("restart_all", PROF_CAT(Scene));
	if (Core.ParamsData.test(ECoreParams::keep_lua))
		return;

	destroy_lua_wpn_params();
	MainMenu()->DestroyInternal(true);
	xr_delete(g_object_factory);
	ai().script_engine().init();

#ifdef DEBUG
	ai().moving_objects().clear	();
#endif // DEBUG
}

namespace detail
{
	bool object_exists_in_alife_registry(u32 id)
	{
		if (ai().get_alife())
		{
			return ai().alife().objects().object((ALife::_OBJECT_ID)id, true) != 0;
		}
		return false;
	}
} // detail

// Reads one spawn+update record of a saved game (saved_game_wrapper.cpp lists saves on every flavour; the registry load uses it too).
CSE_ALifeDynamicObject* CALifeObjectRegistry::get_object(IReader& file_stream)
{
	NET_Packet tNetPacket;
	u16 u_id;
	// Spawn
	tNetPacket.B.count = file_stream.r_u16();
	file_stream.r(tNetPacket.B.data, tNetPacket.B.count);
	tNetPacket.r_begin(u_id);
	R_ASSERT2(M_SPAWN==u_id, "Invalid packet ID (!= M_SPAWN)");

	string64 s_name;
	tNetPacket.r_stringZ(s_name);
#ifdef DEBUG
	if (psAI_Flags.test(aiALife)) {
		Msg					("Loading object %s [%d]b", s_name, tNetPacket.B.count);
	}
#endif
	// create entity
	CSE_Abstract* tpSE_Abstract = F_entity_Create(s_name);
	if (!tpSE_Abstract)
	{
		Msg("! Can't create entity '%s'", s_name);
		tNetPacket.B.count = file_stream.r_u16();
		file_stream.advance(tNetPacket.B.count);
		return nullptr;
	}
	CSE_ALifeDynamicObject* tpALifeDynamicObject = smart_cast<CSE_ALifeDynamicObject*>(tpSE_Abstract);
	R_ASSERT2(tpALifeDynamicObject, "Non-ALife object in the saved game!");
	tpALifeDynamicObject->Spawn_Read(tNetPacket);

	// Update
	tNetPacket.B.count = file_stream.r_u16();
	file_stream.r(tNetPacket.B.data, tNetPacket.B.count);
	tNetPacket.r_begin(u_id);
	R_ASSERT2(M_UPDATE==u_id, "Invalid packet ID (!= M_UPDATE)");
	tpALifeDynamicObject->UPDATE_Read(tNetPacket);

	return (tpALifeDynamicObject);
}

