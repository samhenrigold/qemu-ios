// What a kept device (keep.mjs) has to come from: a build and a saved state, by what is in them, so that a copy does.
import { createHash } from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';

export const hashOf = (...files) => files.reduce((hash, file) => hash.update(fs.readFileSync(file)), createHash('sha256')).digest('hex');

// saves-as.wasm beside the build is an older one whose kept devices it takes, and which takes its: see the README for when.
// takes-NAME.wasm are older ones whose kept devices go on in this build, each over the Home state it came from.
export function keepsOf(build) {
  const savesAs = ['saves-as.wasm', 'qemu-system-arm.wasm'].map((name) => path.join(build, name)).find((file) => fs.existsSync(file));
  const takes = fs.readdirSync(build).filter((f) => /^takes-.*\.wasm$/.test(f)).map((f) => path.join(build, f));
  return {
    identity: ({ state }) => hashOf(savesAs, ...(state ? [state] : [])),
    // homes: every Home state served for the device, each { state, at }.
    goesOn: (homes) => Object.fromEntries(homes.filter((d) => d.state).flatMap((d) => takes.map((wasm) => [hashOf(wasm, d.state), `/${d.at}/manifest.json`]))),
  };
}
