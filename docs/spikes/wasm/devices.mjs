// The devices a server has, and which of them the page shows: #device=ID in its address, or else the first one.
export const address = () => new URLSearchParams(location.hash.slice(1));
export const nameOf = ({ name, os }) => `${name}, ${os}`;
export const kindOf = ({ name }) => name.split(' ')[0];

const version = (os) => os.split('.').map(Number);
const newer = (a, b) => version(a).reduce((found, part, i) => found || part - (version(b)[i] ?? 0), 0) > 0;
const byVersion = (a, b) => newer(a.os, b.os) - newer(b.os, a.os);

// Another device is another page, loaded through /again so that this one's memory is gone. What has to be done before.
export const leaving = { first: async () => {} };
export async function goTo({ id }, more = {}) {
  await leaving.first();
  location.replace(`/again#${new URLSearchParams({ device: id, ...more })}`);
}

export async function fetchManifest() {
  const id = address().get('device');
  addEventListener('hashchange', async () => {
    if (address().get('device') === id) return;
    await leaving.first();
    location.replace(`/again${location.hash}`);
  });
  const reply = id && await fetch(`/${encodeURIComponent(id)}/manifest.json`);
  return (reply?.ok ? reply : await fetch('/manifest.json')).json();
}

// The browser cuts a long name at its end, where the version is. So a short one covers the choice where there's little room.
export function devicePicker(device, devices) {
  const box = document.createElement('div'), shown = document.createElement('button'), picker = document.createElement('select');
  box.id = 'devices';
  Object.assign(shown, { type: 'button', tabIndex: -1, ariaHidden: true });
  shown.textContent = `${kindOf(device)} ${device.os}`;
  picker.ariaLabel = 'Device';
  picker.append(...devices.toSorted(byVersion).map((d) => new Option(nameOf(d), d.id, d.id === device.id, d.id === device.id)));
  picker.onchange = () => goTo({ id: picker.value });
  box.append(shown, picker);
  return box;
}

// Those with an App Store besides the one shown, the oldest first.
export const othersWithApps = (device, devices) => devices.filter((d) => d.install && d.id !== device.id)
  .sort(byVersion);
export const newest = (device, devices) => othersWithApps(device, devices).findLast((d) => newer(d.os, device.os));
export const whyNot = (app, device, needed) => (app.min_os && newer(app.min_os, device.os) ? `Needs iOS ${app.min_os}` : `Needs ${needed.name}`);
