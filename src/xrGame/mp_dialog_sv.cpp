// mp (server only): dialogs of remote players with npcs, M_MP_TALK (docs/protocol.md 13.19). The steps of the stock talk window (CUITalkWnd: the npc's
// greeting, topics, phrases) on the stock CPhraseDialogManagers of the avatar and the npc, without a window: what is said and what can be answered goes
// to the player's client, which sends back the id of the picked line. Preconditions, actions and texts run here only. Main thread only.
#include "stdafx.h"
#include "xrServer.h"
#include "mp_player.h"
#include "mp_validation.h"
#include "Level.h"
#include "Actor.h"
#include "InventoryOwner.h"
#include "character_info.h"
#include "PhraseDialog.h"
#include "PhraseDialogManager.h"
#include "script_engine.h"
#include "ai_space.h"
#include "UsableScriptObject.h"
#include <map>

namespace
{
struct Talk
{
	u16 av, npc;
	DIALOG_SHARED_PTR dlg; // null: choosing a topic
	xr_vector<xr_string> ids; // what the client was offered last: nothing else can be said
	u32 last; // time of the last request
};
std::map<u32, Talk> s_talks; // by client
struct Line { u8 who; xr_string s[4]; }; // 0 the npc, 1 the player, 2 iconed message (caption, text, texture, template)
xr_vector<Line> s_lines;
xr_vector<std::pair<u16, u16>> s_forced; // avatar, npc: talks started by scripts
std::map<u32, u32> s_started; // by client: time of the last start (a start runs scripts of the npc)
bool s_on = false; // a request is being run: lines belong to it
} // namespace

static LPCSTR safe(LPCSTR s) { return s ? s : ""; } // a text function that returns nothing

static void hook_line(const char* caption, const char* text, const char* texture, const char* templ)
{
	if (!s_on || !text || s_lines.size() >= 32) return;
	Line l;
	l.who = caption ? 2 : 0;
	if (caption) { l.s[0] = caption; l.s[1] = text; l.s[2] = texture ? texture : ""; l.s[3] = templ ? templ : ""; }
	else l.s[0] = text;
	s_lines.push_back(l);
}

static CInventoryOwner* npc_of(u16 id)
{
	CObject* o = Level().Objects.net_Find(id);
	CEntityAlive* e = smart_cast<CEntityAlive*>(o);
	return e && e->g_Alive() && !o->getDestroy() && !smart_cast<CActor*>(o) ? smart_cast<CInventoryOwner*>(o) : nullptr;
}

// both still there, near, and talking to each other (scripts stop a talk on either side)
static bool goes_on(const Talk& t, CActor*& A, CInventoryOwner*& io)
{
	A = smart_cast<CActor*>(Level().Objects.net_Find(t.av));
	io = npc_of(t.npc);
	return A && A->g_Alive() && io && A->IsTalking() && io->IsTalking() && A->GetTalkPartner() == io && io->GetTalkPartner() == static_cast<CInventoryOwner*>(A) &&
		smart_cast<CGameObject*>(io)->Position().distance_to(A->Position()) <= g_mp_trade_range;
}

static void say(Talk& t, CPhraseDialogManager* who, u8 side, const shared_str& phrase)
{
	Line l;
	l.who = side;
	l.s[0] = safe(t.dlg->GetPhraseText(phrase));
	s_lines.push_back(l);
	who->SayPhrase(t.dlg, phrase); // actions; the npc answers in here (CAI_PhraseDialogManager::AnswerPhrase -> hook_line)
	if (t.dlg && t.dlg->IsFinished()) t.dlg = DIALOG_SHARED_PTR((CPhraseDialog*)NULL);
}

