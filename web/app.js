import {track} from './analytics.js';
import {acquireProfile, readCheckpoint, writeOwnedCheckpoint, clearCheckpoints, checkpointBytes, nandImageBytes, PROFILE_VERSION, LEGACY_PROFILE_VERSION, COMPATIBLE_PROFILE_VERSIONS} from './storage.js';
import {stageIpa, listStagedIpas, getStagedIpa, removeStagedIpa} from './ipa-storage.js';
import {WebcamCamera} from './camera.js';

const $ = id => document.getElementById(id);
const canvas = $('screen'), context = canvas.getContext('2d', {alpha:false});
const pixels = context.createImageData(320, 480);
const contacts = new Map(), keys = new Map(), pending = new Map();
let worker, sequence = 0, ready = false, paused = false, profileOwned = false;
let saving = false, liveSave = false, lastInput = 0, lastSave = 0, savedRecord = null, silent = false;
let startupRestoreRequested = false;
let serial = '', metrics = {}, captureMs = null, captureChunkMs = null, finalizeMs = null, startTime = 0;
let preparingOffline = false;
let audio = null, audioTime = 0;
const webcam = new WebcamCamera($('camera-preview'), {
  onFrame(buffer) {
    if (!ready || !worker) return;
    if (buffer) worker.postMessage({type:'camera-frame', buffer}, [buffer]);
    else worker.postMessage({type:'camera-clear'});
  },
  onState(connected, message) {
    $('camera-status').textContent = message;
    $('camera-connect').disabled = !ready || connected;
    $('camera-disconnect').disabled = !connected;
  }
});
function setProgress(percent) {
  const progress = $('progress');
  progress.setAttribute('aria-valuenow', String(percent));
  progress.querySelector('span').style.transform = `scaleX(${percent / 100})`;
  $('boot-percent').textContent = `${percent}%`;
}
const setStatus = message => {
  $('status').textContent = message;
  if (!ready && !$('boot-loader').hidden) {
    $('boot-label').textContent = message;
    $('progress').setAttribute('aria-valuetext', message);
  }
};
const describeError = error => error?.message || error?.name || String(error || 'Unknown error');
const queryCpi = Number.parseInt(new URLSearchParams(location.search).get('cpi'), 10);
const cpi = Number.isInteger(queryCpi) && queryCpi >= 1 && queryCpi <= 16 ? queryCpi : 1;

