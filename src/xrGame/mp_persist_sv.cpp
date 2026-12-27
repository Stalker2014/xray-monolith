// mp (server only): persistence of the level worker, docs/research/phase4-design.md.
//
// One snapshot = the stock A-Life save (.scop: every entity, the players' avatars and items included, and the registries), the stock Lua state (.scoc) and
// the map transport key -> avatar entity. It is taken on the main thread between two ticks and committed as one SQLite transaction by the writer thread.
// A player who leaves is parked: their avatar goes offline by the stock path and stays in the A-Life registry until the same key comes back.
#include "stdafx.h"
#include "mp_persist.h"
#include "xrServer.h"
#include "Level.h"
#include "Actor.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_graph_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "xrServer_Objects_ALife_Items.h"
#include "script_engine.h"
#include "net_queue.h"
#include "../xrEngine/igame_persistent.h"
#pragma push_macro("NTDDI_VERSION") // the engine targets Windows 7; the system SQLite is declared from Windows 10 on
#undef NTDDI_VERSION
#define NTDDI_VERSION WDK_NTDDI_VERSION // only functions Windows 10 has are used
#include <winsqlite/winsqlite3.h>
#pragma pop_macro("NTDDI_VERSION")
#include <thread>
#include <mutex>
#include <condition_variable>
#include <string>
#include <map>
#include <set>
#include <vector>
#pragma comment(lib, "winsqlite3.lib")

int g_mp_persist_interval = 60; // s between periodic snapshots
int g_mp_persist_budget = 100;  // ms on the main thread; a dearer snapshot is taken less often (at most 0.5% of the time)

