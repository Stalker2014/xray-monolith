// mp (server only): server-authoritative inventory and validation categories (phase 3.3 / 3.4).
//
// A remote client never reaches the stock event handlers directly. Its M_EVENTs are queued on the net thread (mp_val_queue_event) and, on the
// main thread, checked here (existence, ownership, range, container state, weight, slot) before they are executed through the stock
// Process_event path *as the server client* (so GE_OWNERSHIP_TAKE / GE_OWNERSHIP_REJECT / GE_TRADE_* / GEG_PLAYER_ITEM2* keep their
// CInventory logic and replication; nothing is reimplemented). Anything else is a permission violation. Violations add strikes per
// category (move, hit, packet, perm); `mp_val_strikes` within `mp_val_window` s trigger the category's setting (0 none, 1 kick, 2 ban).
// Also here: mp_trade (atomic item/money swap between two avatars) and the Lua entry points (level.mp_inv_event, level.mp_trade).
#include "stdafx.h"
#include "xrServer.h"
#include "mp_player.h"
#include "mp_validation.h"
#include "xr_level_controller.h"
#include "Level.h"
#include "Actor.h"
#include "Inventory.h"
#include "Weapon.h"
#include "inventory_item.h"
#include "InventoryOwner.h"
#include "game_sv_base.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Items.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "trade.h"
#include "Hit.h"
#include "../Include/xrRender/Kinematics.h"
#include "relation_registry.h"
#include "script_callback_ex.h"
#include "script_game_object.h"
#include "game_object_space.h"
#include <map>

int g_mp_val_mode[VC_N] = {1, 1, 1, 1}; // default: kick (after the strikes below). 0 off, 1 kick, 2 ban
int g_mp_val_strikes = 5;
int g_mp_val_window = 30;
int g_mp_val_ban_s = 3600;
float g_mp_pickup_range = 3.5f;
float g_mp_trade_range = 6.f;
float g_mp_weight_factor = 3.f;

static const char* hook_event(u16 av, const char* name, u16 dest, u16 item, u16 extra, const char* sarg);
static const char* hook_trade(u16 a, u16 b, const char* sa, const char* sb, int money);
static const char* hook_npc_trade(u16 av, u16 npc, const char* sell, const char* buy);
static int hook_count(int cat, int what);
static const char* const s_cat_name[VC_N] = {"move", "hit", "packet", "perm"};

namespace
{
struct VS // per client
{
	u32 strikes[VC_N] = {}, t0[VC_N] = {}, total[VC_N] = {};
	int action = 0, action_cat = 0; // pending penalty: 1 kick, 2 ban; category that triggered it
	struct Q { u16 first; xr_vector<u8> second; u32 t; };
	xr_vector<Q> q; // queued M_EVENT / M_MP_TRADE bodies (type, bytes after it, arrival time), main thread drains
};
xrCriticalSection s_cs;
std::map<u32, VS> s_vs;
u32 s_cnt[VC_N][3]; // violations, kicks, bans
u32 s_ev_ok, s_ev_rej, s_trade_ok, s_trade_rej;
char s_why[200];

const char* why(const char* f, ...)
{
	va_list a; va_start(a, f); vsnprintf(s_why, sizeof(s_why), f, a); va_end(a);
	return s_why;
}
} // namespace

void mp_val_load_ini()
{
	static bool done = false;
	if (done) return;
	done = true;
	g_mp_inv_event_hook = hook_event; g_mp_trade_hook = hook_trade; g_mp_val_count_hook = hook_count; g_mp_npc_trade_hook = hook_npc_trade; // the Lua entry points exist from the first tick
	string_path fn;
	if (!FS.exist(fn, "$game_config$", "axr_options.ltx")) return;
	CInifile ini(fn, TRUE, TRUE, FALSE);
	if (!ini.section_exist("mp_validation")) return;
	static const char* keys[VC_N] = {"move", "hit", "packet", "perm"};
	for (int i = 0; i < VC_N; ++i)
		if (ini.line_exist("mp_validation", keys[i])) g_mp_val_mode[i] = _min(2, _max(0, ini.r_s32("mp_validation", keys[i])));
	if (ini.line_exist("mp_validation", "strikes")) g_mp_val_strikes = _max(1, ini.r_s32("mp_validation", "strikes"));
	if (ini.line_exist("mp_validation", "window")) g_mp_val_window = _max(1, ini.r_s32("mp_validation", "window"));
	if (ini.line_exist("mp_validation", "ban_seconds")) g_mp_val_ban_s = _max(1, ini.r_s32("mp_validation", "ban_seconds"));
	Msg("[mp] validation settings: move=%d hit=%d packet=%d perm=%d strikes=%d/%ds (0 off, 1 kick, 2 ban)", g_mp_val_mode[0], g_mp_val_mode[1], g_mp_val_mode[2], g_mp_val_mode[3], g_mp_val_strikes, g_mp_val_window);
}

