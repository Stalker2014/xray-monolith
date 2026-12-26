#include "stdafx.h"
#include "../xrCore/mp_systime.h"
#include "../xrCDB/frustum.h"
#include "xr_ioconsole.h"
#include "xr_input.h"
#include "../xrCore/profiler.h"

#pragma warning(disable:4995)
// mmsystem.h
#define MMNOSOUND
#define MMNOMIDI
#define MMNOAUX
#define MMNOMIXER
#define MMNOJOY
#include <mmsystem.h>
// d3dx9.h
#include <d3dx9.h>
#pragma warning(default:4995)

#include "x_ray.h"
#include "discord\discord.h"
#include "render.h"
#include <chrono>

// must be defined before include of FS_impl.h
#define INCLUDE_FROM_ENGINE
#include "../xrCore/FS_impl.h"

#ifdef INGAME_EDITOR
# include "../include/editor/ide.hpp"
# include "engine_impl.hpp"
#endif // #ifdef INGAME_EDITOR

#include "xrSash.h"
#include "igame_persistent.h"
#include "shader_bus.h"

#pragma comment( lib, "d3dx9.lib" )

ENGINE_API CRenderDevice Device;
ENGINE_API CLoadScreenRenderer load_screen_renderer;


ENGINE_API BOOL g_bRendering = FALSE;
#if XRCORE_PROFILER == PROFILER_OPTICK
// Frames left in a profiler capture started by prof_capture
ENGINE_API int g_prof_capture_frames = 0;
#endif

BOOL g_bLoaded = FALSE;
ref_light precache_light = 0;

BOOL psLua_ParallelGC = TRUE;
BOOL g_mp_gc_idle = FALSE; // mp worker: run the Lua GC step in the tick's idle slack instead of the parallel thread (console mp_gc_idle)
int g_mp_gc_idle_steps = 3;
BOOL psLua_ParallelGC_debug = FALSE;
int psLua_ParallelGC_CallAmount = 25;

extern discord::Core* discord_core;
extern bool use_discord;

extern Fvector4 ps_ssfx_grass_interactive;

#ifdef ECO_RENDER
std::chrono::high_resolution_clock::time_point tlastf = std::chrono::high_resolution_clock::now(), tcurrentf = std::
	                                               chrono::high_resolution_clock::now();
std::chrono::duration<float> time_span;
ENGINE_API float refresh_rate = 0;
#endif // ECO_RENDER

BOOL CRenderDevice::Begin()
{
	PROF_EVENT(PROF_CAT(Rendering));

#ifndef DEDICATED_SERVER
	switch (m_pRender->GetDeviceState())
	{
	case IRenderDeviceRender::dsOK:
		break;

	case IRenderDeviceRender::dsLost:
		// If the device was lost, do not render until we get it back
		Sleep(33);
		return FALSE;
		break;

	case IRenderDeviceRender::dsNeedReset:
		// Check if the device is ready to be reset
		Reset();
		break;

	default:
		R_ASSERT(0);
	}

	m_pRender->Begin();

	FPU::m24r();
	g_bRendering = TRUE;
#endif
	return TRUE;
}

void CRenderDevice::Clear()
{
	m_pRender->Clear();
}


void CRenderDevice::End(void)
{
	PROF_EVENT(PROF_CAT(Rendering));

#ifndef DEDICATED_SERVER


#ifdef INGAME_EDITOR
    bool load_finished = false;
#endif // #ifdef INGAME_EDITOR
	if (dwPrecacheFrame)
	{
		::Sound->set_master_volume(0.f);
		dwPrecacheFrame--;

		if (!dwPrecacheFrame)
		{
#ifdef INGAME_EDITOR
            load_finished = true;
#endif // #ifdef INGAME_EDITOR

			m_pRender->updateGamma();

			if (precache_light)
			{
				precache_light->set_active(false);
				precache_light.destroy();
			}
			::Sound->set_master_volume(1.f);

			m_pRender->ResourcesDestroyNecessaryTextures();

			Msg("* [x-ray]: Handled Necessary Textures Destruction");
			Memory.mem_compact();
			Msg("* MEMORY USAGE: %lld K", Memory.mem_usage() / 1024);
			Msg("* End of synchronization A[%d] R[%d]", b_is_Active, b_is_Ready);

#ifdef FIND_CHUNK_BENCHMARK_ENABLE
            g_find_chunk_counter.flush();
#endif // FIND_CHUNK_BENCHMARK_ENABLE
		}
	}

	g_bRendering = FALSE;
	// end scene
	// Present goes here, so call OA Frame end.
	if (g_SASH.IsBenchmarkRunning())
		g_SASH.DisplayFrame(Device.fTimeGlobal);
	m_pRender->End();

# ifdef INGAME_EDITOR
    if (load_finished && m_editor)
        m_editor->on_load_finished();
# endif // #ifdef INGAME_EDITOR
#endif
}


