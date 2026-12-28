#include "pch_script.h"
#include "../xrCore/mp_systime.h"
#include "Level.h"
#include "Level_Bullet_Manager.h"
#include "xrserver.h"
#include "xrmessages.h"
#include "game_cl_base.h"
#include "PHCommander.h"
#include "net_queue.h"
#include "MainMenu.h"
#include "space_restriction_manager.h"
#include "ai_space.h"
#include "script_engine.h"
#include "stalker_animation_data_storage.h"
#include "client_spawn_manager.h"
#include "seniority_hierarchy_holder.h"
#include "UIGameCustom.h"
#include "string_table.h"
#include "file_transfer.h"
#include "UI/UIGameTutorial.h"
#include "ui/UIPdaWnd.h"
#include "../xrNetServer/NET_AuthCheck.h"
#include "script_attachment_manager.h"
#include "../xrphysics/physicscommon.h"
extern ENGINE_API bool g_dedicated_server;

const int max_objects_size = 2 * 1024;
const int max_objects_size_in_save = 8 * 1024;

extern bool g_b_ClearGameCaptions;

void CLevel::remove_objects()
{
	PROF_EVENT("remove_objects", PROF_CAT(Scene));
	if (!IsGameTypeSingle()) Msg("CLevel::remove_objects - Start");
	BOOL b_stored = psDeviceFlags.test(rsDisableObjectsAsCrows);

	// SLS_Clear sends children before parents and the actor last. Keep that order for Lua net_destroy.
	Objects.SetDestroyInEventOrder(OnServer());
	int loop = 5;
	while (loop)
	{
#if !MP_CLIENT_BUILD
		if (OnServer())
		{
			R_ASSERT(Server);
			Server->SLS_Clear();
		}
#endif

		if (OnClient())
			ClearAllObjects();

		for (int i = 0; i < 20; ++i)
		{
			snd_Events.clear();
			psNET_Flags.set(NETFLAG_MINIMIZEUPDATES,FALSE);
			// ugly hack for checks that update is twice on frame
			// we need it since we do updates for checking network messages
			++(Device.dwFrame);
			psDeviceFlags.set(rsDisableObjectsAsCrows,TRUE);
			ClientReceive();
			ProcessGameEvents();
			Objects.Update(false);
            Objects.ProcessDestroyQueue();
#ifdef DEBUG
			Msg						("Update objects list...");
#endif // #ifdef DEBUG
			Objects.dump_all_objects();
		}

		if (Objects.o_count() == 0)
			break;
		else
		{
			--loop;
			Msg("Objects removal next loop. Active objects count=%d", Objects.o_count());
		}
	}

	Objects.SetDestroyInEventOrder(false);
	delete_data(m_script_attachments);
	BulletManager().Clear();
	ph_commander().clear();
	ph_commander_scripts().clear();

	if (!g_dedicated_server)
		space_restriction_manager().clear();

	psDeviceFlags.set(rsDisableObjectsAsCrows, b_stored);
	g_b_ClearGameCaptions = true;

	if (!g_dedicated_server)
		ai().script_engine().collect_all_garbage();

	stalker_animation_data_storage().clear();

	VERIFY(Render);
	Render->models_Clear(FALSE);

	Render->clear_static_wallmarks();

#ifdef DEBUG
	if(!g_dedicated_server)
		if (!client_spawn_manager().registry().empty())
			client_spawn_manager().dump				();
#endif // DEBUG
	if (!g_dedicated_server)
	{
#ifdef DEBUG
		VERIFY(client_spawn_manager().registry().empty());
#endif
		client_spawn_manager().clear();
	}

	g_pGamePersistent->destroy_particles(false);

	//.	xr_delete									(m_seniority_hierarchy_holder);
	//.	m_seniority_hierarchy_holder				= xr_new<CSeniorityHierarchyHolder>();
	if (!IsGameTypeSingle()) Msg("CLevel::remove_objects - End");
}

#ifdef DEBUG
	extern void	show_animation_stats	();
#endif // DEBUG

extern CUISequencer* g_tutorial;
extern CUISequencer* g_tutorial2;

