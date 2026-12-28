#include "stdafx.h"
#include "NET_Common.h"
#include "NET_Server.h"
#include "NET_Client.h"
#include "NET_UdpTransport.h"

#include <mpnet/server.h>
#include <mpnet/client.h>
#include <mpnet/files.h>

#include <winsock2.h>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

int g_net_udp_active = 0;

static const char* kTag = "[mp-udp]";

// Session info (level name + version). Server: set by the game (NetUdp_SetSessionInfo), pushed to every UDP client by mpnet.
// Client: filled from the server's SESSION_INFO message (NetUdp_GetSessionInfo). Lock order: g_sinfo_m, then a transport's m.
static std::mutex g_sinfo_m;
static mpnet::SessionInfo g_sinfo_srv;
static bool g_sinfo_srv_set = false;
static class UdpServerTransport* g_srv_transport = nullptr;
static mpnet::SessionInfo g_sinfo_cli;
static bool g_sinfo_cli_set = false;
static const u32 kDefaultPort = 27015;
// ponytail: MSYS_ECHO is a test-only system message, answered by the transport itself (see NetUdp_SelfTest)
static const u32 kEchoSign2 = 0x31337EC0;
struct MSYS_ECHO { u32 sign1, sign2, seq, reliable, t_us; };

//------------------------------------------------------------------------------ helpers