volatile u32 mt_Thread_marker = 0x12345678;
// mp: where the headless tick goes outside the sys scopes: 0 FrameMove, 1 main thread waiting for the parallel thread, 2 seqParallel, 3 seqFrameMT, 4 Lua GC step on the parallel thread
static volatile LONG64 g_mp_ph_us[12]; // 5 = seqParallel inline on the main thread, 6 = seqFrameMT inline
static inline LONGLONG mp_qpc() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static LONGLONG g_mp_pre_t0 = 0, g_mp_post_t0 = 0;
static inline void mp_ph_add(int i, LONGLONG t0) { if (g_mp_headless) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); InterlockedAdd64(&g_mp_ph_us[i], (mp_qpc() - t0) * 1000000 / f.QuadPart); } }
// mp: run the parallel task list (on the parallel thread or, when it did not get its cycle, inline on the main thread), timing each task:
// a task over 6 ms is logged with its function RVA (resolve with the PDB) so an anonymous delegate can be named.
static void mp_run_parallel(xr_vector<fastdelegate::FastDelegate0<>>& v, int bucket)
{
	const LONGLONG q0 = mp_qpc();
	for (u32 pit = 0; pit < v.size(); pit++)
	{
		const LONGLONG t0 = mp_qpc();
		v[pit]();
		if (g_mp_headless)
		{
			LARGE_INTEGER f; QueryPerformanceFrequency(&f);
			const double ms = double(mp_qpc() - t0) * 1000.0 / f.QuadPart;
			if (ms > 6.0)
			{
				const char* raw = reinterpret_cast<const char*>(&v[pit]);
				const u64 fn = *reinterpret_cast<const u64*>(raw + 8), base = (u64)GetModuleHandleA(nullptr);
				Msg("[mp] slow parallel task #%u/%u %.1f ms (fn rva 0x%llx, %s thread)", pit, (u32)v.size(), ms, (unsigned long long)(fn - base), bucket == 2 ? "parallel" : "main");
			}
		}
	}
	v.clear_not_free();
	mp_ph_add(bucket, q0);
}

void mt_Thread(void* ptr)
{
	auto& device = *static_cast<CRenderDevice*>(ptr);
	while (true)
	{
		PROF_EVENT();

		START_PROFILE("Wait for device", PROF_CAT(Wait));
		// waiting for Device permission to execute
		device.mt_csEnter.Enter();

		if (device.mt_bMustExit)
		{
			PROF_EVENT("Must exit");

			device.mt_bMustExit = FALSE; // Important!!!
			device.mt_csEnter.Leave(); // Important!!!
			return;
		}
		// we has granted permission to execute
		mt_Thread_marker = device.dwFrame;
		STOP_PROFILE;

		START_PROFILE("Process seqParallel", PROF_CAT(GameLogic));
		mp_run_parallel(device.seqParallel, 2);
		STOP_PROFILE;

		START_PROFILE("Process seqFrameMT", PROF_CAT(GameLogic));
		{ const LONGLONG q0 = mp_qpc(); device.seqFrameMT.Process(rp_Frame); mp_ph_add(3, q0); }
		STOP_PROFILE;

		// demonized: While Renderer prepares frame and GPU renders it, use time opportunity to repeatedly call Lua GC with small step value
		// Reduces stutters since less work will be done in main GC step or no work at all
		{
			PROF_EVENT("seqLuaGC", PROF_CAT(Script));
			if (psLua_ParallelGC && Device.LuaGC && !g_mp_gc_idle)
			{
				const LONGLONG q0 = mp_qpc();
				// Do at least once
				do
				{
					PROF_EVENT("LuaGC step", PROF_CAT(Script));
					Device.LuaGCCount++;
					if (Device.LuaGC() == 1) // 1 informs that GC cycle is complete
					{
						Device.LuaGCDone = true;
						break;
					}

				} while (Device.isRendering && Device.LuaGCCount < psLua_ParallelGC_CallAmount);
				mp_ph_add(4, q0);
			}
		}

		START_PROFILE("Synchronization", PROF_CAT(Wait));
		// now we give control to device - signals that we are ended our work
		device.mt_csEnter.Leave();
		// waits for device signal to continue - to start again
		device.mt_csLeave.Enter();
		// returns sync signal to device
		device.mt_csLeave.Leave();
		STOP_PROFILE;
	}
}

#include "igame_level.h"

void CRenderDevice::PreCache(u32 amount, bool b_draw_loadscreen, bool b_wait_user_input)
{
#ifdef DEDICATED_SERVER
    amount = 0;
#else
	if (m_pRender->GetForceGPU_REF())
		amount = 0;
#endif

	// mp: headless workers never wait on the loading screen or precache frames
	if (strstr(Core.Params, "-headless"))
	{
		amount = 0;
		b_draw_loadscreen = false;
		b_wait_user_input = false;
	}

	dwPrecacheFrame = dwPrecacheTotal = amount;
	if (amount && !precache_light && g_pGameLevel && g_loading_events.empty())
	{
		precache_light = ::Render->light_create();
		precache_light->set_shadow(false);
		precache_light->set_position(vCameraPosition);
		precache_light->set_color(255, 255, 255);
		precache_light->set_range(5.0f);
		precache_light->set_active(true);
	}

	if (amount && b_draw_loadscreen && !load_screen_renderer.b_registered)
	{
		load_screen_renderer.start(b_wait_user_input);
	}
}

int g_svDedicateServerUpdateReate = 100;

ENGINE_API xr_list<LOADING_EVENT> g_loading_events;

extern bool IsMainMenuActive(); //ECO_RENDER add

static HMONITOR g_StartupMonitor = NULL;

#include "MonitorList.h"

static void InitMonitor()
{
	if (g_StartupMonitor)
		return;

	HMONITOR chosen = ResolveSelectedMonitor();
	if (chosen)
	{
		MONITORINFO mi;
		mi.cbSize = sizeof(mi);
		if (GetMonitorInfoA(chosen, &mi))
		{
			g_StartupMonitor = chosen;
			return;
		}
		Msg("! vid_monitor: resolved handle is invalid, using Auto");
	}

	POINT cursorPos;
	GetCursorPos(&cursorPos);
	g_StartupMonitor = MonitorFromPoint(cursorPos, MONITOR_DEFAULTTOPRIMARY);
}

ENGINE_API void ResetStartupMonitor()
{
	g_StartupMonitor = NULL;
}

ENGINE_API void SetStartupMonitor(HMONITOR h)
{
	g_StartupMonitor = h;
}

ENGINE_API HMONITOR GetStartupMonitor()
{
	InitMonitor();
	return g_StartupMonitor;
}