void CLevel::net_Stop()
{
	Msg("- Disconnect");

	if (CurrentGameUI())
	{
		CurrentGameUI()->HideShownDialogs();
		CurrentGameUI()->GetPdaMenu().Reset();
	}

	if (g_tutorial && !g_tutorial->Persistent())
		g_tutorial->Stop();

	if (g_tutorial2 && !g_tutorial->Persistent())
		g_tutorial2->Stop();

	bReady = false;
	m_bGameConfigStarted = FALSE;

	if (m_file_transfer)
		xr_delete(m_file_transfer);

	if (IsDemoPlay() && m_current_spectator) //destroying demo spectator ...
	{
		m_current_spectator->setDestroy(TRUE);
		SetControlEntity(NULL); //m_current_spectator == CurrentControlEntity()
		m_current_spectator = NULL;
	}
	else if (IsDemoSave() && !IsDemoInfoSaved())
		SaveDemoInfo();

	if (MP_MIRROR()) // mp: leave the server first. It would go on sending objects while we remove them, and nothing of ours may reach it for an actor that is going
	{
		IPureClient::Disconnect();
		net_Disconnected = TRUE; // Send is a no-op from here on
		StartProcessQueue();
		while (net_msg_Retreive()) net_msg_Release();
		EndProcessQueue();
		extern void mp_drop_events(); // Level.cpp
		mp_drop_events();
	}

	remove_objects();

	//WARNING ! remove_objects() uses this flag, so position of this line must e here ..
	game_configured = FALSE;

	IGame_Level::net_Stop();
	IPureClient::Disconnect();

	if (Server)
	{
		Server->Disconnect();
		xr_delete(Server);
	}

    Msg("Device.LuaGC clear");
    Device.LuaGC.clear();
    Device.LuaGCDebug.clear();

	if (!g_dedicated_server)
		ai().script_engine().collect_all_garbage();

#ifdef DEBUG
	show_animation_stats		();
#endif // DEBUG
}


void CLevel::ClientSend()
{
	if (MP_MIRROR()) return; // mp: a mirror sends nothing yet (no avatar); its replicas are Remote() and cannot export
	if (GameID() != eGameIDSingle && OnClient())
	{
		if (!net_HasBandwidth()) return;
	};

	NET_Packet P;
	u32 start = 0;
	//----------- for E3 -----------------------------
	//	if () 
	{
		//		if (!(Game().local_player) || Game().local_player->testFlag(GAME_PLAYER_FLAG_VERY_VERY_DEAD)) return;
		if (CurrentControlEntity())
		{
			CObject* pObj = CurrentControlEntity();
			if (!pObj->getDestroy() && pObj->net_Relevant())
			{
				P.w_begin(M_CL_UPDATE);


				P.w_u16(u16(pObj->ID()));
				P.w_u32(0); //reserved place for client's ping

				pObj->net_Export(P);

				if (P.B.count > 9)
				{
					if (!OnServer())
						Send(P, net_flags(FALSE));
				}
			}
		}
	};
	if (m_file_transfer)
	{
		m_file_transfer->update_transfer();
		m_file_transfer->stop_obsolete_receivers();
	}
	if (OnClient())
	{
		Flush_Send_Buffer();
		return;
	}
	//-------------------------------------------------
	while (1)
	{
		P.w_begin(M_UPDATE);
		start = Objects.net_Export(&P, start, max_objects_size);

		if (P.B.count > 2)
		{
			Device.Statistic->TEST3.Begin();
			Send(P, net_flags(FALSE));
			Device.Statistic->TEST3.End();
		}
		else
			break;
	}
}

u32 CLevel::Objects_net_Save(NET_Packet* _Packet, u32 start, u32 max_object_size)
{
	NET_Packet& Packet = *_Packet;
	u32 position;
	for (; start < Objects.o_count(); start++)
	{
		CObject* _P = Objects.o_get_by_iterator(start);
		CGameObject* P = smart_cast<CGameObject*>(_P);
		//		Msg			("save:iterating:%d:%s, size[%d]",P->ID(),*P->cName(), Packet.w_tell() );
		if (P && !P->getDestroy() && P->net_SaveRelevant())
		{
			Packet.w_u16(u16(P->ID()));
			Packet.w_chunk_open16(position);
			//			Msg						("save:saving:%d:%s",P->ID(),*P->cName());
			P->net_Save(Packet);
#ifdef DEBUG
			u32 size				= u32		(Packet.w_tell()-position)-sizeof(u16);
//			Msg						("save:saved:%d bytes:%d:%s",size,P->ID(),*P->cName());
			if				(size>=65536)			{
				Debug.fatal	(DEBUG_INFO,"Object [%s][%d] exceed network-data limit\n size=%d, Pend=%d, Pstart=%d",
					*P->cName(), P->ID(), size, Packet.w_tell(), position);
			}
#endif
			Packet.w_chunk_close16(position);
			//			if (0==(--count))		
			//				break;
			if (max_object_size >= (NET_PacketSizeLimit - Packet.w_tell()))
				break;
		}
	}
	return ++start;
}

