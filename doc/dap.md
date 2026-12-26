# Debug Lutro games with a DAP client

Lutro can embed a [Debug Adapter Protocol](https://microsoft.github.io/debug-adapter-protocol/overview)
server. When it is enabled, the core listens on a TCP port and any DAP client
(VS Code, nvim-dap, ...) can attach to the running game. No separate adapter
process is needed.

## Build

The server is optional. Build the core with:

```sh
make WANT_DAP=1
```

It works with the default Lua 5.1 build and with `WANT_JIT=1`. With LuaJIT the
JIT compiler is turned off while the debugger is enabled, because line hooks do
not run inside compiled code.

The server builds on Linux, macOS and Windows (MinGW). Other platforms keep
`WANT_DAP=0`.

## Enable it

Use the core options in RetroArch (Quick Menu > Core Options), then load the game:

| Option | Values |
| --- | --- |
| Lua Debugger (DAP) | `Disabled` (default), `Enabled`, `Wait for debugger` |
| Lua Debugger Port | `4711` to `4715` |

Or set environment variables, which take precedence over the core options:

| Variable | Meaning |
| --- | --- |
| `LUTRO_DAP` | `1` / `on` to listen, `wait` to wait for a debugger before running game code, `0` / `off` to disable. |
| `LUTRO_DAP_PORT` | TCP port. Default `4711`. |
| `LUTRO_DAP_HOST` | Address to listen on. Default `127.0.0.1`. |

```sh
LUTRO_DAP=wait retroarch -L lutro_libretro.so path/to/game/
```

The settings apply when the content is loaded.

`Enabled` lets a client attach at any time. `Wait for debugger` blocks while the
game loads until a client has attached and sent `configurationDone`, so
breakpoints in `conf.lua`, `main.lua` and `lutro.load()` are hit. While it waits,
RetroArch does not respond.

By default the server only accepts connections from the same machine. Set
`LUTRO_DAP_HOST=0.0.0.0` to debug a game running on another device, such as a
handheld or a Raspberry Pi, only on a network you trust: the protocol has no
authentication and `evaluate` runs arbitrary Lua code.

## VS Code

Install the extension in [`tools/vscode-lutro`](../tools/vscode-lutro/README.md),
open the game folder and add a configuration:

```json
{
  "version": "0.2.0",
  "configurations": [
    {
      "type": "lutro",
      "request": "launch",
      "name": "Lutro: Launch game",
      "retroarch": "/Applications/RetroArch.app/Contents/MacOS/RetroArch",
      "core": "/path/to/lutro_libretro.dylib",
      "game": "${workspaceFolder}",
      "stopOnEntry": false
    },
    {
      "type": "lutro",
      "request": "attach",
      "name": "Lutro: Attach to RetroArch",
      "port": 4711,
      "sourceRoot": "${workspaceFolder}"
    }
  ]
}
```

`launch` starts RetroArch with `LUTRO_DAP=wait` and attaches once the core
listens. `attach` connects to a game already running with the debugger enabled.

## nvim-dap

```lua
local dap = require("dap")
dap.adapters.lutro = { type = "server", host = "127.0.0.1", port = 4711 }
dap.configurations.lua = {
  {
    type = "lutro",
    request = "attach",
    name = "Attach to Lutro",
    sourceRoot = vim.fn.getcwd(),
  },
}
```

## Attach options

The `attach` and `launch` requests accept:

| Property | Meaning |
| --- | --- |
| `sourceRoot` | Local folder that matches the game root, the folder with `main.lua`. Defaults to the loaded game folder. Needed when the game is a `.lutro`/`.zip` archive and you want breakpoints in your local files. |
| `stopOnEntry` | Stop on the first line of game code. Only applies in wait mode, before the game starts. |

## Features

- Line breakpoints, with `condition`, `hitCondition` (`5`, `==5`, `>=5`, `>5`, `<5`, `%5`) and
  logpoints (`logMessage` with `{expression}`; `{{` and `}}` are literal braces).
- Stop on Lua errors that reach the core (from `lutro.update`, `lutro.draw`,
  `lutro.load` and other callbacks) through the "Lua errors" exception filter,
  with the stack intact. `exceptionInfo` gives the message.
- `pause`, `continue`, `next`, `stepIn`, `stepOut`. Stepping over
  `coroutine.resume` does not stop inside the coroutine.
- Call stack with locals, upvalues and globals. Tables expand, including their
  metatables. Values can be changed with `setVariable`.
- `evaluate` in the selected frame, for watches, hovers and the debug console.
  Locals and upvalues are visible; assigning to them in the console changes
  them. While the game runs, `evaluate` uses the global environment.
- `print()` output and error tracebacks are sent to the debug console.
- Files inside an archive and code loaded from strings are served through
  `source` requests when there is no local file.

## How it works and limits

- Paths. Lua reports each file by its path inside the game (`main.lua`,
  `lib/util.lua`). The server maps those to `sourceRoot` and matches breakpoint
  paths by that relative path.
- Stops suspend the frontend. A stop runs inside the Lua line hook, on the
  thread that calls `retro_run`, so RetroArch stops drawing and playing audio
  until you continue. This is expected.
- Threads. The game is shown as a single thread. A stop inside a coroutine
  shows that coroutine's stack.
- Breakpoints are always reported as verified; a breakpoint on a line without
  code is never hit.
- Requests are handled between frames, every 4096 Lua lines while code runs,
  and continuously while stopped. `pause` takes effect on the next Lua line.
- Coroutines created before the debugger starts are not traced. The debugger
  starts before any game code runs, so this only affects coroutines created by
  the core itself.
- Performance. With the debugger enabled, every Lua line calls the hook.
  Measured on an Apple Silicon Mac with a `player` build running a Lua-heavy loop:
  about 1.4x slower with no client and 1.6x with breakpoints set in another
  file. Disable the option for normal play.
- The server does not support function breakpoints, data breakpoints,
  `restart`, `goto` or `stepBack`.

## Test

The integration test runs the core in a headless libretro frontend and drives
a full session over TCP (Linux and macOS):

```sh
make WANT_DAP=1
make -C tests/dap test
```
