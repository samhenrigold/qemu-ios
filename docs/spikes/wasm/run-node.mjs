// Runs the wasm qemu-system-arm under Node: node run-node.mjs path/to/qemu-system-arm.mjs [qemu args...]
// The Mac's /Users is mounted at /Users (NODEFS), so host paths work unchanged; SPIKE_* and IT_* environment
// variables are passed through (Emscripten's getenv doesn't read process.env).
import path from 'node:path';

const [, , modPath, ...args] = process.argv;
const factory = (await import(path.resolve(modPath))).default;
await factory({
  arguments: args,
  preRun: [(M) => {
    M.FS.mkdir('/Users');
    M.FS.mount(M.FS.filesystems.NODEFS, { root: '/Users' }, '/Users');
    for (const [k, v] of Object.entries(process.env)) {
      if (k.startsWith('SPIKE_') || k.startsWith('IT_')) M.ENV[k] = v;
    }
  }],
  print: (s) => process.stdout.write(s + '\n'),
  printErr: (s) => process.stderr.write(s + '\n'),
});
// A hung run still writes its --cpu-prof profiles when interrupted.
process.on('SIGINT', () => process.exit(130));