void CLevel::ClientSave()
{
	NET_Packet P;
	u32 start = 0;

	for (;;)
	{
		P.w_begin(M_SAVE_PACKET);

		start = Objects_net_Save(&P, start, max_objects_size_in_save);

		if (P.B.count > 2)
			Send(P, net_flags(FALSE));
		else
			break;
	}
}

//extern	XRPHYSICS_API	float		phTimefactor;
extern BOOL g_SV_Disable_Auth_Check;

void CLevel::Send(NET_Packet& P, u32 dwFlags, u32 dwTimeout)
{
	if (IsDemoPlayStarted() || IsDemoPlayFinished()) return;
	// mp: a client's own actor runs stock code that raises events and spawns; the worker refuses them (strikes, then a kick).
	// Through: weapon keys, the wanted slot, blocked slots, our own falls (13.13 to 13.15). Looped back into our own queue, as the local server does in
	// single-player: the state changes of our own items, blocked slots and the sprint lock.
	if (MP_MIRROR() && P.B.count >= 2)
	{
		const u16 type = *(u16*)P.B.data;
		const u16 ev = type == M_EVENT && P.B.count >= 10 ? *(u16*)(P.B.data + 6) : 0xffff;
		bool fall = false; // our own landing: the reaction plays here at once, the damage is the worker's (13.15)
		if (ev == GE_HIT)
		{
			extern bool mp_own_fall(u16 dest, NET_Packet P);
			extern BOOL g_mp_dead;
			extern u16 g_mp_dead_actor;
			const u16 dest = *(u16*)(P.B.data + 8);
			P.r_seek(10); // the payload
			fall = !g_mp_dead && dest != g_mp_dead_actor && mp_own_fall(dest, P);
		}
		// The player's items (13.18). Moves within the inventory play here at once and are requests over there; take, drop, eat and the two halves of a
		// transfer (own inventory <-> open container) are requests only. Anything else stock code raises for other objects stays here.
		bool item = false, move = false;
		if (ev != 0xffff && g_actor)
		{
			extern BOOL g_mp_dead;
			extern u16 g_mp_dead_actor, g_mp_open;
			extern bool g_mp_no_loop;
			const u16 dest = *(u16*)(P.B.data + 8);
			const bool mine = dest == g_actor->ID() && dest != g_mp_dead_actor && !g_mp_dead;
			move = mine && (ev == GEG_PLAYER_ITEM2SLOT || ev == GEG_PLAYER_ITEM2BELT || ev == GEG_PLAYER_ITEM2RUCK);
			item = move || (mine && (ev == GE_OWNERSHIP_TAKE || ev == GE_OWNERSHIP_REJECT || ev == GEG_PLAYER_ITEM_EAT)) ||
				((mine || (dest == g_mp_open && !g_mp_dead)) && (ev == GE_TRADE_SELL || ev == GE_TRADE_BUY));
			move = move || (mine && ev == GEG_PLAYER_ACTIVATE_SLOT && !g_mp_no_loop);
			if (item) Msg("[mp] cl item request %u dest=%u item=%u", u32(ev), u32(dest), P.B.count >= 12 ? u32(*(u16*)(P.B.data + 10)) : 0xffffu);
		}
		if (fall || move || ((ev == GE_WPN_STATE_CHANGE || ev == GEG_PLAYER_WEAPON_HIDE_STATE || ev == GEG_PLAYER_DISABLE_SPRINT) && mp_own_state(Objects.net_Find(*(u16*)(P.B.data + 8)))))
		{
			u32& stamp = *(u32*)(P.B.data + 2);
			const u32 sent = stamp;
			stamp = MP_LOOPBACK_STAMP; // tells it from the worker's event for the same item (ProcessGameEvents)
			{
				xrSRWLockGuard g(prefetch_lock);
				game_events->insert(P);
			}
			stamp = sent;
		}
		const bool input = fall || item || ev == GE_INV_ACTION || ev == GEG_PLAYER_ACTIVATE_SLOT || ev == GEG_PLAYER_WEAPON_HIDE_STATE;
		if (!input && ev != GE_WPN_STATE_CHANGE && ev != GEG_PLAYER_DISABLE_SPRINT && (type == M_EVENT || type == M_EVENT_PACK || type == M_SPAWN || type == M_UPDATE))
		{
			static u32 n = 0;
			if (n++ < 20) Msg("[mp] cl not sent: message %u (event type %u)", u32(type), u32(ev));
			return;
		}
		if (type == M_EVENT && !input) return;
	}
	// optimize the case when server located in our memory
	if (psNET_direct_connect)
	{
		ClientID _clid;
		_clid.set(1);
		Server->OnMessage(P, _clid);
	}
#if !MP_CLIENT_BUILD
	else if (Server && game_configured && OnServer())
	{
#ifdef DEBUG
		VERIFY2(Server->IsPlayersMonitorLockedByMe() == false, "potential deadlock detected");
#endif
		Server->OnMessageSync(P, Game().local_svdpnid);
	}
#endif
	else
		IPureClient::Send(P, dwFlags, dwTimeout);

	if (g_pGameLevel && Level().game && GameID() != eGameIDSingle && !g_SV_Disable_Auth_Check)
	{
		// anti-cheat
		phTimefactor = 1.f;
		psDeviceFlags.set(rsConstantFPS,FALSE);
	}
}

