// What run-chrome.mjs and site/make.mjs, which both serve the page its devices, have in common.
import { createHash } from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';

export const hashOf = (...files) => files.reduce((hash, file) => hash.update(fs.readFileSync(file)), createHash('sha256')).digest('hex');

// What a kept device (keep.mjs) has to come from: this build and its saved state, by what is in them, so that a copy does.
// saves-as.wasm beside the build is an older one whose kept devices it takes, and which takes its: see the README for when.
// takes-NAME.wasm are older ones whose kept devices go on in this build, each over the Home state it came from. So do
// those of saves-as.wasm, where the Home state is a newer one now.
export function keepsOf(build) {
  const savesAs = ['saves-as.wasm', 'qemu-system-arm.wasm'].map((name) => path.join(build, name)).find((file) => fs.existsSync(file));
  const takes = fs.readdirSync(build).filter((f) => /^(takes-.*|saves-as)\.wasm$/.test(f)).map((f) => path.join(build, f));
  const identity = ({ state }) => hashOf(savesAs, ...(state ? [state] : []));
  // homes: every Home state served, each { device, state, at }.
  const goesOn = (now, homes) => Object.fromEntries(homes.filter((d) => d.device.id === now.device.id && d.state).flatMap((d) => takes.map((wasm) => [hashOf(wasm, d.state), `/${d.at}/manifest.json`])).filter(([whose]) => whose !== identity(now)));
  return { identity, goesOn, savesAs: hashOf(savesAs), reads: [savesAs, ...takes].map((wasm) => hashOf(wasm)) };
}

// A device's arguments with its network cards, and whether it has any.
export function online(args) {
  const machine = args.indexOf('-M') + 1, wifi = !args[machine].includes(',wifi=off');  // a state without the card (machine.py) stays without a network
  const edge = args[machine].startsWith('iPhone-2G');  // its modem's own line, which no saved state knows of
  const more = [...(wifi ? ['-netdev', 'user,id=wifi0'] : []), ...(edge ? ['-netdev', 'user,id=cell0'] : [])];
  return { args: [...args.map((arg, i) => (i === machine && wifi ? `${arg.replace(',wifi=on', '')},wifi=on` : arg)), ...more], any: wifi || edge };
}
