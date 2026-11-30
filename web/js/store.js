// The browser's Origin Private File System (OPFS): a private on-disk area per site. A day
// lives in tickmap/<day id>/: the shards' page files (written by the workers through
// synchronous access handles) plus the index and pyramids saved here, so reopening a day
// needs neither the original file nor a second pass.

export const opfsSupported = () => !!(navigator.storage && navigator.storage.getDirectory);

async function base(create = true) {
  const root = await navigator.storage.getDirectory();
  return root.getDirectoryHandle('tickmap', { create });
}

export async function dayDir(id, create = false) {
  return (await base(true)).getDirectoryHandle(id, { create });
}

export function dayIdFor(name, size, lastModified) {
  const slug = name.replace(/[^A-Za-z0-9._-]+/g, '_').slice(0, 60);
  return `${slug}-${size}-${lastModified || 0}`;
}

async function writeFile(dir, name, data) {
  const fh = await dir.getFileHandle(name, { create: true });
  if (fh.createWritable) {
    const w = await fh.createWritable();
    await w.write(data);
    await w.close();
    return true;
  }
  return false;  // Safari before 17: no async writer on the main thread
}

async function readFile(dir, name) {
  const fh = await dir.getFileHandle(name);
  return (await fh.getFile()).arrayBuffer();
}

// files: { name: ArrayBuffer | TypedArray }
export async function saveDay(id, meta, files) {
  const dir = await dayDir(id, true);
  for (const [name, data] of Object.entries(files)) {
    if (!(await writeFile(dir, name, data))) return false;
  }
  return writeFile(dir, 'meta.json', JSON.stringify(meta));
}

export async function loadDay(id, names) {
  const dir = await dayDir(id, false);
  const meta = JSON.parse(new TextDecoder().decode(await readFile(dir, 'meta.json')));
  const files = {};
  for (const n of names) files[n] = await readFile(dir, n);
  return { meta, files };
}

export async function listDays() {
  if (!opfsSupported()) return [];
  const out = [];
  try {
    const b = await base(true);
    for await (const [name, handle] of b.entries()) {
      if (handle.kind !== 'directory') continue;
      try {
        const meta = JSON.parse(new TextDecoder().decode(await readFile(handle, 'meta.json')));
        out.push({ id: name, meta });
      } catch { /* incomplete day: ignore */ }
    }
  } catch { /* storage blocked */ }
  return out.sort((a, b) => (b.meta.created || 0) - (a.meta.created || 0));
}

export async function deleteDay(id) {
  try { await (await base(true)).removeEntry(id, { recursive: true }); } catch { /* already gone */ }
}

export async function storageEstimate() {
  try { return await navigator.storage.estimate(); } catch { return null; }
}