function call(type, fields = {}, transfer = []) {
  if (!worker) return Promise.reject(new Error('iPhone is not running'));
  const id = ++sequence;
  return new Promise((resolve, reject) => {
    pending.set(id, {resolve, reject});
    worker.postMessage({type, id, ...fields}, transfer);
  });
}
function controls() {
  document.querySelectorAll('[data-button]').forEach(button => { button.disabled = !ready || paused; });
  // Ordinary checkpoints own their captured bytes while the guest stays live.
  // Import/reset still serialize controls through the separate saving guard.
  $('pause').disabled = !ready || (saving && !liveSave);
  $('pause').textContent = paused ? 'Resume' : 'Pause';
  $('save').disabled = !ready || saving || !profileOwned;
  $('export').disabled = saving || (!ready && !savedRecord);
  $('import').disabled = !ready || saving || !profileOwned;
  $('reset').disabled = saving || !profileOwned;
  $('recover').disabled = saving || !profileOwned;
  $('offline').disabled = !ready || preparingOffline || !('serviceWorker' in navigator);
  $('storage').disabled = !ready || saving;
  $('nand-export').disabled = !ready || saving;
  $('camera-source').disabled = !ready || saving;
  $('camera-connect').disabled = !ready || webcam.busy;
  $('camera-disconnect').disabled = !webcam.busy;
  canvas.style.pointerEvents = ready && !paused ? '' : 'none';
}
function fail(error) {
  track('emulator failed', {error_type:error?.name || 'Error', startup:!ready});
  ready = false;
  canvas.dataset.ready = 'false'; document.body.dataset.ready = 'false';
  $('boot-loader').hidden = false;
  $('boot-loader').dataset.state = 'error';
  setStatus(describeError(error));
  webcam.stop('The emulator stopped. Webcam permission was released.');
  worker?.terminate();
  worker = null;
  for (const req of pending.values()) req.reject(new Error(describeError(error)));
  pending.clear();
  $('progress').hidden = true;
  $('retry').hidden = false; $('retry').disabled = false;
  $('recover').hidden = !savedRecord;
  $('start-fresh').hidden = !startupRestoreRequested;
  $('start-fresh').disabled = !startupRestoreRequested;
  controls();
}
function showRunning() {
  if (paused) setStatus('Paused. Your iPhone will wait here.');
  else if (!profileOwned) setStatus('Ready · browser saving is unavailable in this tab. Export keeps a backup.');
  else if (lastSave) setStatus(`Saved at ${new Date(lastSave).toLocaleTimeString([], {hour:'2-digit',minute:'2-digit'})}`);
  else setStatus('Ready. Your iPhone, just as you left it.');
}
function inputError(error) {
  setStatus(`Input could not be delivered: ${error.message}`);
  releaseInputs().catch(() => {});
}
function releaseInputs() {
  contacts.clear(); keys.clear();
  document.querySelectorAll('.pressed').forEach(button => button.classList.remove('pressed'));
  return ready ? call('release') : Promise.resolve();
}
async function start(recovery = null, options = {}) {
  const skipSavedRestore = Boolean(options.skipSavedRestore);
  startupRestoreRequested = false;
  track('emulator started', {recovery:Boolean(recovery), skip_saved_restore:skipSavedRestore});
  webcam.stop('The emulator is restarting. Webcam permission was released.');
  ready = false; paused = false;
  $('boot-loader').hidden = false;
  $('boot-loader').dataset.state = 'loading';
  $('start-fresh').hidden = true;
  $('start-fresh').disabled = true;
  worker?.terminate();
  for (const req of pending.values()) req.reject(new Error('Phone restarted'));
  pending.clear(); contacts.clear(); keys.clear();
  canvas.dataset.ready = 'false'; document.body.dataset.ready = 'false';
  controls(); $('progress').hidden = false; $('retry').hidden = true; $('recover').hidden = true;
  setProgress(0);
  setStatus('Downloading iPhone OS…');
  let checkpoint = null, nandImage = null;
  savedRecord = null;
  try {
    const candidate = recovery || await readCheckpoint();
    savedRecord = candidate;
    if (candidate) {
      const savedWhen = candidate.savedAt
        ? new Date(candidate.savedAt).toLocaleString()
        : 'an earlier session';
      const shouldRestore = !skipSavedRestore && window.confirm(
        `A saved iPhone snapshot is available from ${savedWhen}.\n\nLoad that saved session? Choose Cancel to boot a fresh iPhone. Your saved snapshot will be kept.`
      );
      if (shouldRestore) {
        startupRestoreRequested = true;
        if (!COMPATIBLE_PROFILE_VERSIONS.includes(candidate.version))
          throw new Error('This saved snapshot is from an incompatible emulator version. It has not been changed. Choose “Start fresh” to boot without loading it.');
        checkpoint = await checkpointBytes(candidate);
        nandImage = await nandImageBytes(candidate);
        if (candidate.version !== LEGACY_PROFILE_VERSION && !nandImage)
          throw new Error('This saved phone is missing its paired NAND image. The saved snapshot has been kept. Choose “Start fresh” to boot without it.');
        lastSave = candidate.savedAt || 0;
      } else {
        lastSave = 0;
        if (!skipSavedRestore) track('saved snapshot restore declined');
      }
    } else {
      lastSave = 0;
    }
  } catch (error) {
    if (startupRestoreRequested) { fail(error); return; }
    profileOwned = false;
  }
  const workerURL = new URL('./emu-worker.js', import.meta.url);
  // A diagnostic opt-out compares the same build's literal interpreter loop.
  if (new URLSearchParams(location.search).get('jit') === '0')
    workerURL.searchParams.set('jit', '0');
  worker = new Worker(workerURL);
  worker.onerror = event => fail(new Error(event.message || 'Emulator worker failed'));
  worker.onmessage = ({data:message}) => {
    if (message.type === 'audio') playAudio(message.rate, message.buffer);
    else if (message.type === 'camera-sensor-state') {
      if (webcam.active) {
        $('camera-status').textContent = message.active
          ? 'Webcam frames are feeding the powered MT9D112 sensor in parallel-stream mode. The S5L8900 CIF receiver and Camera Roll path are still unfinished.'
          : 'Webcam connected. Frames are stored by the MT9D112 sensor; iPhone OS has not enabled parallel sensor streaming yet.';
      }
    }
    else if (message.type === 'frame') {
      pixels.data.set(new Uint8Array(message.buffer));
      context.putImageData(pixels, 0, 0);
      canvas.dataset.frame = String(message.sequence);
      worker.postMessage({type:'recycle', buffer:message.buffer}, [message.buffer]);
    } else if (message.type === 'loading') {
      setStatus(message.message);
      if (message.total > 0) setProgress(Math.min(99, Math.floor(message.received / message.total * 100)));
    }
    else if (message.type === 'ready') {
      setProgress(100);
      ready = true; paused = false; lastInput = performance.now();
      $('boot-loader').hidden = true;
      document.querySelector('.companion').hidden = false;
      canvas.dataset.ready = 'true'; document.body.dataset.ready = 'true';
      $('progress').hidden = true;
      silent = Boolean(message.silent);
      document.querySelector('[data-toggle]').setAttribute('aria-pressed', String(silent));
      controls(); showRunning();
      track('emulator ready', {startup_ms:Math.round(performance.now() - startTime), restored:Boolean(message.restored)});
      startupRestoreRequested = false;
      window.dispatchEvent(new CustomEvent('iphone-ready', {detail:{startupMs:performance.now() - startTime, restored:Boolean(message.restored)}}));
    } else if (message.type === 'reply') {
      const req = pending.get(message.id); pending.delete(message.id);
      if (req) message.error ? req.reject(new Error(message.error)) : req.resolve(message);
    } else if (message.type === 'metrics') {
      metrics = message; serial = (serial + message.serial).slice(-16000);
      $('diagnostics').textContent = `${message.mips.toFixed(2)} M instructions/s\n` +
        `${message.fps.toFixed(1)} changed frames/s · ${message.guestRate.toFixed(2)}× guest time\n` +
        `Instruction ${message.cycles.toLocaleString()} · WASM heap ${(message.memory / 1048576).toFixed(0)} MiB\n` +
        `Snapshot capture: ${captureMs?.toFixed(0) || '—'} ms\n\n${serial}`;
    } else if (message.type === 'log') serial = (serial + message.message + '\n').slice(-16000);
    else if (message.type === 'fatal') {
      for (const req of pending.values()) req.reject(new Error(message.message));
      pending.clear(); fail(new Error(message.message));
    }
  };
  startTime = performance.now();
  try {
    const transfer = [];
    if (checkpoint) transfer.push(checkpoint);
    if (nandImage) transfer.push(nandImage);
    worker.postMessage({type:'start', cpi, checkpoint, nandImage}, transfer);
  } catch (error) {
    fail(error);
  }
}

