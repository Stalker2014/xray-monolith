#pragma once
// mpnet (authenticated, encrypted UDP) as an alternative transport under IPureServer / IPureClient.
// Selected at runtime with `-mp_transport udp`; DirectPlay stays the default and is untouched.
// Server:  -mp_listen <port> (default 27015)  -mp_key <file> (default mp_server.key, created if missing)
//          -mp_allowlist <file> (default allowlist.txt, one hex Ed25519 public key per line; polled once a second:
//                                keys added are allowed, keys removed are revoked and kicked, no restart)
//          -mp_open (no allowlist, test only)
//          -mp_open_enroll (DEV ONLY: authenticated unknown keys are appended to the allowlist instead of refused)
//          -mp_banfile <file> (default bans.txt: key bans and IP bans are appended here and re-applied at start)
// Client:  -mp_identity <file> (default identity.key, created if missing)
//          -mp_pin <hex> | -mp_pin_file <file> (explicit server public key)
//          -mp_known_servers <file> (default known_servers.txt, "host:port hexkey" per line; without an explicit pin the entry for
//                                    host:port pins the server, a different key is a hard failure; first contact is trust on first
//                                    use and writes the entry)
//          -mp_require_pin (refuse servers that have neither an explicit pin nor a known_servers entry)
// Relative files are resolved next to the exe. See docs/protocol.md for the wire format.
//
// Threading: each side runs one pump thread (mpnet is single threaded and needs update() >= 100 Hz).
// mpnet callbacks only queue events under the transport lock; events are dispatched into the engine
// (new_client, RecievePacket, client_Destroy) after the lock is released, so engine locks (csMessage)
// can never be taken while the transport lock is held (no lock-order inversion).

#include <string>

class IPureServer;
class IPureClient;
struct ip_address;

// true when -mp_transport udp is on the command line
bool NetUdp_Enabled();
// host a UDP server: always for a dedicated-style (non /single) server, for a /single worker only with -mp_listen
bool NetUdp_ListenRequested();
// non-zero while a UDP server/client transport is live (compressor uses it instead of psNET_direct_connect)
extern int g_net_udp_active;

// Level name + version of the running session. The server game code calls Set once the level is known (and again on level change);
// mpnet delivers it to each UDP client on its system channel right after admission. The client game code calls Get (optionally waiting
// up to wait_ms for it to arrive after connect). Replaces appending level/version to the connect result (see docs/protocol.md 10.1).
void NetUdp_SetSessionInfo(const char* level, const char* version);
bool NetUdp_GetSessionInfo(std::string& level, std::string& version, u32 wait_ms = 0);

// Server with -mp_relay (behind server\mp_orchestrator): listens on 127.0.0.1 only and admits only keys announced with NetUdp_RelayExpect, each once and for a minute.
// Allowlist, bans and limits per address are the orchestrator's: every client seems to come from 127.0.0.1 here, an address ban would hit all of them.
bool NetUdp_Relay();
extern void (*g_net_udp_relay_event)(const char* what, const char* key, u32 arg); // "join", "left", "expected", "ban" (arg: seconds). Any thread, transport lock held: only queue it
void NetUdp_RelayExpect(const char* hex);
void NetUdp_RelayDrop(const char* hex);         // no longer expected; disconnected if connected
void NetUdp_RelayPlayers();                     // reports "join" for everybody who is connected
void NetUdp_RelayBan(u32 client_id, u32 seconds);

// Engine ClientIDs of UDP clients are kUdpIdBase + mpnet ClientId (the in-process local client is ID 1).
const u32 kUdpIdBase = 0x10000;
IC bool NetUdp_IsUdpId(u32 id) { return id >= kUdpIdBase && id < 0xFFFFFF00u; }

// Test entry: "host:port [seconds [hold_seconds [delay_seconds]]]". Runs a client thread that connects, waits for the
// server's MSYS_CONFIG, runs the MSYS_PING clock sync, then echoes unreliable and reliable payloads
// through the server and logs RTT/loss. hold_seconds > 0 keeps the session open to observe kicks.
void NetUdp_SelfTest(LPCSTR args);
void NetUdp_SelfTestFromCmdline(); // -mp_net_selftest host:port,seconds,hold,delay

class UdpServerTransport;
class UdpClientTransport;
