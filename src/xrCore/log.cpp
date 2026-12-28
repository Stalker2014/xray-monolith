#include "stdafx.h"
#pragma hdrstop

#include <time.h>
#include "resource.h"
#include "log.h"
#ifdef _EDITOR
#include "malloc.h"
#endif

#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <string>

#include "profiler.h"

extern BOOL LogExecCB = TRUE;
static string_path logFName = "engine.log";
static string_path log_file_name = "engine.log";
static BOOL no_log = TRUE;
#ifdef PROFILE_CRITICAL_SECTIONS
static xrCriticalSection logCS(MUTEX_PROFILE_ID(log));
#else // PROFILE_CRITICAL_SECTIONS
static xrCriticalSection logCS;
#endif // PROFILE_CRITICAL_SECTIONS
xr_vector<xr_string> LogFile;
static LogCallback LogCB = 0;

void FlushLog()
{
	PROF_EVENT(PROF_CAT(IO));

	if (!no_log)
	{
		PROF_EVENT("Flushing", PROF_CAT(IO));
		logCS.Enter();
		IWriter* f = FS.w_open(logFName);
		if (f)
		{
			for (const auto& i : LogFile)
			{
				LPCSTR s = i.c_str();
				f->w_string(s ? s : "");
			}
			FS.w_close(f);
		}
		logCS.Leave();
	}
}

std::string getCurrentTimeStamp(LPCSTR format = "%d.%m.%Y %H:%M:%S") {
	using namespace std::chrono;

	// get current time
	auto now = system_clock::now();

	// get number of milliseconds for the current second
	// (remainder after division into seconds)
	auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;

	// convert to std::time_t in order to convert to std::tm (broken time)
	auto timer = system_clock::to_time_t(now);

	// convert to broken time
	std::tm bt = *std::localtime(&timer);

	std::ostringstream oss;

	oss << std::put_time(&bt, format); // HH:MM:SS
	oss << '.' << std::setfill('0') << std::setw(3) << ms.count();

	return oss.str();
}

std::string timeInDMYHMSMMM()
{
	return getCurrentTimeStamp("%d.%m.%Y %H:%M:%S");
}

std::string timeInHMSMMM()
{
	return getCurrentTimeStamp("%H:%M:%S");
}

// mp: headless worker console. Mirrors only the important log lines (warnings, errors,
// [mp] status) to a real console window, like a dedicated-server terminal.
#include "mp_systime.h"
XRCORE_API bool g_mp_headless = false;
#if !MP_CLIENT_BUILD
XRCORE_API bool g_mp_norender = false;
#endif
XRCORE_API int g_mp_role = MP_ROLE_NONE;
XRCORE_API u32 g_mp_interp_delay = 200;
XRCORE_API u32 g_mp_extrap_cap = 250;
XRCORE_API volatile LONG64 g_mp_sys_us[MP_SYS_COUNT] = {};
static HANDLE s_mpCon = nullptr;