// Browsers start audio only from a user gesture; the guest keeps running silently until then.
function unlockAudio() {
  const Context = window.AudioContext || window.webkitAudioContext;
  if (!audio && Context) audio = new Context({latencyHint:'interactive'});
  if (audio?.state === 'suspended') audio.resume().catch(() => {});
}
for (const type of ['pointerdown','keydown','touchend'])
  document.addEventListener(type, unlockAudio, {capture:true, passive:true});
function playAudio(rate, buffer) {
  if (!audio || audio.state !== 'running' || paused) return;
  const pcm = new Int16Array(buffer), frames = pcm.length >> 1;
  if (!frames || !rate) return;
  const out = audio.createBuffer(2, frames, rate);
  const left = out.getChannelData(0), right = out.getChannelData(1);
  for (let i = 0; i < frames; i++) { left[i] = pcm[2 * i] / 32768; right[i] = pcm[2 * i + 1] / 32768; }
  // Keep a short lead; when the guest falls behind real time, restart the queue rather than drift.
  const now = audio.currentTime;
  if (audioTime < now + 0.01 || audioTime > now + 0.5) audioTime = now + 0.04;
  const source = audio.createBufferSource();
  source.buffer = out; source.connect(audio.destination); source.start(audioTime);
  audioTime += frames / rate;
}

