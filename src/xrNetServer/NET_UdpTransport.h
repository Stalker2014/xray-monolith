#pragma once
// mpnet (authenticated, encrypted UDP) as an alternative transport under IPureServer / IPureClient.
// Selected at runtime with `-mp_transport udp`; DirectPlay stays the default and is untouched.
// Server:  -mp_listen <port> (default 27015)  -mp_key <file> (default mp_server.key, created if missing)
//          -mp_allowlist <file> (default allowlist.txt, one hex Ed25519 public key per line, hot-reloaded)
//          -mp_open (no allowlist, test only)
// Client:  -mp_identity <file> (default identity.key, created if missing)
//          -mp_pin <hex> | -mp_pin_file <file> (server public key; none = trust on first use)
// Relative files are resolved next to the exe. See docs/protocol.md for the wire format.
//
// Threading: each side runs one pump thread (mpnet is single threaded and needs update() >= 100 Hz).
// mpnet callbacks only queue events under the transport lock; events are dispatched into the engine
// (new_client, RecievePacket, client_Destroy) after the lock is released, so engine locks (csMessage)
// can never be taken while the transport lock is held (no lock-order inversion).

class IPureServer;
class IPureClient;
struct ip_address;

// true when -mp_transport udp is on the command line
bool NetUdp_Enabled();
// host a UDP server: always for a dedicated-style (non /single) server, for a /single worker only with -mp_listen
bool NetUdp_ListenRequested();
// non-zero while a UDP server/client transport is live (compressor uses it instead of psNET_direct_connect)
extern int g_net_udp_active;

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
