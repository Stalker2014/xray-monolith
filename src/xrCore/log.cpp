#include "stdafx.h"

#include "resource.h"
#include "log.h"
#include "TimeUtils.h"

#include "profiler.h"
#include "string_concatenations.h"

static xrLogger* theLogger = nullptr;
XRCORE_API xr_queue <xrLogger::LogRecord>* xrLogger::logData;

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

// Timestamp flag and helpers
BOOL logTimestamps = FALSE;
enum Console_mark;
extern bool is_console_mark(Console_mark type);

void Log(const char* s)
{
    theLogger->SimpleMessage(s);
}

void Msg(const char *format, ...)
{
	if (!format)
		return;

	va_list		mark;
	va_start	(mark, format );
	theLogger->Msg(format, mark);
    va_end		(mark);
}

void Log(const char* msg, const char* dop)
{
	if (!msg)
		return;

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
	if (!msg)
		return;

	u32 buffer_size = (xr_strlen(msg) + 1 + 10 + 1) * sizeof(char);
	PSTR buf = (PSTR)_alloca(buffer_size);

	xr_sprintf(buf, buffer_size, "%s %d", msg, dop);
	Log(buf);
}

void Log(const char* msg, int dop)
{
	if (!msg)
		return;

	u32 buffer_size = (xr_strlen(msg) + 1 + 11 + 1) * sizeof(char);
	PSTR buf = (PSTR)_alloca(buffer_size);

	xr_sprintf(buf, buffer_size, "%s %i", msg, dop);
	Log(buf);
}

void Log(const char* msg, float dop)
{
	if (!msg)
		return;

	// actually, float string representation should be no more, than 40 characters,
	// but we will count with slight overhead
	u32 buffer_size = (xr_strlen(msg) + 1 + 64 + 1) * sizeof(char);
	PSTR buf = (PSTR)_alloca(buffer_size);

	xr_sprintf(buf, buffer_size, "%s %f", msg, dop);
	Log(buf);
}

void Log (const char *msg, const Fvector &dop)
{
	if (!msg)
		return;

	u32 buffer_size = (xr_strlen(msg) + 2 + 3 * (64 + 1) + 1) * sizeof(char);
	char* buf = (char*)_alloca(buffer_size);

	xr_sprintf(buf, buffer_size, "%s (%f,%f,%f)", msg, VPUSH(dop));
	Log(buf);
}

void Log(const char* msg, const Fmatrix& dop)
{
	if (!msg)
		return;

	u32	buffer_size = (xr_strlen(msg) + 2 + 4 * (4 * (64 + 1) + 1) + 1) * sizeof(char);
	char* buf = (char*)_alloca(buffer_size);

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
	if (!msg)
		return;

	Msg("%s: %s", msg, Debug.error2string(err_code));
}

void xrLogger::Msg(LPCSTR Msg, va_list argList)
{
	if (!Msg)
		return;

	string4096	formattedMessage;
	int MsgSize = _vsnprintf(formattedMessage, sizeof(formattedMessage) - 1, Msg, argList);

	if (MsgSize < 0)
		return;

	formattedMessage[MsgSize] = 0;

	if (IsDebuggerPresent())
	{
		OutputDebugStringA(formattedMessage);
		OutputDebugStringA("\n");
	}

	SimpleMessage(formattedMessage, MsgSize);
}

void xrLogger::PauseLogging()
{
	ResetEvent(hLogThread);
}

void xrLogger::UnpauseLogging()
{
	// Immediate mode runs in the crash filter, so a drain held elsewhere hands off to the log thread
	if (bImmediateMode && logFlushGuard.TryEnter())
	{
		__try
		{
			InternalPrintAllRecords();
		}
		__finally
		{
			logFlushGuard.Leave();
		}
	}
	else
		SetEvent(hLogThread);
}