void GetMonitorResolution(u32& horizontal, u32& vertical)
{
	InitMonitor();

	MONITORINFO mi;
	mi.cbSize = sizeof(mi);
	if (GetMonitorInfoA(g_StartupMonitor, &mi))
	{
		horizontal = mi.rcMonitor.right - mi.rcMonitor.left;
		vertical = mi.rcMonitor.bottom - mi.rcMonitor.top;
	}
	else
	{
		RECT desktop;
		const HWND hDesktop = GetDesktopWindow();
		GetWindowRect(hDesktop, &desktop);
		horizontal = desktop.right - desktop.left;
		vertical = desktop.bottom - desktop.top;
	}
}

void GetMonitorPosition(int& x, int& y)
{
	InitMonitor();

	MONITORINFO mi;
	mi.cbSize = sizeof(mi);
	if (GetMonitorInfoA(g_StartupMonitor, &mi))
	{
		x = mi.rcMonitor.left;
		y = mi.rcMonitor.top;
	}
	else
	{
		x = 0;
		y = 0;
	}
}

float GetMonitorRefresh()
{
	DEVMODE lpDevMode;
	memset(&lpDevMode, 0, sizeof(DEVMODE));
	lpDevMode.dmSize = sizeof(DEVMODE);
	lpDevMode.dmDriverExtra = 0;

	if (EnumDisplaySettings(NULL, ENUM_CURRENT_SETTINGS, &lpDevMode) == 0)
	{
		return 1.f / 60.f;
	}
	else
		return 1.f / lpDevMode.dmDisplayFrequency;
}

extern int ps_framelimiter;
extern u32 g_screenmode;

CTimer FreezeTimer;
void mt_FreezeThread(void *ptr) {
	float freezetime = 0.f;
	float repeatcheck = 500.f;

	while (true)
	{
		PROF_EVENT(PROF_CAT(Debug));

		if (g_loading_events.size())
			freezetime = 25000.0f;
		else
			freezetime = 5000.0f;

		repeatcheck = 500.f;

		START_PROFILE("Check timer", PROF_CAT(Debug));
		if (FreezeTimer.GetElapsed_sec()*1000.f > freezetime)
		{
			FlushLog();
			repeatcheck = 5000.f;
		}
		STOP_PROFILE;

		Sleep(repeatcheck);
	}
}

#include <algorithm>
#include <thread>
#include "../xrCore/mp_systime.h"

// mp: ops/test hook, run console commands from mp_cmd.txt (cwd) then delete it. Headless workers and mirror clients.
// mp: "mp_burst N dt" (mp_cmd.txt): N screenshots dt seconds apart (contact sheet evidence)
static int s_burst_left = 0;
static float s_burst_dt = 0.25f;
static double s_burst_next = 0;
static void mp_burst_tick()
{
	if (s_burst_left <= 0) return;
	const double t = double(Device.dwTimeGlobal) / 1000.0;
	if (t < s_burst_next) return;
	s_burst_next = t + s_burst_dt;
	--s_burst_left;
	Device.Screenshot();
}
static void mp_run_cmd_file()
{
	FILE* f = fopen("mp_cmd.txt", "r");
	if (!f) return;
	char line[512];
	xr_vector<xr_string> cmds;
	while (fgets(line, sizeof(line), f))
	{
		xr_string c = line;
		while (!c.empty() && (c.back() == '\n' || c.back() == '\r')) c.pop_back();
		if (!c.empty()) cmds.push_back(c);
	}
	fclose(f);
	remove("mp_cmd.txt");
	for (auto& c : cmds)
	{
		Msg("[mp] exec: %s", c.c_str());
		if (c.compare(0, 9, "mp_burst ") == 0) { int n = 0; float dt = 0.25f; if (sscanf(c.c_str() + 9, "%d %f", &n, &dt) >= 1) { s_burst_left = n; s_burst_dt = dt; s_burst_next = 0; } }
		else if (c == "shot") Device.Screenshot(); // mp: client-side verification screenshot
		else
			Console->Execute(c.c_str());
	}
}

