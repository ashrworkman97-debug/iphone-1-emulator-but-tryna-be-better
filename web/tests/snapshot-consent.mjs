import {chromium} from 'playwright';
import assert from 'node:assert/strict';

const baseURL = process.env.BASE_URL || 'http://localhost:8080';
const browser = await chromium.launch({
  executablePath:process.env.CHROME_PATH || '/usr/bin/google-chrome',
  args:['--no-sandbox','--disable-dev-shm-usage']
});

async function runCase(approveRestore) {
  const context = await browser.newContext();
  await context.addInitScript(approve => {
    window.snapshotConfirmations = [];
    window.snapshotStarts = [];
    window.confirm = message => {
      window.snapshotConfirmations.push(String(message));
      return approve;
    };
    window.Worker = class {
      constructor(url) { this.url = String(url); this.onmessage = null; this.onerror = null; }
      postMessage(message) {
        if (message.type !== 'start') return;
        const start = {
          checkpointBytes:message.checkpoint?.byteLength || 0,
          nandBytes:message.nandImage?.byteLength || 0
        };
        window.snapshotStarts.push(start);
        queueMicrotask(() => {
          if (approve && start.checkpointBytes && window.snapshotStarts.length === 1) {
            this.onmessage?.({data:{
              type:'fatal',
              message:'snapshot machine layout does not match this machine (RAM size/base, NOR size, or the stub windows differ)'
            }});
          } else {
            this.onmessage?.({data:{
              type:'ready',
              restored:Boolean(start.checkpointBytes),
              silent:false
            }});
          }
        });
      }
      terminate() {}
    };
  }, approveRestore);

  const page = await context.newPage();
  try {
    // Seed the real IndexedDB store on this origin before loading app.js.
    await page.goto(new URL('/manifest.json', baseURL).href);
    const savedAt = await page.evaluate(async () => {
      const db = await new Promise((resolve,reject) => {
        const request = indexedDB.open('iphone-1', 1);
        request.onupgradeneeded = () => request.result.createObjectStore('checkpoints');
        request.onsuccess = () => resolve(request.result);
        request.onerror = () => reject(request.error);
      });
      const savedAt = Date.now() - 60000;
      const record = {
        version:'m68-1a543a-snapshot49',
        savedAt,
        size:4,
        storedSize:4,
        nandSize:4,
        encoding:'raw',
        data:new Blob([new Uint8Array([1,2,3,4])]),
        nandData:new Blob([new Uint8Array([5,6,7,8])])
      };
      await new Promise((resolve,reject) => {
        const tx = db.transaction('checkpoints','readwrite');
        tx.objectStore('checkpoints').put(record,'current');
        tx.oncomplete = resolve;
        tx.onabort = () => reject(tx.error || new Error('seed transaction aborted'));
      });
      db.close();
      return savedAt;
    });

    await page.goto(baseURL);
    await page.waitForFunction(() => window.snapshotStarts?.length > 0);
    if (approveRestore) await page.locator('#start-fresh').waitFor({state:'visible'});
    else await page.waitForFunction(() => window.iphone?.ready);
    assert.equal(await page.locator('#start-fresh').isVisible(), approveRestore);

    const confirmations = await page.evaluate(() => window.snapshotConfirmations);
    assert.equal(confirmations.length, 1, 'saved snapshot must ask exactly once before loading');
    assert.match(confirmations[0], /Load that saved session/);
    assert.match(confirmations[0], /saved snapshot will be kept/);

    const first = await page.evaluate(() => window.snapshotStarts[0]);
    if (!approveRestore) {
      assert.deepEqual(first, {checkpointBytes:0,nandBytes:0},
        'Cancel must boot without passing the saved checkpoint or NAND to the worker');
      await page.waitForFunction(() => window.iphone?.ready);
    } else {
      assert.deepEqual(first, {checkpointBytes:4,nandBytes:4},
        'Approve must pass the paired checkpoint and NAND image together');
      assert.match(await page.locator('#boot-label').textContent(), /snapshot machine layout/);
      await page.getByRole('button',{name:'Start fresh (keep saved snapshot)'}).waitFor({state:'visible'});
      await page.locator('#start-fresh').click();
      await page.waitForFunction(() => window.iphone?.ready);
      const starts = await page.evaluate(() => window.snapshotStarts);
      assert.deepEqual(starts[1], {checkpointBytes:0,nandBytes:0},
        'Start fresh must bypass the failed snapshot while leaving the save available');
      assert.equal((await page.evaluate(() => window.snapshotConfirmations)).length, 1,
        'the deliberate Start fresh action must not prompt to load the same failed save again');
    }

    const remaining = await page.evaluate(async () => {
      const storage = await import('./storage.js');
      const record = await storage.readCheckpoint();
      return {
        savedAt:record?.savedAt,
        checkpointSize:record?.data?.size,
        nandSize:record?.nandSize,
        nandBytes:record?.nandData?.size
      };
    });
    assert.deepEqual(remaining, {
      savedAt,
      checkpointSize:4,
      nandSize:4,
      nandBytes:4
    }, 'declining or bypassing a snapshot must not delete or alter the stored save');
  } finally {
    await context.close();
  }
}

try {
  await runCase(false);
  console.log('PASS saved snapshot decline starts clean and preserves the save');
  await runCase(true);
  console.log('PASS approved snapshot restore is explicit and geometry failure offers safe fresh boot');
} finally {
  await browser.close();
}
