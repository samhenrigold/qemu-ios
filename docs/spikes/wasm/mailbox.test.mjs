// A thread hears of every call proxied to it although the browser loses wake-ups of Atomics.waitAsync (util/mailbox-wasm.js).
// Builds a small program as the emulator is built, with emcc from PATH or deps.sh's emsdk, and loses every third one on purpose.
import { execFileSync, spawnSync } from 'node:child_process';
import { existsSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { homedir, tmpdir } from 'node:os';
import path from 'node:path';
import test from 'node:test';
import assert from 'node:assert/strict';

const emcc = [`${process.env.ROOT ?? `${homedir()}/Developer/wasm-deps.noindex`}/emsdk/upstream/emscripten/emcc`].find(existsSync) ?? 'emcc';
const library = path.join(import.meta.dirname, '../../../util/mailbox-wasm.js');
const program = `
#include <emscripten.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
static _Atomic unsigned done;
static void job(void *arg) { done++; emscripten_futex_wake(&done, 1); }
static void *listen(void *arg) { emscripten_exit_with_live_runtime(); }
int main(void)
{
    pthread_t thread;
    em_proxying_queue *queue = em_proxying_queue_create();
    pthread_create(&thread, NULL, listen, NULL);
    for (unsigned i = 0; i < 200; i++) {
        emscripten_proxy_async(queue, thread, job, NULL);
        while (done == i) {
            if (emscripten_futex_wait(&done, i, 5000) == -ETIMEDOUT) {
                printf("lost after %u\\n", i);
                exit(1);
            }
        }
    }
    printf("all arrived\\n");
    exit(0);
}`;
const loseWakeups = `
if (Atomics.waitAsync) {
  const waitAsync = Atomics.waitAsync;
  let waits = 0;
  Atomics.waitAsync = (...a) => (++waits % 3 ? waitAsync(...a) : { async: true, value: new Promise(() => {}) });
}`;

test('every proxied call arrives', { skip: spawnSync(emcc, ['--version']).error && 'no emcc' }, () => {
  const dir = mkdtempSync(path.join(tmpdir(), 'mailbox-'));
  try {
    writeFileSync(`${dir}/a.c`, `#include <errno.h>\n${program}`);
    writeFileSync(`${dir}/lose.js`, loseWakeups);
    execFileSync(emcc, ['-O3', '-sMEMORY64=2', '-sEXPORT_ES6', '-pthread', '-sPROXY_TO_PTHREAD', '-sEXIT_RUNTIME', '--pre-js', `${dir}/lose.js`,
      ...(process.env.WITHOUT_FIX ? [] : ['--js-library', library]), `${dir}/a.c`, '-o', `${dir}/a.mjs`], { stdio: 'inherit' });
    writeFileSync(`${dir}/run.mjs`, "import start from './a.mjs'; await start();");
    const run = spawnSync('node', [`${dir}/run.mjs`], { encoding: 'utf8', timeout: 30000 });
    assert.match(run.stdout + run.stderr, /all arrived/);
  } finally {
    rmSync(dir, { recursive: true });
  }
});