namespace
{
const char* const SAVE = "mp_world"; // scratch files in $game_saves$
const int SCHEMA = 1, KEEP_LAST = 5, KEEP_HOURS = 6, MAX_ATTEMPTS = 3;

struct Player { u16 eid; u32 pid; };                 // pid 0: away
struct PlayerRow { std::string key; u16 eid; Fvector pos; float health; u32 money, items; };
struct ItemRow { u16 id, parent; std::string section; float cond; int count, place; };
struct Job
{
	s64 gen = 0;
	CMemoryWriter world; // uncompressed stock save
	std::vector<u8> lua;
	std::vector<PlayerRow> players;
	std::vector<ItemRow> items;
	float ms = 0.f;
};

bool s_on = false, s_audit = false, s_resumed = false;
sqlite3* s_db = nullptr;
s64 s_gen = 0;                        // last generation given out
std::map<std::string, Player> s_players; // by transport key. Main thread only, like everything here except the job slot
std::vector<u16> s_leaving;           // avatars to park at the next snapshot moment
bool s_request = false, s_confirmed = false, s_loaded = false;
u32 s_last = 0, s_up = 0, s_wait = 0, s_cost_ms = 0;

std::mutex s_m;
std::condition_variable s_cv;
Job* s_job = nullptr; // one slot: set by the main thread, cleared by the writer when it is committed

[[noreturn]] void refuse(const char* f, ...)
{
	char b[1024];
	va_list a; va_start(a, f); vsnprintf(b, sizeof(b), f, a); va_end(a);
	Msg("! [mp] persist: REFUSED TO START: %s", b);
	Msg("! [mp] persist: the saved world was not touched. Restore a backup of the file, or start a new world on purpose: tools\\start-server.ps1 -NewWorld");
	FlushLog();
	TerminateProcess(GetCurrentProcess(), 3);
	for (;;) Sleep(1000);
}

bool exec(const char* sql)
{
	char* e = nullptr;
	if (sqlite3_exec(s_db, sql, nullptr, nullptr, &e) == SQLITE_OK) return true;
	Msg("! [mp] persist: sql failed: %s (%s)", e ? e : "?", sql);
	sqlite3_free(e);
	return false;
}

struct Stmt
{
	sqlite3_stmt* s = nullptr;
	explicit Stmt(const char* sql) { if (sqlite3_prepare_v2(s_db, sql, -1, &s, nullptr) != SQLITE_OK) Msg("! [mp] persist: sql failed: %s (%s)", sqlite3_errmsg(s_db), sql); }
	~Stmt() { sqlite3_finalize(s); }
	bool row() { return s && sqlite3_step(s) == SQLITE_ROW; }
	bool done() { const bool ok = s && sqlite3_step(s) == SQLITE_DONE; if (s) sqlite3_reset(s); return ok; } // a write; ready for the next set of values
	void i(int n, s64 v) { sqlite3_bind_int64(s, n, v); }
	void f(int n, double v) { sqlite3_bind_double(s, n, v); }
	void t(int n, const char* v) { sqlite3_bind_text(s, n, v, -1, SQLITE_TRANSIENT); }
	void b(int n, const void* p, size_t c) { sqlite3_bind_blob64(s, n, p, c, SQLITE_STATIC); }
	s64 ci(int n) { return sqlite3_column_int64(s, n); }
};

bool commit(Job& j)
{
	const u64 t0 = GetTickCount64();
	std::vector<u8> scop(3 * sizeof(u32) + rtc_csize(j.world.size())); // the stock file: -1, version, size, packed data
	u32* h = (u32*)scop.data();
	h[0] = u32(-1); h[1] = ALIFE_VERSION; h[2] = j.world.size();
	scop.resize(3 * sizeof(u32) + rtc_compress(scop.data() + 3 * sizeof(u32), u32(scop.size()) - 3 * sizeof(u32), j.world.pointer(), j.world.size()));

	if (!exec("BEGIN IMMEDIATE")) return false;
	bool ok = true;
	{
		Stmt s("INSERT INTO snapshot(gen,created,scop,scop_crc,scoc,scoc_crc,attempts) VALUES(?,CAST(strftime('%s','now') AS INTEGER),?,?,?,?,0)");
		s.i(1, j.gen); s.b(2, scop.data(), scop.size()); s.i(3, crc32(scop.data(), u32(scop.size()))); s.b(4, j.lua.data(), j.lua.size()); s.i(5, crc32(j.lua.data(), u32(j.lua.size())));
		ok = s.done();
		Stmt p("INSERT INTO player(gen,key,eid,x,y,z,health,money,items) VALUES(?,?,?,?,?,?,?,?,?)");
		for (const PlayerRow& r : j.players)
		{
			p.i(1, j.gen); p.t(2, r.key.c_str()); p.i(3, r.eid); p.f(4, r.pos.x); p.f(5, r.pos.y); p.f(6, r.pos.z); p.f(7, r.health); p.i(8, r.money); p.i(9, r.items);
			ok = ok && p.done();
		}
		Stmt t("INSERT INTO item(gen,id,parent,section,cond,count,place) VALUES(?,?,?,?,?,?,?)");
		for (const ItemRow& r : j.items)
		{
			t.i(1, j.gen); t.i(2, r.id); t.i(3, r.parent); t.t(4, r.section.c_str()); t.f(5, r.cond); t.i(6, r.count); t.i(7, r.place);
			ok = ok && t.done();
		}
		char sql[400];
		xr_sprintf(sql, "DELETE FROM snapshot WHERE gen NOT IN (SELECT gen FROM snapshot ORDER BY gen DESC LIMIT %d) "
			"AND gen NOT IN (SELECT max(gen) FROM snapshot GROUP BY created/3600 ORDER BY 1 DESC LIMIT %d)", KEEP_LAST, KEEP_HOURS);
		ok = ok && exec(sql) && exec("DELETE FROM player WHERE gen NOT IN (SELECT gen FROM snapshot)") && exec("DELETE FROM item WHERE gen NOT IN (SELECT gen FROM snapshot)");
	}
	if (!ok || !exec("COMMIT")) { exec("ROLLBACK"); return false; }
	Msg("[mp] persist: committed generation %lld: %u players, %u item rows, world %u -> %u KB, lua %u KB, main thread %.1f ms, writer %u ms", j.gen, u32(j.players.size()), u32(j.items.size()),
		j.world.size() / 1024, u32(scop.size() / 1024), u32(j.lua.size() / 1024), j.ms, u32(GetTickCount64() - t0));
	return true;
}

void writer()
{
	for (;;)
	{
		Job* j;
		{
			std::unique_lock<std::mutex> l(s_m);
			s_cv.wait(l, [] { return s_job != nullptr; });
			j = s_job;
		}
		if (!commit(*j)) Msg("! [mp] persist: generation %lld NOT saved, the previous one stays the last", j->gen);
		FlushLog();
		delete j;
		std::lock_guard<std::mutex> l(s_m);
		s_job = nullptr;
	}
}

bool busy() { std::lock_guard<std::mutex> l(s_m); return s_job != nullptr; }

void scratch(string_path& out, const char* ext)
{
	string_path n;
	strconcat(sizeof(n), n, SAVE, ext);
	FS.update_path(out, "$game_saves$", n);
}

bool write_file(const char* name, const void* p, size_t n)
{
	FILE* f = nullptr;
	if (fopen_s(&f, name, "wb")) return false;
	const bool ok = fwrite(p, 1, n, f) == n;
	return !fclose(f) && ok;
}

CSE_ALifeDynamicObject* entity(u16 id) { return ai().alife().objects().object(id, true); }

// Everything an A-Life item needs to be recognised: written for queries and the audit, the save itself is what is loaded
void item_row(CSE_ALifeDynamicObject* o, std::vector<ItemRow>& out)
{
	CSE_ALifeInventoryItem* i = smart_cast<CSE_ALifeInventoryItem*>(o);
	if (!i || !o->can_save()) return;
	int count = -1;
	if (CSE_ALifeItemAmmo* a = smart_cast<CSE_ALifeItemAmmo*>(o)) count = a->a_elapsed;
	else if (CSE_ALifeItemWeapon* w = smart_cast<CSE_ALifeItemWeapon*>(o)) count = w->a_elapsed;
	else if (o->ID_Parent != 0xffff && o->client_data.size() >= 8 && pSettings->line_exist(o->s_name, "max_uses")) count = o->client_data[7]; // CEatableItem::save: place, condition, no physics, uses
	const int place = o->client_data.size() >= 2 ? *(const u16*)o->client_data.data() : -1; // CInventoryItem::save begins with it
	out.push_back({o->ID, o->ID_Parent, o->s_name.c_str(), i->m_fCondition, count, place});
}

bool take_snapshot(CALifeSimulator* sim, float prepare_ms)
{
	CTimer t; t.Start();
	std::unique_ptr<Job> j(new Job);
	string_path fn;
	scratch(fn, ".scoc");
	remove(fn);
	::luabind::functor<void> before;
	if (!ai().script_engine().functor("alife_storage_manager.CALifeStorageManager_before_save", before)) { Msg("! [mp] persist: no Lua state writer"); return false; }
	string_path name;
	strconcat(sizeof(name), name, SAVE, ".scop");
	before((LPCSTR)name);
	FILE* f = nullptr;
	if (!fopen_s(&f, fn, "rb"))
	{
		fseek(f, 0, SEEK_END); j->lua.resize(ftell(f)); rewind(f);
		if (fread(j->lua.data(), 1, j->lua.size(), f) != j->lua.size()) j->lua.clear();
		fclose(f);
	}
	if (j->lua.empty()) { Msg("! [mp] persist: the Lua state was not written, no snapshot"); return false; }
	const float lua_ms = t.GetElapsed_sec() * 1000.f;
	sim->serialize(j->world);
	for (auto& kv : s_players)
	{
		CSE_ALifeCreatureActor* a = smart_cast<CSE_ALifeCreatureActor*>(entity(kv.second.eid));
		if (!a) continue; // removed this moment for a respawn: cannot be (one call), but a row without an avatar is worse than no row
		const size_t n0 = j->items.size();
		if (!s_audit) for (u16 c : a->children) if (CSE_ALifeDynamicObject* o = entity(c)) item_row(o, j->items);
		j->players.push_back({kv.first, kv.second.eid, a->o_Position, a->get_health(), a->m_dwMoney, s_audit ? u32(a->children.size()) : u32(j->items.size() - n0)});
	}
	if (s_audit) for (auto& kv : ai().alife().objects().objects()) item_row(kv.second, j->items);
	j->gen = ++s_gen;
	j->ms = prepare_ms + t.GetElapsed_sec() * 1000.f;
	s_cost_ms = u32(j->ms);
	Msg("[mp] persist: snapshot %lld taken in %.1f ms (prepare %.1f, lua %.1f)", j->gen, j->ms, prepare_ms, lua_ms);
	std::lock_guard<std::mutex> l(s_m);
	s_job = j.release();
	s_cv.notify_one();
	return true;
}
} // namespace