void mp_attach_console(const char* title)
{
	g_mp_headless = true;
#if !MP_CLIENT_BUILD
	g_mp_norender = strstr(GetCommandLine(), "-mp_norender") != nullptr;
#endif
	// no window by default: any console takes the user's focus when it opens (Windows Terminal does it even when asked not to). The log file has everything
	if (s_mpCon || !strstr(GetCommandLine(), "-mp_console") || !AllocConsole()) return;
	SetConsoleTitleA(title);
	s_mpCon = GetStdHandle(STD_OUTPUT_HANDLE);
	DWORD mode = 0;
	if (GetConsoleMode(s_mpCon, &mode))
		SetConsoleMode(s_mpCon, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
	static const char banner[] = "\x1b[96m[mp] Anomaly level worker (headless). Close this window to stop it.\x1b[0m\r\n";
	DWORD w;
	WriteConsoleA(s_mpCon, banner, DWORD(sizeof(banner) - 1), &w, nullptr);
}

// The console is written by its own thread: WriteConsole blocks while conhost is busy (e.g. the whole machine is loaded by a
// crashing client writing its dump), and when it ran on the worker's tick thread that stalled the tick for 10+ seconds.
// Bounded queue; when it is full lines are dropped (they are all in the log file anyway) and counted.
#include <mutex>
#include <condition_variable>
#include <deque>
#include <thread>
struct mp_con_q_t
{
	std::mutex m;
	std::condition_variable cv;
	std::deque<std::string> q;
	size_t dropped = 0;
	bool started = false;
};
static mp_con_q_t* s_mpq = new mp_con_q_t; // never destroyed: the writer thread outlives static destruction

static void mp_console_enqueue(std::string&& line)
{
	std::lock_guard<std::mutex> g(s_mpq->m);
	if (!s_mpq->started)
	{
		s_mpq->started = true;
		std::thread([]() {
			std::deque<std::string> local;
			for (;;)
			{
				size_t dropped;
				{
					std::unique_lock<std::mutex> lk(s_mpq->m);
					s_mpq->cv.wait(lk, [] { return !s_mpq->q.empty(); });
					local.swap(s_mpq->q);
					dropped = s_mpq->dropped;
					s_mpq->dropped = 0;
				}
				std::string out;
				if (dropped) out = "! [mp] console: " + std::to_string(dropped) + " lines dropped (console too slow; see the log file)\r\n";
				for (auto& l : local) out += l;
				local.clear();
				DWORD w;
				WriteConsoleA(s_mpCon, out.data(), DWORD(out.size()), &w, nullptr);
			}
		}).detach();
	}
	if (s_mpq->q.size() >= 4000) { s_mpq->dropped++; return; }
	s_mpq->q.push_back(std::move(line));
	s_mpq->cv.notify_one();
}

static void mp_console_write(const char* line)
{
	// first char may be a console mark ('!' warning, '*' info, '-' ok, '~' ...)
	const bool err = strstr(line, "[error]") || strstr(line, "FATAL") || strstr(line, "Expression");
	const bool warn = line[0] == '!' && !strstr(line, "Unknown command"); // startup noise from modded cvars
	const bool mp = strstr(line, "[mp]") != nullptr;
	const bool key = strstr(line, "Creating new game") || strstr(line, "New game is") || strstr(line, "Starting Main Loop");
	if (!(err || warn || mp || key)) return;
	const char* col = err ? "\x1b[91m" : warn ? "\x1b[93m" : mp ? "\x1b[96m" : "\x1b[92m";
	char buf[1024];
	SYSTEMTIME st;
	GetLocalTime(&st);
	const int n = _snprintf_s(buf, sizeof(buf), _TRUNCATE, "\x1b[90m%02d:%02d:%02d %s%s\x1b[0m\r\n", st.wHour, st.wMinute,
	                          st.wSecond, col, line);
	if (n > 0) mp_console_enqueue(std::string(buf, size_t(n)));
}

BOOL logTimestamps = FALSE;
enum Console_mark;
extern bool is_console_mark(Console_mark type);

void AddOne(const char* split)
{

	logCS.Enter();

#ifdef DEBUG
    OutputDebugString(split);
    OutputDebugString("\n");
#endif

	// DUMP_PHASE;
	{
		// demonized: add timestamps to log
		std::string t = split;
		if (logTimestamps) {
			std::string c = "";
			if (t.length() > 0 && is_console_mark((Console_mark)t[0])) {
				c += t[0];
				c += " ";
				t.erase(0, 1);
			}
			t = c + "[" + timeInHMSMMM() + "] " + t;
		}
		auto temp = shared_str(t.c_str());
		static shared_str last_str;
		static int items_count;

		if (last_str.equal(temp))
		{
			xr_string tmp = temp.c_str();

			if (items_count == 0)
				items_count = 2;
			else
				items_count++;

			tmp += " [";
			tmp += std::to_string(items_count).c_str();
			tmp += "]";

			LogFile.erase(LogFile.end()-1);
			LogFile.push_back(xr_string(tmp.c_str()));
		}
		else
		{
			// DUMP_PHASE;
			LogFile.push_back(xr_string(temp.c_str()));
			last_str = temp;
			items_count = 0;
		}
	}

	//exec CallBack
	if (LogExecCB && LogCB)LogCB(split);

	if (s_mpCon) mp_console_write(split);

	logCS.Leave();
}

void Log(const char* s)
{
	int i, j;

	u32 length = xr_strlen(s);
#ifndef _EDITOR
	PSTR split = (PSTR)_alloca((length + 1) * sizeof(char));
#else
    PSTR split = (PSTR)alloca((length + 1) * sizeof(char));
#endif
	for (i = 0, j = 0; s[i] != 0; i++)
	{
		if (s[i] == '\n')
		{
			split[j] = 0; // end of line
			if (split[0] == 0)
			{
				split[0] = ' ';
				split[1] = 0;
			}
			AddOne(split);
			j = 0;
		}
		else
		{
			split[j++] = s[i];
		}
	}
	split[j] = 0;
	AddOne(split);
}

void __cdecl Msg(const char* format, ...)
{
	va_list mark;
	string2048 buf;
	va_start(mark, format);
	int sz = _vsnprintf(buf, sizeof(buf) - 1, format, mark);
	buf[sizeof(buf) - 1] = 0;
	va_end(mark);
	if (sz) Log(buf);
}

void Log(const char* msg, const char* dop)
{
	if (!dop)
	{
		Log(msg);
		return;
	}

	u32 buffer_size = (xr_strlen(msg) + 1 + xr_strlen(dop) + 1) * sizeof(char);
	PSTR buf = (PSTR)_alloca(buffer_size);
	strconcat(buffer_size, buf, msg, " ", dop);
	Log(buf);
}

void Log(const char* msg, u32 dop)
{
	u32 buffer_size = (xr_strlen(msg) + 1 + 10 + 1) * sizeof(char);
	PSTR buf = (PSTR)_alloca(buffer_size);

	xr_sprintf(buf, buffer_size, "%s %d", msg, dop);
	Log(buf);
}

void Log(const char* msg, int dop)
{
	u32 buffer_size = (xr_strlen(msg) + 1 + 11 + 1) * sizeof(char);
	PSTR buf = (PSTR)_alloca(buffer_size);

	xr_sprintf(buf, buffer_size, "%s %i", msg, dop);
	Log(buf);
}

void Log(const char* msg, float dop)
{
	// actually, float string representation should be no more, than 40 characters,
	// but we will count with slight overhead
	u32 buffer_size = (xr_strlen(msg) + 1 + 64 + 1) * sizeof(char);
	PSTR buf = (PSTR)_alloca(buffer_size);

	xr_sprintf(buf, buffer_size, "%s %f", msg, dop);
	Log(buf);
}

void Log(const char* msg, const Fvector& dop)
{
	u32 buffer_size = (xr_strlen(msg) + 2 + 3 * (64 + 1) + 1) * sizeof(char);
	PSTR buf = (PSTR)_alloca(buffer_size);

	xr_sprintf(buf, buffer_size, "%s (%f,%f,%f)", msg, VPUSH(dop));
	Log(buf);
}

void Log(const char* msg, const Fmatrix& dop)
{
	u32 buffer_size = (xr_strlen(msg) + 2 + 4 * (4 * (64 + 1) + 1) + 1) * sizeof(char);
	PSTR buf = (PSTR)_alloca(buffer_size);

	xr_sprintf(buf, buffer_size, "%s:\n%f,%f,%f,%f\n%f,%f,%f,%f\n%f,%f,%f,%f\n%f,%f,%f,%f\n",
	           msg,
	           dop.i.x, dop.i.y, dop.i.z, dop._14_,
	           dop.j.x, dop.j.y, dop.j.z, dop._24_,
	           dop.k.x, dop.k.y, dop.k.z, dop._34_,
	           dop.c.x, dop.c.y, dop.c.z, dop._44_
	);
	Log(buf);
}

void LogWinErr(const char* msg, long err_code)
{
	Msg("%s: %s", msg, Debug.error2string(err_code));
}

LogCallback SetLogCB(LogCallback cb)
{
	LogCallback result = LogCB;
	LogCB = cb;
	return (result);
}

LPCSTR log_name()
{
	return (log_file_name);
}

void InitLog()
{
	LogFile.reserve(10000);
}

void CreateLog(BOOL nl)
{
	no_log = nl;
	strconcat(sizeof(log_file_name), log_file_name, Core.ApplicationName, "_", Core.UserName, ".log");
	if (FS.path_exist("$logs$"))
		FS.update_path(logFName, "$logs$", log_file_name);
	if (!no_log)
	{
		//Alun: Backup existing log
		xr_string backup_logFName = EFS.ChangeFileExt(logFName, ".bkp");
		FS.file_rename(logFName, backup_logFName.c_str(), true);
		//-Alun
		IWriter* f = FS.w_open(logFName);
		if (f == NULL)
		{
			MessageBox(NULL, "Can't create log file.", "Error", MB_ICONERROR);
			abort();
		}
		FS.w_close(f);
	}
}

void CloseLog(void)
{
	FlushLog();
	LogFile.clear();
}

xr_string FormatString(LPCSTR fmt, ...)
{
	va_list mark;
	string2048 buf;
	va_start(mark, fmt);
	int sz = _vsnprintf(buf, sizeof(buf) - 1, fmt, mark);
	buf[sizeof(buf) - 1] = 0;
	va_end(mark);
	if (sz) return xr_string(buf);
	return xr_string("");
}