void xrLogger::SimpleMessage(LPCSTR Message, u32 MessageSize /*= 0*/)
{
	if (!Message)
		return;

	switch (MessageSize)
	{
	case (u32(-1)): return;
	case 0:			MessageSize = xr_strlen(Message); break;
	default:		break;
	}

	xr_string msgToLog = Message;
	if (logTimestamps)
	{
		xr_string t = msgToLog;
		xr_string c = "";
		if (!t.empty() && is_console_mark((Console_mark)t[0]))
		{
            c += t[0];
			c += " ";
			t.erase(0, 1);
		}
		msgToLog = c + "[" + timeInHMSMMM() + "] " + t;
	}

	// Lock regions that call out use __finally because xrCore builds without C++ unwinding,
	// so a guard would stay owned after an exception caught higher up
	bool queued = false;
	logDataGuard.Enter();
	__try
	{
		if (bIsAlive)
		{
			logData->emplace(LogRecord(msgToLog.c_str(), (u32)msgToLog.size()));
			queued = true;
		}
	}
	__finally
	{
		logDataGuard.Leave();
	}

	// Immediate mode drains here under logFlushGuard, which must not nest inside logDataGuard
	if (queued)
		UnpauseLogging();
}

void xrLogger::OpenLogFile()
{
	static bool isLogOpened = false;
	if (!isLogOpened) {
		theLogger->InternalOpenLogFile();
		isLogOpened = true;
	}
}

const string_path& xrLogger::GetLogPath()
{
	return theLogger->logFileName;
}

void xrLogger::EnableFastDebugLog()
{
	theLogger->bFastDebugLog = true;
}

void LogThreadEntryStartup(void* nullParam)
{
	PROF_THREAD("Logger Thread");
	theLogger->UnpauseLogging();
	theLogger->LogThreadEntry();
}

void xrLogger::InitLog()
{
	if (theLogger == nullptr)
	{
		theLogger = new xrLogger;
		xrLogger::logData = new xr_queue <xrLogger::LogRecord>;
		thread_spawn(LogThreadEntryStartup, "X-Ray Log Thread", 0, nullptr);
	}	
}

void xrLogger::InternalFlushLog()
{
	logFlushGuard.Enter();
	__try
	{
		PROF_EVENT("Log Flush", PROF_CAT(IO))
		if (logFile != nullptr)
		{
			IWriter* mutableWritter = (IWriter*)logFile;
			mutableWritter->flush();
		}
	}
	__finally
	{
		logFlushGuard.Leave();
	}
}

void xrLogger::FlushLog()
{
	theLogger->bFlushRequested = true;
	theLogger->UnpauseLogging();
}

void xrLogger::SetImmediateMode(bool enable)
{
	if (theLogger == nullptr)
		return;

	theLogger->bImmediateMode = enable;		
}

void xrLogger::CloseLog()
{
	theLogger->InternalCloseLog();
}

void xrLogger::AddLogCallback(LogCallback logCb)
{
	if (logCb == nullptr)
		return;

	theLogger->logCallbackGuard.Enter();
	__try
	{
		theLogger->logCallbackList.push_back(logCb);
	}
	__finally
	{
		theLogger->logCallbackGuard.Leave();
	}
}

void xrLogger::RemoveLogCallback(LogCallback logCb)
{
	theLogger->logCallbackGuard.Enter();
	__try
	{
		theLogger->logCallbackList.remove(logCb);
	}
	__finally
	{
		theLogger->logCallbackGuard.Leave();
	}
}

void xrLogger::InternalCloseLog()
{
	SimpleMessage("[xrLogger] InternalCloseLog called, terminating thread");
	bIsAlive = false;

	// Hold the drain lock so the log thread cannot write while the file closes
	logFlushGuard.Enter();
	__try
	{
		InternalPrintAllRecords();
		InternalFlushLog();

		IWriter* tempCopy = (IWriter*)logFile;
		logFile = nullptr;

		if (tempCopy != nullptr)
			FS.w_close(tempCopy);
	}
	__finally
	{
		logFlushGuard.Leave();
	}

	UnpauseLogging();
}

xrLogger::xrLogger()
	: logFile(nullptr), bFastDebugLog(false), 
	bIsAlive(true),
	bFlushRequested(false),
	bImmediateMode(false)
{
	hLogThread = CreateEvent(nullptr, TRUE, FALSE, nullptr);
}

xrLogger::~xrLogger()
{
	InternalCloseLog();
}