// First simulator of the process: open the database; if it has a world, turn "new game" into a load of its newest good generation
void mp_persist_boot(IGame_Persistent::params& p)
{
	static bool first = true;
	if (!first) return; // a new world changes level once on its way (fake_start): that load is the stock one
	first = false;
	const char* a = strstr(Core.Params, "-mp_persist ");
	if (!a) return;
	string_path path = "";
	a += xr_strlen("-mp_persist ");
	while (*a == ' ') ++a;
	const char* end = *a == '"' ? strchr(++a, '"') : strchr(a, ' ');
	strncpy_s(path, sizeof(path), a, end ? size_t(end - a) : _TRUNCATE);
	s_audit = !!strstr(Core.Params, "-mp_persist_audit");

	if (sqlite3_open(path, &s_db) != SQLITE_OK) refuse("cannot open %s: %s", path, sqlite3_errmsg(s_db));
	sqlite3_busy_timeout(s_db, 3000);
	// exclusive: a second worker on the same world stops here
	if (!exec("PRAGMA locking_mode=EXCLUSIVE") || !exec("PRAGMA journal_mode=WAL") || !exec("PRAGMA synchronous=FULL") || !exec("BEGIN IMMEDIATE")) refuse("%s is damaged, not a world, or in use by another server", path);
	exec("CREATE TABLE IF NOT EXISTS meta(name TEXT PRIMARY KEY, value)");
	exec("CREATE TABLE IF NOT EXISTS snapshot(gen INTEGER PRIMARY KEY, created INTEGER, scop BLOB, scop_crc INTEGER, scoc BLOB, scoc_crc INTEGER, attempts INTEGER)");
	exec("CREATE TABLE IF NOT EXISTS player(gen INTEGER, key TEXT, eid INTEGER, x REAL, y REAL, z REAL, health REAL, money INTEGER, items INTEGER, PRIMARY KEY(gen,key)) WITHOUT ROWID");
	exec("CREATE TABLE IF NOT EXISTS item(gen INTEGER, id INTEGER, parent INTEGER, section TEXT, cond REAL, count INTEGER, place INTEGER, PRIMARY KEY(gen,id)) WITHOUT ROWID");
	char sql[200];
	xr_sprintf(sql, "INSERT OR IGNORE INTO meta VALUES('schema',%d)", SCHEMA);
	exec(sql);
	if (!exec("COMMIT")) refuse("cannot write %s", path);
	{ Stmt s("SELECT value FROM meta WHERE name='schema'"); if (!s.row() || s.ci(0) != SCHEMA) refuse("%s has another schema version (this server knows %d)", path, SCHEMA); }
	s64 rows = 0;
	{ Stmt s("SELECT count(*), max(gen) FROM snapshot"); if (!s.row()) refuse("cannot read the generations of %s", path); rows = s.ci(0); s_gen = s.ci(1); }

	s64 use = 0;
	{
		// one that failed to come up MAX_ATTEMPTS times goes behind the others, not away: the cause may be the content or the exe
		xr_sprintf(sql, "SELECT gen,scop,scop_crc,scoc,scoc_crc,attempts FROM snapshot ORDER BY attempts>=%d, gen DESC", MAX_ATTEMPTS);
		Stmt s(sql);
		while (!use && s.row())
		{
			const void *w = sqlite3_column_blob(s.s, 1), *l = sqlite3_column_blob(s.s, 3);
			const int wn = sqlite3_column_bytes(s.s, 1), ln = sqlite3_column_bytes(s.s, 3);
			if (!w || !l || wn < 16 || crc32(w, u32(wn)) != u32(s.ci(2)) || crc32(l, u32(ln)) != u32(s.ci(4))) { Msg("! [mp] persist: generation %lld is DAMAGED, trying the one before", s.ci(0)); continue; }
			string_path f1, f2;
			scratch(f1, ".scop"); scratch(f2, ".scoc");
			VerifyPath(f1);
			if (!write_file(f1, w, wn) || !write_file(f2, l, ln)) refuse("cannot write %s", f1);
			use = s.ci(0);
		}
	}
	if (rows && !use) refuse("%s has %lld generations and none of them is usable", path, rows);
	if (use && use != s_gen) Msg("! [mp] persist: the newest generation is %lld, going back to %lld (damaged, or failed to come up %d times)", s_gen, use, MAX_ATTEMPTS);
	if (use)
	{
		xr_sprintf(sql, "UPDATE snapshot SET attempts=attempts+1 WHERE gen=%lld", use);
		if (!exec(sql)) refuse("cannot write %s", path);
		Stmt s("SELECT key,eid FROM player WHERE gen=?");
		s.i(1, use);
		while (s.row()) s_players[(const char*)sqlite3_column_text(s.s, 0)] = {u16(s.ci(1)), 0};
		xr_strcpy(p.m_game_or_spawn, SAVE);
		xr_strcpy(p.m_new_or_load, "load");
		s_resumed = true;
		Msg("[mp] persist: resuming generation %lld of %s: %u known players", use, path, u32(s_players.size()));
	}
	else Msg("[mp] persist: %s is empty, a new world starts", path);
	FlushLog();
	s_on = true;
	std::thread(writer).detach(); // lives as long as the process: a kill at any moment leaves the last commit
}

