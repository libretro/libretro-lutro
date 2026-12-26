#ifndef LUTRO_DAP_H
#define LUTRO_DAP_H

// Debug Adapter Protocol server embedded in the core.
//
// When enabled, the core listens on a TCP port (127.0.0.1:4711 by default) and
// speaks DAP directly, so any DAP client (VS Code, nvim-dap, ...) can attach to
// a running game and set breakpoints, step, and inspect Lua state.
// See doc/dap.md for usage.

#include "runtime.h"

#define LUTRO_DAP_OFF  0
#define LUTRO_DAP_ON   1
#define LUTRO_DAP_WAIT 2   // like ON, but lutro_load waits for a client first

#ifdef HAVE_DAP

// Sets mode and port from the core options. The LUTRO_DAP, LUTRO_DAP_PORT and
// LUTRO_DAP_HOST environment variables take precedence. Only takes effect
// before the game starts.
void lutro_dap_configure(int mode, int port);

// Starts listening and installs the debug hook on L. Call before running
// the game's code. In wait mode this blocks until a client has configured.
void lutro_dap_start(lua_State *L);

// Accepts clients and handles pending requests. Call once per frame.
void lutro_dap_poll(lua_State *L);

// Call from the Lua error handler, with the error object at index 1 and the
// formatted traceback on top of the stack. May suspend until the client resumes.
void lutro_dap_on_error(lua_State *L);

// Sends text to the client's debug console (category: "console", "stdout" or "stderr").
void lutro_dap_output(const char *category, const char *text);

// Closes the session and the listening socket.
void lutro_dap_stop(void);

#else

#define lutro_dap_configure(mode, port) ((void)0)
#define lutro_dap_start(L)              ((void)0)
#define lutro_dap_poll(L)               ((void)0)
#define lutro_dap_on_error(L)           ((void)0)
#define lutro_dap_output(category, text) ((void)0)
#define lutro_dap_stop()                ((void)0)

#endif

#endif // LUTRO_DAP_H
