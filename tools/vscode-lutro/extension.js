// Lutro debugger extension: connects VS Code to the DAP server built into the
// Lutro core. "attach" connects to a running RetroArch; "launch" starts
// RetroArch with LUTRO_DAP=wait and connects once the core listens.

const vscode = require('vscode');
const net = require('net');
const path = require('path');
const fs = require('fs');
const cp = require('child_process');

const processes = new Map();   // debug session id -> RetroArch process
let output;

function log(text) {
  if (!output) output = vscode.window.createOutputChannel('Lutro');
  output.append(text);
}

function canConnect(host, port) {
  return new Promise((resolve) => {
    const socket = net.connect({ host, port });
    socket.once('connect', () => { socket.destroy(); resolve(true); });
    socket.once('error', () => resolve(false));
  });
}

async function waitForPort(host, port, timeout, proc) {
  const deadline = Date.now() + timeout;
  while (Date.now() < deadline) {
    if (proc && proc.exitCode !== null) throw new Error(`RetroArch exited with code ${proc.exitCode}. See the Lutro output.`);
    if (await canConnect(host, port)) return;
    await new Promise((r) => setTimeout(r, 200));
  }
  throw new Error(`The Lutro core did not listen on ${host}:${port} within ${timeout} ms. Is it built with WANT_DAP=1?`);
}

function startRetroArch(config, folder) {
  const settings = vscode.workspace.getConfiguration('lutro');
  const retroarch = config.retroarch || settings.get('retroarchPath') || 'retroarch';
  const core = config.core || settings.get('corePath');
  const game = config.game || (folder && folder.uri.fsPath);

  if (!core) throw new Error('Set "core" in launch.json or the lutro.corePath setting to a Lutro core built with WANT_DAP=1.');
  if (!game) throw new Error('Set "game" in launch.json to the game folder, main.lua or .lutro file.');

  const env = Object.assign({}, process.env, config.env || {}, {
    LUTRO_DAP: 'wait',
    LUTRO_DAP_PORT: String(config.port || 4711),
  });
  if (config.host && config.host !== '127.0.0.1' && config.host !== 'localhost') env.LUTRO_DAP_HOST = config.host;

  const args = ['-L', core, game].concat(config.args || []);
  const cwd = fs.existsSync(game) && fs.statSync(game).isDirectory() ? game : path.dirname(game);
  log(`> ${retroarch} ${args.join(' ')}\n`);

  const proc = cp.spawn(retroarch, args, { env, cwd });
  proc.stdout.on('data', (d) => log(d.toString()));
  proc.stderr.on('data', (d) => log(d.toString()));
  proc.on('error', (e) => {
    log(`failed to start RetroArch: ${e.message}\n`);
    vscode.window.showErrorMessage(`Lutro: failed to start RetroArch (${retroarch}): ${e.message}`);
  });
  proc.on('exit', (code) => log(`RetroArch exited (${code})\n`));
  return proc;
}

class ConfigurationProvider {
  resolveDebugConfiguration(folder, config) {
    if (!config.type && !config.request) {
      // F5 without a launch.json: attach to a running game
      config.type = 'lutro';
      config.request = 'attach';
      config.name = 'Lutro: Attach to RetroArch';
    }
    if (!config.sourceRoot && folder) config.sourceRoot = folder.uri.fsPath;
    if (!config.port) config.port = 4711;
    if (!config.host) config.host = '127.0.0.1';
    return config;
  }
}

class AdapterFactory {
  async createDebugAdapterDescriptor(session) {
    const config = session.configuration;
    const host = config.host || '127.0.0.1';
    const port = config.port || 4711;

    if (config.request === 'launch') {
      const proc = startRetroArch(config, session.workspaceFolder);
      processes.set(session.id, proc);
      await waitForPort(host, port, config.timeout || 20000, proc);
    }
    return new vscode.DebugAdapterServer(port, host);
  }
}

function activate(context) {
  context.subscriptions.push(
    vscode.debug.registerDebugConfigurationProvider('lutro', new ConfigurationProvider()),
    vscode.debug.registerDebugAdapterDescriptorFactory('lutro', new AdapterFactory()),
    vscode.debug.onDidTerminateDebugSession((session) => {
      const proc = processes.get(session.id);
      processes.delete(session.id);
      // the core shuts RetroArch down on terminate; make sure it is gone
      if (proc && proc.exitCode === null) setTimeout(() => { if (proc.exitCode === null) proc.kill(); }, 3000);
    }),
  );
}

function deactivate() {
  for (const proc of processes.values()) if (proc.exitCode === null) proc.kill();
  processes.clear();
}

module.exports = { activate, deactivate };