void mp_val_violation(xrClientData* CL, int cat, const char* reason)
{
	if (!CL || cat < 0 || cat >= VC_N) return;
	xrCriticalSection::raii g(&s_cs);
	VS& v = s_vs[CL->ID.value()];
	const u32 now = Device.dwTimeGlobal;
	if (now - v.t0[cat] > u32(g_mp_val_window) * 1000u) { v.t0[cat] = now; v.strikes[cat] = 0; }
	++v.strikes[cat]; ++v.total[cat]; ++s_cnt[cat][0];
	Msg("! [mp] violation client 0x%08x %s: %s (strike %u/%d, mode %d)", CL->ID.value(), s_cat_name[cat], reason, v.strikes[cat], g_mp_val_strikes, g_mp_val_mode[cat]);
	if (g_mp_val_mode[cat] > 0 && v.strikes[cat] >= u32(g_mp_val_strikes)) { if (g_mp_val_mode[cat] >= v.action) v.action_cat = cat; v.action = _max(v.action, g_mp_val_mode[cat]); }
}

// message types a remote client has no business sending: each one is a packet violation and is dropped. Everything else passes as before.
bool mp_val_gate(xrServer*, xrClientData* CL, u16 type)
{
	switch (type)
	{
	case M_SPAWN: case M_UPDATE: case M_SAVE_GAME: case M_LOAD_GAME: case M_RELOAD_GAME: case M_CHANGE_LEVEL: case M_SAVE_PACKET:
	case M_SWITCH_DISTANCE: case M_GAMEMESSAGE: case M_STATISTIC_UPDATE: case M_CHANGE_LEVEL_GAME: case M_REMOTE_CONTROL_AUTH:
	case M_REMOTE_CONTROL_CMD: case M_FILE_TRANSFER: case M_PLAYER_FIRE:
		{
			char b[64]; xr_sprintf(b, "message type %u not allowed from a remote client", (u32)type);
			mp_val_violation(CL, VC_PACKET, b);
			return false;
		}
	}
	return true;
}

void mp_val_queue_event(xrClientData* CL, u16 type, NET_Packet& P)
{
	const u32 n = P.r_elapsed();
	if (n < (type == M_EVENT ? 8u : 3u) || n > 256) { mp_val_violation(CL, VC_PACKET, "event of bad size"); return; }
	xrCriticalSection::raii g(&s_cs);
	VS& v = s_vs[CL->ID.value()];
	if (v.q.size() >= 32) { ++s_cnt[VC_PACKET][0]; return; } // flood: drop (a strike would let a spoofed-address flood kick an honest client)
	xr_vector<u8> b(n);
	P.r(b.data(), n);
	v.q.push_back({type, std::move(b), Device.dwTimeGlobal});
}

// ---------------------------------------------------------------------------------------------------------------------------------
// validation of one inventory event
static CActor* av_actor(u16 eid) { return smart_cast<CActor*>(Level().Objects.net_Find(eid)); }

static CInventoryItem* online_item(u16 id)
{
	CObject* o = Level().Objects.net_Find(id);
	return o && !o->getDestroy() ? smart_cast<CInventoryItem*>(o) : nullptr;
}

static const char* check_container(xrServer* S, u16 av, CActor* A, u16 dest, bool taking)
{
	CSE_Abstract* e = S->game->get_entity_from_eid(dest);
	if (!e) return why("container %u does not exist", (u32)dest);
	CObject* co = Level().Objects.net_Find(dest);
	if (!co || co->Position().distance_to(A->Position()) > g_mp_pickup_range + 1.f) return why("container %u out of range", (u32)dest);
	if (CSE_ALifeInventoryBox* box = smart_cast<CSE_ALifeInventoryBox*>(e))
	{
		if (box->m_closed || (taking && !box->m_can_take)) return why("container %u is closed", (u32)dest);
		return nullptr;
	}
	CSE_ALifeCreatureAbstract* cr = smart_cast<CSE_ALifeCreatureAbstract*>(e);
	CSE_ALifeTraderAbstract* tr = smart_cast<CSE_ALifeTraderAbstract*>(e);
	if (cr && tr && !cr->g_Alive() && taking)
	{
		if (mp_is_avatar(dest)) return why("other player's corpse container");
		if (tr->m_deadbody_closed || !tr->m_deadbody_can_take) return why("corpse %u is closed", (u32)dest);
		return nullptr;
	}
	(void)av;
	return why("entity %u is not an open container (other player or npc inventory)", (u32)dest);
}

