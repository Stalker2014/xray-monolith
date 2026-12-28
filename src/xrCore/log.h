#ifndef logH
#define logH

#define VPUSH(a) ((a).x), ((a).y), ((a).z)

void XRCORE_API __cdecl Msg(LPCSTR format, ...);
void XRCORE_API Log(LPCSTR msg);
void XRCORE_API Log(LPCSTR msg);
void XRCORE_API Log(LPCSTR msg, LPCSTR dop);
void XRCORE_API Log(LPCSTR msg, u32 dop);
void XRCORE_API Log(LPCSTR msg, int dop);
void XRCORE_API Log(LPCSTR msg, float dop);
void XRCORE_API Log(LPCSTR msg, const Fvector& dop);
void XRCORE_API Log(LPCSTR msg, const Fmatrix& dop);
void XRCORE_API LogWinErr(LPCSTR msg, long err_code);

typedef void (*LogCallback)(LPCSTR string);
LogCallback XRCORE_API SetLogCB(LogCallback cb);
void XRCORE_API CreateLog(BOOL no_log = FALSE);
void InitLog();
void CloseLog();
void XRCORE_API FlushLog();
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

extern XRCORE_API xr_vector<xr_string> LogFile;
extern XRCORE_API BOOL LogExecCB;

xr_string FormatString(LPCSTR fmt, ...);

#endif
