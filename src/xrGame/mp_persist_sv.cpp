// mp (server only): persistence of the level worker, docs/research/phase4-design.md.
//
// One snapshot = the stock A-Life save (.scop: every entity, the players' avatars and items included, and the registries), the stock Lua state (.scoc) and
// the map transport key -> avatar entity. It is taken on the main thread between two ticks and committed as one SQLite transaction by the writer thread.
// A player who leaves is parked: their avatar goes offline by the stock path and stays in the A-Life registry until the same key comes back.
//
// Several workers, one per level, share the file (phase5-design.md D5-2, D5-3): each loads and writes the generations of its own level. A level without any is opened
// from the newest generation of another one: the same world, the ghost actor moved to where a level changer leads to on this level, the players left out.
#include "stdafx.h"
#include "mp_persist.h"
#include "xrServer.h"
#include "Level.h"
#include "Actor.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_graph_registry.h"
#include "alife_time_manager.h"
#include "game_graph.h"
#include "mp_player.h"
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
const int SCHEMA = 2, KEEP_LAST = 5, KEEP_HOURS = 6, MAX_ATTEMPTS = 3;

struct Player { u16 eid; u32 pid; };                 // pid 0: away
struct PlayerRow { std::string key; u16 eid; Fvector pos; float health; u32 money, items; };
struct ItemRow { u16 id, parent; std::string section; float cond; int count, place; };
struct Job
{
	s64 game_time = 0;
	CMemoryWriter world; // uncompressed stock save
	std::vector<u8> lua;
	std::vector<PlayerRow> players;
	std::vector<ItemRow> items;
	float ms = 0.f;
};

bool s_on = false, s_audit = false, s_resumed = false;
sqlite3* s_db = nullptr;
string_path s_path = "";
std::string s_level;                  // the level of this worker: -mp_level, or that of the loaded generation; empty: a new world decides
bool s_opened = false;                // loaded from a generation of another level
s64 s_clock = 0;                      // game time of the world as a whole (ms), read at the start
HANDLE s_creating = INVALID_HANDLE_VALUE; // held from an empty database to the first commit
std::map<std::string, Player> s_players; // by transport key. Main thread only, like everything here except the job slot
std::vector<u16> s_leaving;           // avatars to park at the next snapshot moment
bool s_request = false, s_confirmed = false, s_loaded = false;
u32 s_last = 0, s_up = 0, s_wait = 0, s_cost_ms = 0;

std::mutex s_m;
std::condition_variable s_cv;
u32 s_commits = 0;    // guarded by s_m
Job* s_job = nullptr; // one slot: set by the main thread, cleared by the writer when it is committed