static u64 NowUs()
{
	static LARGE_INTEGER f = []{ LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
	LARGE_INTEGER c;
	QueryPerformanceCounter(&c);
	return u64(c.QuadPart / f.QuadPart) * 1000000ull + u64(c.QuadPart % f.QuadPart) * 1000000ull / u64(f.QuadPart);
}

// value following `name ` on the (lowercased) command line; false if absent
static bool Param(const char* name, char* out, size_t cap)
{
	const char* p = Core.Params;
	size_t n = strlen(name);
	while ((p = strstr(p, name)) != nullptr)
	{
		if ((p == Core.Params || p[-1] == ' ') && (p[n] == ' ' || p[n] == 0))
		{
			p += n;
			while (*p == ' ') ++p;
			size_t i = 0;
			const char end = *p == '"' ? *p++ : ' '; // "a path with spaces"
			while (*p && *p != end && i + 1 < cap) out[i++] = *p++;
			out[i] = 0;
			return true;
		}
		p += n;
	}
	return false;
}

bool NetUdp_Enabled()
{
	char v[16];
	return Param("-mp_transport", v, sizeof(v)) && !strcmp(v, "udp");
}

bool NetUdp_ListenRequested()
{
	char v[16];
	return Param("-mp_listen", v, sizeof(v));
}

// -mp_relay: this worker is behind the orchestrator (server\mp_orchestrator.cpp). Every client seems to come from 127.0.0.1, so nothing here may go by address
bool NetUdp_Relay()
{
	static const bool on = strstr(Core.Params, "-mp_relay") != nullptr;
	return on;
}
void (*g_net_udp_relay_event)(const char* what, const char* key, u32 arg) = nullptr;
static const u64 kExpectUs = 60000000;

static std::string ExeDir()
{
	char b[MAX_PATH];
	GetModuleFileNameA(nullptr, b, MAX_PATH);
	char* s = strrchr(b, '\\');
	if (s) s[1] = 0;
	return b;
}

static std::string ResolvePath(const char* f)
{
	if (strchr(f, ':') || f[0] == '\\' || f[0] == '/') return f;
	return ExeDir() + f;
}

static bool ReadText(const std::string& path, std::string& out)
{
	FILE* f = fopen(path.c_str(), "rb");
	if (!f) return false;
	char buf[4096];
	size_t n;
	out.clear();
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
	fclose(f);
	return true;
}

static bool WriteText(const std::string& path, const std::string& s)
{
	FILE* f = fopen(path.c_str(), "wb");
	if (!f) return false;
	fwrite(s.data(), 1, s.size(), f);
	fclose(f);
	return true;
}

static std::string Trim(const std::string& s)
{
	size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
	return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

// Load the hex Ed25519 secret key; create (and write <file>.pub) when the file does not exist.
static bool LoadOrCreateIdentity(const std::string& path, mpnet::Identity& id)
{
	std::string txt;
	if (ReadText(path, txt))
	{
		if (mpnet::Identity::fromHex(Trim(txt), id)) return true;
		Msg("! %s key file %s is not a valid key; refusing to overwrite", kTag, path.c_str());
		return false;
	}
	id = mpnet::Identity::generate();
	if (!WriteText(path, id.toHex() + "\n"))
	{
		Msg("! %s cannot write key file %s", kTag, path.c_str());
		return false;
	}
	WriteText(path + ".pub", id.pub.hex() + "\n");
	Msg("* %s created key file %s (public key %s)", kTag, path.c_str(), id.pub.hex().c_str());
	return true;
}

static void ToIp(const mpnet::Address& a, ip_address& o)
{
	o.m_data.a1 = u8(a.ip >> 24);
	o.m_data.a2 = u8(a.ip >> 16);
	o.m_data.a3 = u8(a.ip >> 8);
	o.m_data.a4 = u8(a.ip);
}

static u32 FromIp(const ip_address& a)
{
	return (u32(a.m_data.a1) << 24) | (u32(a.m_data.a2) << 16) | (u32(a.m_data.a3) << 8) | a.m_data.a4;
}

// The pump threads sleep 1 ms. Windows 11 ignores timeBeginPeriod for processes without a visible foreground
// window (headless workers), which turns Sleep(1) into ~15 ms and RTTs into 30+ ms; opt out of that throttling.
static void FastTimers()
{
	PROCESS_POWER_THROTTLING_STATE s = {};
	s.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
	s.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
	s.StateMask = 0;
	typedef BOOL(WINAPI * SetProcInfo_t)(HANDLE, PROCESS_INFORMATION_CLASS, LPVOID, DWORD); // not in the SDK level xrCore targets
	if (SetProcInfo_t f = (SetProcInfo_t)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation"))
		f(GetCurrentProcess(), ProcessPowerThrottling, &s, sizeof(s));
	timeBeginPeriod(1);
}

// engine send flags -> mpnet channel: guaranteed => reliable ordered; else unreliable; oversize unreliable => reliable
static uint8_t ChannelFor(u32 flags, u32 size)
{
	if (flags & DPNSEND_GUARANTEED) return mpnet::kReliable1;
	return size > mpnet::kMaxUnreliableSize ? mpnet::kReliable1 : mpnet::kUnreliable;
}

static void FillConnInfo(const mpnet::ConnStats& s, DPN_CONNECTION_INFO& ci)
{
	ZeroMemory(&ci, sizeof(ci));
	ci.dwSize = sizeof(ci);
	ci.dwRoundTripLatencyMS = u32(s.rttUs / 1000);
	ci.dwPacketsDropped = u32(s.packetsLost);
	ci.dwPacketsRetried = u32(s.fragsRetransmitted);
	ci.dwMessagesReceived = u32(s.packetsRecv);
	ci.dwMessagesTransmittedNormalPriority = u32(s.packetsSent);
	ci.dwBytesSentGuaranteed = u32(s.bytesSent);
	ci.dwBytesReceivedGuaranteed = u32(s.bytesRecv);
}

// ponytail: queue-depth gate (DirectPlay's GetSendQueueInfo analogue): block game sends while this much reliable data is unacked
static const u64 kMaxQueuedBytes = 64 * 1024;

struct UdpEvent
{
	enum Type { Conn, Disc, Msg } t;
	mpnet::ClientId id = 0;
	mpnet::PublicKey key;
	mpnet::Reason reason = mpnet::Reason::None;
	std::vector<uint8_t> data;
};

//------------------------------------------------------------------------------ server

class UdpServerTransport
{
public:
	IPureServer* S;
	std::unique_ptr<mpnet::IDatagramSocket> sock;
	std::unique_ptr<mpnet::Server> srv;
	std::mutex m;
	std::thread th;
	std::atomic<bool> stop{false};
	std::vector<UdpEvent> evs;
	std::map<u32, time_t> bans; // ip (host order) -> until; guarded by m
	std::unique_ptr<mpnet::AllowlistFile> allowFile; // hot-reloaded, polled once a second
	std::unique_ptr<mpnet::BanFile> banFile;         // key bans and IP bans survive a restart
	u64 nextAllowCheck = 0;
	bool open = false;
	bool enroll = false;
	std::map<mpnet::PublicKey, u64> expected; // -mp_relay: keys the orchestrator announced -> until; one connection each. Guarded by m
	// test hooks (-mp_net_test_kick <s> | -mp_net_test_ban <s>): kick (or ban, then kick) the first client <s> s after it connects
	int testMode = 0;
	u32 testSec = 0;
	u64 testAt = 0;
	ClientID testId;

	explicit UdpServerTransport(IPureServer* s) : S(s) {}
	~UdpServerTransport() { Stop(); }

	bool Start(u32 port, u32 maxClients)
	{
		mpnet::ServerConfig cfg;
		char v[260];
		std::string keyPath = ResolvePath(Param("-mp_key", v, sizeof(v)) ? v : "mp_server.key");
		if (!LoadOrCreateIdentity(keyPath, cfg.identity)) return false;
		open = Param("-mp_open", v, sizeof(v));
		if (Param("-mp_net_test_kick", v, sizeof(v))) { testMode = 1; testSec = u32(atoi(v)); }
		else if (Param("-mp_net_test_ban", v, sizeof(v))) { testMode = 2; testSec = u32(atoi(v)); }
		std::string allowPath = ResolvePath(Param("-mp_allowlist", v, sizeof(v)) ? v : "allowlist.txt");
		allowFile.reset(new mpnet::AllowlistFile(allowPath));
		banFile.reset(new mpnet::BanFile(ResolvePath(Param("-mp_banfile", v, sizeof(v)) ? v : "bans.txt")));
		enroll = !open && Param("-mp_open_enroll", v, sizeof(v)); // DEV ONLY: unknown keys are appended to the allowlist
		cfg.maxClients = maxClients;
		cfg.allowlistEnabled = !open;
		cfg.openEnroll = enroll;
		const bool relay = NetUdp_Relay(); // who may play, bans and the limits per address are the orchestrator's
		if (relay)
		{
			open = true; enroll = false;
			cfg.allowlistEnabled = cfg.openEnroll = false;
			cfg.maxPendingPerIp = cfg.maxPending;
			cfg.handshakesPerIpPerSec = 1000;
		}
		sock = mpnet::createUdpSocket(relay ? 0x7F000001 : 0, u16(port));
		if (!sock)
		{
			Msg("! %s cannot bind udp port %u", kTag, port);
			return false;
		}
		srv.reset(new mpnet::Server(cfg, sock.get()));
		srv->onConnect = [this](mpnet::ClientId id, const mpnet::PublicKey& k) {
			UdpEvent e; e.t = UdpEvent::Conn; e.id = id; e.key = k; evs.push_back(std::move(e));
			if (NetUdp_Relay()) { expected.erase(k); Report("join", k); }
		};
		srv->onDisconnect = [this](mpnet::ClientId id, const mpnet::PublicKey& k, mpnet::Reason r) {
			if (NetUdp_Relay() && r != mpnet::Reason::Replaced) Report("left", k);
			UdpEvent e; e.t = UdpEvent::Disc; e.id = id; e.key = k; e.reason = r; evs.push_back(std::move(e));
		};
		srv->onMessage = [this](mpnet::ClientId id, uint8_t, const uint8_t* d, size_t n) {
			UdpEvent e; e.t = UdpEvent::Msg; e.id = id; e.data.assign(d, d + n); evs.push_back(std::move(e));
		};
		srv->isBanned = [this](const mpnet::Address& a, const mpnet::PublicKey*) {
			auto it = bans.find(a.ip); // called from update(), m is held
			return it != bans.end() && it->second > time(nullptr);
		};
		srv->onEnroll = [this](const mpnet::PublicKey& k, const mpnet::Address& a) { // called from update(), m is held
			Msg("! %s -mp_open_enroll: adding unknown key %s from %s to %s (DEV ONLY, anyone can join)", kTag, k.hex().c_str(), a.toString().c_str(),
			    allowFile->path().c_str());
			if (!allowFile->enroll(k, "enrolled " + a.toString())) Msg("! %s cannot append to %s", kTag, allowFile->path().c_str());
		};
		if (relay) srv->admit = [this](const mpnet::PublicKey& k, const mpnet::Address&, uint32_t, uint32_t) {
			mpnet::AdmitResult r;
			auto it = expected.find(k);
			if (it == expected.end() || it->second < NowUs()) { r.decision = mpnet::Admit::Deny; r.reason = mpnet::Reason::NotAllowed; }
			return r;
		};
		if (!relay)
		{
			for (IBannedClient* b : S->BannedAddresses) bans[FromIp(b->HAddr)] = b->BanTime;
			mpnet::BanFile::Data d = banFile->load();
			for (auto& k : d.keys) srv->banKey(k);
			for (auto& i : d.ips) bans[i.ip] = i.until ? time_t(i.until) : time_t(0x7FFFFFFF);
			if (d.keys.size() || d.ips.size() || d.bad) Msg("* %s ban file %s: %u keys, %u ips (%d bad lines)", kTag, banFile->path().c_str(), u32(d.keys.size()), u32(d.ips.size()), d.bad);
		}
		ReloadAllowlist(true);
		Msg("* %s listening on udp port %u, server key %s, %s%s (max %u clients)", kTag, port, cfg.identity.pub.hex().c_str(),
		    relay ? "only for the relay (-mp_relay)" : open ? "allowlist OFF (-mp_open)" : ("allowlist " + allowFile->path()).c_str(), enroll ? ", OPEN ENROLL (dev only)" : "", maxClients);
		{
			std::lock_guard<std::mutex> g(g_sinfo_m);
			if (g_sinfo_srv_set) srv->setSessionInfo(g_sinfo_srv);
			g_srv_transport = this;
		}
		g_net_udp_active++;
		FastTimers();
		th = std::thread([this] { Run(); });
		return true;
	}

	void Stop()
	{
		if (!th.joinable()) return;
		stop = true;
		th.join();
		{
			std::lock_guard<std::mutex> g(g_sinfo_m);
			if (g_srv_transport == this) g_srv_transport = nullptr;
		}
		{
			std::lock_guard<std::mutex> g(m);
			srv->shutdown();
			for (int i = 0; i < 3; i++) srv->update(NowUs());
		}
		srv.reset();
		sock.reset();
		g_net_udp_active--;
		timeEndPeriod(1);
		Msg("* %s server stopped", kTag);
	}

	// allowlist.txt: one hex public key per line, '#' starts a comment. Polled (mtime/size) once a second: keys added to the file are
	// allowed, keys removed are revoked and their live sessions kicked, without a restart. Caller holds m (or is Start).
	void ReloadAllowlist(bool force)
	{
		if (open) return;
		mpnet::AllowlistFile::Delta d = allowFile->sync(*srv, force);
		if (!d.loaded)
		{
			if (force) Msg("! %s allowlist %s not found: nobody can connect%s", kTag, allowFile->path().c_str(), enroll ? " until the first enrolls" : " (use -mp_open or -mp_open_enroll for tests)");
			return;
		}
		if (force || d.added.size() || d.removed.size())
			Msg("* %s allowlist loaded: %u keys (+%u -%u)%s", kTag, u32(allowFile->size()), u32(d.added.size()), u32(d.removed.size()),
			    allowFile->badLines() ? " (bad lines ignored)" : "");
	}

	void Report(const char* what, const mpnet::PublicKey& k, u32 arg = 0) { if (g_net_udp_relay_event) g_net_udp_relay_event(what, k.hex().c_str(), arg); }

	void Run()
	{
		std::vector<UdpEvent> local;
		while (!stop)
		{
			{
				std::lock_guard<std::mutex> g(m);
				u64 now = NowUs();
				srv->update(now);
				if (now >= nextAllowCheck)
				{
					nextAllowCheck = now + 1000000;
					ReloadAllowlist(false);
				}
				local.swap(evs);
			}
			for (UdpEvent& e : local) Dispatch(e);
			local.clear();
			if (testAt && NowUs() >= testAt)
			{
				testAt = 0;
				if (IClient* c = S->GetClientByID(testId))
				{
					Msg("* %s test hook: %s client 0x%08x", kTag, testMode == 2 ? "banning" : "kicking", testId.value());
					if (testMode == 2) S->BanClient(c, 600);
					S->DisconnectClient(c, "mp_net_test");
				}
			}
			Sleep(1);
		}
	}

	void Dispatch(UdpEvent& e)
	{
		ClientID cid;
		cid.set(kUdpIdBase + e.id);
		switch (e.t)
		{
		case UdpEvent::Conn:
			{
				SClientConnectData d;
				d.clientID = cid;
				xr_strcpy(d.name, e.key.hex().substr(0, 8).c_str());
				Msg("* %s client 0x%08x connected key=%s", kTag, cid.value(), e.key.hex().c_str());
				S->new_client(&d);
				if (testMode && !testId.value())
				{
					testId = cid;
					testAt = NowUs() + u64(testSec) * 1000000;
				}
			}
			break;
		case UdpEvent::Disc:
			{
				Msg("* %s client 0x%08x disconnected (%s)", kTag, cid.value(), mpnet::reasonName(e.reason));
				IClient* c = S->net_players.GetFoundClient(ClientIdSearchPredicate(cid));
				if (c)
				{
					c->flags.bConnected = FALSE;
					c->flags.bReconnect = FALSE;
					S->OnCL_Disconnected(c);
					S->client_Destroy(c);
				}
			}
			break;
		case UdpEvent::Msg:
			{
				const u8* d = e.data.data();
				u32 n = u32(e.data.size());
				const MSYS_PING* p = (const MSYS_PING*)d;
				if (n > 2 * sizeof(u32) && p->sign1 == 0x12071980 && p->sign2 == 0x26111975)
				{
					if (n == sizeof(MSYS_PING) && S->GetClientByID(cid))
					{
						MSYS_PING r = *p;
						r.dwTime_Server = TimerAsync(S->device_timer);
						S->SendTo_Buf(cid, &r, sizeof(r), net_flags(FALSE, FALSE, TRUE, TRUE));
					}
				}
				else if (n >= sizeof(MSYS_ECHO) && ((const MSYS_ECHO*)d)->sign1 == 0x12071980 && ((const MSYS_ECHO*)d)->sign2 == kEchoSign2)
				{
					Send(cid, d, n, ((const MSYS_ECHO*)d)->reliable ? DPNSEND_GUARANTEED : 0);
				}
				else if (n >= 3 && S->GetClientByID(cid)) // multipacket header is 3 bytes; unknown peers (e.g. mp_bot) are ignored
				{
					S->MultipacketReciever::RecievePacket(d, n, cid.value());
				}
			}
			break;
		}
	}

	void Send(ClientID id, const void* data, u32 size, u32 flags)
	{
		if (size > mpnet::kMaxMessageSize)
		{
			Msg("! %s dropping %u byte send (limit %u)", kTag, size, u32(mpnet::kMaxMessageSize));
			return;
		}
		std::lock_guard<std::mutex> g(m);
		if (srv) srv->sendTo(id.value() - kUdpIdBase, ChannelFor(flags, size), (const uint8_t*)data, size);
	}

	bool Kick(ClientID id, LPCSTR reason)
	{
		std::lock_guard<std::mutex> g(m);
		if (!srv) return false;
		Msg("* %s kicking client 0x%08x: %s", kTag, id.value(), reason ? reason : "");
		srv->kick(id.value() - kUdpIdBase, mpnet::Reason::Kicked);
		return true;
	}

	bool GetAddr(ClientID id, ip_address& a, DWORD* port)
	{
		std::lock_guard<std::mutex> g(m);
		mpnet::Address ma;
		if (!srv || !srv->clientInfo(id.value() - kUdpIdBase, nullptr, &ma)) return false;
		ToIp(ma, a);
		if (port) *port = ma.port;
		return true;
	}

	bool Stats(ClientID id, mpnet::ConnStats& s)
	{
		std::lock_guard<std::mutex> g(m);
		return srv && srv->clientStats(id.value() - kUdpIdBase, s);
	}

	void BanIp(u32 ip, time_t until)
	{
		std::lock_guard<std::mutex> g(m);
		bans[ip] = until;
		if (banFile) banFile->addIp(ip, long long(until), "engine ban");
	}
	void UnbanIp(u32 ip)
	{
		std::lock_guard<std::mutex> g(m);
		bans.erase(ip);
		if (banFile) banFile->removeIp(ip);
	}
	void BanKeyOf(ClientID id)
	{
		std::lock_guard<std::mutex> g(m);
		mpnet::PublicKey k;
		if (srv && srv->clientInfo(id.value() - kUdpIdBase, &k, nullptr))
		{
			srv->banKey(k);
			if (banFile) banFile->addKey(k, "engine ban"); // ponytail: permanent; remove the line to unban
		}
	}
};

// ---- IPureServer glue (called from NET_Server.cpp when the transport is UDP)

bool IPureServer::UdpStart(u32 maxClients)
{
	char v[32];
	u32 port = Param("-mp_listen", v, sizeof(v)) ? u32(atoi(v)) : kDefaultPort;
	if (Param("-mp_max_clients", v, sizeof(v)) && atoi(v) > 0) maxClients = u32(atoi(v)); // DirectPlay caps at 32; the UDP transport does not
	udp = new UdpServerTransport(this);
	if (!udp->Start(port, maxClients))
	{
		delete udp;
		udp = nullptr;
		return false;
	}
	psNET_Port = int(port);
	return true;
}

void IPureServer::UdpStop()
{
	delete udp;
	udp = nullptr;
}

bool IPureServer::UdpIsClient(ClientID id) { return udp && NetUdp_IsUdpId(id.value()); }
void IPureServer::UdpSend(ClientID id, void* data, u32 size, u32 flags) { udp->Send(id, data, size, flags); }
bool IPureServer::UdpDisconnect(IClient* C, LPCSTR reason) { return udp->Kick(C->ID, reason); }
bool IPureServer::UdpGetAddress(ClientID id, ip_address& a, DWORD* port) { return udp->GetAddr(id, a, port); }
void IPureServer::UdpBan(const ip_address& a, time_t until) { if (udp) udp->BanIp(FromIp(a), until); }
void IPureServer::UdpUnban(const ip_address& a) { if (udp) udp->UnbanIp(FromIp(a)); }
bool IPureServer::UdpClientKey(ClientID id, string128& hex)
{
	hex[0] = 0;
	mpnet::PublicKey k;
	if (!UdpIsClient(id)) return false;
	std::lock_guard<std::mutex> g(udp->m);
	if (!udp->srv || !udp->srv->clientInfo(id.value() - kUdpIdBase, &k, nullptr)) return false;
	xr_strcpy(hex, k.hex().c_str());
	return true;
}
void IPureServer::UdpBanClientKey(ClientID id) { if (UdpIsClient(id)) udp->BanKeyOf(id); }

void IPureServer::UdpUpdateStatistic(IClient* C)
{
	mpnet::ConnStats s;
	if (!udp->Stats(C->ID, s)) return;
	DPN_CONNECTION_INFO ci;
	FillConnInfo(s, ci);
	C->stats.Update(ci);
}

BOOL IPureServer::UdpHasBandwidth(IClient* C)
{
	u32 dwTime = TimeGlobal(device_timer);
	u32 dwInterval = psNET_ServerUpdate != 0 ? 1000 / psNET_ServerUpdate : 0;
	if (psNET_Flags.test(NETFLAG_MINIMIZEUPDATES)) dwInterval = 1000;
	if (psNET_ServerUpdate == 0 || (dwTime - C->dwTime_LastUpdate) <= dwInterval) return FALSE;
	mpnet::ConnStats s;
	if (!udp->Stats(C->ID, s)) return FALSE;
	if (s.queuedReliableBytes > kMaxQueuedBytes)
	{
		C->stats.dwTimesBlocked++;
		return FALSE;
	}
	UdpUpdateStatistic(C);
	C->dwTime_LastUpdate = dwTime;
	return TRUE;
}

//------------------------------------------------------------------------------ client

class UdpClientTransport
{
public:
	IPureClient* C;
	std::unique_ptr<mpnet::IDatagramSocket> sock;
	std::unique_ptr<mpnet::Client> cl;
	std::mutex m;
	std::thread th;
	std::atomic<bool> stop{false};
	std::vector<UdpEvent> evs;
	std::string serverHost;
	mpnet::Address addr;
	std::function<void(const u8*, u32)> onEcho; // test hook, called from the pump thread
	std::string hostPort;                       // key of the known_servers entry
	std::string level;                          // a server with several levels first says which one is ours; then we connect again with its name
	int round = 0;
	std::atomic<bool> connecting{true};

	explicit UdpClientTransport(IPureClient* c) : C(c) {}
	~UdpClientTransport() { Stop(); }

	static bool Resolve(const char* host, mpnet::Address& a)
	{
		if (!stricmp(host, "localhost")) host = "127.0.0.1";
		unsigned long ip = inet_addr(host);
		if (ip == INADDR_NONE)
		{
			hostent* h = gethostbyname(host);
			if (!h || !h->h_addr_list[0]) return false;
			ip = *(unsigned long*)h->h_addr_list[0];
		}
		a.ip = ntohl(ip);
		return true;
	}

	// Not the end of connecting: the lobby named a level, or that level's server did not take us (it was just restarted) and we ask the lobby again
	bool Again(mpnet::Reason r) const { return connecting && round < 5 && (r == mpnet::Reason::Redirected || !level.empty() && (r == mpnet::Reason::NotAllowed || r == mpnet::Reason::HandshakeTimeout)); }

	bool Open(const mpnet::Identity& id, const mpnet::PublicKey* pin)
	{
		sock = mpnet::createUdpSocket(0, 0);
		if (!sock) return false;
		cl.reset(new mpnet::Client(sock.get()));
		cl->onMessage = [this](uint8_t, const uint8_t* d, size_t n) {
			UdpEvent e; e.t = UdpEvent::Msg; e.data.assign(d, d + n); evs.push_back(std::move(e));
		};
		cl->onDisconnected = [this](mpnet::Reason r) {
			if (Again(r)) return;
			UdpEvent e; e.t = UdpEvent::Disc; e.reason = r; evs.push_back(std::move(e));
		};
		cl->onQueued = [](uint32_t pos) { Msg("* %s waiting for the server, position %u", kTag, pos); };
		cl->onSessionInfo = [](const mpnet::SessionInfo& si) { // pump thread, m held
			Msg("* %s session info: level '%s' version '%s'", kTag, si.level.c_str(), si.version.c_str());
			std::lock_guard<std::mutex> g(g_sinfo_m);
			g_sinfo_cli = si;
			g_sinfo_cli_set = true;
		};
		cl->connect(addr, id, pin, NowUs(), level);
		FastTimers();
		stop = false;
		th = std::thread([this] { Run(); });
		return true;
	}

	bool Connect(const char* host, u32 port)
	{
		char v[260];
		mpnet::Identity id;
		if (!LoadOrCreateIdentity(ResolvePath(Param("-mp_identity", v, sizeof(v)) ? v : "identity.key"), id)) return false;
		// Pin sources, strongest first: -mp_pin / -mp_pin_file (explicit), then the known_servers file entry for host:port,
		// else trust on first use and remember the key. A key that differs from a pin is a hard failure, never auto-updated.
		mpnet::PublicKey pin;
		bool pinned = false, fromFile = false;
		if (Param("-mp_pin", v, sizeof(v))) pinned = mpnet::PublicKey::fromHex(v, pin);
		else if (Param("-mp_pin_file", v, sizeof(v)))
		{
			std::string t;
			pinned = ReadText(ResolvePath(v), t) && mpnet::PublicKey::fromHex(Trim(t), pin);
		}
		if ((Param("-mp_pin", v, sizeof(v)) || Param("-mp_pin_file", v, sizeof(v))) && !pinned)
		{
			Msg("! %s pinned server key is invalid", kTag);
			return false;
		}
		char ports[16];
		xr_sprintf(ports, sizeof(ports), ":%u", port);
		hostPort = std::string(host) + ports;
		mpnet::KnownServers known(ResolvePath(Param("-mp_known_servers", v, sizeof(v)) ? v : "known_servers.txt"));
		fromFile = !pinned && known.lookup(hostPort, pin);
		pinned = pinned || fromFile;
		if (!pinned && Param("-mp_require_pin", v, sizeof(v)))
		{
			Msg("! %s no pin for %s and -mp_require_pin is set (add it to %s or pass -mp_pin)", kTag, hostPort.c_str(), known.path().c_str());
			return false;
		}
		u64 t0 = NowUs();
		addr.port = u16(port);
		{
			std::lock_guard<std::mutex> g(g_sinfo_m);
			g_sinfo_cli_set = false;
		}
		if (!Resolve(host, addr) || !Open(id, pinned ? &pin : nullptr))
		{
			Msg("! %s cannot resolve/open socket for %s", kTag, host);
			return false;
		}
		// DirectPlay Connect is synchronous; so is this (mpnet's own handshake timeout is 8 s)
		for (;;)
		{
			mpnet::Client::State st;
			{
				std::lock_guard<std::mutex> g(m);
				st = cl->state();
			}
			if (st == mpnet::Client::State::Connected) break;
			if (st == mpnet::Client::State::Disconnected && Again(cl->disconnectReason())) // final: nobody changes the client's state any more
			{
				const mpnet::Reason r = cl->disconnectReason();
				const mpnet::PublicKey key = cl->serverKey();
				const std::string next = r == mpnet::Reason::Redirected ? cl->redirectLevel() : std::string();
				if (next.empty()) Msg("! %s level '%s' did not take us (%s), asking again", kTag, level.c_str(), mpnet::reasonName(r));
				else Msg("* %s our level is '%s', connecting to it", kTag, next.c_str());
				Stop();
				evs.clear();
				level = next;
				++round;
				if (!Open(id, pinned ? &pin : r == mpnet::Reason::Redirected ? &key : nullptr)) return false; // the same server, also on first use
				continue;
			}
			if (st == mpnet::Client::State::Disconnected)
			{
				std::lock_guard<std::mutex> g(m);
				mpnet::Reason r = cl->disconnectReason();
				Msg("! %s connect failed: %s", kTag, mpnet::reasonName(r));
				if (r == mpnet::Reason::ServerKeyMismatch)
					Msg("! %s SERVER KEY CHANGED for %s: expected %s, server presented %s. Refusing to connect. If the server key was rotated on purpose, "
					    "verify the new key out of band and replace/remove the line in %s (or pass the new -mp_pin).",
					    kTag, hostPort.c_str(), pin.hex().c_str(), cl->serverKey().hex().c_str(), known.path().c_str());
				if (r == mpnet::Reason::ServerFull) C->OnSessionFull();
				else if (r == mpnet::Reason::HandshakeTimeout) C->OnInvalidHost();
				else C->OnConnectRejected();
				return false;
			}
			Sleep(1);
		}
		connecting = false;
		std::lock_guard<std::mutex> g(m);
		const char* how = !pinned ? " (first use, remembered)" : fromFile ? " (pinned, known_servers)" : " (pinned)";
		if (!pinned)
		{
			if (!known.remember(hostPort, cl->serverKey())) how = " (first use, CANNOT write known_servers: not remembered)";
		}
		Msg("* %s connected to %s:%u in %u ms, id %u, server key %s%s", kTag, host, port, u32((NowUs() - t0) / 1000),
		    cl->clientId(), cl->serverKey().hex().c_str(), how);
		return true;
	}

	void Stop()
	{
		if (!th.joinable()) return;
		{
			std::lock_guard<std::mutex> g(m);
			if (cl) cl->disconnect();
			for (int i = 0; i < 2 && cl; i++) cl->update(NowUs());
		}
		stop = true;
		th.join();
		timeEndPeriod(1);
		cl.reset();
		sock.reset();
	}

	void Run()
	{
		std::vector<UdpEvent> local;
		while (!stop)
		{
			{
				std::lock_guard<std::mutex> g(m);
				cl->update(NowUs());
				local.swap(evs);
			}
			for (UdpEvent& e : local) Dispatch(e);
			local.clear();
			Sleep(1);
		}
	}

	void Dispatch(UdpEvent& e)
	{
		if (e.t == UdpEvent::Disc)
		{
			Msg("* %s disconnected from server (%s)", kTag, mpnet::reasonName(e.reason));
			C->net_Disconnected = TRUE;
			C->OnSessionTerminate(mpnet::reasonName(e.reason));
		}
		else if (e.t == UdpEvent::Msg)
		{
			const u8* d = e.data.data();
			u32 n = u32(e.data.size());
			if (n >= sizeof(MSYS_ECHO) && ((const MSYS_ECHO*)d)->sign1 == 0x12071980 && ((const MSYS_ECHO*)d)->sign2 == kEchoSign2)
			{
				if (onEcho) onEcho(d, n);
			}
			else if (n >= 3)
				C->MultipacketReciever::RecievePacket(d, n);
		}
	}

	void Send(const void* data, u32 size, u32 flags)
	{
		if (size > mpnet::kMaxMessageSize)
		{
			Msg("! %s dropping %u byte send (limit %u)", kTag, size, u32(mpnet::kMaxMessageSize));
			return;
		}
		std::lock_guard<std::mutex> g(m);
		if (cl) cl->send(ChannelFor(flags, size), (const uint8_t*)data, size);
	}

	bool Stats(mpnet::ConnStats& s)
	{
		std::lock_guard<std::mutex> g(m);
		if (!cl) return false;
		s = cl->stats();
		return true;
	}
};

// ---- IPureClient glue

BOOL IPureClient::UdpConnect(LPCSTR options)
{
	char host[256] = "";
	const char* slash = strchr(options, '/');
	strncpy_s(host, options, slash ? size_t(slash - options) : _TRUNCATE);
	u32 port = kDefaultPort;
	if (const char* p = strstr(options, "port=")) port = u32(atoi(p + 5));
	net_Connected = EnmConnectionWait;
	net_Syncronised = FALSE;
	net_Disconnected = FALSE;
	udp = new UdpClientTransport(this);
	if (!udp->Connect(host, port))
	{
		delete udp;
		udp = nullptr;
		return FALSE;
	}
	g_net_udp_active++;
	HOST_NODE NODE;
	ZeroMemory(&NODE, sizeof(NODE));
	net_Hosts.push_back(NODE); // net_SessionName() expects one entry; the map name comes later over the game protocol
	net_TimeDelta = 0;
	return TRUE;
}

void IPureClient::UdpDisconnect()
{
	if (!udp) return;
	delete udp;
	udp = nullptr;
	g_net_udp_active--;
}

void IPureClient::UdpSend(void* data, u32 size, u32 flags) { udp->Send(data, size, flags); }

void IPureClient::UdpUpdateStatistic()
{
	mpnet::ConnStats s;
	if (!udp->Stats(s)) return;
	DPN_CONNECTION_INFO ci;
	FillConnInfo(s, ci);
	net_Statistic.Update(ci);
}

BOOL IPureClient::UdpHasBandwidth()
{
	u32 dwTime = TimeGlobal(device_timer);
	u32 dwInterval = psNET_ClientUpdate != 0 ? 1000 / psNET_ClientUpdate : 0;
	if (psNET_Flags.test(NETFLAG_MINIMIZEUPDATES)) dwInterval = 1000;
	if (psNET_ClientUpdate == 0 || (dwTime - net_Time_LastUpdate) <= dwInterval) return FALSE;
	mpnet::ConnStats s;
	if (!udp->Stats(s)) return FALSE;
	if (s.queuedReliableBytes > kMaxQueuedBytes)
	{
		net_Statistic.dwTimesBlocked++;
		return FALSE;
	}
	UdpUpdateStatistic();
	net_Time_LastUpdate = dwTime;
	return TRUE;
}

bool IPureClient::UdpGetServerAddress(ip_address& a, DWORD* port)
{
	ToIp(udp->addr, a);
	*port = udp->addr.port;
	return true;
}

void IPureClient::UdpSendRaw(const void* data, u32 size) { udp->Send(data, size, 0); }

//------------------------------------------------------------------------------ session info

void NetUdp_SetSessionInfo(const char* level, const char* version)
{
	std::lock_guard<std::mutex> g(g_sinfo_m);
	g_sinfo_srv.level = level ? level : "";
	g_sinfo_srv.version = version ? version : "";
	g_sinfo_srv_set = true;
	if (g_srv_transport)
	{
		std::lock_guard<std::mutex> g2(g_srv_transport->m);
		if (g_srv_transport->srv) g_srv_transport->srv->setSessionInfo(g_sinfo_srv); // every connected UDP client gets it
	}
}

bool NetUdp_GetSessionInfo(std::string& level, std::string& version, u32 wait_ms)
{
	for (u32 waited = 0;; waited += 5)
	{
		{
			std::lock_guard<std::mutex> g(g_sinfo_m);
			if (g_sinfo_cli_set)
			{
				level = g_sinfo_cli.level;
				version = g_sinfo_cli.version;
				return true;
			}
		}
		if (waited >= wait_ms) return false;
		Sleep(5);
	}
}

//------------------------------------------------------------------------------ behind the relay (called by xrGame\mp_orch_sv.cpp on its own thread)

template <class F> static void WithServer(F f)
{
	std::lock_guard<std::mutex> g(g_sinfo_m);
	if (!g_srv_transport) return;
	std::lock_guard<std::mutex> g2(g_srv_transport->m);
	if (g_srv_transport->srv) f(*g_srv_transport);
}

void NetUdp_RelayExpect(const char* hex)
{
	mpnet::PublicKey k;
	if (!mpnet::PublicKey::fromHex(hex, k)) return;
	WithServer([&](UdpServerTransport& t) {
		const u64 now = NowUs();
		for (auto it = t.expected.begin(); it != t.expected.end();) it = it->second < now ? t.expected.erase(it) : std::next(it);
		t.expected[k] = now + kExpectUs;
		t.Report("expected", k);
	});
}

void NetUdp_RelayDrop(const char* hex)
{
	mpnet::PublicKey k;
	if (mpnet::PublicKey::fromHex(hex, k)) WithServer([&](UdpServerTransport& t) { t.expected.erase(k); t.srv->revoke(k); });
}

void NetUdp_RelayPlayers()
{
	WithServer([](UdpServerTransport& t) { for (auto& k : t.srv->connectedKeys()) t.Report("join", k); });
}

void NetUdp_RelayBan(u32 id, u32 seconds)
{
	WithServer([&](UdpServerTransport& t) {
		mpnet::PublicKey k;
		if (t.srv->clientInfo(id - kUdpIdBase, &k, nullptr)) t.Report("ban", k, seconds);
	});
}

//------------------------------------------------------------------------------ self test

namespace
{
class TestClient : public IPureClient
{
public:
	std::string endReason;
	TestClient(CTimer* t) : IPureClient(t) { m_udp_standalone = true; }
	UdpClientTransport* T() { return udp; }
	virtual void OnSessionTerminate(LPCSTR reason) { endReason = reason; }
};

struct EchoState
{
	std::mutex m;
	std::vector<u64> sentAt;     // unreliable, by seq
	std::vector<u32> rttUs;
	u32 relOk = 0, relBad = 0;
	std::vector<u32> relSize;    // by seq - 1000000
};

void SelfTestRun(std::string host, u32 port, u32 seconds, u32 hold, u32 delay)
{
	Sleep(delay * 1000); // lets a loading level finish so the RTT numbers are not CPU-starved
	CTimer timer;
	timer.Start();
	TestClient* c = new TestClient(&timer);
	char opt[300];
	xr_sprintf(opt, sizeof(opt), "%s/port=%u", host.c_str(), port);
	u64 t0 = NowUs();
	bool ok = false;
	for (int attempt = 1; attempt <= 30 && !ok; attempt++) // retries let the server operator add our key to allowlist.txt meanwhile
	{
		ok = c->Connect(opt) != FALSE;
		if (!ok)
		{
			Msg("! [mp-udp-test] connect attempt %d FAILED (our public key is in identity.key.pub)", attempt);
			Sleep(5000);
		}
	}
	if (!ok)
	{
		delete c;
		return;
	}
	Msg("* [mp-udp-test] transport connected after %u ms", u32((NowUs() - t0) / 1000));
	// wait for the engine's own MSYS_CONFIG (sent by xrServer::AttachNewClient through new_client)
	u64 tw = NowUs();
	while (!c->net_isCompleted_Connect() && !c->net_isDisconnected() && NowUs() - tw < 20000000) Sleep(5);
	if (!c->net_isCompleted_Connect())
	{
		Msg("! [mp-udp-test] no MSYS_CONFIG from server (new_client/AttachNewClient did not run)");
		delete c;
		return;
	}
	Msg("* [mp-udp-test] MSYS_CONFIG received after %u ms (server new_client fired)", u32((NowUs() - tw) / 1000));
	c->net_Syncronize();
	tw = NowUs();
	while (!c->net_isCompleted_Sync() && !c->net_isDisconnected() && NowUs() - tw < 20000000) Sleep(5);
	Msg("* [mp-udp-test] clock sync %s in %u ms: server-client delta %d ms, rtt %u ms", c->net_isCompleted_Sync() ? "done" : "FAILED",
	    u32((NowUs() - tw) / 1000), c->timeServer_Delta(), c->GetStatistic().getPing());

	c->UpdateStatistic();
	EchoState st;
	c->T()->onEcho = [&st](const u8* d, u32 n) {
		const MSYS_ECHO* e = (const MSYS_ECHO*)d;
		std::lock_guard<std::mutex> g(st.m);
		if (!e->reliable)
		{
			st.rttUs.push_back(u32(NowUs() - e->t_us));
			return;
		}
		bool ok = e->seq - 1000000 < st.relSize.size() && st.relSize[e->seq - 1000000] == n;
		for (u32 i = sizeof(MSYS_ECHO); ok && i < n; i++) ok = d[i] == u8(i * 7 + e->seq);
		(ok ? st.relOk : st.relBad)++;
	};
	std::vector<u8> buf(65536);
	u32 unrelSent = 0, relSent = 0;
	const u32 sizes[] = {1000, 20000, 60000};
	for (u32 tick = 0; tick < seconds * 20 && !c->net_isDisconnected(); tick++)
	{
		MSYS_ECHO* e = (MSYS_ECHO*)buf.data();
		e->sign1 = 0x12071980; e->sign2 = kEchoSign2; e->seq = tick; e->reliable = 0; e->t_us = u32(NowUs());
		for (u32 i = sizeof(MSYS_ECHO); i < 200; i++) buf[i] = u8(i);
		c->T()->Send(buf.data(), 200, 0);
		unrelSent++;
		if (tick % 20 == 10) // 1 Hz reliable echoes of 1/20/60 KB
			for (u32 s : sizes)
			{
				e->seq = 1000000 + relSent; e->reliable = 1;
				for (u32 i = sizeof(MSYS_ECHO); i < s; i++) buf[i] = u8(i * 7 + e->seq);
				{ std::lock_guard<std::mutex> g(st.m); st.relSize.push_back(s); }
				c->T()->Send(buf.data(), s, DPNSEND_GUARANTEED);
				relSent++;
			}
		Sleep(50);
	}
	Sleep(500);
	{
		std::lock_guard<std::mutex> g(st.m);
		u64 sum = 0; u32 mn = 0xffffffff, mx = 0;
		for (u32 r : st.rttUs) { sum += r; mn = r < mn ? r : mn; mx = r > mx ? r : mx; }
		u32 got = u32(st.rttUs.size());
		mpnet::ConnStats cs;
		c->T()->Stats(cs);
		c->UpdateStatistic();
		Msg("* [mp-udp-test] unreliable echo: sent %u recv %u (loss %.1f%%) rtt min/avg/max %u/%u/%u us", unrelSent, got,
		    unrelSent ? 100.0 * (unrelSent - got) / unrelSent : 0.0, got ? mn : 0, got ? u32(sum / got) : 0, mx);
		Msg("* [mp-udp-test] reliable echo (1/20/60 KB): sent %u ok %u corrupt/unknown %u", relSent, st.relOk, st.relBad);
		Msg("* [mp-udp-test] transport: rtt %u us, packets sent/recv %u/%u, bytes sent/recv %u/%u, lost %u", u32(cs.rttUs),
		    u32(cs.packetsSent), u32(cs.packetsRecv), u32(cs.bytesSent), u32(cs.bytesRecv), u32(cs.packetsLost));
	}
	u64 th0 = NowUs();
	while (hold && !c->net_isDisconnected() && NowUs() - th0 < u64(hold) * 1000000) Sleep(50);
	if (c->net_isDisconnected()) Msg("* [mp-udp-test] session ended by server: %s after %u ms", c->endReason.c_str(), u32((NowUs() - th0) / 1000));
	else Msg("* [mp-udp-test] done, disconnecting");
	c->Disconnect();
	delete c;
}
} // namespace

void NetUdp_SelfTest(LPCSTR args)
{
	char host[128] = "";
	int port = 0, seconds = 10, hold = 0, delay = 0;
	if (sscanf(args, "%127[^: ]:%d %d %d %d", host, &port, &seconds, &hold, &delay) < 2)
	{
		Msg("! usage: mp_net_test host:port [seconds [hold_seconds [delay_seconds]]]");
		return;
	}
	if (!NetUdp_Enabled()) Msg("! mp_net_test needs -mp_transport udp");
	std::thread(SelfTestRun, std::string(host), u32(port), u32(seconds), u32(hold), u32(delay)).detach();
}

// command line trigger: -mp_net_selftest host:port,seconds,hold
void NetUdp_SelfTestFromCmdline()
{
	static std::atomic<bool> started{false}; // Connect() runs again for every level load: test once per process
	char v[128];
	if (!Param("-mp_net_selftest", v, sizeof(v)) || started.exchange(true)) return;
	for (char* p = v; *p; ++p)
		if (*p == ',') *p = ' ';
	NetUdp_SelfTest(v);
}