void CLevel::net_Update()
{
	PROF_EVENT("net_Update", PROF_CAT(Network));
	if (game_configured)
	{
		// If we have enought bandwidth - replicate client data on to server
		Device.Statistic->netClient2.Begin();
		ClientSend();
		Device.Statistic->netClient2.End();
	}
	// If server - perform server-update
	if (Server && OnServer())
	{
		Device.Statistic->netServer.Begin();
		Server->Update();
		Device.Statistic->netServer.End();
	}
}

struct _NetworkProcessor : public pureFrame
{
	virtual void _BCL OnFrame()
	{
		if (g_pGameLevel && !Device.Paused()) g_pGameLevel->net_Update();
	}
} NET_processor;

pureFrame* g_pNetProcessor = &NET_processor;

const int ConnectionTimeOut = 60000; //1 min

bool CLevel::Connect2Server(const char* options)
{
	NET_Packet P;
	m_bConnectResultReceived = false;
	m_bConnectResult = true;

	if (!psNET_direct_connect && !MP_MIRROR())
	{
		xr_auth_strings_t tmp_ignore;
		xr_auth_strings_t tmp_check;
		fill_auth_check_params(tmp_ignore, tmp_check);
		FS.auth_generate(tmp_ignore, tmp_check);
	}

	if (!Connect(options)) return FALSE;
	//---------------------------------------------------------------------------
	if (psNET_direct_connect) m_bConnectResultReceived = true;
	u32 EndTime = GetTickCount() + ConnectionTimeOut;
	while (!m_bConnectResultReceived)
	{
		ClientReceive();
		Sleep(5);
		if (Server)
			Server->Update();
		//-----------------------------------------
		u32 CurTime = GetTickCount();
		if (CurTime > EndTime)
		{
			NET_Packet P;
			P.B.count = 0;
			P.r_pos = 0;

			P.w_u8(0);
			P.w_u8(0);
			P.w_stringZ("Data verification failed. Cheater?");

			OnConnectResult(&P);
		}
		if (net_isFails_Connect())
		{
			OnConnectRejected();
			Disconnect();
			return FALSE;
		}
		//-----------------------------------------
	}
	Msg("%c client : connection %s - <%s>", m_bConnectResult ? '*' : '!', m_bConnectResult ? "accepted" : "rejected",
	    m_sConnectResult.c_str());
	if (!m_bConnectResult)
	{
		if (Server)
		{
			Server->Disconnect();
			xr_delete(Server);
		}
		OnConnectRejected();
		Disconnect();
		return FALSE;
	};


	if (psNET_direct_connect)
		net_Syncronised = TRUE;
	else
		net_Syncronize();

	while (!net_IsSyncronised())
	{
		Sleep(1);
		if (net_Disconnected)
		{
			OnConnectRejected();
			Disconnect();
			return FALSE;
		}
	};

	//---------------------------------------------------------------------------
	//P.w_begin	(M_CLIENT_REQUEST_CONNECTION_DATA);
	//Send		(P, net_flags(TRUE, TRUE, TRUE, TRUE));
	//---------------------------------------------------------------------------
	return TRUE;
};