function point(event) {
  const rect = canvas.getBoundingClientRect();
  return {x:Math.max(0, Math.min(319, Math.floor((event.clientX - rect.left) * 320 / rect.width))),
    y:Math.max(0, Math.min(479, Math.floor((event.clientY - rect.top) * 480 / rect.height)))};
}
function sendContacts() {
  lastInput = performance.now();
  call('contacts', {contacts:[...contacts.values()]}).catch(inputError);
}
canvas.addEventListener('pointerdown', event => {
  if (!ready || paused || (event.pointerType === 'mouse' && event.button !== 0)) return;
  const used = new Set([...contacts.values()].map(c => c.id));
  const id = [1,2,3,4,5].find(n => !used.has(n));
  if (!id) return;
  contacts.set(event.pointerId, {id, ...point(event)});
  canvas.setPointerCapture(event.pointerId); sendContacts(); event.preventDefault();
  if (!canvas.dataset.analyticsInteracted) {
    canvas.dataset.analyticsInteracted = 'true';
    track('emulator interacted', {input_type:event.pointerType});
  }
});
canvas.addEventListener('pointermove', event => {
  const contact = contacts.get(event.pointerId);
  if (!contact || !ready || paused) return;
  Object.assign(contact, point(event)); sendContacts(); event.preventDefault();
});
function lift(event) {
  if (!contacts.delete(event.pointerId)) return;
  sendContacts(); event.preventDefault();
}
for (const event of ['pointerup','pointercancel','lostpointercapture']) canvas.addEventListener(event, lift);
function setButton(which, pressed) {
  if (!ready || paused) return;
  if (pressed || which === 4) track('phone control used', {control:['sleep_wake','home','volume_up','volume_down','silent'][which], ...(which === 4 ? {enabled:pressed} : {})});
  lastInput = performance.now();
  document.querySelector(`[data-button="${which}"]`)?.classList.toggle('pressed', pressed);
  call('button', {which, pressed}).catch(inputError);
}
function toggleSilent() {
  if (!ready || paused) return;
  silent = !silent;
  document.querySelector('[data-toggle]').setAttribute('aria-pressed', String(silent));
  setButton(4, silent);
}
document.querySelectorAll('[data-button]').forEach(button => {
  const which = Number(button.dataset.button);
  if (button.hasAttribute('data-toggle')) { button.addEventListener('click', toggleSilent); return; }
  button.addEventListener('pointerdown', event => {
    if (event.button !== 0) return;
    button.setPointerCapture(event.pointerId); setButton(which, true); event.preventDefault();
  });
  for (const type of ['pointerup','pointercancel','lostpointercapture'])
    button.addEventListener(type, () => setButton(which, false));
  button.addEventListener('click', event => {
    if (event.detail === 0) { setButton(which, true); setButton(which, false); }
  });
});
const keyButtons = new Map([['escape',1],['h',1],['p',0],['+',2],['=',2],['-',3],['_',3]]);
document.addEventListener('keydown', event => {
  if (event.repeat || event.ctrlKey || event.metaKey || event.altKey ||
      event.target.closest('input,textarea,[contenteditable="true"]')) return;
  const key = event.key.toLowerCase();
  if (key === 'm') { toggleSilent(); event.preventDefault(); return; }
  const which = keyButtons.get(key);
  if (which === undefined) return;
  keys.set(event.code, which); setButton(which, true); event.preventDefault();
});
document.addEventListener('keyup', event => {
  const which = keys.get(event.code);
  if (which === undefined) return;
  keys.delete(event.code); setButton(which, false); event.preventDefault();
});
window.addEventListener('blur', () => releaseInputs().catch(() => {}));

async function capture() {
  const result = await call('snapshot');
  captureMs = result.captureMs; captureChunkMs = result.maxChunkMs; finalizeMs = result.finalizeMs;
  if (!(result.buffer instanceof ArrayBuffer) ||
      !(result.nandBuffer instanceof ArrayBuffer))
    throw new Error('The emulator did not return a paired NAND image with its checkpoint');
  return {buffer:result.buffer, nandBuffer:result.nandBuffer};
}
async function save(manual = false) {
  if (!ready || saving || !profileOwned) return;
  if (!manual && (paused || contacts.size || keys.size || performance.now() - lastInput < 2000)) return;
  saving = true; liveSave = true; controls();
  let phase = 'input release';
  try {
    if (manual) await releaseInputs();
    const {idle} = await call('idle');
    if (!idle) { if (manual) setStatus('Finishing your last touch. Save again in a moment.'); return; }
    if (manual) setStatus('Saving your iPhone…');
    phase = 'snapshot capture';
    const {buffer, nandBuffer} = await capture();
    phase = 'browser storage write';
    lastSave = await writeOwnedCheckpoint(buffer, nandBuffer);
    track('phone saved', {manual});
    phase = 'browser storage read';
    savedRecord = await readCheckpoint(); showRunning();
    navigator.storage?.persist?.().catch(() => {});
  } catch (error) {
    track('phone save failed', {phase, manual, error_type:error?.name || 'Error'});
    console.error(`Save failed during ${phase}`, error?.name, error?.message, error);
    setStatus(`Save failed: ${describeError(error)}. Export a backup to keep this session.`);
  }
  finally { saving = false; liveSave = false; controls(); }
}

