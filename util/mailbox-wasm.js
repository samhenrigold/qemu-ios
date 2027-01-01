// Emscripten tells a thread of a call for it by waking an Atomics.waitAsync, and sends no other notice while one is pending.
// WebKit loses such a wake-up now and then (docs/spikes/wasm/waitasync-lost.mjs), and the thread never hears of a call
// again. If no thread waits that way, Emscripten sends each notice as a message, which arrives.
addToLibrary({
  _emscripten_thread_mailbox_await: (thread) => {},
});