static void send(xrServer* S, xrClientData* CL, Talk& t, u8 flags)
{
	CActor* A; CInventoryOwner* io;
	struct Choice { xr_string id, text; bool last; };
	xr_vector<Choice> choices;
	for (int guard = 0; guard < 16 && goes_on(t, A, io); ++guard) // CUITalkWnd::UpdateQuestions
	{
		CPhraseDialogManager* we = smart_cast<CPhraseDialogManager*>(A);
		CPhraseDialogManager* they = smart_cast<CPhraseDialogManager*>(io);
		if (!t.dlg)
		{
			we->UpdateAvailableDialogs(they);
			for (const DIALOG_SHARED_PTR& d : we->AvailableDialogs())
				choices.push_back({d->GetDialogID().c_str(), safe(d->DialogCaption()), d->GetPhrase("0")->IsFinalizer()});
		}
		else if (t.dlg->IsWeSpeaking(we) && !t.dlg->PhraseList().empty())
		{
			if (t.dlg->allIsDummy())
			{
				const shared_str id = t.dlg->PhraseList()[Random.randI(t.dlg->PhraseList().size())]->GetID();
				say(t, we, 1, id);
				continue;
			}
			for (CPhrase* p : t.dlg->PhraseList()) choices.push_back({p->GetID().c_str(), safe(t.dlg->GetPhraseText(p->GetID())), p->IsFinalizer()});
		}
		break;
	}
	const bool on = goes_on(t, A, io);
	if (!on) { flags |= 8; choices.clear(); }
	else if (io->IsTradeEnabled() && !io->SpecificCharacter().upgrade_mechanic()) flags |= 2; // a mechanic's button is his repair screen
	if (on && io->bDisableBreakDialog) flags |= 4;

	NET_Packet P;
	P.w_begin(M_MP_TALK);
	P.w_u8(flags);
	P.w_u16(t.npc);
	auto text = [&](const xr_string& s) { P.w_stringZ(s.size() < 2000 ? s.c_str() : s.substr(0, 2000).c_str()); };
	auto fits = [&]() { return P.w_tell() < NET_PacketSizeLimit - 9000; }; // the largest entry, 4 strings
	u32 at = P.w_tell();
	u8 n = 0;
	P.w_u8(0);
	for (const Line& l : s_lines)
	{
		if (!fits()) break;
		P.w_u8(l.who);
		for (int i = 0; i < (l.who == 2 ? 4 : 1); ++i) text(l.s[i]);
		++n;
	}
	P.B.data[at] = n;
	at = P.w_tell();
	n = 0;
	P.w_u8(0);
	t.ids.clear();
	for (const Choice& c : choices)
	{
		if (!fits() || n == 255) break;
		text(c.id); text(c.text); P.w_u8(c.last);
		t.ids.push_back(c.id);
		++n;
	}
	P.B.data[at] = n;
	S->SendTo(CL->ID, P, net_flags(TRUE, TRUE));
	Msg("[mp] sv talk avatar %u npc %u: %u lines, %u choices, flags %u%s%s", (u32)t.av, (u32)t.npc, (u32)s_lines.size(), (u32)n, (u32)flags, t.dlg ? " in " : "", t.dlg ? t.dlg->GetDialogID().c_str() : "");
}

static void stop(xrClientData* CL, u32 key)
{
	auto it = s_talks.find(key);
	if (it == s_talks.end()) return;
	const Talk t = it->second;
	s_talks.erase(it);
	if (CL->mp_open == t.npc) CL->mp_open = 0xffff;
	CActor* A = smart_cast<CActor*>(Level().Objects.net_Find(t.av));
	if (A && A->IsTalking()) A->StopTalk();
	CInventoryOwner* io = smart_cast<CInventoryOwner*>(Level().Objects.net_Find(t.npc));
	if (io && io->IsTalking() && io->GetTalkPartner() == static_cast<CInventoryOwner*>(A)) io->StopTalk();
}

static void hook_run_talk(u16 av, u16 npc) { if (mp_is_avatar(av)) s_forced.push_back({av, npc}); } // the ghost talks to nobody. Later: it is called from npc updates

static const char* start(xrServer* S, xrClientData* CL, u16 npc, bool use);

void mp_talk_tick(xrServer* S, xrClientData* CL)
{
	g_mp_talk_line_hook = hook_line;
	g_mp_run_talk_hook = hook_run_talk;
	for (auto f = s_forced.begin(); f != s_forced.end(); ++f)
		if (f->first == CL->mp_avatar_eid)
		{
			const u16 npc = f->second;
			s_forced.erase(f);
			mp_ctx_scope ctx(CL->mp_avatar_eid);
			s_lines.clear();
			s_on = true;
			if (const char* r = start(S, CL, npc, false)) Msg("! [mp] talk of avatar %u to %u (script) refused: %s", (u32)CL->mp_avatar_eid, (u32)npc, r);
			s_on = false;
			break;
		}
	const u32 key = CL->ID.value();
	auto it = s_talks.find(key);
	if (it == s_talks.end()) return;
	CActor* A; CInventoryOwner* io;
	if (it->second.av == CL->mp_avatar_eid && goes_on(it->second, A, io)) return;
	s_lines.clear();
	send(S, CL, it->second, 0); // over
	stop(CL, key);
}

