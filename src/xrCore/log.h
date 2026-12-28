#pragma once
#include "DateTime.hpp"

#define VPUSH(a)	((a).x), ((a).y), ((a).z)

void 	XRCORE_API		Msg	(const char* format, ...);

// Old shit
void 	XRCORE_API		Log			(const char* msg);
void 	XRCORE_API		Log			(const char* msg, const Fvector& dop);
void 	XRCORE_API		Log			(const char* msg, const Fmatrix& dop);
void 	XRCORE_API		Log			(const char* msg, const char* dop);
void 	XRCORE_API		Log			(const char* msg, u32 dop);
void 	XRCORE_API		Log			(const char* msg, int dop);
void 	XRCORE_API		Log			(const char* msg, float dop);
void 	XRCORE_API		LogWinErr(const char* msg, long err_code);
void XRCORE_API mp_attach_console(const char* title); // headless worker terminal (important lines only)

// mp: a headless process (server, test client) never touches the user's mouse, window focus or screen: no cursor clip / hide / warp, no window brought to the
// front, no error dialog (the log has the error). All engine code goes through these.
extern XRCORE_API bool g_mp_headless;
// mp: -headless -mp_norender = a level worker that never draws. WARP keeps every D3D resource in system RAM, so the renderer creates none of any size then. Never true in a client.
#include "mp_build.h"
#if MP_CLIENT_BUILD
static const bool g_mp_norender = false;
#else
extern XRCORE_API bool g_mp_norender;
#endif
#ifdef _WINUSER_
inline BOOL mp_ClipCursor(const RECT* r) { return g_mp_headless ? TRUE : ::ClipCursor(r); }
inline int mp_ShowCursor(BOOL b) { return g_mp_headless ? 0 : ::ShowCursor(b); }
inline BOOL mp_SetCursorPos(int x, int y) { return g_mp_headless ? TRUE : ::SetCursorPos(x, y); }
inline BOOL mp_SetForegroundWindow(HWND h) { return g_mp_headless ? TRUE : ::SetForegroundWindow(h); }
inline HWND mp_SetActiveWindow(HWND h) { return g_mp_headless ? nullptr : ::SetActiveWindow(h); }
inline int mp_MessageBox(HWND h, LPCSTR text, LPCSTR title, UINT type) { return g_mp_headless ? IDOK : ::MessageBoxA(h, text, title, type); }
#define ClipCursor mp_ClipCursor
#define ShowCursor mp_ShowCursor
#define SetForegroundWindow mp_SetForegroundWindow
#define SetActiveWindow mp_SetActiveWindow
#undef MessageBox
#define MessageBox mp_MessageBox
#endif

xr_string FormatString(LPCSTR fmt, ...);

class XRCORE_API xrLogger
{
public:
	using LogCallback = void(*)	(const char* string);

	void Msg(LPCSTR Msg, va_list argList);
	void SimpleMessage(LPCSTR Message, u32 MessageSize = 0);

	static void OpenLogFile();
	static const string_path& GetLogPath();
	static void EnableFastDebugLog();
	static void InitLog();
	static void FlushLog();
	static void CloseLog();
	static void SetImmediateMode(bool enable);

	static void AddLogCallback(LogCallback logCb);
	static void RemoveLogCallback(LogCallback logCb);

	void PauseLogging();
	void UnpauseLogging();

	xrLogger();
	~xrLogger();

	void LogThreadEntry();

private:
	void InternalCloseLog();
	volatile bool bIsAlive;
	ThreadID hLogThread;

	void InternalOpenLogFile();

	void InternalPrintRecord();
	void InternalPrintAllRecords();

	void InternalFlushLog();

	string_path logFileName;
	volatile IWriter* logFile;

	struct LogRecord
	{
		LogRecord() {}
		LogRecord(LPCSTR Msg, u32 sizeMsg);
		xr_string Message;
		Time time;
	};

	xrCriticalSection logDataGuard;
	xrCriticalSection logCallbackGuard;
	xrCriticalSection logFlushGuard;
	bool bFastDebugLog;

	std::atomic_bool bFlushRequested;
	bool bImmediateMode;

	//LogCallback onLogMsg;
	xr_list<LogCallback> logCallbackList;
	xr_fixedqueue<xr_string, 512> tempLogData;
public:
	static xr_queue <LogRecord>* logData;
};

inline void FlushLog() { xrLogger::FlushLog(); } // mp: asynchronous, the log thread writes