// P is positioned at the payload (after timestamp, type, destination). Returns null when the event may run. `cat` = category of a failure.
static const char* check_event(xrServer* S, u16 av, u16 ev, u16 dest, NET_Packet& P, int& cat)
{
	cat = VC_PERM;
	if (!S->game) return "no game";
	CActor* A = av_actor(av);
	if (!A) return "avatar is not online";
	if (!A->g_Alive()) return "avatar is dead";
	switch (ev)
	{
	case GE_INV_ACTION:
		{ // the weapon keys of a playing client, run by the stock CActor::OnEvent on its avatar (13.13): u16 cmd, u32 flags, 2 x s32 seeds
			if (dest != av || P.r_elapsed() != 14) return "bad input action";
			const u16 cmd = P.r_u16();
			if (!mp_inv_action_allowed(cmd))
				return why("input action %u not allowed", (u32)cmd);
			return nullptr;
		}
	case GE_OWNERSHIP_TAKE:
	case GE_TRADE_BUY:
		{
			// an item released from a box this same tick still hangs under it on the level side: measure to what holds it
			auto item_pos = [](CInventoryItem* i) -> Fvector { CObject* o = &i->object(); return o->H_Parent() ? o->H_Parent()->Position() : o->Position(); };
			if (P.r_elapsed() < 2) return "short packet";
			const u16 item = P.r_u16();
			CSE_Abstract* ie = S->game->get_entity_from_eid(item);
			if (!ie || !smart_cast<CSE_ALifeInventoryItem*>(ie)) return why("item %u does not exist", (u32)item);
			CInventoryItem* ii = online_item(item);
			if (!ii) return why("item %u is not online", (u32)item);
			if (ie->ID_Parent != 0xffff)
			{
				if (ie->ID_Parent == av) return "item is already in your inventory";
				const u16 owner = mp_player_of(item);
				return owner != MP_NO_PLAYER ? "item belongs to another player" : "item is held by another entity";
			}
			if (!ii->CanTake()) return "item cannot be taken";
			if (dest != av)
			{
				if (const char* r = check_container(S, av, A, dest, false)) return r; // putting an item into a container
				if (!(smart_cast<CSE_ALifeInventoryBox*>(S->game->get_entity_from_eid(dest)))) return "can only put items into a box";
				if (item_pos(ii).distance_to(A->Position()) > g_mp_pickup_range) return "item out of range";
				return nullptr;
			}
			if (item_pos(ii).distance_to(A->Position()) > g_mp_pickup_range) return "item out of range";
			if (A->inventory().TotalWeight() + ii->Weight() > A->MaxCarryWeight() * g_mp_weight_factor) return "overweight";
			return nullptr;
		}
	case GE_OWNERSHIP_REJECT:
	case GE_TRADE_SELL:
		{
			if (P.r_elapsed() < 2) return "short packet";
			const u16 item = P.r_u16();
			CSE_Abstract* ie = S->game->get_entity_from_eid(item);
			if (!ie || !smart_cast<CSE_ALifeInventoryItem*>(ie)) return why("item %u does not exist", (u32)item);
			if (ie->ID_Parent == 0xffff) return "item has no owner";
			if (ie->ID_Parent != dest) return "item is not in that container";
			if (P.r_elapsed() >= 1)
			{
				if (P.r_u8() != 0) return "destroy flag not allowed";
				if (P.r_elapsed() >= int(sizeof(Fvector)))
				{
					Fvector d; P.r_vec3(d);
					if (!(d.x == d.x && d.y == d.y && d.z == d.z) || d.distance_to(A->Position()) > g_mp_pickup_range) return "drop position out of range";
				}
			}
			if (dest == av) return nullptr;
			if (mp_is_avatar(dest)) return "item belongs to another player";
			return check_container(S, av, A, dest, true);
		}
	case GEG_PLAYER_ITEM2SLOT:
	case GEG_PLAYER_ITEM2BELT:
	case GEG_PLAYER_ITEM2RUCK:
	case GEG_PLAYER_ITEM_EAT:
		{
			if (P.r_elapsed() < 2) return "short packet";
			const u16 item = P.r_u16();
			CSE_Abstract* ie = S->game->get_entity_from_eid(item);
			if (!ie || ie->ID_Parent != av || dest != av) return "item is not in your inventory";
			if (!online_item(item)) return "item is not online";
			if (ev == GEG_PLAYER_ITEM2SLOT)
			{
				if (P.r_elapsed() < 2) return "short packet";
				const u16 slot = P.r_u16();
				if (slot == 0xffff || slot > A->inventory().LastSlot()) return "bad slot";
			}
			return nullptr;
		}
	case GEG_PLAYER_ACTIVATE_SLOT:
		{
			if (dest != av || P.r_elapsed() < 2) return "bad event";
			const u16 slot = P.r_u16();
			if (slot != 0xffff && slot > A->inventory().LastSlot()) return "bad slot";
			return nullptr;
		}
	case GEG_PLAYER_WEAPON_HIDE_STATE: // ladder: u16 slot mask, u8 block; its own avatar only
		return dest == av && P.r_elapsed() == 3 ? nullptr : "bad hide state";
	case GE_INSTALL_UPGRADE:
		{ // the stock upgrade UI installs through Lua (cost, tech level); a raw event would skip them
			shared_str up; P.r_stringZ(up);
			CSE_Abstract* ie = S->game->get_entity_from_eid(dest);
			if (!ie || ie->ID_Parent != av) return "item is not in your inventory";
			if (!pSettings->section_exist(up)) return "unknown upgrade";
			return "upgrades are installed by the worker (no client event)";
		}
	case GE_HIT:
		{ // a playing client's own landing (13.15): 36 bytes, hitter = weapon = itself. The worker's avatar is placed, it does not fall. All it can do is hurt the sender.
			cat = VC_HIT;
			if (dest != av || P.r_elapsed() != 36) return "forged damage/kill event";
			const u32 at = P.r_tell();
			SHit H;
			H.PACKET_TYPE = ev;
			H.Read_Packet_Cont(P);
			IKinematics* K = smart_cast<IKinematics*>(A->Visual());
			if (H.whoID != av || H.weaponID != av || (H.hit_type != ALife::eHitTypeStrike && H.hit_type != ALife::eHitTypeRadiation) || !_valid(H.power) || H.power < 0.f ||
			    H.impulse != 0.f || !_valid(H.p_in_bone_space) || (H.boneID != BI_NONE && (!K || H.boneID >= K->LL_BoneCount())))
				return "forged damage/kill event";
			float& power = *(float*)(P.B.data + at + 6); // after u16 hitter, u16 weapon, u16 dir
			power = _min(power, 10.f); // 1 = the whole health bar before armour
			return nullptr;
		}
	case GE_HIT_STATISTIC: case GE_DIE: case GE_ASSIGN_KILLER:
		cat = VC_HIT;
		return "forged damage/kill event";
	default:
		return why("event type %u not allowed from a remote client", (u32)ev);
	}
}

