// mp (server only): the worker's end of the control channel to the orchestrator (server\mp_orchestrator.cpp, docs/research/phase5-design.md D5-9, D5-10).
// One loopback TCP connection, text lines. Environment MP_ORCH="<port> <token>" (so that the token is on no command line). The thread connects again whenever the
// connection breaks; without an orchestrator for LOST_MS the worker saves and exits. The game runs on meanwhile.
#include "stdafx.h"
#include <winsock2.h>
#include "mp_persist.h"
#include "Level.h"
#include "Actor.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_time_manager.h"
#include "alife_graph_registry.h"
#include "../xrEngine/igame_persistent.h"
#include "../xrEngine/Environment.h"
#include "../xrNetServer/NET_UdpTransport.h"
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
const u32 LOST_MS = 60000, SAVE_MS = 60000;
const s64 BEHIND_MS = 5 * 60000; // of game time: less than that is the age of the message

std::mutex s_m;
std::vector<std::string> s_out;    // lines to send; guarded by s_m
std::string s_level;               // set once, when players can join; guarded by s_m
std::atomic<u32> s_frames{0};
std::atomic<s64> s_time{0}, s_clock{0};
std::atomic<bool> s_save{false}, s_stop{false};

void push(const std::string& l) { std::lock_guard<std::mutex> g(s_m); s_out.push_back(l); }

void on_event(const char* what, const char* key, u32 arg)
{
	push(std::string(what) + " " + key + (arg ? " " + std::to_string(arg) : ""));
}

bool send_all(SOCKET s, const std::string& l)
{
	size_t at = 0;
	while (at < l.size())
	{
		const int n = ::send(s, l.data() + at, int(l.size() - at), 0);
		if (n <= 0) return false;
		at += n;
	}
	return true;
}

void on_line(const std::string& l)
{
	const size_t sp = l.find(' ');
	const std::string cmd = l.substr(0, sp), arg = sp == std::string::npos ? "" : l.substr(sp + 1);
	if (cmd == "expect") NetUdp_RelayExpect(arg.c_str());
	else if (cmd == "drop") NetUdp_RelayDrop(arg.c_str());
	else if (cmd == "clock") s_clock = _atoi64(arg.c_str());
	else if (cmd == "save") s_save = true;
	else if (cmd == "stop") s_stop = true;
}

void thread_main(int port, std::string token)
{
	WSADATA wd;
	WSAStartup(MAKEWORD(2, 2), &wd);
	const char* p = strstr(Core.Params, "-mp_listen ");
	const int listen = p ? atoi(p + 11) : 0;
	u32 lost = GetTickCount(), stopping = 0;
	for (;; Sleep(500))
	{
		if (!s_stop && GetTickCount() - lost > LOST_MS)
		{
			Msg("! [mp] orchestrator: gone for %u s, saving and stopping", LOST_MS / 1000);
			s_stop = true;
		}
		if (s_stop && !stopping) stopping = _max(GetTickCount(), DWORD(1));
		if (stopping && GetTickCount() - stopping > SAVE_MS) TerminateProcess(GetCurrentProcess(), 4); // the main thread hangs
		SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		sockaddr_in a = {};
		a.sin_family = AF_INET; a.sin_port = htons(u16(port)); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (s == INVALID_SOCKET || connect(s, (sockaddr*)&a, sizeof(a))) { closesocket(s); continue; }

		std::string level;
		{
			std::lock_guard<std::mutex> g(s_m);
			level = s_level;
			for (size_t i = s_out.size(); i--;) if (s_out[i].compare(0, 4, "ban ")) s_out.erase(s_out.begin() + i); // the state is reported anew; a ban must not be lost
		}
		bool ok = send_all(s, "hello " + token + " worker " + std::to_string(GetCurrentProcessId()) + " " + std::to_string(listen) + " " + (level.empty() ? "-" : level) + "\n");
		NetUdp_RelayPlayers();
		Msg("[mp] orchestrator: connected");
		std::string in;
		u32 beat = 0, frames = 0;
		while (ok)
		{
			lost = GetTickCount();
			if (s_stop && !stopping) stopping = _max(lost, 1u); // never later than `lost`: the difference below is unsigned
			if (stopping && lost - stopping > SAVE_MS) TerminateProcess(GetCurrentProcess(), 4);
			fd_set r;
			FD_ZERO(&r); FD_SET(s, &r);
			timeval tv = {0, 50000};
			const int n = select(0, &r, nullptr, nullptr, &tv);
			if (n < 0) break;
			if (n)
			{
				char b[4096];
				const int got = recv(s, b, sizeof(b), 0);
				if (got <= 0) break;
				in.append(b, got);
				size_t e;
				while ((e = in.find('\n')) != std::string::npos) { on_line(in.substr(0, e)); in.erase(0, e + 1); }
			}
			std::string out;
			{
				std::lock_guard<std::mutex> g(s_m);
				for (auto& l : s_out) out += l + "\n";
				s_out.clear();
			}
			if (lost - beat >= 2000 && s_frames != frames) // only while the main thread runs: this is how a hang is seen
			{
				beat = lost; frames = s_frames;
				out += "beat " + std::to_string(s_time) + "\n";
			}
			ok = out.empty() || send_all(s, out);
		}
		closesocket(s);
		Msg("! [mp] orchestrator: connection lost");
	}
}
} // namespace