// After that load: all players are away
void mp_persist_loaded(CALifeSimulator* sim)
{
	if (!s_on || !s_resumed || s_loaded) return;
	s_loaded = true;
	for (auto it = s_players.begin(); it != s_players.end();)
	{
		CSE_ALifeDynamicObject* o = ai().alife().objects().object(it->second.eid, true);
		if (smart_cast<CSE_ALifeCreatureActor*>(o) && it->second.eid) { sim->m_parked.insert(it->second.eid); ++it; continue; }
		Msg("! [mp] persist: player %.8s has no avatar (entity %u): will start anew", it->first.c_str(), it->second.eid);
		it = s_players.erase(it);
	}
}

// The avatar of a returning player. 0: none (new player, no key), 1: `eid` and `pos` are set, 2: not yet (the old connection or actor is still going)
int mp_persist_attach(u32 pid, const char* key, u16& eid, Fvector& pos, float& health)
{
	if (!s_on || !key[0]) return 0;
	auto it = s_players.find(key);
	if (it == s_players.end()) return 0;
	eid = it->second.eid;
	if (it->second.pid || Level().Objects.net_Find(eid) || std::find(s_leaving.begin(), s_leaving.end(), eid) != s_leaving.end()) return 2;
	CALifeSimulator* sim = const_cast<CALifeSimulator*>(ai().get_alife());
	CSE_ALifeCreatureActor* a = smart_cast<CSE_ALifeCreatureActor*>(entity(eid));
	if (!a) { Msg("! [mp] persist: avatar %u of player %.8s is gone", eid, key); s_players.erase(it); return 0; }
	it->second.pid = pid;
	pos = a->o_Position;
	health = a->get_health();
	sim->m_parked.erase(eid);
	sim->m_avatars[pid] = CALifeSimulator::mp_avatar_t{eid, pos}; // online with the next switch update
	Level().GameTaskManagerFor(eid); // takes the tasks of this player from the registry
	Msg("[mp] persist: player %.8s is back: entity %u at %.1f,%.1f,%.1f health %.2f, %u items, money %u", key, eid, VPUSH(pos), health, u32(a->children.size()), a->m_dwMoney);
	return 1;
}