// Parse an M_EVENT body (positioned after the message type), validate, execute. Returns null if executed, else the reject reason.
static const char* run_event(xrServer* S, u16 av, xrClientData* CL, NET_Packet& P)
{
	const u32 mark = P.r_tell();
	u32 ts; u16 ev, dest;
	P.r_u32(ts); P.r_u16(ev); P.r_u16(dest);
	int cat = VC_PERM;
	const char* r = check_event(S, av, ev, dest, P, cat);
	if (r)
	{
		++s_ev_rej;
		Msg("! [mp] inventory event %u dest=%u from avatar %u rejected: %s", (u32)ev, (u32)dest, (u32)av, r);
		if (CL) mp_val_violation(CL, cat, r);
		return r;
	}
	P.r_seek(mark);
	IClient* sv = S->GetServerClient();
	if (!sv) return "no server client";
	++s_ev_ok;
	S->Process_event(P, sv->ID); // as the server client: ownership checks of the stock path pass, all other logic is the stock logic
	return nullptr;
}

static void run_trade_msg(xrServer* S, xrClientData* CL, NET_Packet& P);

// A weapon key press while the avatar's weapon is still busy (draw, reload): the client's own weapon was ready when it was pressed (it does not send
// presses made while busy), ours is a tick or two behind. Hold it, and everything after it, until ours is ready too; otherwise the shot is lost here only.
static const u32 MP_HOLD_MS = 300;
static bool hold_press(u16 av, const VS::Q& b)
{
	if (b.first != M_EVENT || b.second.size() < 14 || Device.dwTimeGlobal - b.t >= MP_HOLD_MS) return false;
	const u8* d = b.second.data(); // u32 time, u16 event, u16 dest, u16 cmd, u32 flags
	if (*(const u16*)(d + 4) != GE_INV_ACTION || !(*(const u32*)(d + 10) & CMD_START)) return false;
	CActor* A = av_actor(av);
	if (!A) return false;
	CInventory& inv = A->inventory();
	if (inv.GetActiveSlot() != inv.GetNextActiveSlot()) return true;
	CWeapon* w = smart_cast<CWeapon*>(inv.ActiveItem());
	const u16 cmd = *(const u16*)(d + 8);
	if (!w) return false;
	// a reload pressed in the tick in which the last shot's animation ends is cancelled by that end (stock: the idle event comes after the reload event)
	const bool last_shot = cmd == kWPN_RELOAD && w->GetState() == CWeapon::eFire && !w->IsWorking();
	const bool mode = (cmd == kWPN_FIREMODE_NEXT || cmd == kWPN_FIREMODE_PREV) && w->GetState() != CHUDState::eIdle;
	return w->IsPending() || last_shot || mode;
}