[[noreturn]] void refuse(const char* f, ...)
{
	char b[1024];
	va_list a; va_start(a, f); vsnprintf(b, sizeof(b), f, a); va_end(a);
	Msg("! [mp] persist: REFUSED TO START: %s", b);
	Msg("! [mp] persist: the saved world was not touched. Restore a backup of the file, or start a new world on purpose: tools\\start-server.ps1 -NewWorld");
	xrLogger::CloseLog(); // writes what is left; FlushLog only asks the log thread to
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

// Fencing between workers: a file opened without sharing. Windows closes it, and by that deletes it, when the process dies in whatever way
HANDLE lock(const char* what)
{
	string_path fn;
	xr_sprintf(fn, "%s.%s.lock", s_path, what);
	for (int i = 0;; ++i) // a worker that was just killed may take a moment to go
	{
		HANDLE h = CreateFileA(fn, GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
		if (h != INVALID_HANDLE_VALUE || i == 10) return h;
		Sleep(500);
	}
}

void lock_level()
{
	if (lock(s_level.c_str()) == INVALID_HANDLE_VALUE) refuse("level %s of %s already has a running worker", s_level.c_str(), s_path); // the handle stays open as long as the process
}

// "-name value" or "-name "value""
bool param(const char* name, string_path& out)
{
	const char* a = strstr(Core.Params, name);
	if (!a) return false;
	a += xr_strlen(name);
	while (*a == ' ') ++a;
	const char* end = *a == '"' ? strchr(++a, '"') : strchr(a, ' ');
	strncpy_s(out, sizeof(out), a, end ? size_t(end - a) : _TRUNCATE);
	return true;
}

// The level a stock save was made on (CALifeSpawnRegistry::save); empty: not in there
std::string saved_level(const void* scop, u32 size)
{
	const u32 n = ((const u32*)scop)[2];
	std::vector<u8> d(n);
	rtc_decompress(d.data(), n, (const u8*)scop + 3 * sizeof(u32), size - 3 * sizeof(u32));
	IReader r(d.data(), int(n));
	std::string res;
	if (IReader* c = r.open_chunk(SPAWN_CHUNK_DATA))
	{
		if (IReader* h = c->open_chunk(0))
		{
			string_path name; xrGUID guid;
			h->r_stringZ(name, sizeof(name));
			h->r(&guid, sizeof(guid));
			if (h->elapsed() > 0) { h->r_u8(); h->r_stringZ(name, sizeof(name)); res = name; }
			h->close();
		}
		c->close();
	}
	return res;
}

bool create_tables()
{
	return exec("CREATE TABLE IF NOT EXISTS snapshot(gen INTEGER PRIMARY KEY, level TEXT COLLATE NOCASE, created INTEGER, attempts INTEGER, scop_crc INTEGER, scoc_crc INTEGER, scop BLOB, scoc BLOB)")
		&& exec("CREATE TABLE IF NOT EXISTS player(gen INTEGER, key TEXT, eid INTEGER, x REAL, y REAL, z REAL, health REAL, money INTEGER, items INTEGER, PRIMARY KEY(gen,key)) WITHOUT ROWID")
		&& exec("CREATE TABLE IF NOT EXISTS item(gen INTEGER, id INTEGER, parent INTEGER, section TEXT, cond REAL, count INTEGER, place INTEGER, PRIMARY KEY(gen,id)) WITHOUT ROWID")
		&& exec("CREATE TABLE IF NOT EXISTS clock(id INTEGER PRIMARY KEY CHECK(id=1), game_time INTEGER, wall_time INTEGER)") // ms of game time, s since 1970: the farthest any worker has been
		// written by the orchestrator and the handoff of players (phase5-design.md, slices 3 and 5), not yet by anybody
		&& exec("CREATE TABLE IF NOT EXISTS home(key TEXT PRIMARY KEY, level TEXT COLLATE NOCASE) WITHOUT ROWID")
		&& exec("CREATE TABLE IF NOT EXISTS handoff(id INTEGER PRIMARY KEY, kind TEXT, key TEXT, src TEXT, dst TEXT, destination TEXT, blob BLOB, crc INTEGER, done_gen INTEGER)")
		&& exec("CREATE TABLE IF NOT EXISTS worker(level TEXT COLLATE NOCASE PRIMARY KEY, port INTEGER, pid INTEGER, state TEXT, beat INTEGER) WITHOUT ROWID");
}

// Schema 1 (one worker, no level column) to 2, inside the open transaction; a copy of the file comes first
void migrate()
{
	std::map<s64, std::string> levels;
	std::string any;
	{
		Stmt s("SELECT gen,scop,scop_crc FROM snapshot ORDER BY gen");
		while (s.row())
		{
			const void* w = sqlite3_column_blob(s.s, 1);
			const int n = sqlite3_column_bytes(s.s, 1);
			std::string& l = levels[s.ci(0)];
			if (w && n >= 16 && crc32(w, u32(n)) == u32(s.ci(2))) l = saved_level(w, u32(n));
			if (!l.empty()) any = l;
		}
	}
	if (!levels.empty() && any.empty()) refuse("%s has %u generations of the older schema 1 and none of them is usable", s_path, u32(levels.size()));

	string_path copy;
	time_t now = time(nullptr); tm t; localtime_s(&t, &now);
	xr_sprintf(copy, "%s.%04d%02d%02d-%02d%02d%02d.schema1.old", s_path, t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
	sqlite3 *from = nullptr, *to = nullptr; // a second connection reads: the one that holds the write transaction may not
	bool ok = sqlite3_open(s_path, &from) == SQLITE_OK && sqlite3_open(copy, &to) == SQLITE_OK;
	if (ok)
	{
		sqlite3_backup* b = sqlite3_backup_init(to, "main", from, "main");
		ok = b && sqlite3_backup_step(b, -1) == SQLITE_DONE;
		ok = (!b || sqlite3_backup_finish(b) == SQLITE_OK) && ok;
	}
	sqlite3_close(from);
	ok = sqlite3_close(to) == SQLITE_OK && ok;
	if (!ok) refuse("cannot copy %s to %s before the change to schema %d", s_path, copy, SCHEMA);

	ok = exec("ALTER TABLE snapshot RENAME TO snapshot1") && create_tables();
	{
		Stmt i("INSERT INTO snapshot(gen,level,created,attempts,scop_crc,scoc_crc,scop,scoc) SELECT gen,?,created,attempts,scop_crc,scoc_crc,scop,scoc FROM snapshot1 WHERE gen=?");
		for (auto& kv : levels) { i.t(1, (kv.second.empty() ? any : kv.second).c_str()); i.i(2, kv.first); ok = ok && i.done(); } // a damaged one: schema 1 knew one level only
	}
	char sql[100];
	xr_sprintf(sql, "UPDATE meta SET value=%d WHERE name='schema'", SCHEMA);
	if (!ok || !exec("DROP TABLE snapshot1") || !exec(sql)) refuse("cannot change %s to schema %d", s_path, SCHEMA);
	Msg("[mp] persist: %s changed from schema 1 to %d: %u generations of level %s; the file as it was: %s", s_path, SCHEMA, u32(levels.size()), any.c_str(), copy);
}

bool commit(Job& j)
{
	const u64 t0 = GetTickCount64();
	std::vector<u8> scop(3 * sizeof(u32) + rtc_csize(j.world.size())); // the stock file: -1, version, size, packed data
	u32* h = (u32*)scop.data();
	h[0] = u32(-1); h[1] = ALIFE_VERSION; h[2] = j.world.size();
	scop.resize(3 * sizeof(u32) + rtc_compress(scop.data() + 3 * sizeof(u32), u32(scop.size()) - 3 * sizeof(u32), j.world.pointer(), j.world.size()));

	if (!exec("BEGIN IMMEDIATE")) return false;
	bool ok = true;
	s64 gen = 0; // one number for all levels
	{
		{ Stmt g("SELECT ifnull(max(gen),0)+1 FROM snapshot"); ok = g.row(); if (ok) gen = g.ci(0); }
		Stmt s("INSERT INTO snapshot(gen,created,scop,scop_crc,scoc,scoc_crc,attempts,level) VALUES(?,CAST(strftime('%s','now') AS INTEGER),?,?,?,?,0,?)");
		s.t(6, s_level.c_str());
		s.i(1, gen); s.b(2, scop.data(), scop.size()); s.i(3, crc32(scop.data(), u32(scop.size()))); s.b(4, j.lua.data(), j.lua.size()); s.i(5, crc32(j.lua.data(), u32(j.lua.size())));
		ok = ok && s.done();
		Stmt p("INSERT INTO player(gen,key,eid,x,y,z,health,money,items) VALUES(?,?,?,?,?,?,?,?,?)");
		for (const PlayerRow& r : j.players)
		{
			p.i(1, gen); p.t(2, r.key.c_str()); p.i(3, r.eid); p.f(4, r.pos.x); p.f(5, r.pos.y); p.f(6, r.pos.z); p.f(7, r.health); p.i(8, r.money); p.i(9, r.items);
			ok = ok && p.done();
		}
		Stmt t("INSERT INTO item(gen,id,parent,section,cond,count,place) VALUES(?,?,?,?,?,?,?)");
		for (const ItemRow& r : j.items)
		{
			t.i(1, gen); t.i(2, r.id); t.i(3, r.parent); t.t(4, r.section.c_str()); t.f(5, r.cond); t.i(6, r.count); t.i(7, r.place);
			ok = ok && t.done();
		}
		Stmt c("INSERT OR REPLACE INTO clock(id,game_time,wall_time) SELECT 1,?1,CAST(strftime('%s','now') AS INTEGER) WHERE ?1>ifnull((SELECT game_time FROM clock),0)");
		c.i(1, j.game_time);
		Stmt d("DELETE FROM snapshot WHERE level=?1 AND gen NOT IN (SELECT gen FROM snapshot WHERE level=?1 ORDER BY gen DESC LIMIT ?2) "
			"AND gen NOT IN (SELECT max(gen) FROM snapshot WHERE level=?1 GROUP BY created/3600 ORDER BY 1 DESC LIMIT ?3)");
		d.t(1, s_level.c_str()); d.i(2, KEEP_LAST); d.i(3, KEEP_HOURS);
		ok = ok && c.done() && d.done() && exec("DELETE FROM player WHERE gen NOT IN (SELECT gen FROM snapshot)") && exec("DELETE FROM item WHERE gen NOT IN (SELECT gen FROM snapshot)");
	}
	if (!ok || !exec("COMMIT")) { exec("ROLLBACK"); return false; }
	if (s_creating != INVALID_HANDLE_VALUE) { CloseHandle(s_creating); s_creating = INVALID_HANDLE_VALUE; } // now there is a world other levels can be opened from
	Msg("[mp] persist: committed generation %lld of %s: %u players, %u item rows, world %u -> %u KB, lua %u KB, main thread %.1f ms, writer %u ms", gen, s_level.c_str(), u32(j.players.size()), u32(j.items.size()),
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
		const bool ok = commit(*j);
		if (!ok) Msg("! [mp] persist: snapshot NOT saved, the previous one stays the last");
		FlushLog();
		delete j;
		std::lock_guard<std::mutex> l(s_m);
		s_commits += ok;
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

// Through the engine's file system: it finds only files it knows, and in a new sandbox these were not there when it listed them
bool write_file(const char* name, const void* p, size_t n)
{
	IWriter* w = FS.w_open(name);
	const bool ok = w->valid();
	if (ok) w->w(p, u32(n)); // stops the process if it cannot write
	FS.w_close(w);
	return ok;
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
	j->game_time = s64(sim->time_manager().game_time());
	j->ms = prepare_ms + t.GetElapsed_sec() * 1000.f;
	s_cost_ms = u32(j->ms);
	Msg("[mp] persist: snapshot taken in %.1f ms (prepare %.1f, lua %.1f)", j->ms, prepare_ms, lua_ms);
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
	string_path level = "";
	if (param("-mp_level ", level))
	{
		_strlwr_s(level);
		if (!level[0] || strspn(level, "abcdefghijklmnopqrstuvwxyz0123456789_") != xr_strlen(level)) refuse("-mp_level %s is not a level name", level);
		s_level = level;
	}
	if (!param("-mp_persist ", s_path)) return;
	s_audit = !!strstr(Core.Params, "-mp_persist_audit");
	if (!s_level.empty()) lock_level(); // before anything is read: the worker before this one may be in the middle of its last commit

	if (sqlite3_open(s_path, &s_db) != SQLITE_OK) refuse("cannot open %s: %s", s_path, sqlite3_errmsg(s_db));
	sqlite3_busy_timeout(s_db, 3000);
	// other workers write to it too; the change to WAL of a new file does not wait for them by itself
	bool ok = false;
	for (int i = 0; i < 5 && !ok; ++i)
	{
		if (i) Sleep(300);
		ok = exec("PRAGMA journal_mode=WAL") && exec("PRAGMA synchronous=FULL") && exec("BEGIN IMMEDIATE");
	}
	if (!ok) refuse("%s is damaged, not a world, or in use by a server of an older version", s_path);
	s64 schema = 0;
	if (!exec("CREATE TABLE IF NOT EXISTS meta(name TEXT PRIMARY KEY, value)")) refuse("cannot write %s", s_path);
	{ Stmt s("SELECT value FROM meta WHERE name='schema'"); if (s.row()) schema = s.ci(0); }
	char sql[200];
	xr_sprintf(sql, "INSERT INTO meta VALUES('schema',%d)", SCHEMA);
	if (schema == 1) migrate();
	else if (schema == 0 ? !exec(sql) : schema != SCHEMA) refuse("%s has another schema version (%lld, this server knows %d)", s_path, schema, SCHEMA);
	if (!create_tables() || !exec("COMMIT")) refuse("cannot write %s", s_path);
	sqlite3_busy_timeout(s_db, 15000); // the writer thread can wait

	auto count = [](const char* q) { Stmt s(q); s.t(1, s_level.c_str()); if (!s.row()) refuse("cannot read the generations of %s", s_path); return s.ci(0); };
	const char* const all = "SELECT count(*) FROM snapshot WHERE ?1=?1";
	if (!count(all))
	{
		// all levels must descend from one world: one worker makes it, the others wait for its first commit
		s_creating = lock("new");
		if (s_creating == INVALID_HANDLE_VALUE) refuse("another worker is just making the new world in %s; start this one when it has saved", s_path);
		if (count(all)) { CloseHandle(s_creating); s_creating = INVALID_HANDLE_VALUE; }
	}
	if (s_level.empty() && count("SELECT count(DISTINCT level) FROM snapshot WHERE ?1=?1") > 1) refuse("%s has several levels, say which one: -mp_level <name>", s_path);
	if (s_level.empty() && count(all))
	{
		{ Stmt s("SELECT max(level) FROM snapshot"); if (s.row() && sqlite3_column_text(s.s, 0)) s_level = (const char*)sqlite3_column_text(s.s, 0); }
		lock_level();
	}
	const bool own = !!count("SELECT count(*) FROM snapshot WHERE level=?1");

	s64 use = 0, rows = 0;
	std::string from;
	{
		// one that failed to come up MAX_ATTEMPTS times goes behind the others, not away: the cause may be the content or the exe.
		// A level that has generations of its own never falls back to those of another
		Stmt s("SELECT gen,scop,scop_crc,scoc,scoc_crc,level FROM snapshot WHERE (level=?1)=?2 ORDER BY attempts>=?3, gen DESC");
		s.t(1, s_level.c_str()); s.i(2, own); s.i(3, MAX_ATTEMPTS);
		while (!use && s.row())
		{
			++rows;
			const void *w = sqlite3_column_blob(s.s, 1), *l = sqlite3_column_blob(s.s, 3);
			const int wn = sqlite3_column_bytes(s.s, 1), ln = sqlite3_column_bytes(s.s, 3);
			if (!w || !l || wn < 16 || crc32(w, u32(wn)) != u32(s.ci(2)) || crc32(l, u32(ln)) != u32(s.ci(4))) { Msg("! [mp] persist: generation %lld is DAMAGED, trying the one before", s.ci(0)); continue; }
			string_path f1, f2;
			scratch(f1, ".scop"); scratch(f2, ".scoc");
			VerifyPath(f1);
			if (!write_file(f1, w, wn) || !write_file(f2, l, ln)) refuse("cannot write %s", f1);
			use = s.ci(0);
			from = (const char*)sqlite3_column_text(s.s, 5);
		}
	}
	if (rows && !use) refuse("%s has %lld generations for this level and none of them is usable", s_path, rows);
	if (use && own)
	{
		Stmt m("SELECT max(gen) FROM snapshot WHERE level=?");
		m.t(1, s_level.c_str());
		if (m.row() && use != m.ci(0)) Msg("! [mp] persist: the newest generation is %lld, going back to %lld (damaged, or failed to come up %d times)", m.ci(0), use, MAX_ATTEMPTS);
	}
	{ Stmt s("SELECT game_time FROM clock"); if (s.row()) s_clock = s.ci(0); }
	if (use)
	{
		if (own)
		{
			xr_sprintf(sql, "UPDATE snapshot SET attempts=attempts+1 WHERE gen=%lld", use);
			if (!exec(sql)) refuse("cannot write %s", s_path);
			Stmt s("SELECT key,eid FROM player WHERE gen=?");
			s.i(1, use);
			while (s.row()) s_players[(const char*)sqlite3_column_text(s.s, 0)] = {u16(s.ci(1)), 0};
			Msg("[mp] persist: resuming generation %lld of %s: %u known players, level %s", use, s_path, u32(s_players.size()), s_level.c_str());
		}
		else // not counted as an attempt: if this level does not come up, that says nothing about the other one's save
		{
			s_opened = true;
			Msg("[mp] persist: opening %s from generation %lld of %s, level %s", s_level.c_str(), use, s_path, from.c_str());
		}
		xr_strcpy(p.m_game_or_spawn, SAVE);
		xr_strcpy(p.m_new_or_load, "load");
		s_resumed = true;
	}
	else Msg("[mp] persist: %s is empty, a new world starts", s_path);
	FlushLog();
	s_on = true;
	std::thread(writer).detach(); // lives as long as the process: a kill at any moment leaves the last commit
}

// In every load, between reading the objects and registering them: the ghost actor decides which level this process runs (CALifeGraphRegistry::setup_current_level),
// and it cannot be changed after that. What CALifeUpdateManager::change_level does to the actor before its save
void mp_persist_place(CALifeObjectRegistry& objects)
{
	if (s_level.empty()) return;
	const CGameGraph& g = ai().game_graph();
	auto level_of = [&](GameGraph::_GRAPH_ID v) -> const char* { return g.valid_vertex_id(v) ? *g.header().level(g.vertex(v)->level_id()).name() : ""; };
	CSE_ALifeCreatureActor* a = smart_cast<CSE_ALifeCreatureActor*>(objects.object(0, true));
	if (!a) refuse("the save has no actor");
	const std::string from = level_of(a->m_tGraphID);
	if (!_stricmp(from.c_str(), s_level.c_str())) return;
	const CSE_ALifeLevelChanger* best = nullptr; // one on the level the world comes from, else any other; the lowest id, so it is always the same place
	bool best_near = false;
	for (auto& kv : objects.objects())
	{
		const CSE_ALifeLevelChanger* c = smart_cast<const CSE_ALifeLevelChanger*>(kv.second);
		if (!c || _stricmp(level_of(c->m_tNextGraphID), s_level.c_str()) || !_stricmp(level_of(c->m_tGraphID), s_level.c_str())) continue;
		const bool is_near = !_stricmp(level_of(c->m_tGraphID), from.c_str());
		if (!best || is_near && !best_near) { best = c; best_near = is_near; }
	}
	if (!best) refuse("no level changer leads to a level %s", s_level.c_str());
	a->m_tGraphID = best->m_tNextGraphID;
	a->m_tNodeID = best->m_dwNextNodeID;
	a->o_Position = best->m_tNextPosition;
	a->o_Angle = best->m_tAngles;
	a->o_torso.yaw = a->o_Angle.y;
	a->o_torso.pitch = a->o_Angle.x;
	a->o_torso.roll = 0.f;
	Msg("[mp] persist: ghost actor moved from %s to %s at %.1f,%.1f,%.1f (%s on %s)", from.c_str(), s_level.c_str(), VPUSH(a->o_Position), best->name_replace(), level_of(best->m_tGraphID));
}

// After that load: all players are away
void mp_persist_loaded(CALifeSimulator* sim)
{
	if (!s_on || !s_resumed || s_loaded) return;
	s_loaded = true;
	if (s_opened) // the players are where they were, with everything they have: nothing of theirs may exist here as well
	{
		xr_vector<CSE_ALifeDynamicObject*> gone;
		for (auto& kv : ai().alife().objects().objects()) if (!xr_strcmp(*kv.second->s_name, "mp_avatar")) gone.push_back(kv.second);
		for (CSE_ALifeDynamicObject* o : gone)
		{
			const u16 id = o->ID;
			const u32 items = u32(o->children.size());
			mp_player_release(id);
			Msg("[mp] persist: avatar %u and its %u items left out", id, items);
		}
	}
	s64 behind = s_clock - s64(sim->time_manager().game_time());
	if (behind > 0) // the other levels went on; time only goes forward
	{
		Msg("[mp] persist: game time moved forward by %.1f min, to that of the world", float(behind) / 60000.f);
		for (; behind > 0; behind -= 0x7fffffff) sim->time_manager().change_game_time(u32(_min(behind, s64(0x7fffffff))));
	}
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

// The two halves of a move by hand (tools\mp-transfer-test.ps1); the handoff (phase5-design.md D5-4) does the same inside the snapshot transactions
void mp_persist_export(const char* args)
{
	string256 key = "", how = ""; string_path file = "";
	if (!s_on || sscanf(args, "%255s %259s %255s", key, file, how) < 2) { Msg("! [mp] transfer: mp_export <key> <file> [remove], with a saved world"); return; }
	auto it = s_players.find(key);
	if (it == s_players.end()) { Msg("! [mp] transfer: export refused: no player %.8s here", key); return; }
	const u16 eid = it->second.eid;
	if (it->second.pid || Level().Objects.net_Find(eid) || std::find(s_leaving.begin(), s_leaving.end(), eid) != s_leaving.end()) { Msg("! [mp] transfer: export refused: player %.8s is still here", key); return; }
	xr_vector<u8> blob;
	FILE* f = nullptr;
	bool ok = mp_player_export(eid, blob) && !fopen_s(&f, file, "wb");
	if (ok) { ok = fwrite(blob.data(), 1, blob.size(), f) == blob.size(); ok = !fclose(f) && ok; }
	if (!ok) { Msg("! [mp] transfer: export of %.8s to %s failed", key, file); return; }
	if (!xr_strcmp(how, "remove"))
	{
		s_players.erase(it);
		mp_player_release(eid);
		s_request = true;
	}
	Msg("[mp] transfer: player %.8s written to %s%s", key, file, how[0] ? ", and removed here" : "");
}

void mp_persist_import(const char* args)
{
	string256 key = ""; string_path file = "";
	if (!s_on || sscanf(args, "%255s %259s", key, file) < 2) { Msg("! [mp] transfer: mp_import <key> <file>, with a saved world"); return; }
	if (s_players.count(key)) { Msg("! [mp] transfer: import refused: player %.8s has a character here", key); return; }
	xr_vector<u8> blob;
	FILE* f = nullptr;
	if (!fopen_s(&f, file, "rb"))
	{
		fseek(f, 0, SEEK_END); blob.resize(ftell(f)); rewind(f);
		if (fread(blob.data(), 1, blob.size(), f) != blob.size()) blob.clear();
		fclose(f);
	}
	const CSE_ALifeCreatureActor* at = ai().alife().graph().actor(); // where a level changer leads to (mp_persist_place), or the start of the world
	xr_string error;
	const u16 eid = mp_player_import(blob.data(), u32(blob.size()), at->m_tGraphID, at->m_tNodeID, at->o_Position, at->o_Angle, error);
	if (eid == 0xffff) { Msg("! [mp] transfer: import of %.8s refused: %s", key, error.c_str()); return; }
	s_players[key] = {eid, 0};
	s_request = true;
	Msg("[mp] transfer: player %.8s is here now, entity %u", key, eid);
}

bool mp_persist_saving() { return s_on && (s_request || busy()); }
u32 mp_persist_commits() { std::lock_guard<std::mutex> l(s_m); return s_commits; }

// Main thread, once a frame, right after the level has processed its events
void mp_persist_frame()
{
	if (!s_on || !ai().get_alife() || !g_actor || Device.dwPrecacheFrame) return;
	CALifeSimulator* sim = const_cast<CALifeSimulator*>(ai().get_alife());
	if (!xr_strcmp(*sim->level_name(), "fake_start")) return;
	const u32 now = Device.dwTimeGlobal;
	if (!s_up)
	{
		s_up = s_last = now;
		if (s_level.empty()) { s_level = *sim->level_name(); lock_level(); } // a new world, where its start location is
		else if (_stricmp(s_level.c_str(), *sim->level_name())) refuse("this worker is for level %s but runs %s", s_level.c_str(), *sim->level_name());
	}
	if (!s_confirmed && now - s_up > 5000 && !busy())
	{
		s_confirmed = true;
		if (!s_resumed || s_opened) s_request = true; // this level has no generation of its own yet
		{ Stmt u("UPDATE snapshot SET attempts=0 WHERE attempts>0 AND level=?"); u.t(1, s_level.c_str()); u.done(); } // it runs. The writer is idle: nobody else uses the connection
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