const BACKUP_MAGIC = [0x49,0x50,0x48,0x4f,0x4e,0x45,0x31,0x42]; // IPHONE1B
const MAX_BACKUP_BYTES = 512 * 1048576;
function backupHeader(snapshotSize, nandSize) {
  const bytes = new Uint8Array(24);
  bytes.set(BACKUP_MAGIC, 0);
  const view = new DataView(bytes.buffer);
  view.setUint32(8, 1, true);
  view.setUint32(12, 24, true);
  view.setUint32(16, snapshotSize, true);
  view.setUint32(20, nandSize, true);
  return bytes;
}
function parseBackup(buffer) {
  const bytes = new Uint8Array(buffer);
  if (bytes.length < 8 || !BACKUP_MAGIC.every((value,i) => bytes[i] === value))
    return {snapshot:buffer, nandImage:null};
  if (bytes.length < 24) throw new Error('Backup header is truncated');
  const view = new DataView(buffer);
  const version = view.getUint32(8, true), headerSize = view.getUint32(12, true);
  const snapshotSize = view.getUint32(16, true), nandSize = view.getUint32(20, true);
  const total = 24 + snapshotSize + nandSize;
  if (version !== 1 || headerSize !== 24 || !snapshotSize ||
      total !== buffer.byteLength || total > MAX_BACKUP_BYTES)
    throw new Error('Backup has invalid lengths or an unsupported format');
  return {
    snapshot:buffer.slice(24, 24 + snapshotSize),
    nandImage:nandSize ? buffer.slice(24 + snapshotSize) : null
  };
}
function makeBackup(snapshot, nandImage) {
  if (!(snapshot instanceof ArrayBuffer) || !snapshot.byteLength ||
      !(nandImage instanceof ArrayBuffer) && nandImage !== null)
    throw new Error('Backup is missing its machine checkpoint');
  const nandSize = nandImage?.byteLength || 0;
  const total = 24 + snapshot.byteLength + nandSize;
  if (snapshot.byteLength > 0xffffffff || nandSize > 0xffffffff ||
      total > MAX_BACKUP_BYTES)
    throw new Error('Backup exceeds the 512 MB export limit');
  return new Blob([backupHeader(snapshot.byteLength, nandSize), snapshot,
                   ...(nandImage ? [nandImage] : [])],
                  {type:'application/octet-stream'});
}

function download(blob, name) {
  const url = URL.createObjectURL(blob), a = document.createElement('a');
  a.href = url; a.download = name; a.click(); setTimeout(() => URL.revokeObjectURL(url), 30000);
}

let storageMode = 'friendly';
function setStorageMode(mode) {
  storageMode = mode === 'full' ? 'full' : 'friendly';
  const full = storageMode === 'full';
  $('storage-full-mode').setAttribute('aria-pressed', String(full));
  $('storage-friendly-mode').setAttribute('aria-pressed', String(!full));
  $('storage-full').hidden = !full;
  $('storage-friendly').hidden = full;
}
function formatStorageBytes(bytes) {
  if (bytes < 1024) return `${bytes} B`;
  if (bytes < 1048576) return `${(bytes / 1024).toFixed(1)} KB`;
  if (bytes < 1073741824) return `${(bytes / 1048576).toFixed(1)} MB`;
  return `${(bytes / 1073741824).toFixed(2)} GB`;
}
async function refreshIpaShelf() {
  const entries = await listStagedIpas();
  const list = $('ipa-list');
  list.replaceChildren();
  $('ipa-count').textContent = `${entries.length} IPA ${entries.length === 1 ? 'package' : 'packages'} stored in this browser.`;
  $('ipa-full-count').textContent = String(entries.length);
  $('ipa-empty').hidden = entries.length > 0;
  for (const entry of entries) {
    const item = document.createElement('li');
    item.className = 'ipa-list-item';
    const info = document.createElement('div');
    info.className = 'ipa-file-info';
    const name = document.createElement('strong');
    name.textContent = entry.name;
    const meta = document.createElement('span');
    meta.textContent = `${formatStorageBytes(entry.size)} · Added ${new Date(entry.savedAt).toLocaleString()}`;
    info.append(name, meta);
    const actions = document.createElement('div');
    actions.className = 'ipa-file-actions';
    const exportButton = document.createElement('button');
    exportButton.type = 'button';
    exportButton.className = 'text-button ipa-action';
    exportButton.textContent = 'Download';
    exportButton.addEventListener('click', async () => {
      try {
        const stored = await getStagedIpa(entry.id);
        if (!stored?.blob) throw new Error('The staged IPA is no longer available.');
        download(stored.blob, stored.name);
      } catch (error) {
        $('ipa-status').textContent = `Could not download ${entry.name}: ${describeError(error)}`;
      }
    });
    const deleteButton = document.createElement('button');
    deleteButton.type = 'button';
    deleteButton.className = 'text-button ipa-action';
    deleteButton.textContent = 'Remove';
    deleteButton.addEventListener('click', async () => {
      try {
        await removeStagedIpa(entry.id);
        await refreshIpaShelf();
        $('ipa-status').textContent = `${entry.name} was removed from browser storage.`;
      } catch (error) {
        $('ipa-status').textContent = `Could not remove ${entry.name}: ${describeError(error)}`;
      }
    });
    actions.append(exportButton, deleteButton);
    item.append(info, actions);
    list.append(item);
  }
}
async function addIpaFile(file) {
  if (!file) return;
  $('ipa-status').textContent = 'Checking the IPA archive…';
  $('ipa-dropzone').classList.remove('is-dragging');
  try {
    await stageIpa(file);
    await refreshIpaShelf();
    $('ipa-status').textContent = `${file.name} was saved in this browser. It is staged, not installed: guest filesystem installation is not connected yet.`;
    track('IPA staged');
  } catch (error) {
    $('ipa-status').textContent = `Could not stage this IPA: ${describeError(error)}`;
  }
}


