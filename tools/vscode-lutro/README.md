# Lutro Debugger for VS Code

Debugs Lutro games through the DAP server built into the Lutro core. See
[doc/dap.md](../../doc/dap.md) for building the core with `WANT_DAP=1` and the
available options.

## Install

The extension has no dependencies. Package and install it with
[vsce](https://github.com/microsoft/vscode-vsce):

```sh
cd tools/vscode-lutro
npx @vscode/vsce package
code --install-extension lutro-debug-0.1.0.vsix
```

Or copy this folder to `~/.vscode/extensions/lutro-debug` and restart VS Code.

## Use

Open the game folder (the one with `main.lua`), then add a configuration from
Run and Debug > create a launch.json > Lutro:

- **Lutro: Launch game** starts RetroArch with the debugger enabled and
  attaches. Set `core` (or the `lutro.corePath` setting) to a core built with
  `WANT_DAP=1`, and `retroarch` (or `lutro.retroarchPath`) when RetroArch is
  not on PATH. On macOS that is
  `/Applications/RetroArch.app/Contents/MacOS/RetroArch`.
- **Lutro: Attach to RetroArch** connects to a game already running with the
  core option "Lua Debugger (DAP)" enabled.

Pressing F5 without a launch.json attaches to `127.0.0.1:4711`.

RetroArch's own output is shown in the "Lutro" output channel. `print()` from
the game appears in the debug console.