void CRenderDevice::on_idle()
{
	FreezeTimer.Start();

	// mp: keep the render window hidden in headless mode (the renderer may show it on mode changes)
	static const bool s_headless = strstr(Core.Params, "-headless") != nullptr;
	if (s_headless && IsWindowVisible(m_hWnd))
		ShowWindow(m_hWnd, SW_HIDE);

	if (MP_MIRROR()) mp_burst_tick();
	if (MP_MIRROR() && g_pGameLevel && dwFrame % 30 == 0) mp_run_cmd_file();

	// mp: headless fixed-rate tick limiter (-tick <hz>, default 30) + work-time metrics + heartbeat.
	// "work" = time spent in the frame excluding our own pacing sleep. ponytail: sleep-based pacing,
	// no catch-up cap yet; add when game time must track wall time under load.
	if (s_headless)
	{
		static const u32 s_hz = []() {
			const char* t = strstr(Core.Params, "-tick ");
			const int v = t ? atoi(t + 6) : 30;
			return u32(v > 0 ? v : 30);
		}();
		static LARGE_INTEGER s_freq = []() { timeBeginPeriod(1); LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }(); // 1 ms Sleep granularity
		static LARGE_INTEGER s_frame_start = {}, s_hb = {};
		static xr_vector<float> s_work_ms;
		static float s_ph_ms[12] = {};
		static int s_gc_steps = 0; static double s_step_peak = 1.0; // mp_gc_idle bookkeeping (see the pacing loop)

		// mp (opt-in, -mp_stall_dump): watchdog writes a minidump of this process when the main frame counter does not advance for 300 ms
		static volatile u32 s_wd_frame = 0;
		s_wd_frame = dwFrame;
		static const bool s_wd = []() {
			if (!strstr(Core.Params, "-mp_stall_dump")) return false;
			std::thread([]() {
				typedef BOOL(WINAPI * MDW)(HANDLE, DWORD, HANDLE, int, void*, void*, void*);
				MDW fn = (MDW)GetProcAddress(LoadLibraryA("dbghelp.dll"), "MiniDumpWriteDump");
				u32 last = 0, n = 0, steady = 0; ULONGLONG t0 = GetTickCount64();
				for (;;)
				{
					Sleep(15);
					const u32 f = s_wd_frame;
					if (f != last) { last = f; steady++; t0 = GetTickCount64(); continue; }
					if (GetTickCount64() - t0 > 300 && n < 4 && fn && g_pGameLevel && steady > 600)
					{
						char nm[64]; xr_sprintf(nm, "mp_stall_%u.mdmp", n++);
						HANDLE h = CreateFileA(nm, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
						fn(GetCurrentProcess(), GetCurrentProcessId(), h, 0x1 /*WithDataSegs*/ | 0x1000 /*ThreadInfo*/, 0, 0, 0);
						CloseHandle(h);
						while (s_wd_frame == f) Sleep(15);
					}
				}
			}).detach();
			return true;
		}();
		(void)s_wd;
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		if (g_mp_post_t0) mp_ph_add(11, g_mp_post_t0);
		static xr_vector<float> s_sys_ms[MP_SYS_COUNT];
		static const char* const s_sys_name[MP_SYS_COUNT] = {"alife", "lua", "phys", "sched", "objects", "render", "rep", "send"};
		if (s_frame_start.QuadPart)
		{
			s_work_ms.push_back(float(now.QuadPart - s_frame_start.QuadPart) * 1000.0f / s_freq.QuadPart);
			for (int i = 0; i < MP_SYS_COUNT; i++)
				s_sys_ms[i].push_back(float(InterlockedExchange64(&g_mp_sys_us[i], 0)) / 1000.0f);
			for (int i = 0; i < 12; i++) s_ph_ms[i] = float(InterlockedExchange64(&g_mp_ph_us[i], 0)) / 1000.0f;
			{ // mp: opt-in per-tick CSV (-mp_tickcsv): frame,work_ms,<systems ms>; analysed offline for any time window
				static FILE* s_csv = strstr(Core.Params, "-mp_tickcsv") ? fopen("mp_ticks.csv", "w") : nullptr;
				if (s_csv)
				{
					fprintf(s_csv, "%u,%.3f", dwFrame, s_work_ms.back());
					for (int i = 0; i < MP_SYS_COUNT; i++) fprintf(s_csv, ",%.3f", s_sys_ms[i].back());
					for (int i = 0; i < 12; i++) fprintf(s_csv, ",%.3f", s_ph_ms[i]);
					fputc(10, s_csv);
					if (dwFrame % 150 == 0) fflush(s_csv);
				}
			}
			if (s_work_ms.back() > 33.f) // mp: which system made this tick slow (the heartbeat only has percentiles)
			{
				char b[420]; int l = 0;
				for (int i = 0; i < MP_SYS_COUNT; i++) l += _snprintf_s(b + l, sizeof(b) - l, _TRUNCATE, " %s=%.1f", s_sys_name[i], s_sys_ms[i].back());
				{ static const char* const pn[12] = {"fm", "susp", "par", "fmt", "gcmt", "parI", "fmtI", "resu", "tail", "pre", "mid", "post"}; for (int i = 0; i < 12; i++) l += _snprintf_s(b + l, sizeof(b) - l, _TRUNCATE, " %s=%.1f", pn[i], s_ph_ms[i]); }
				Msg("[mp] SLOW tick f=%u work=%.1f ms:%s", dwFrame, s_work_ms.back(), b);
			}
		}

		// pace: sleep out the remainder of the tick period, spin the last ~1 ms
		const double period_ms = 1000.0 / s_hz;
		if (s_frame_start.QuadPart)
		{
			for (;;)
			{
				QueryPerformanceCounter(&now);
				const double elapsed = double(now.QuadPart - s_frame_start.QuadPart) * 1000.0 / s_freq.QuadPart;
				if (elapsed >= period_ms) break;
				// mp: Lua GC in the tick's idle slack (cvar mp_gc_idle): the step is deferred out of the tick work; only started when the
				// remaining slack covers the slowest step seen so far (decaying), so an indivisible GC phase does not stretch the tick period
				if (g_mp_gc_idle && Device.LuaGC && g_pGameLevel)
				{
					const double rem = period_ms - elapsed;
					if (s_gc_steps < g_mp_gc_idle_steps && rem > s_step_peak * 1.25 + 0.5)
					{
						LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
						Device.LuaGC();
						QueryPerformanceCounter(&b);
						++s_gc_steps;
						const double ms = double(b.QuadPart - a.QuadPart) * 1000.0 / s_freq.QuadPart;
						s_step_peak = ms > s_step_peak ? ms : s_step_peak * 0.999;
						continue;
					}
				}
				if (period_ms - elapsed > 2.0) Sleep(1);
			}
		}
		s_frame_start = now;
		s_gc_steps = 0;
		g_mp_pre_t0 = mp_qpc();

		mp_burst_tick();
		// mp: ops/test hook, once a second run console commands from mp_cmd.txt (cwd), then delete it
		if (g_pGameLevel && dwFrame % s_hz == 0)
		{
			mp_run_cmd_file();
		}

		if (!s_hb.QuadPart) s_hb = now;
		if (double(now.QuadPart - s_hb.QuadPart) / s_freq.QuadPart >= 5.0)
		{
			std::sort(s_work_ms.begin(), s_work_ms.end());
			const size_t n = s_work_ms.size();
			auto pct = [&](double p) { return n ? s_work_ms[std::min(n - 1, size_t(p * n))] : 0.0f; };
			Msg("[mp] heartbeat level=%s frame=%u ticks=%zu hz=%u work_ms p50=%.2f p99=%.2f max=%.2f",
			    g_pGameLevel ? g_pGameLevel->name().c_str() : "<none>", dwFrame, n, s_hz, pct(0.5), pct(0.99),
			    n ? s_work_ms.back() : 0.0f);
			char sys[512];
			int len = 0;
			for (int i = 0; i < MP_SYS_COUNT; i++)
			{
				auto& v = s_sys_ms[i];
				std::sort(v.begin(), v.end());
				const size_t m = v.size();
				len += _snprintf_s(sys + len, sizeof(sys) - len, _TRUNCATE, " %s=%.2f/%.2f/%.2f", s_sys_name[i],
				                   m ? v[m / 2] : 0.0f, m ? v[std::min(m - 1, size_t(0.99 * m))] : 0.0f, m ? v.back() : 0.0f);
				v.clear();
			}
			Msg("[mp] systems p50/p99/max ms (sched and objects include alife/lua; lua = script processor + GC only):%s", sys);
			// mp: FlushLog() only for the first heartbeats in a level (tools wait for them): flushing the multi-MB worker log stalled the next tick 30-40 ms every 5 s
			{ static u32 s_hb_flush = 0; if (g_pGameLevel && s_hb_flush++ < 3) FlushLog(); }
			s_work_ms.clear();
			s_hb = now;
		}
	}

	if (!b_is_Ready)
	{
		Sleep(100);
		return;
	}

	PROF_FRAME("X-RAY Primary thread");
	PROF_EVENT();

#if XRCORE_PROFILER == PROFILER_OPTICK
	if (g_prof_capture_frames > 0 && --g_prof_capture_frames == 0)
	{
		PROF_STOP_CAPTURE();
		string_path fn;
		FS.update_path(fn, "$logs$", "optick.opt");
		FILETIME before;
		GetSystemTimeAsFileTime(&before);
		PROF_SAVE_CAPTURE(fn);
		// Optick reports success even when it cannot open the file, so the file itself is checked
		WIN32_FILE_ATTRIBUTE_DATA fa;
		if (GetFileAttributesExA(fn, GetFileExInfoStandard, &fa) && CompareFileTime(&fa.ftLastWriteTime, &before) >= 0 && (fa.nFileSizeLow || fa.nFileSizeHigh))
			Msg("~ profiler capture saved to %s", fn);
		else
			Msg("! profiler capture could not be saved to %s", fn);
	}
#endif

#ifdef DEDICATED_SERVER
    u32 FrameStartTime = TimerGlobal.GetElapsed_ms();
#endif

	START_PROFILE("Set stat gathering", PROF_CAT(Debug));
	if (psDeviceFlags.test(rsStatistic))
		g_bEnableStatGather = TRUE;
	else g_bEnableStatGather = FALSE;
	STOP_PROFILE;

	if (g_loading_events.size())
	{
		// Loads lower the perf hub's gate, so the hub skips the frames they span
		frame_record_on = false;
		PROF_EVENT("Pop loading event", PROF_CAT(Scene));
		if (g_loading_events.front()())
			g_loading_events.pop_front();
		pApp->LoadDraw();
		return;
	}

	if (!Device.dwPrecacheFrame && !g_SASH.IsBenchmarkRunning() && g_bLoaded)
	{
		PROF_EVENT("Start xrSASH Benchmark", PROF_CAT(Debug));
		g_SASH.StartBenchmark();
	}

	// The perf hub raises the gate in seqFrame, so it holds from FrameMove to the next
	if (frame_record_on)
		frame_record.start = CPU::QPC();
	{ const LONGLONG q0 = mp_qpc(); if (g_mp_pre_t0) mp_ph_add(9, g_mp_pre_t0); FrameMove(); mp_ph_add(0, q0); }
	const LONGLONG mp_mid0 = mp_qpc();
	const bool record = frame_record_on;
	// The hub reads the last loop's spins in FrameMove, so this loop counts from here
	if (record)
		frame_record.wait = 0;

	// Precache
	if (dwPrecacheFrame)
	{
		// Precache frames are part of the load for the perf hub too
		frame_record_on = false;
		PROF_EVENT("Precache frame", PROF_CAT(Rendering));
		float factor = float(dwPrecacheFrame) / float(dwPrecacheTotal);
		float angle = PI_MUL_2 * factor;
		vCameraDirection.set(_sin(angle), 0, _cos(angle));
		vCameraDirection.normalize();
		vCameraTop.set(0, 1, 0);
		vCameraRight.crossproduct(vCameraTop, vCameraDirection);

		mView.build_camera_dir(vCameraPosition, vCameraDirection, vCameraTop);
	}

	// Matrices
	START_PROFILE("Matrices", PROF_CAT(Camera));
	mFullTransform.mul(mProject, mView);
	mFullTransformHud.mul(mProjectHud, mView);
	mFullTransformCamAttached.mul(mProjectCamAttached, mView);
	mFullTransform3DIcons.mul(mProject3DIcons, mView);
	m_pRender->SetCacheXform(mView, mProject);

	// Previous frame data -- 
	mView_prev = mView_saved;
	mProject_prev = mProject_saved;
	//mFullTransform_prev = mFullTransform_saved; // Unused?

	m_pRender->SetCacheXform_prev(mView_prev, mProject_prev);

	// Save previous frame grass benders data
	IGame_Persistent::grass_data& GData = g_pGamePersistent->grass_shader_data;

	GData.prev_pos[0].set(Device.vCameraPosition.x, Device.vCameraPosition.y, Device.vCameraPosition.z, -1);
	GData.prev_dir[0].set(0.0f, -99.0f, 0.0f, 1.0f);

	for (int pBend = 1; pBend < _min(16, ps_ssfx_grass_interactive.y + 1); pBend++)
	{
		GData.prev_pos[pBend].set(GData.pos[pBend].x, GData.pos[pBend].y, GData.pos[pBend].z, GData.radius_curr[pBend]);
		GData.prev_dir[pBend].set(GData.dir[pBend].x, GData.dir[pBend].y, GData.dir[pBend].z, GData.str[pBend]);
	}

	// Save wind animation position
	wind_anim_prev = wind_anim_saved;
	wind_anim_saved = g_pGamePersistent->Environment().wind_anim;

	//RCache.set_xform_view ( mView );
	//RCache.set_xform_project ( mProject );
	D3DXMatrixInverse((D3DXMATRIX*)&mInvFullTransform, 0, (D3DXMATRIX*)&mFullTransform);

	vCameraPosition_saved = vCameraPosition;
	mFullTransform_saved = mFullTransform;
	mView_saved = mView;
	mProject_saved = mProject;
	STOP_PROFILE;

	Device.isRendering = true;
	Device.LuaGCCount = 0;
	Device.LuaGCDone = false;

	// *** Resume threads
	// Capture end point - thread must run only ONE cycle
	// Release start point - allow thread to run
	START_PROFILE("Resume threads", PROF_CAT(Wait));
	{ const LONGLONG q0 = mp_qpc(); mt_csLeave.Enter(); mt_csEnter.Leave(); mp_ph_add(7, q0); }
	STOP_PROFILE;
	const LONGLONG mp_tail0 = mp_qpc();

	if (record)
		frame_record.cap[0] = CPU::QPC();
#ifdef ECO_RENDER // ECO_RENDER START
	if (Device.Paused() || IsMainMenuActive() || ps_framelimiter)
	{
		PROF_EVENT("Eco Render", PROF_CAT(Wait));

		if (refresh_rate == 0)
			refresh_rate = GetMonitorRefresh();

		float rr;

		if (ps_framelimiter)
			rr = 1.f / ps_framelimiter;
		else
			rr = refresh_rate;

		time_span = std::chrono::duration_cast<std::chrono::duration<float>>(tcurrentf - tlastf);
		while (time_span.count() < rr)
		{
			tcurrentf = std::chrono::high_resolution_clock::now();
			time_span = std::chrono::duration_cast<std::chrono::duration<float>>(tcurrentf - tlastf);
		}
		tlastf = std::chrono::high_resolution_clock::now();
	}
#endif // ECO_RENDER END
	if (record)
		frame_record.cap[1] = CPU::QPC();

#ifndef DEDICATED_SERVER
	Statistic->RenderTOTAL_Real.FrameStart();
	Statistic->RenderTOTAL_Real.Begin();

	// mp: experiment, -mp_norender skips the whole render pass (Begin/seqRender/End) on headless workers
	static const bool s_mp_norender = strstr(Core.Params, "-headless") && strstr(Core.Params, "-mp_norender");
	if (b_is_Active && !s_mp_norender && Begin())
	{
		START_PROFILE("Process seqRender", PROF_CAT(Rendering));
		{ mp_scope _mp(MP_RENDER); seqRender.Process(rp_Render); }
		STOP_PROFILE;

		if (psDeviceFlags.test(rsCameraPos) || psDeviceFlags.test(rsStatistic) || Statistic->errors.size())
		{
			PROF_EVENT("Draw statistics", PROF_CAT(Debug));
			RENDER_SCOPE(stats);
			Statistic->Show();
		}

		End();
	}
	Statistic->RenderTOTAL_Real.End();
	Statistic->RenderTOTAL_Real.FrameEnd();
	Statistic->RenderTOTAL.accum = Statistic->RenderTOTAL_Real.accum;
#endif // #ifndef DEDICATED_SERVER
	Device.isRendering = false;

	// *** Suspend threads
	// Capture startup point
	// Release end point - allow thread to wait for startup point
	if (record)
		frame_record.join[0] = CPU::QPC();
	mp_ph_add(10, mp_mid0);
	START_PROFILE("Suspend threads", PROF_CAT(Wait));
	{ const LONGLONG q0 = mp_qpc(); mt_csEnter.Enter(); mp_ph_add(1, q0); }
	mt_csLeave.Leave();
	STOP_PROFILE;

	// Ensure, that second thread gets chance to execute anyway
	if (dwFrame != mt_Thread_marker)
	{
		PROF_EVENT("Execute second thread", PROF_CAT(GameLogic));
		mp_run_parallel(Device.seqParallel, 5);
		{ const LONGLONG q0 = mp_qpc(); seqFrameMT.Process(rp_Frame); mp_ph_add(6, q0); }
	}
	if (record)
	{
		frame_record.join[1] = CPU::QPC();
		frame_record.frame = dwFrame;
	}

	if (psLua_ParallelGC_debug && psLua_ParallelGC && Device.LuaGCDebug)
	{
		Device.LuaGCDebug();
	}

#ifdef DEDICATED_SERVER
    u32 FrameEndTime = TimerGlobal.GetElapsed_ms();
    u32 FrameTime = (FrameEndTime - FrameStartTime);
    u32 DSUpdateDelta = 1000 / g_svDedicateServerUpdateReate;
    if (FrameTime < DSUpdateDelta)
        Sleep(DSUpdateDelta - FrameTime);
#endif
	if (!b_is_Active)
		Sleep(1);
	mp_ph_add(8, mp_tail0);
	g_mp_post_t0 = mp_qpc();
}

#ifdef INGAME_EDITOR
void CRenderDevice::message_loop_editor()
{
    m_editor->run();
    m_editor_finalize(m_editor);
    xr_delete(m_engine);
}
#endif // #ifdef INGAME_EDITOR

void CRenderDevice::Screenshot()
{
	PROF_EVENT(PROF_CAT(IO));
	Render->Screenshot();
}

void CRenderDevice::message_loop()
{
#ifdef INGAME_EDITOR
    if (editor())
    {
        message_loop_editor();
        return;
    }
#endif
	MSG msg;
	PeekMessage(&msg, NULL, 0U, 0U, PM_NOREMOVE);
	while (msg.message != WM_QUIT)
	{
		if (PeekMessage(&msg, NULL, 0U, 0U, PM_REMOVE))
		{
			TranslateMessage(&msg);
			DispatchMessage(&msg);
			continue;
		}
		on_idle();
	}
}

void mt_DiscordThread(void*)
{
	while (true)
	{
		if (!pApp)
		{
			Msg("[Discord] pApp destroyed, killing thread");
			return;
		}

		//Discord
		if (use_discord && psDeviceFlags2.test(rsDiscord))
		{
			START_PROFILE("Discord", PROF_CAT(Network));
			discord_core->RunCallbacks();
			updateDiscordPresence();
			STOP_PROFILE;
			Sleep(int(discord_update_rate * 1000));
		}
		else
		{
			Sleep(1000); // Sleep for 1 second if Discord is not used or disabled
		}
	}
}

void CRenderDevice::Run()
{
	// DUMP_PHASE;
	g_bLoaded = FALSE;
	Log("Starting engine...");
	thread_name("X-RAY Primary thread");
	// Startup timers and calculate timer delta
	dwTimeGlobal = 0;
	Timer_MM_Delta = 0;
	{
		u32 time_mm = timeGetTime();
		while (timeGetTime() == time_mm); // wait for next tick
		u32 time_system = timeGetTime();
		u32 time_local = TimerAsync();
		Timer_MM_Delta = time_system - time_local;
	}
	// Start all threads
	// InitializeCriticalSection (&mt_csEnter);
	// InitializeCriticalSection (&mt_csLeave);
	mt_csEnter.Enter();
	mt_bMustExit = FALSE;
	thread_spawn(mt_FreezeThread, "Freeze detecting thread", 0, 0);
	thread_spawn(mt_Thread, "X-RAY Secondary thread", 0, this);
	if (!strstr(Core.Params, "-headless")) // mp: no Discord presence on servers
		thread_spawn(mt_DiscordThread, "X-RAY Discord thread", 0, 0);
	// Message cycle
	seqAppStart.Process(rp_AppStart);
	m_pRender->ClearTarget();
	SetForegroundWindow(m_hWnd);
	message_loop();
	seqAppEnd.Process(rp_AppEnd);
	// Stop Balance-Thread
	mt_bMustExit = TRUE;
	mt_csEnter.Leave();
	while (mt_bMustExit) Sleep(0);
	// DeleteCriticalSection (&mt_csEnter);
	// DeleteCriticalSection (&mt_csLeave);
}

u32 app_inactive_time = 0;
u32 app_inactive_time_start = 0;

void CRenderDevice::FrameMove()
{
	PROF_EVENT(PROF_CAT(GameLogic));

	if (InterlockedExchange(&g_monitor_list_dirty, 0))
		refresh_vid_monitor_list();

	dwFrame++;
	Core.dwFrame = dwFrame;
	dwTimeContinual = TimerMM.GetElapsed_ms() - app_inactive_time;
	if (psDeviceFlags.test(rsConstantFPS))
	{
		PROF_EVENT("Constant FPS", PROF_CAT(Debug));

		// 20ms = 50fps
		//fTimeDelta = 0.020f;
		//fTimeGlobal += 0.020f;
		//dwTimeDelta = 20;
		//dwTimeGlobal += 20;
		// 33ms = 30fps
		fTimeDelta = 0.033f;
		fTimeGlobal += 0.033f;
		dwTimeDelta = 33;
		dwTimeGlobal += 33;
	}
	else
	{
		PROF_EVENT("Timer FPS", PROF_CAT(Debug));

		// Timer
		float fPreviousFrameTime = Timer.GetElapsed_sec();
		Timer.Start(); // previous frame
		fTimeDelta = 0.1f * fTimeDelta + 0.9f * fPreviousFrameTime;
		// smooth random system activity - worst case ~7% error
		//fTimeDelta = 0.7f * fTimeDelta + 0.3f*fPreviousFrameTime; // smooth random system activity
		if (fTimeDelta > .1f)
			fTimeDelta = .1f; // limit to 15fps minimum
		if (fTimeDelta <= 0.f)
			fTimeDelta = EPS_S + EPS_S; // limit to 15fps minimum
		if (Paused())
			fTimeDelta = 0.0f;
		// u64 qTime = TimerGlobal.GetElapsed_clk();
		fTimeGlobal = TimerGlobal.GetElapsed_sec(); //float(qTime)*CPU::cycles2seconds;
		u32 _old_global = dwTimeGlobal;
		dwTimeGlobal = TimerGlobal.GetElapsed_ms();
		dwTimeDelta = dwTimeGlobal - _old_global;
	}
	// Frame move
	Statistic->EngineTOTAL.Begin();

	ShaderBus::frame_latch();

	// TODO: HACK to test loading screen.
	//if(!g_bLoaded)
	START_PROFILE("Process seqFrame", PROF_CAT(GameLogic));
	Device.seqFrame.Process(rp_Frame);
	STOP_PROFILE;
	g_bLoaded = TRUE;
	//else
	// seqFrame.Process(rp_Frame);
	Statistic->EngineTOTAL.End();
}

ENGINE_API BOOL bShowPauseString = TRUE;
#include "IGame_Persistent.h"

void CRenderDevice::Pause(BOOL bOn, BOOL bTimer, BOOL bSound, LPCSTR reason)
{
	PROF_EVENT(PROF_CAT(GameLogic));

	static int snd_emitters_ = -1;

	if (g_bBenchmark)
		return;
#ifndef DEDICATED_SERVER
	if (bOn)
	{
		if (!Paused())
			bShowPauseString =
#ifdef INGAME_EDITOR
                editor() ? FALSE :
#endif // #ifdef INGAME_EDITOR
#ifdef DEBUG
                !xr_strcmp(reason, "li_pause_key_no_clip") ? FALSE :
#endif // DEBUG
				TRUE;

		if (bTimer && (!g_pGamePersistent || g_pGamePersistent->CanBePaused()))
		{
			g_pauseMngr().Pause(true);
#ifdef DEBUG
            if (!xr_strcmp(reason, "li_pause_key_no_clip"))
                TimerGlobal.Pause(FALSE);
#endif // DEBUG
		}

		if (bSound && ::Sound)
		{
			snd_emitters_ = ::Sound->pause_emitters(true);
#ifdef DEBUG
			// Log("snd_emitters_[true]",snd_emitters_);
#endif // DEBUG
		}
	}
	else
	{
		if (bTimer && g_pauseMngr().Paused())
		{
			fTimeDelta = EPS_S + EPS_S;
			g_pauseMngr().Pause(false);
		}

		if (bSound)
		{
			if (snd_emitters_ > 0) //avoid crash
			{
				snd_emitters_ = ::Sound->pause_emitters(false);
#ifdef DEBUG
				// Log("snd_emitters_[false]",snd_emitters_);
#endif
			}
			else
			{
#ifdef DEBUG
                Log("Sound->pause_emitters underflow");
#endif
			}
		}
	}

#endif
}

bool CRenderDevice::Paused()
{
	return g_pauseMngr().Paused();
}

void CRenderDevice::OnWM_Activate(WPARAM wParam, LPARAM lParam)
{
	if (g_mp_headless) return; // mp: always active, without ever having the focus (CRenderDevice::Create)
	u16 fActive = LOWORD(wParam);
	BOOL fMinimized = (BOOL)HIWORD(wParam);
	BOOL bActive = ((fActive != WA_INACTIVE) && (!fMinimized)) ? TRUE : FALSE;

	if (psDeviceFlags2.test(rsAlwaysActive) && g_screenmode != 2)
	{
		Device.b_is_Active = TRUE;

		if (Device.b_hide_cursor != bActive)
		{
			Device.b_hide_cursor = bActive;

			if (Device.b_hide_cursor)
			{
				ShowCursor(FALSE);
				if (m_hWnd)
				{
					RECT winRect;
					GetClientRect(m_hWnd, &winRect);
					MapWindowPoints(m_hWnd, nullptr, reinterpret_cast<LPPOINT>(&winRect), 2);
					ClipCursor(&winRect);
				}
				pInput->OnAppActivate();
			}
			else
			{
				ShowCursor(TRUE);
				ClipCursor(NULL);
				pInput->OnAppDeactivate();
			}
		}

		return;
	}

	if (bActive != Device.b_is_Active)
	{
		Device.b_is_Active = bActive;

		if (Device.b_is_Active)
		{
			Device.seqAppActivate.Process(rp_AppActivate);
			app_inactive_time += TimerMM.GetElapsed_ms() - app_inactive_time_start;

#ifndef DEDICATED_SERVER
# ifdef INGAME_EDITOR
            if (!editor())
# endif // #ifdef INGAME_EDITOR
			ShowCursor(FALSE);
			if (m_hWnd)
			{
				RECT winRect;
				GetClientRect(m_hWnd, &winRect);
				MapWindowPoints(m_hWnd, nullptr, reinterpret_cast<LPPOINT>(&winRect), 2);
				ClipCursor(&winRect);
			}
#endif // #ifndef DEDICATED_SERVER
		}
		else
		{
			app_inactive_time_start = TimerMM.GetElapsed_ms();
			Device.seqAppDeactivate.Process(rp_AppDeactivate);
			ShowCursor(TRUE);
			ClipCursor(NULL);
		}
	}
}

void CRenderDevice::AddSeqFrame(pureFrame* f, bool mt)
{
	PROF_EVENT(PROF_CAT(GameLogic));

	if (mt)
		seqFrameMT.Add(f, REG_PRIORITY_HIGH);
	else
		seqFrame.Add(f, REG_PRIORITY_LOW);
}

void CRenderDevice::RemoveSeqFrame(pureFrame* f)
{
	PROF_EVENT(PROF_CAT(GameLogic));

	seqFrameMT.Remove(f);
	seqFrame.Remove(f);
}

CLoadScreenRenderer::CLoadScreenRenderer()
	: b_registered(false)
{
}

void CLoadScreenRenderer::start(bool b_user_input)
{
	PROF_EVENT(PROF_CAT(UI));

	Device.seqRender.Add(this, 0);
	b_registered = true;
	b_need_user_input = b_user_input;
}

void CLoadScreenRenderer::stop()
{
	PROF_EVENT(PROF_CAT(UI));

	if (!b_registered)
		return;
	Device.seqRender.Remove(this);
	pApp->destroy_loading_shaders();
	b_registered = false;
	b_need_user_input = false;
}

void CLoadScreenRenderer::OnRender()
{
	PROF_EVENT(PROF_CAT(UI));
	RENDER_SCOPE(load_screen);

	pApp->load_draw_internal();
}

void CRenderDevice::CSecondVPParams::SetSVPActive(bool bState) //--#SM+#-- +SecondVP+
{
	isActive = bState;
	if (g_pGamePersistent != NULL)
		g_pGamePersistent->m_pGShaderConstants->m_blender_mode.z = (isActive ? 1.0f : 0.0f);
}

bool CRenderDevice::CSecondVPParams::IsSVPFrame() //--#SM+#-- +SecondVP+
{
	return IsSVPActive() && Device.dwFrame % frameDelay == 0;
}