void mp_persist_created(u32 pid, const char* key, u16 eid)
{
	if (s_on && key[0]) s_players[key] = {eid, pid};
}

void mp_persist_rekey(u16 old_id, u16 new_id)
{
	for (auto& kv : s_players) if (kv.second.eid == old_id) kv.second.eid = new_id;
}

// The connection is gone: true = the avatar stays (parked at the next snapshot moment)
bool mp_persist_detach(u32 pid)
{
	if (!s_on) return false;
	for (auto& kv : s_players)
	{
		if (kv.second.pid != pid) continue;
		CALifeSimulator* sim = const_cast<CALifeSimulator*>(ai().get_alife());
		kv.second.pid = 0;
		sim->m_avatars.erase(pid);
		sim->m_parked.insert(kv.second.eid);
		s_leaving.push_back(kv.second.eid);
		Level().ForgetTaskManager(kv.second.eid);
		Msg("[mp] persist: player %.8s left, avatar %u stays", kv.first.c_str(), kv.second.eid);
		return true;
	}
	return false;
}

void mp_persist_request() { if (s_on) s_request = true; else Msg("! [mp] persist: off (start the server with -mp_persist <file>)"); }

// Main thread, once a frame, right after the level has processed its events
void mp_persist_frame()
{
	if (!s_on || !ai().get_alife() || !g_actor || Device.dwPrecacheFrame) return;
	CALifeSimulator* sim = const_cast<CALifeSimulator*>(ai().get_alife());
	if (!xr_strcmp(*sim->level_name(), "fake_start")) return;
	const u32 now = Device.dwTimeGlobal;
	if (!s_up) s_up = s_last = now;
	if (!s_confirmed && now - s_up > 5000 && !busy())
	{
		s_confirmed = true;
		exec("UPDATE snapshot SET attempts=0 WHERE attempts>0"); // it runs. The writer is idle: nobody else uses the connection
		if (s_resumed) // avatars nobody can come back to (a client without a key)
		{
			std::set<u16> known;
			for (auto& kv : s_players) known.insert(kv.second.eid);
			for (auto& kv : sim->m_avatars) known.insert(kv.second.id);
			xr_vector<CSE_ALifeDynamicObject*> gone;
			for (auto& kv : ai().alife().objects().objects()) if (!xr_strcmp(*kv.second->s_name, "mp_avatar") && !known.count(kv.first) && !kv.second->m_bOnline) gone.push_back(kv.second);
			for (CSE_ALifeDynamicObject* o : gone) { Msg("[mp] persist: avatar %u belongs to nobody, removed", o->ID); sim->release(o, true); }
		}
	}
	const u32 every = _max(u32(g_mp_persist_interval) * 1000u, s_cost_ms > u32(g_mp_persist_budget) ? s_cost_ms * 200u : 0u);
	const bool leave = !s_leaving.empty();
	if (!leave && !s_request && now - s_last < every) return;
	if (!leave && busy()) return;
	// between ticks: what the server entities say has reached the level objects. Under constant fire the queue is never empty for long: 1 s, then as it is
	if (!Level().game_events->queue.empty() && ++s_wait < 30) return;
	s_wait = 0;
	CTimer t; t.Start();
	sim->prepare_objects_for_save();
	for (u16 eid : s_leaving)
	{
		CSE_ALifeDynamicObject* o = entity(eid);
		if (!o || !o->m_bOnline) continue; // it never came online
		sim->m_parking = true; // keeps client_data of the avatar and its items
		sim->switch_offline(o);
		sim->m_parking = false;
		Msg("[mp] persist: avatar %u parked with %u items", eid, u32(o->children.size()));
	}
	s_leaving.clear();
	if (busy()) { s_request = true; return; }
	s_request = false;
	s_last = now;
	if (!take_snapshot(sim, t.GetElapsed_sec() * 1000.f)) Msg("! [mp] persist: snapshot failed");
}