void mp_val_drain(xrServer* S, xrClientData* CL)
{
	xr_vector<VS::Q> q;
	{
		xrCriticalSection::raii g(&s_cs);
		auto it = s_vs.find(CL->ID.value());
		if (it == s_vs.end() || it->second.q.empty()) return;
		q.swap(it->second.q);
	}
	for (auto it = q.begin(); it != q.end(); ++it)
	{
		auto& b = *it;
		if (!CL->mp_has_avatar || CL->mp_dead_av) { ++s_ev_rej; continue; }
		if (hold_press(CL->mp_avatar_eid, b))
		{
			xrCriticalSection::raii g(&s_cs);
			auto& rest = s_vs[CL->ID.value()].q;
			rest.insert(rest.begin(), std::make_move_iterator(it), std::make_move_iterator(q.end()));
			return;
		}
		NET_Packet P;
		P.w_begin(b.first);
		P.w(b.second.data(), (u32)b.second.size());
		u16 t; P.r_begin(t);
		if (t == M_EVENT) run_event(S, CL->mp_avatar_eid, CL, P);
		else run_trade_msg(S, CL, P);
	}
}

void mp_val_tick(xrServer* S)
{
	mp_val_load_ini();
	struct Act { u32 id; int act, cat; };
	xr_vector<Act> acts;
	{
		xrCriticalSection::raii g(&s_cs);
		for (auto& kv : s_vs) if (kv.second.action) { acts.push_back({kv.first, kv.second.action, kv.second.action_cat}); kv.second.action = 0; for (int i = 0; i < VC_N; ++i) kv.second.strikes[i] = 0; }
		if (s_vs.size() > 512) // forget clients that left
			for (auto it = s_vs.begin(); it != s_vs.end();) { ClientID c; c.set(it->first); if (!S->ID_to_client(c, true)) it = s_vs.erase(it); else ++it; }
	}
	for (auto& a : acts)
	{
		ClientID c; c.set(a.id);
		xrClientData* X = S->ID_to_client(c);
		if (!X) continue;
		Msg("! [mp] validation: %s client 0x%08x (%s)", a.act == 2 ? "BAN" : "KICK", a.id, s_cat_name[a.cat]);
		s_cnt[a.cat][a.act]++;
		if (a.act == 2) S->BanClient(X, (u32)g_mp_val_ban_s);
		S->DisconnectClient(X, "mp validation");
	}
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Lua / console entry points
static const char* hook_event(u16 av, const char* name, u16 dest, u16 item, u16 extra, const char* sarg)
{
	xrServer* S = Level().Server;
	if (!S || !S->game) return "no server";
	if (dest == 0xffff) dest = av;
	struct E { const char* n; u16 t; } tab[] = {{"take", GE_OWNERSHIP_TAKE}, {"drop", GE_OWNERSHIP_REJECT}, {"sell", GE_TRADE_SELL}, {"buy", GE_TRADE_BUY},
		{"slot", GEG_PLAYER_ITEM2SLOT}, {"belt", GEG_PLAYER_ITEM2BELT}, {"ruck", GEG_PLAYER_ITEM2RUCK}, {"eat", GEG_PLAYER_ITEM_EAT},
		{"activate_slot", GEG_PLAYER_ACTIVATE_SLOT}, {"upgrade", GE_INSTALL_UPGRADE}, {"hit", GE_HIT}, {"money", GE_MONEY}, {"destroy", GE_DESTROY}};
	u16 ev = 0xffff;
	for (auto& e : tab) if (!xr_strcmp(e.n, name)) ev = e.t;
	if (ev == 0xffff) return "unknown event name";
	NET_Packet P;
	P.w_begin(M_EVENT);
	P.w_u32(Level().timeServer());
	P.w_u16(ev);
	P.w_u16(ev == GE_INSTALL_UPGRADE ? item : dest);
	switch (ev)
	{
	case GE_INSTALL_UPGRADE: P.w_stringZ(sarg ? sarg : ""); break;
	case GEG_PLAYER_ACTIVATE_SLOT: P.w_u16(extra); break;
	case GEG_PLAYER_ITEM2SLOT: P.w_u16(item); P.w_u16(extra); P.w_u8(0); break;
	case GE_OWNERSHIP_REJECT: case GE_TRADE_SELL: P.w_u16(item); if (extra == 1) { P.w_u8(0); Fvector v = {1e6f, 0, 0}; P.w_vec3(v); } break; // extra 1: with a drop position far away
	case GE_HIT: case GE_MONEY: case GE_DESTROY: P.w_u16(item); P.w_u32(1000000); break;
	default: P.w_u16(item);
	}
	u16 t; P.r_begin(t);
	const char* r = run_event(S, av, nullptr, P); // no strikes through this entry point: it is a test and tooling hook
	return r ? r : "ok";
}

static void parse_ids(const char* s, xr_vector<u16>& out)
{
	while (s && *s) { while (*s == ',' || *s == ' ') ++s; if (!*s) break; out.push_back((u16)atoi(s)); while (*s && *s != ',') ++s; }
}

static void send_pair(xrServer* S, u16 from, u16 to, u16 item)
{
	IClient* sv = S->GetServerClient();
	NET_Packet P; u16 t;
	P.w_begin(M_EVENT); P.w_u32(Level().timeServer()); P.w_u16(GE_TRADE_SELL); P.w_u16(from); P.w_u16(item); P.r_begin(t);
	S->Process_event(P, sv->ID);
	P.w_begin(M_EVENT); P.w_u32(Level().timeServer()); P.w_u16(GE_TRADE_BUY); P.w_u16(to); P.w_u16(item); P.r_begin(t);
	S->Process_event(P, sv->ID);
}

static const char* do_trade(u16 a, u16 b, xr_vector<u16> ia, xr_vector<u16> ib, int money)
{
	xrServer* S = Level().Server;
	if (!S || !S->game || !S->GetServerClient()) return "no server";
	auto fail = [&](const char* r) { ++s_trade_rej; Msg("! [mp] trade %u<->%u rejected: %s", (u32)a, (u32)b, r); return r; };
	if (a == b || !mp_is_avatar(a) || !mp_is_avatar(b)) return fail("both parties must be different avatars");
	CActor* A = av_actor(a); CActor* B = av_actor(b);
	if (!A || !B || !A->g_Alive() || !B->g_Alive()) return fail("a party is not online or dead");
	if (A->Position().distance_to(B->Position()) > g_mp_trade_range) return fail("parties out of range");
	if (ia.empty() && ib.empty() && money == 0) return fail("nothing to trade");
	float wa = 0.f, wb = 0.f; // weight leaving A / B
	auto check_side = [&](xr_vector<u16>& ids, u16 owner, float& w, const xr_vector<u16>& other) -> const char* {
		for (size_t i = 0; i < ids.size(); ++i)
		{
			for (size_t j = 0; j < i; ++j) if (ids[j] == ids[i]) return "duplicate item";
			for (u16 o : other) if (o == ids[i]) return "item on both sides";
			CSE_Abstract* e = S->game->get_entity_from_eid(ids[i]);
			if (!e || !smart_cast<CSE_ALifeInventoryItem*>(e)) return "item does not exist";
			if (e->ID_Parent != owner) return "item is not owned by that party";
			CInventoryItem* ii = online_item(ids[i]);
			if (!ii) return "item is not online";
			w += ii->Weight();
		}
		return nullptr;
	};
	if (const char* r = check_side(ia, a, wa, ib)) return fail(r);
	if (const char* r = check_side(ib, b, wb, ia)) return fail(r);
	if (A->inventory().TotalWeight() - wa + wb > A->MaxCarryWeight() * g_mp_weight_factor) return fail("party A would be overweight");
	if (B->inventory().TotalWeight() - wb + wa > B->MaxCarryWeight() * g_mp_weight_factor) return fail("party B would be overweight");
	if (money > 0 && A->get_money() < u32(money)) return fail("party A has not enough money");
	if (money < 0 && B->get_money() < u32(-money)) return fail("party B has not enough money");
	// everything checked: perform (server entity state changes synchronously, so a later item cannot fail on an earlier one)
	for (u16 i : ia) send_pair(S, a, b, i);
	for (u16 i : ib) send_pair(S, b, a, i);
	if (money) { A->set_money(u32(int(A->get_money()) - money), true); B->set_money(u32(int(B->get_money()) + money), true); }
	++s_trade_ok;
	Msg("[mp] trade %u<->%u ok: %u items out, %u items in, money %d", (u32)a, (u32)b, (u32)ia.size(), (u32)ib.size(), money);
	return "ok";
}

static const char* hook_trade(u16 a, u16 b, const char* sa, const char* sb, int money)
{
	xr_vector<u16> ia, ib;
	parse_ids(sa, ia); parse_ids(sb, ib);
	return do_trade(a, b, ia, ib, money);
}

// trade with a living NPC / trader: the stock price (CTrade::GetItemPrice, the same numbers the trade window shows), money checked on both
// sides, everything validated before the first item moves. `sell` = avatar -> npc, `buy` = npc -> avatar.
static const char* do_npc_trade(u16 av, u16 npc, const xr_vector<u16>& sell, const xr_vector<u16>& buy)
{
	xrServer* S = Level().Server;
	if (!S || !S->game || !S->GetServerClient()) return "no server";
	auto fail = [&](const char* r) { ++s_trade_rej; Msg("! [mp] npc trade %u<->%u rejected: %s", (u32)av, (u32)npc, r); return r; };
	CActor* A = mp_is_avatar(av) ? av_actor(av) : nullptr;
	if (!A || !A->g_Alive()) return fail("avatar is not online or dead");
	CObject* o = Level().Objects.net_Find(npc);
	CInventoryOwner* io = smart_cast<CInventoryOwner*>(o);
	CEntity* e = smart_cast<CEntity*>(o);
	if (!io || !e || !e->g_Alive() || smart_cast<CActor*>(o)) return fail("not a living npc");
	if (!io->IsTradeEnabled()) return fail("npc does not trade");
	if (o->Position().distance_to(A->Position()) > g_mp_trade_range) return fail("npc out of range");
	if (RELATION_REGISTRY().GetRelationType(io, static_cast<CInventoryOwner*>(A)) == ALife::eRelationTypeEnemy) return fail("npc is hostile");
	if (sell.empty() && buy.empty()) return fail("nothing to trade");
	CTrade* t = io->GetTrade();
	t->StartTradeEx(A);
	struct Line { CInventoryItem* ii; u32 price; };
	xr_vector<Line> ls, lb;
	float w = A->inventory().TotalWeight();
	s64 gain = 0; // avatar money change
	auto side = [&](const xr_vector<u16>& ids, u16 owner, bool npc_buys, xr_vector<Line>& out) -> const char* {
		for (size_t i = 0; i < ids.size(); ++i)
		{
			for (size_t j = 0; j < i; ++j) if (ids[j] == ids[i]) return "duplicate item";
			CSE_Abstract* se = S->game->get_entity_from_eid(ids[i]);
			if (!se || se->ID_Parent != owner) return "item is not owned by that party";
			CInventoryItem* ii = online_item(ids[i]);
			if (!ii || !ii->CanTrade()) return "item cannot be traded";
			if (!npc_buys && !io->CInventoryOwner::AllowItemToTrade(ii, ii->m_ItemCurrPlace)) return "npc does not offer this item";
			const u32 price = t->GetItemPrice(ii, npc_buys);
			if (!price) return "npc does not trade this item";
			out.push_back({ii, price});
			gain += npc_buys ? s64(price) : -s64(price);
			w += npc_buys ? -ii->Weight() : ii->Weight();
		}
		return nullptr;
	};
	const char* r = side(sell, av, true, ls);
	if (!r) r = side(buy, npc, false, lb);
	const s64 am = s64(A->get_money()) + gain, nm = s64(io->get_money()) - gain;
	if (!r && am < 0) r = "avatar has not enough money";
	if (!r && nm < 0 && !io->InfinitiveMoney()) r = "npc has not enough money";
	if (!r && !buy.empty() && w > A->MaxCarryWeight() * g_mp_weight_factor) r = "avatar would be overweight";
	if (r) { t->StopTrade(); return fail(r); }
	for (const xr_vector<u16>* ids : {&sell, &buy})
		for (u16 i : *ids) send_pair(S, ids == &sell ? av : npc, ids == &sell ? npc : av, i);
	A->set_money(u32(am), true);
	io->set_money(u32(_max(nm, s64(0))), true);
	for (const xr_vector<Line>* side_lines : {&ls, &lb})
		for (const Line& l : *side_lines) A->callback(GameObject::eTradeSellBuyItem)(l.ii->object().lua_game_object(), side_lines == &ls, l.price);
	t->StopTrade();
	++s_trade_ok;
	Msg("[mp] npc trade %u<->%u ok: sold %u, bought %u, money %d", (u32)av, (u32)npc, (u32)ls.size(), (u32)lb.size(), (int)gain);
	return "ok";
}

static const char* hook_npc_trade(u16 av, u16 npc, const char* sell, const char* buy)
{
	xr_vector<u16> is, ib;
	parse_ids(sell, is); parse_ids(buy, ib);
	return do_npc_trade(av, npc, is, ib);
}

// ---------------------------------------------------------------------------------------------------------------------------------
// M_MP_TRADE (docs/protocol.md 13.11): npc trade, and offer / accept / cancel between two avatars. Main thread only.
enum { TR_NPC, TR_OFFER, TR_ACCEPT, TR_CANCEL, TR_RESULT };
struct Offer { u16 to; u32 id, at; xr_vector<u16> give, want; int money; };
static std::map<u16, Offer> s_offers; // by offering avatar; one pending offer each, 30 s
static u32 s_offer_id;

static void send_to_avatar(xrServer* S, u16 av, NET_Packet& P)
{
	IClient* c = S->FindClient([av](IClient* cl) { xrClientData* x = static_cast<xrClientData*>(cl); return x->mp_remote && x->mp_has_avatar && x->mp_avatar_eid == av; });
	if (c) S->SendTo(c->ID, P, net_flags(TRUE, TRUE));
}

static void trade_result(xrServer* S, u16 av, u8 op, u16 partner, const char* r, u32 offer_id)
{
	NET_Packet P;
	P.w_begin(M_MP_TRADE);
	P.w_u8(TR_RESULT); P.w_u8(op); P.w_u16(partner); P.w_u8(!xr_strcmp(r, "ok")); P.w_stringZ(r); P.w_u32(offer_id);
	send_to_avatar(S, av, P);
}

static bool read_ids(NET_Packet& P, xr_vector<u16>& out)
{
	if (P.r_elapsed() < 1) return false;
	const u8 n = P.r_u8();
	if (n > 32 || P.r_elapsed() < int(n) * 2) return false;
	for (u8 i = 0; i < n; ++i) out.push_back(P.r_u16());
	return true;
}

static void run_trade_msg(xrServer* S, xrClientData* CL, NET_Packet& P)
{
	const u16 av = CL->mp_avatar_eid;
	const u8 op = P.r_u8();
	const u16 other = P.r_u16(); // queue guarantees 3 bytes
	const u32 now = Device.dwTimeGlobal;
	xr_vector<u16> a, b;
	switch (op)
	{
	case TR_NPC:
		if (!read_ids(P, a) || !read_ids(P, b)) break;
		trade_result(S, av, op, other, do_npc_trade(av, other, a, b), 0);
		return;
	case TR_OFFER:
		{
			if (!read_ids(P, a) || !read_ids(P, b) || P.r_elapsed() < 4) break;
			const int money = P.r_s32();
			auto it = s_offers.find(av);
			CActor* A = av_actor(av); CActor* B = mp_is_avatar(other) && other != av ? av_actor(other) : nullptr;
			if (it != s_offers.end() && now - it->second.at < 1000) { trade_result(S, av, op, other, "offers too fast", 0); return; }
			if (!A || !B || !B->g_Alive() || A->Position().distance_to(B->Position()) > g_mp_trade_range) { trade_result(S, av, op, other, "partner not available", 0); return; }
			Offer o = {other, ++s_offer_id, now, a, b, money};
			s_offers[av] = o;
			NET_Packet F;
			F.w_begin(M_MP_TRADE);
			F.w_u8(TR_OFFER); F.w_u16(av); F.w_u32(o.id);
			F.w_u8(u8(a.size())); for (u16 i : a) F.w_u16(i);
			F.w_u8(u8(b.size())); for (u16 i : b) F.w_u16(i);
			F.w_s32(money);
			send_to_avatar(S, other, F);
			Msg("[mp] trade offer %u: %u -> %u (%u for %u, money %d)", o.id, (u32)av, (u32)other, (u32)a.size(), (u32)b.size(), money);
			trade_result(S, av, op, other, "ok", o.id);
			return;
		}
	case TR_ACCEPT:
		{
			if (P.r_elapsed() < 4) break;
			const u32 id = P.r_u32(); // the id pins what was offered: a changed offer has a new id
			auto it = s_offers.find(other);
			if (it == s_offers.end() || it->second.to != av || it->second.id != id || now - it->second.at > 30000) { trade_result(S, av, op, other, "no such offer", id); return; }
			const Offer o = it->second;
			s_offers.erase(it);
			const char* r = do_trade(other, av, o.give, o.want, o.money);
			trade_result(S, av, op, other, r, id);
			trade_result(S, other, op, av, r, id);
			return;
		}
	case TR_CANCEL:
		s_offers.erase(av);
		trade_result(S, av, op, av, "ok", 0); // the partner field of a cancel result is the sender's own avatar id
		return;
	}
	mp_val_violation(CL, VC_PACKET, "bad trade message");
}

static int hook_count(int cat, int what)
{
	if (cat == 10) return (int)s_ev_ok; if (cat == 11) return (int)s_ev_rej; if (cat == 12) return (int)s_trade_ok; if (cat == 13) return (int)s_trade_rej;
	if (cat < 0 || cat >= VC_N || what < 0 || what > 2) return -1;
	return (int)s_cnt[cat][what];
}

void mp_val_print_stats()
{
	Msg("[mp] validation: mode move=%d hit=%d packet=%d perm=%d strikes=%d/%ds ban=%ds", g_mp_val_mode[0], g_mp_val_mode[1], g_mp_val_mode[2], g_mp_val_mode[3], g_mp_val_strikes, g_mp_val_window, g_mp_val_ban_s);
	for (int i = 0; i < VC_N; ++i) Msg("[mp] validation %s violations=%u kicks=%u bans=%u", s_cat_name[i], s_cnt[i][0], s_cnt[i][1], s_cnt[i][2]);
	Msg("[mp] inventory events ok=%u rejected=%u trades ok=%u rejected=%u", s_ev_ok, s_ev_rej, s_trade_ok, s_trade_rej);
}