$('camera-source').addEventListener('click', () => {
  const opening = $('camera-panel').hidden;
  $('camera-panel').hidden = !opening;
  $('camera-source').setAttribute('aria-expanded', String(opening));
});
$('camera-close').addEventListener('click', () => {
  $('camera-panel').hidden = true;
  $('camera-source').setAttribute('aria-expanded', 'false');
});
$('camera-connect').addEventListener('click', async () => {
  if (!ready || webcam.busy) return;
  $('camera-connect').disabled = true;
  $('camera-status').textContent = 'Waiting for browser camera permission…';
  try {
    const connection = webcam.start();
    $('camera-disconnect').disabled = !webcam.busy;
    await connection;
    if (webcam.active) track('webcam source connected');
  } catch (error) {
    $('camera-status').textContent = `Could not connect webcam: ${describeError(error)}`;
    $('camera-connect').disabled = !ready;
    track('webcam source failed', {error_type:error?.name || 'Error'});
  }
});
$('camera-disconnect').addEventListener('click', () => {
  webcam.stop();
  track('webcam source disconnected');
});

$('storage').addEventListener('click', async () => {
  const opening = $('storage-panel').hidden;
  $('storage-panel').hidden = !opening;
  $('storage').setAttribute('aria-expanded', String(opening));
  if (opening) {
    setStorageMode(storageMode);
    try { await refreshIpaShelf(); }
    catch (error) { $('ipa-status').textContent = `Browser storage is unavailable: ${describeError(error)}`; }
  }
});
$('nand-export').addEventListener('click', async () => {
  if (!ready || saving) return;
  saving = true; controls();
  try {
    setStatus('Reading the iPhone NAND image…');
    const {nandBuffer} = await capture();
    if (!(nandBuffer instanceof ArrayBuffer) || !nandBuffer.byteLength)
      throw new Error('The emulator returned an empty NAND image.');
    download(new Blob([nandBuffer], {type:'application/octet-stream'}),
      `iphone-nand-${new Date().toISOString().slice(0,10)}.bin`);
    track('raw NAND exported', {bytes:nandBuffer.byteLength});
    setStatus(`Raw NAND image downloaded (${formatStorageBytes(nandBuffer.byteLength)}).`);
  } catch (error) {
    setStatus(`NAND export failed: ${describeError(error)}`);
  } finally { saving = false; controls(); }
});
$('storage-close').addEventListener('click', () => {
  $('storage-panel').hidden = true;
  $('storage').setAttribute('aria-expanded', 'false');
});
$('storage-full-mode').addEventListener('click', () => setStorageMode('full'));
$('storage-friendly-mode').addEventListener('click', () => setStorageMode('friendly'));
$('ipa-input').addEventListener('change', event => {
  const file = event.target.files?.[0];
  event.target.value = '';
  addIpaFile(file);
});
const ipaDropzone = $('ipa-dropzone');
ipaDropzone.addEventListener('keydown', event => {
  if (event.target === ipaDropzone && (event.key === 'Enter' || event.key === ' ')) {
    event.preventDefault();
    $('ipa-input').click();
  }
});
ipaDropzone.addEventListener('dragover', event => {
  event.preventDefault();
  event.dataTransfer.dropEffect = 'copy';
  ipaDropzone.classList.add('is-dragging');
});
ipaDropzone.addEventListener('dragleave', event => {
  if (!event.relatedTarget || !ipaDropzone.contains(event.relatedTarget))
    ipaDropzone.classList.remove('is-dragging');
});
ipaDropzone.addEventListener('drop', event => {
  event.preventDefault();
  ipaDropzone.classList.remove('is-dragging');
  const files = [...(event.dataTransfer?.files || [])];
  if (files.length !== 1) {
    $('ipa-status').textContent = files.length ? 'Drop one IPA package at a time.' : 'No file was dropped.';
    return;
  }
  addIpaFile(files[0]);
});
window.addEventListener('dragover', event => event.preventDefault());
window.addEventListener('drop', event => event.preventDefault());
setStorageMode('friendly');

