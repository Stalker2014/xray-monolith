#pragma once
// mp: build flavour. /p:MpBuild=Client defines MP_CLIENT_BUILD=1 (no server logic), /p:MpBuild=Server defines MP_SERVER_BUILD=1.
// Neither = the combined exe (both roles selectable at runtime), unchanged.
#ifndef MP_CLIENT_BUILD
#define MP_CLIENT_BUILD 0
#endif
#ifndef MP_SERVER_BUILD
#define MP_SERVER_BUILD 0
#endif
