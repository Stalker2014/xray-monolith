#pragma once
#include "mp_build.h"
// mp: per-system scoped timers for the headless heartbeat. No-op unless -headless.
// Accumulates microseconds per system; device.cpp drains the totals once per tick.
// Systems nest (sched and objects are inclusive of alife/lua), so do not add the columns up.
enum mp_sys { MP_ALIFE, MP_LUA, MP_PHYS, MP_SCHED, MP_OBJ, MP_RENDER, MP_REP, MP_SEND, MP_SYS_COUNT };
extern XRCORE_API bool g_mp_headless;
// mp: runtime role. Game type stays 'single' on both sides; this flag separates worker/mirror from stock single.
enum mp_role_e { MP_ROLE_NONE, MP_ROLE_WORKER, MP_ROLE_MIRROR };
extern XRCORE_API int g_mp_role;
// mp: mirror interpolation: replicas play back this far behind the newest snapshot (ms); past the newest they extrapolate
// at most g_mp_extrap_cap ms. Snapshots are stamped with their arrival time on the mirror (worker timestamps are irregular).
extern XRCORE_API u32 g_mp_interp_delay;
extern XRCORE_API u32 g_mp_extrap_cap;
// per-build constants: a client binary can never act as a worker, a server binary never as a mirror
#if MP_CLIENT_BUILD
#define MP_MIRROR() (true)
#define MP_WORKER() (false)
#elif MP_SERVER_BUILD
#define MP_MIRROR() (false)
#define MP_WORKER() (true)
#else
#define MP_MIRROR() (g_mp_role == MP_ROLE_MIRROR)
#define MP_WORKER() (g_mp_role == MP_ROLE_WORKER)
#endif
#define MP_NET_DELAY(stock) (MP_MIRROR() ? g_mp_interp_delay : (stock))
extern XRCORE_API volatile LONG64 g_mp_sys_us[MP_SYS_COUNT]; // thread-safe: A-Life/GC may run on the parallel thread
struct mp_scope
{
	int id;
	LARGE_INTEGER t0;
	explicit mp_scope(int i) : id(i)
	{
		if (g_mp_headless) QueryPerformanceCounter(&t0);
	}
	~mp_scope()
	{
		if (!g_mp_headless) return;
		LARGE_INTEGER t1, f;
		QueryPerformanceCounter(&t1);
		QueryPerformanceFrequency(&f);
		InterlockedAdd64(&g_mp_sys_us[id], (t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart);
	}
};
