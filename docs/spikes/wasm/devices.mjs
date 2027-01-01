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

// Under each kind of device its versions. A short name covers the choice.
export function devicePicker(device, devices) {
  const box = document.createElement('div'), shown = document.createElement('span'), picker = document.createElement('select');
  Object.assign(box, { id: 'devices', className: 'pill', hidden: devices.length < 2 });
  shown.ariaHidden = true;
  shown.textContent = `${kindOf(device)} ${device.os}`;
  picker.ariaLabel = 'Device';
  const kinds = Map.groupBy(devices.toSorted(byVersion), ({ name }) => name);
  picker.append(...[...kinds].map(([label, those]) => {
    const group = Object.assign(document.createElement('optgroup'), { label });
    group.append(...those.map(({ id, os }) => new Option(`${version(os)[0] < 4 ? 'iPhone OS' : 'iOS'} ${os}`, id, id === device.id, id === device.id)));
    return group;
  }));
  picker.onchange = () => goTo({ id: picker.value });
  box.append(shown, picker);
  return box;
}

// Those with an App Store besides the one shown, the oldest first.
export const othersWithApps = (device, devices) => devices.filter((d) => d.install && d.id !== device.id)
  .sort(byVersion);
export const newest = (device, devices) => othersWithApps(device, devices).findLast((d) => newer(d.os, device.os));
export const whyNot = (app, device, needed) => (app.min_os && newer(app.min_os, device.os) ? `Needs iOS ${app.min_os}` : `Needs ${needed.name}`);