static const char* start(xrServer* S, xrClientData* CL, u16 npc, bool use)
{
	const u16 av = CL->mp_avatar_eid;
	CActor* A = smart_cast<CActor*>(Level().Objects.net_Find(av));
	CInventoryOwner* io = npc_of(npc);
	if (!A || !A->g_Alive()) return "avatar is not online or dead";
	CPhraseDialogManager* they = smart_cast<CPhraseDialogManager*>(io);
	if (!io || !they) return "nobody to talk to";
	CGameObject* o = smart_cast<CGameObject*>(io);
	if (o->Position().distance_to(A->Position()) > g_mp_pickup_range + 1.f) return "too far away";
	stop(CL, CL->ID.value());
	if (io->IsTalking() && io->GetTalkPartner() != static_cast<CInventoryOwner*>(A)) return "busy with somebody else";
	// CActor::ActorUse, CActor::RunTalkDialog
	if (CUsableScriptObject* u = !use ? nullptr : smart_cast<CUsableScriptObject*>(o)) u->use(A);
	if (!io->OfferTalk(A)) return "does not want to talk";
	A->StartTalk(io);
	Talk& t = s_talks[CL->ID.value()];
	t.av = av; t.npc = npc; t.last = Device.dwTimeGlobal;
	t.dlg = DIALOG_SHARED_PTR((CPhraseDialog*)NULL);
	// CUITalkWnd::InitOthersStartDialog
	CPhraseDialogManager* we = smart_cast<CPhraseDialogManager*>(A);
	they->UpdateAvailableDialogs(we);
	if (!they->AvailableDialogs().empty())
	{
		t.dlg = they->AvailableDialogs().front();
		they->InitDialog(we, t.dlg);
		say(t, they, 0, "0");
	}
	send(S, CL, t, 1);
	return nullptr;
}

void mp_talk_msg(xrServer* S, xrClientData* CL, NET_Packet& P)
{
	const u8 op = P.r_u8(); // the queue guarantees 1 byte
	const u32 key = CL->ID.value(), now = Device.dwTimeGlobal;
	mp_ctx_scope ctx(CL->mp_avatar_eid); // text functions ask for "the player" too
	s_lines.clear();
	s_on = true;
	if (op == 0 && P.r_elapsed() == 2)
	{
		const u16 npc = P.r_u16();
		u32& started = s_started[key];
		const bool flood = started && now - started < 300;
		if (!flood) started = now;
		const char* r = flood ? "too fast" : start(S, CL, npc, true);
		if (r) Msg("! [mp] talk of avatar %u to %u refused: %s", (u32)CL->mp_avatar_eid, (u32)npc, r); // no strike: it walked off, somebody else was faster
	}
	else if (op == 1 && P.r_elapsed() && memchr(P.B.data + P.r_tell(), 0, P.r_elapsed()))
	{
		xr_string id;
		P.r_stringZ(id);
		auto it = s_talks.find(key);
		CActor* A; CInventoryOwner* io;
		if (it != s_talks.end() && goes_on(it->second, A, io))
		{
			Talk& t = it->second;
			CPhraseDialogManager* we = smart_cast<CPhraseDialogManager*>(A);
			CPhraseDialogManager* they = smart_cast<CPhraseDialogManager*>(io);
			const bool offered = std::find(t.ids.begin(), t.ids.end(), id) != t.ids.end();
			if (offered && now - t.last >= 100) // CUITalkWnd::AskQuestion
			{
				t.last = now;
				if (t.dlg) say(t, we, 1, id.c_str());
				else if (we->HaveAvailableDialog(id.c_str()))
				{
					t.dlg = we->GetDialogByID(id.c_str());
					we->InitDialog(they, t.dlg);
					say(t, we, 1, "0");
				}
			}
			else if (!offered) Msg("! [mp] talk: avatar %u cannot say [%s]", (u32)t.av, id.c_str());
			send(S, CL, t, 0);
			if (!goes_on(t, A, io)) stop(CL, key);
		}
	}
	else if (op == 2) stop(CL, key);
	else mp_val_violation(CL, VC_PACKET, "bad talk message");
	s_on = false;
}
