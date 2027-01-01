// SPIKE_RECORD=SECONDS, for record.sh: installs and opens each of the page's apps, taps about in it that long, and ends
// the run, which saves the blocks (IT_TB_RECORD). With a set for Home given (IT_TB_PRELOAD) it is the app that is recorded,
// from its launch on; without, it is Home, and the iPod's own apps are opened too.
const wait = (ms) => new Promise((done) => setTimeout(done, ms));
const START = 9000;  // from a launch to the app's first own screen
const OWN = ['com.apple.Preferences', 'com.apple.mobilenotes', 'com.apple.mobilesafari', 'com.apple.mobileslideshow-Photos', 'com.apple.mobileipod-MediaPlayer'];
const SPOTS = [[160, 240], [160, 330], [160, 414], [80, 240], [240, 240], [160, 150], [40, 440], [280, 40]];

export async function record(guest, { apps, env }, log, nand) {
  const live = (op, x = 0, y = 0) => guest.M._spike_live(op.charCodeAt(0), op.charCodeAt(1) || 0, x, y);
  const tap = async (x, y) => {
    live('d', x, y);
    await wait(90);
    live('u', x, y);
  };
  const swipe = async (from, to) => {
    live('d', from, 240);
    for (let i = 1; i <= 12; i++) {
      await wait(16);
      live('m', Math.round(from + (to - from) * i / 12), 240);
    }
    live('u', to, 240);
    await wait(1200);
  };
  const home = async () => {
    live('hd');
    await wait(120);
    live('hu');
    await wait(2500);
  };
  const tool = new Uint8Array(await (await fetch(`/f${env.IT_INSTALL}`)).arrayBuffer());
  for (const app of apps) {
    const stream = guest.newStream(), open = () => guest.agent(`launch ${app.bundle}`);
    await guest.agent(`dlicon add ${stream}`);
    await guest.install(stream, async () => (await fetch(`/f${encodeURI(app.file)}`)).blob(), tool);
    await wait(2000);
    for (const [from, to] of [[280, 40], [40, 280], [280, 40]]) await swipe(from, to);
    if (env.IT_TB_PRELOAD) {
      live('f');
      nand.read.clear();
    }
    await open();
    await wait(START);
    for (let i = 0, end = performance.now() + env.SPIKE_RECORD * 1000; performance.now() < end; i++) {
      await tap(...SPOTS[i % SPOTS.length]);
      await wait(1200);
      if (i % 4 === 3 && !(await guest.agent('frontmost')).startsWith(app.bundle)) await open();
    }
    log(`page: recorded ${app.bundle}, in front at the end: ${(await guest.agent('frontmost')).split('\n')[0]}`);
    await home();
  }
  for (const bundle of env.IT_TB_PRELOAD ? [] : OWN) {
    await guest.agent(`launch ${bundle}`).catch((e) => log(`page: not recorded: ${e.message}`));
    await wait(3000);
    for (const [x, y] of SPOTS.slice(0, 3)) {
      await tap(x, y);
      await wait(1000);
    }
    await home();
  }
  await swipe(40, 280);
  live('e');
}
