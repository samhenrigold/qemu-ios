import { collectGarbage } from './collect.mjs';

// Plays the ring that audio/webaudio.c fills: two 32-bit words, the frames written so far and whether the guest's stream
// is on, then 16-bit stereo frames. A stream starts once `lead` frames wait. A stream that runs dry is a dropout, and
// waits for `lead` frames again. One that has gathered more than `most`, after a stall or before the user gesture that
// starts the page's audio, jumps to `lead` behind the newest: the delay never grows past `most`.
// shortcut: the sound card's clock and the guest's differ a little, which ends in a jump or a dropout every so many
// minutes; resample by that difference if it is heard on real hardware.
export class Ring {
  constructor({ memory, at, frames, lead, most }) {
    this.state = new Int32Array(memory, at, 2);
    this.samples = new Int16Array(memory, at + 8, frames * 2);
    Object.assign(this, { frames, lead, most, read: Atomics.load(this.state, 0), on: false, level: 0, dropouts: 0, skipped: 0 });
  }

  // Fills both channels and returns how many frames came from the guest.
  pull(left, right) {
    const written = Atomics.load(this.state, 0), ending = !Atomics.load(this.state, 1);
    this.ending = ending;
    this.level = (written - this.read) | 0;
    if (this.level > this.most) {
      this.skipped += this.level - this.lead;
      this.read = (written - this.lead) | 0;
      this.level = this.lead;
    }
    this.on ||= this.level >= this.lead || (ending && this.level > 0);
    const n = this.on ? Math.min(this.level, left.length) : 0;
    for (let i = 0; i < n; i++) {
      const at = ((this.read + i) & (this.frames - 1)) * 2;
      left[i] = this.samples[at] / 32768;
      right[i] = this.samples[at + 1] / 32768;
    }
    left.fill(0, n);
    right.fill(0, n);
    if (this.on && n < left.length) {
      this.on = false;
      if (!ending) this.dropouts++;
    }
    this.read = (this.read + n) | 0;
    return n;
  }
}

const REPORT_BLOCKS = 64;

registerProcessor('ring', class extends AudioWorkletProcessor {
  constructor({ processorOptions }) {
    super();
    this.ring = new Ring(processorOptions);
    this.port.onmessage = collectGarbage;
    this.report = processorOptions.report && { blocks: [], samples: [] };
  }

  process(_, [[left, right]]) {
    const { ring, report } = this;
    const n = ring.pull(left, right);
    if (report) {
      report.blocks.push([Date.now(), ring.read, n, ring.level, ring.dropouts, ring.skipped, ring.ending]);
      for (let i = 0; i < left.length; i++) report.samples.push(left[i] * 32768, right[i] * 32768);
      if (report.blocks.length === REPORT_BLOCKS) {
        this.port.postMessage({ blocks: report.blocks, samples: Int16Array.from(report.samples) });
        this.report = { blocks: [], samples: [] };
      }
    }
    return true;
  }
});