// Main thread, once a frame, after mp_persist_frame
void mp_orch_frame()
{
	static int on = -1;
	if (on < 0)
	{
		char e[200]; int port = 0; char token[100];
		on = NetUdp_Relay() && GetEnvironmentVariableA("MP_ORCH", e, sizeof(e)) && sscanf(e, "%d %99s", &port, token) == 2;
		if (NetUdp_Relay() && !on) Msg("! [mp] orchestrator: -mp_relay without MP_ORCH: nobody can join");
		if (on)
		{
			g_net_udp_relay_event = on_event;
			std::thread(thread_main, port, std::string(token)).detach();
		}
	}
	if (!on) return;
	++s_frames;
	if (!ai().get_alife() || !g_actor || Device.dwPrecacheFrame) return;
	CALifeSimulator* sim = const_cast<CALifeSimulator*>(ai().get_alife());
	const char* const level = *sim->level_name();
	if (!xr_strcmp(level, "fake_start")) return;
	const s64 now = s64(sim->time_manager().game_time());
	s_time = now;
	static bool ready = false;
	if (!ready)
	{
		ready = true;
		std::lock_guard<std::mutex> g(s_m);
		s_level = level;
		s_out.push_back("ready " + s_level);
	}
	if (const s64 c = s_clock.exchange(0))
	{
		const s64 behind = c - now;
		if (behind > BEHIND_MS && behind < s64(0x7fffffff)) // as level.change_game_time
		{
			Msg("[mp] orchestrator: game time moved forward by %.1f min, to that of the world", float(behind) / 60000.f);
			g_pGamePersistent->Environment().ChangeGameTime(float(behind) / 1000.f);
			sim->time_manager().change_game_time(u32(behind));
		}
	}
	if (s_save.exchange(false)) mp_persist_request();
	static int step = 0, tries = 0;
	static u32 commits = 0;
	if (!s_stop) return;
	if (step == 0) { step = 1; commits = mp_persist_commits(); if (strstr(Core.Params, "-mp_persist ")) mp_persist_request(); return; }
	if (mp_persist_saving()) return;
	const bool saved = mp_persist_commits() > commits;
	if (!saved && strstr(Core.Params, "-mp_persist ") && ++tries < 3) { step = 0; return; }
	Msg("[mp] orchestrator: stopping, the world was %s", saved ? "saved" : "NOT saved");
	push(saved ? "bye saved" : "bye not-saved");
	Sleep(300); // the thread sends it
	xrLogger::CloseLog(); // writes what is left; FlushLog only asks the log thread to
	TerminateProcess(GetCurrentProcess(), 0);
}