$('save').addEventListener('click', () => save(true));
// Updates wait for every phone tab to close, so a running guest keeps one
// matching shell/manifest/WASM bundle. Keep this notice separate from save status.
const updateNotice = document.createElement('p');
updateNotice.id = 'update-notice';
updateNotice.setAttribute('role', 'status');
updateNotice.hidden = true;
$('status').after(updateNotice);
const watchedRegistrations = new WeakSet();
function watchOfflineUpdates(registration) {
  const showUpdate = () => {
    if (!registration.waiting || !registration.active) return;
    updateNotice.textContent = 'Phone update ready. Save, close all phone tabs, then reopen to update.';
    updateNotice.hidden = false;
  };
  showUpdate();
  if (watchedRegistrations.has(registration)) return;
  watchedRegistrations.add(registration);
  const watchInstalling = () => {
    registration.installing?.addEventListener('statechange', showUpdate);
    showUpdate();
  };
  registration.addEventListener('updatefound', watchInstalling);
  watchInstalling();
}
async function checkOfflineUpdate() {
  if (!('serviceWorker' in navigator)) return;
  try {
    // Looking up an existing registration does not opt new visitors into offline
    // installation. Ignore registrations inherited from a parent application.
    const scope = new URL('./', location.href).href;
    const registration = await navigator.serviceWorker.getRegistration(scope);
    if (!registration || registration.scope !== scope) return;
    watchOfflineUpdates(registration);
    await registration.update();
  } catch {
    // Offline visits remain usable; the next connected visit checks again.
  }
}
checkOfflineUpdate();
$('offline').addEventListener('click', async () => {
  preparingOffline = true; controls();
  try {
    setStatus('Preparing your phone for offline visits…');
    const manifest = await (await fetch('manifest.json', {cache:'no-cache'})).json();
    const {assetBytes} = await import('./assets.js');
    for (const paths of [manifest.kernel, manifest.devicetree, manifest.snapshot || manifest.rootfs]) {
      await assetBytes(paths, bytes => setStatus(`Keeping your phone offline · ${(bytes / 1048576).toFixed(1)} MB`), manifest.assetSha256 || {});
    }
    const cache = await caches.open('iphone-1-assets-1a543a-v1');
    for (const path of [manifest.kernel, manifest.devicetree, manifest.snapshot || manifest.rootfs].flat())
      if (!await cache.match(new URL(path, location.href))) throw new Error('Browser storage could not retain all phone files');
    const registration = await navigator.serviceWorker.register('./service-worker.js');
    watchOfflineUpdates(registration);
    const candidate = registration.installing || registration.waiting || registration.active;
    if (!candidate) throw new Error('Offline installation did not start');
    if (!['installed','activated'].includes(candidate.state)) await new Promise((resolve, reject) => {
      candidate.addEventListener('statechange', () => {
        if (['installed','activated'].includes(candidate.state)) resolve();
        if (candidate.state === 'redundant') reject(new Error('Offline installation failed'));
      });
    });
    track('offline enabled');
    setStatus('Your phone is available offline. Save to keep your latest changes.');
  } catch (error) { track('offline setup failed', {error_type:error?.name || 'Error'}); setStatus(`Offline setup failed: ${describeError(error)}. Try again when connected.`); }
  finally { preparingOffline = false; controls(); }
});
$('export').addEventListener('click', async () => {
  saving = true; controls();
  try {
    let snapshot, nandImage;
    if (ready) ({buffer:snapshot, nandBuffer:nandImage} = await capture());
    else {
      if (!savedRecord) throw new Error('There is no saved phone to export');
      snapshot = await checkpointBytes(savedRecord);
      nandImage = await nandImageBytes(savedRecord);
    }
    const blob = makeBackup(snapshot, nandImage);
    download(blob, `iphone-${new Date().toISOString().slice(0,10)}.iphone`);
    track('backup exported');
    setStatus('Complete phone backup downloaded, including NAND flash.');
  } catch (error) { track('backup export failed', {error_type:error?.name || 'Error'}); setStatus(`Export failed: ${error.message}`); }
  finally { saving = false; controls(); }
});
$('pause').addEventListener('click', async () => {
  try {
    await releaseInputs(); paused = !paused;
    if (paused) { audio?.suspend().catch(() => {}); audioTime = 0; } else unlockAudio();
    await call('pause', {value:paused}); controls();
    track(paused ? 'emulator paused' : 'emulator resumed');
    paused ? setStatus('Paused. Your iPhone will wait here.') : showRunning();
  } catch (error) { fail(error); }
});
$('import').addEventListener('change', async event => {
  const file = event.target.files[0]; event.target.value = '';
  if (!file || !ready || !profileOwned) return;
  saving = true; controls();
  try {
    if (file.size > 512 * 1048576) throw new Error('Backup exceeds the 512 MB import limit');
    if (file.size > MAX_BACKUP_BYTES) throw new Error('Backup exceeds the 512 MB import limit');
    let fileBuffer = await file.arrayBuffer();
    if (new Uint8Array(fileBuffer)[0] === 0x1f && new Uint8Array(fileBuffer)[1] === 0x8b) {
      if (typeof DecompressionStream !== 'function')
        throw new Error('This browser cannot open compressed legacy saves');
      const reader = new Blob([fileBuffer]).stream().pipeThrough(new DecompressionStream('gzip')).getReader();
      const chunks = []; let length = 0;
      try { for (;;) {
        const {done,value} = await reader.read(); if (done) break;
        length += value.length;
        if (length > MAX_BACKUP_BYTES) throw new Error('Expanded backup exceeds the 512 MB import limit');
        chunks.push(value);
      } } finally { await reader.cancel(); }
      fileBuffer = await new Blob(chunks).arrayBuffer();
    }
    const parsed = parseBackup(fileBuffer);
    const buffer = parsed.snapshot, nandBuffer = parsed.nandImage;
    const approved = window.confirm(
      `Load the snapshot in “${file.name}”? This will replace the iPhone currently running. The current session will be backed up first.`
    );
    if (!approved) {
      setStatus('Import cancelled. Your running iPhone was not changed.');
      return;
    }
    await releaseInputs();
    const current = await capture();
    await writeOwnedCheckpoint(current.buffer, current.nandBuffer);
    const transfer = nandBuffer ? [buffer, nandBuffer] : [buffer];
    const restored = await call('restore', {buffer, nandBuffer}, transfer);
    silent = Boolean(restored.silent);
    document.querySelector('[data-toggle]').setAttribute('aria-pressed', String(silent));
    const updated = await capture();
    lastSave = await writeOwnedCheckpoint(updated.buffer, updated.nandBuffer);
    savedRecord = await readCheckpoint();
    track('backup imported');
    setStatus('Your backup is restored.');
  } catch (error) { track('backup import failed', {error_type:error?.name || 'Error'}); setStatus(`Import failed: ${describeError(error)}. Your previous save is retained.`); }
  finally { saving = false; controls(); }
});
$('reset').addEventListener('click', async () => {
  if (!profileOwned || !confirm('Reset this phone and delete its browser saves? Export first to keep a backup.')) return;
  saving = true; controls();
  try { await clearCheckpoints(); track('phone reset'); savedRecord = null; lastSave = 0; await start(); }
  catch (error) { fail(error); }
  finally { saving = false; controls(); }
});
$('retry').addEventListener('click', () => {
  track('emulator retry requested');
  start().catch(fail);
});
$('start-fresh').addEventListener('click', () => {
  track('saved snapshot bypassed after restore failure');
  start(null, {skipSavedRestore:true}).catch(fail);
});
window.addEventListener('pagehide', () => webcam.stop('Page closed. Webcam permission was released.'), {once:true});
$('recover').addEventListener('click', async () => {
  try {
    const previous = await readCheckpoint('previous');
    if (!previous) throw new Error('There is no earlier saved checkpoint. Export the current save before resetting.');
    track('previous save restored');
    await start(previous);
  } catch (error) { fail(error); }
});
setInterval(() => save(false), 30000);
document.addEventListener('visibilitychange', () => {
  if (document.hidden) webcam.stop('Page hidden. Webcam permission was released.');
  if (!ready) return;
  releaseInputs().catch(() => {});
  if (document.hidden) { save(false); call('pause', {value:true}).catch(() => {}); }
  else call('pause', {value:paused}).catch(fail);
});
window.iphone = {get ready() { return ready; }, get paused() { return paused; }, get cameraConnected() { return webcam.active; },
  get metrics() { return {...metrics, captureMs, captureChunkMs, finalizeMs}; }, get profileOwned() { return profileOwned; },
  get savedAt() { return lastSave; }};
try { profileOwned = await acquireProfile(); } catch { profileOwned = false; }
start().catch(fail);