void xrLogger::InternalOpenLogFile()
{
	// IXRay format
	/*string256 CurrentDate;
	string256 CurrentTime;
	Time time;
	xr_strconcat(CurrentDate, time.GetYearString().c_str(), ".", time.GetMonthString().c_str(), ".", time.GetDayString().c_str());
	xr_strconcat(CurrentTime, time.GetHoursString().c_str(), ".", time.GetMinutesString().c_str(), ".", time.GetSecondsString().c_str());
	xr_strconcat(logFileName, Core.ApplicationName, "-", CurrentDate, "-", CurrentTime, "-", Core.UserName, ".log");*/

	// Vanilla
	xr_strconcat(logFileName, Core.ApplicationName, "_", Core.UserName, ".log");

	//Alun: Backup existing log
	xr_string backup_logFName = EFS.ChangeFileExt(logFileName, ".bkp");
	FS.file_rename(logFileName, backup_logFName.c_str(), true);
	//-Alun

	if (FS.path_exist("$logs$"))
	{
		FS.update_path(logFileName, "$logs$", logFileName);
	}
	logFile = FS.w_open(logFileName);
	CHECK_OR_EXIT(logFile, "Can't create log file");
}

void xrLogger::InternalPrintRecord()
{
	LogRecord theRecord;

	{
		xrCriticalSectionGuard g(&logDataGuard);
		theRecord = logData->front();
		logData->pop();
	}

	xr_vector<xr_string> LogLines = theRecord.Message.Split('\n');

	string256 TimeOfDay = {};

	PROF_EVENT("Log: Apply Messages", PROF_CAT(IO))
		int TimeOfDaySize = 0;
	for (const xr_string& line : LogLines)
	{
		string4096 finalLine;
		xr_strconcat(finalLine, TimeOfDay, line.c_str());

		int FinalSize = TimeOfDaySize + (int)line.size();
		// line is ready, ready up everything

		// Output to MSVC debug output
		if (IsDebuggerPresent() && !bFastDebugLog)
		{
			OutputDebugStringA(finalLine);
			OutputDebugStringA("\n");
		}

		// demonized: add tempLogData in case the logFile initialization takes time
		if (logFile != nullptr)
		{
			IWriter* mutableWritter = (IWriter*)logFile;

			while (!tempLogData.empty())
			{
				auto line = tempLogData.front();
				tempLogData.pop();
				mutableWritter->w(line.c_str(), line.size());
				mutableWritter->w("\r\n", 2);
			}

			// write to file
			mutableWritter->w(finalLine, FinalSize);
			mutableWritter->w("\r\n", 2);
			if (bImmediateMode)
                InternalFlushLog();
		}
		else
		{
			tempLogData.push(finalLine);
		}

		if (s_mpCon) mp_console_write(finalLine);

		logCallbackGuard.Enter();
		__try
		{
			for (const LogCallback& FnCallback : logCallbackList)
			{
				FnCallback(finalLine);
			}
		}
		__finally
		{
			logCallbackGuard.Leave();
		}
	}
}

void xrLogger::InternalPrintAllRecords()
{
	// One drain at a time, a second one would pop the record the first just checked
	logFlushGuard.Enter();
	__try
	{
		while (true)
		{
			{
				xrCriticalSectionGuard g(&logDataGuard);
				if (logData->empty())
					break;
			}
			InternalPrintRecord();
		}
	}
	__finally
	{
		logFlushGuard.Leave();
	}
}

void xrLogger::LogThreadEntry()
{
	auto FlushLogIfRequestedLambda = [this]()
		{
			// mp: every batch, so that whoever reads the file sees whole lines. The flag goes first: a request that comes during the flush is not lost
			if (bFlushRequested || g_mp_headless)
			{
				bFlushRequested = false;
				InternalFlushLog();
			}
		};

	while (true)
	{
		// The event stays open for the process, late FlushLog and CloseLog calls still signal it
		if (!bIsAlive)
			return;
		
		WaitForSingleObject(hLogThread, INFINITE);
		{
			PROF_EVENT("Log Frame", PROF_CAT(IO));
			PauseLogging();
			InternalPrintAllRecords();
			FlushLogIfRequestedLambda();
		}
	}
}

xrLogger::LogRecord::LogRecord(LPCSTR Msg, u32 sizeMsg)
	: Message(Msg, sizeMsg)
{}