void CLevel::OnBuildVersionChallenge()
{
	NET_Packet P;
	P.w_begin(M_CL_AUTH);
#ifdef USE_DEBUG_AUTH
	u64 auth = MP_DEBUG_AUTH;
	Msg("* Sending auth value ...");
#else
	u64 auth = FS.auth_get();
#endif //#ifdef DEBUG
	P.w_u64(auth);
	SecureSend(P, net_flags(TRUE, TRUE, TRUE, TRUE));
};

void CLevel::OnConnectResult(NET_Packet* P)
{
	// multiple results can be sent during connection they should be "AND-ed"
	m_bConnectResultReceived = true;
	u8 result = P->r_u8();
	u8 res1 = P->r_u8();
	string512 ResultStr;
	P->r_stringZ_s(ResultStr);
	ClientID tmp_client_id;
	P->r_clientID(tmp_client_id);
	SetClientID(tmp_client_id);
	if (!result)
	{
		m_bConnectResult = false;
		switch (res1)
		{
		case ecr_data_verification_failed: //Standart error
			{
				if (strstr(ResultStr, "Data verification failed. Cheater?"))
					MainMenu()->SetErrorDialog(CMainMenu::ErrDifferentVersion);
			}
			break;
		case ecr_cdkey_validation_failed: //GameSpy CDKey
			{
				if (!xr_strcmp(ResultStr, "Invalid CD Key"))
					MainMenu()->SetErrorDialog(CMainMenu::ErrCDKeyInvalid); //, ResultStr);
				if (!xr_strcmp(ResultStr, "CD Key in use"))
					MainMenu()->SetErrorDialog(CMainMenu::ErrCDKeyInUse); //, ResultStr);
				if (!xr_strcmp(ResultStr, "Your CD Key is disabled. Contact customer service."))
					MainMenu()->SetErrorDialog(CMainMenu::ErrCDKeyDisabled); //, ResultStr);
			}
			break;
		case ecr_password_verification_failed: //login+password
			{
				MainMenu()->SetErrorDialog(CMainMenu::ErrInvalidPassword);
			}
			break;
		case ecr_have_been_banned:
			{
				if (!xr_strlen(ResultStr))
				{
					MainMenu()->OnSessionTerminate(
						CStringTable().translate("st_you_have_been_banned").c_str()
					);
				}
				else
				{
					MainMenu()->OnSessionTerminate(
						CStringTable().translate(ResultStr).c_str()
					);
				}
			}
			break;
		case ecr_profile_error:
			{
				if (!xr_strlen(ResultStr))
				{
					MainMenu()->OnSessionTerminate(
						CStringTable().translate("st_profile_error").c_str()
					);
				}
				else
				{
					MainMenu()->OnSessionTerminate(
						CStringTable().translate(ResultStr).c_str()
					);
				}
			}
		}
	};
	m_sConnectResult = ResultStr;
	if (result && MP_MIRROR())
	{
		// mp: level to load from the worker (see xrServer::SendConnectResult)
		if (NetUdp_Enabled())
		{
			// UDP: level arrives as SESSION_INFO on the system channel (docs/protocol.md 10.1)
			std::string lv, ver;
			if (!NetUdp_GetSessionInfo(lv, ver, 2000)) Msg("! [mp] mirror: no SESSION_INFO from server");
			xr_strcpy(m_game_description.map_name, lv.c_str());
			xr_strcpy(m_game_description.map_version, ver.c_str());
		}
		else // DirectPlay mirror: strings appended to the connect result
		{
			string512 opts;
			P->r_u8();
			P->r_stringZ_s(opts);
			P->r_stringZ_s(m_game_description.map_name);
			P->r_stringZ_s(m_game_description.map_version);
		}
		m_game_description.download_url[0] = 0;
		Msg("[mp] mirror: server level %s ver %s", m_game_description.map_name, m_game_description.map_version);
		return;
	}
	if (IsDemoSave() && result)
	{
		P->r_u8(); //server client or not
		shared_str server_options;
		P->r_stringZ(server_options);
		StartSaveDemo(server_options);
	}
};

