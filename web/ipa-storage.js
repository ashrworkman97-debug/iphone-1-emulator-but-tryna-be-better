const DB_NAME = 'iphone-1-ipa-shelf';
const DB_VERSION = 1;
const STORE = 'packages';

let databasePromise;

function openDatabase() {
  if (databasePromise) return databasePromise;
  const opening = new Promise((resolve, reject) => {
    if (!globalThis.indexedDB) {
      reject(new Error('This browser does not support local package storage.'));
      return;
    }
    const request = indexedDB.open(DB_NAME, DB_VERSION);
    request.onupgradeneeded = () => {
      const db = request.result;
      if (!db.objectStoreNames.contains(STORE))
        db.createObjectStore(STORE, {keyPath:'id', autoIncrement:true});
    };
    request.onsuccess = () => {
      const db = request.result;
      db.onversionchange = () => db.close();
      resolve(db);
    };
    request.onerror = () => reject(request.error || new Error('Could not open local package storage.'));
    request.onblocked = () => reject(new Error('Package storage is busy in another tab. Close older emulator tabs and retry.'));
  });
  databasePromise = opening;
  opening.catch(() => { if (databasePromise === opening) databasePromise = null; });
  return opening;
}

/** Check the filename and ZIP signature without extracting or executing anything. */
export async function validateIpaFile(file) {
  if (!file || typeof file.name !== 'string' || !/\.ipa$/i.test(file.name))
    throw new Error('Choose a file ending in .ipa.');
  if (!Number.isSafeInteger(file.size) || file.size < 4 || typeof file.slice !== 'function')
    throw new Error('The IPA file is empty or too small to be a valid archive.');
  const signature = new Uint8Array(await file.slice(0, 4).arrayBuffer());
  const zipHeader = signature.length === 4 && signature[0] === 0x50 && signature[1] === 0x4b &&
    ((signature[2] === 0x03 && signature[3] === 0x04) ||
     (signature[2] === 0x05 && signature[3] === 0x06) ||
     (signature[2] === 0x07 && signature[3] === 0x08));
  if (!zipHeader) throw new Error('This .ipa does not begin with a ZIP archive signature.');
  return {name:file.name, size:file.size};
}

export async function stageIpa(file) {
  await validateIpaFile(file);
  const db = await openDatabase();
  return new Promise((resolve, reject) => {
    const tx = db.transaction(STORE, 'readwrite');
    const record = {
      name:file.name,
      size:file.size,
      type:'application/octet-stream',
      savedAt:Date.now(),
      blob:file.slice(0, file.size, 'application/octet-stream')
    };
    const request = tx.objectStore(STORE).add(record);
    let id;
    request.onsuccess = () => { id = request.result; };
    request.onerror = () => reject(request.error || new Error('Could not save the IPA.'));
    tx.oncomplete = () => resolve(id);
    tx.onabort = () => reject(tx.error || new Error('The browser could not save this IPA. Check available storage.'));
    tx.onerror = () => reject(tx.error || new Error('The browser could not save this IPA.'));
  });
}

export async function listStagedIpas() {
  const db = await openDatabase();
  return new Promise((resolve, reject) => {
    const tx = db.transaction(STORE, 'readonly');
    const request = tx.objectStore(STORE).getAll();
    let entries = [];
    request.onsuccess = () => {
      entries = request.result.map(({id, name, size, savedAt}) => ({id, name, size, savedAt}));
    };
    request.onerror = () => reject(request.error || new Error('Could not list staged IPA packages.'));
    tx.oncomplete = () => {
      entries.sort((a, b) => b.savedAt - a.savedAt || b.id - a.id);
      resolve(entries);
    };
    tx.onerror = () => reject(tx.error || new Error('Could not read staged IPA packages.'));
  });
}

export async function getStagedIpa(id) {
  const db = await openDatabase();
  return new Promise((resolve, reject) => {
    const tx = db.transaction(STORE, 'readonly');
    const request = tx.objectStore(STORE).get(id);
    request.onsuccess = () => resolve(request.result || null);
    request.onerror = () => reject(request.error || new Error('Could not open the staged IPA.'));
  });
}

export async function removeStagedIpa(id) {
  const db = await openDatabase();
  return new Promise((resolve, reject) => {
    const tx = db.transaction(STORE, 'readwrite');
    tx.objectStore(STORE).delete(id);
    tx.oncomplete = () => resolve();
    tx.onabort = () => reject(tx.error || new Error('Could not remove the staged IPA.'));
    tx.onerror = () => reject(tx.error || new Error('Could not remove the staged IPA.'));
  });
}