void CLevel::ClearAllObjects()
{
	u32 CLObjNum = Level().Objects.o_count();

	bool ParentFound = true;

	while (ParentFound)
	{
		ParentFound = false;
		for (u32 i = 0; i < CLObjNum; i++)
		{
			CObject* pObj = Level().Objects.o_get_by_iterator(i);
			if (!pObj->H_Parent()) continue;
			//-----------------------------------------------------------
			NET_Packet GEN;
			GEN.w_begin(M_EVENT);
			//---------------------------------------------		
			GEN.w_u32(Level().timeServer());
			GEN.w_u16(GE_OWNERSHIP_REJECT);
			GEN.w_u16(pObj->H_Parent()->ID());
			GEN.w_u16(u16(pObj->ID()));
			{
				xrSRWLockGuard g(prefetch_lock); // mp: not around ProcessGameEvents, which takes it too
				game_events->insert(GEN);
			}
			if (g_bDebugEvents) ProcessGameEvents();
			//-------------------------------------------------------------
			ParentFound = true;
			//-------------------------------------------------------------
#ifdef DEBUG
			Msg ("Rejection of %s[%d] from %s[%d]", *(pObj->cNameSect()), pObj->ID(), *(pObj->H_Parent()->cNameSect()), pObj->H_Parent()->ID());
#endif
		};
		ProcessGameEvents();
	};

	CLObjNum = Level().Objects.o_count();

	for (u32 i = 0; i < CLObjNum; i++)
	{
		CObject* pObj = Level().Objects.o_get_by_iterator(i);
		if (pObj->H_Parent() != NULL)
		{
			if (IsGameTypeSingle())
			{
				FATAL("pObj->H_Parent()==NULL");
			}
			else
			{
				Msg("! ERROR: object's parent is not NULL");
			}
		}

		//-----------------------------------------------------------
		NET_Packet GEN;
		GEN.w_begin(M_EVENT);
		//---------------------------------------------		
		GEN.w_u32(Level().timeServer());
		GEN.w_u16(GE_DESTROY);
		GEN.w_u16(u16(pObj->ID()));
		{
			xrSRWLockGuard g(prefetch_lock);
			game_events->insert(GEN);
		}
		if (g_bDebugEvents) ProcessGameEvents();
		//-------------------------------------------------------------
		ParentFound = true;
		//-------------------------------------------------------------
#ifdef DEBUG
		Msg ("Destruction of %s[%d]", *(pObj->cNameSect()), pObj->ID());
#endif
	};
	ProcessGameEvents();
};

void CLevel::OnInvalidHost()
{
	IPureClient::OnInvalidHost();
	if (MainMenu()->GetErrorDialogType() == CMainMenu::ErrNoError)
		MainMenu()->SetErrorDialog(CMainMenu::ErrInvalidHost);
};

void CLevel::OnInvalidPassword()
{
	IPureClient::OnInvalidPassword();
	MainMenu()->SetErrorDialog(CMainMenu::ErrInvalidPassword);
};

void CLevel::OnSessionFull()
{
	IPureClient::OnSessionFull();
	if (MainMenu()->GetErrorDialogType() == CMainMenu::ErrNoError)
		MainMenu()->SetErrorDialog(CMainMenu::ErrSessionFull);
}

void CLevel::OnConnectRejected()
{
	IPureClient::OnConnectRejected();

	//	if (MainMenu()->GetErrorDialogType() != CMainMenu::ErrNoError)
	//		MainMenu()->SetErrorDialog(CMainMenu::ErrServerReject);
};

void CLevel::net_OnChangeSelfName(NET_Packet* P)
{
	if (!P) return;
	string64 NewName;
	P->r_stringZ(NewName);
	if (!strstr(*m_caClientOptions, "/name="))
	{
		string1024 tmpstr;
		xr_strcpy(tmpstr, *m_caClientOptions);
		xr_strcat(tmpstr, "/name=");
		xr_strcat(tmpstr, NewName);
		m_caClientOptions = tmpstr;
	}
	else
	{
		string1024 tmpstr;
		xr_strcpy(tmpstr, *m_caClientOptions);
		*(strstr(tmpstr, "name=") + 5) = 0;
		xr_strcat(tmpstr, NewName);
		const char* ptmp = strstr(strstr(*m_caClientOptions, "name="), "/");
		if (ptmp)
			xr_strcat(tmpstr, ptmp);
		m_caClientOptions = tmpstr;
	}
}
