import test from 'node:test';
import assert from 'node:assert/strict';
import {validateIpaFile} from '../ipa-storage.js';

function fakeFile(name, bytes) {
  const blob = new Blob([Uint8Array.from(bytes)]);
  Object.defineProperty(blob, 'name', {value:name});
  return blob;
}

test('accepts a ZIP-based IPA with a standard local file header', async () => {
  const result = await validateIpaFile(fakeFile('TestApp.ipa', [0x50,0x4b,0x03,0x04,0x00]));
  assert.deepEqual(result, {name:'TestApp.ipa', size:5});
});

test('accepts case-insensitive IPA extensions and valid ZIP signatures', async () => {
  assert.equal((await validateIpaFile(fakeFile('APP.IPA', [0x50,0x4b,0x05,0x06]))).name, 'APP.IPA');
  assert.equal((await validateIpaFile(fakeFile('data.ipa', [0x50,0x4b,0x07,0x08]))).size, 4);
});

test('rejects a non-IPA filename', async () => {
  await assert.rejects(validateIpaFile(fakeFile('app.zip', [0x50,0x4b,0x03,0x04])), /\.ipa/);
});

test('rejects empty or too-short files', async () => {
  await assert.rejects(validateIpaFile(fakeFile('empty.ipa', [])), /empty|small/i);
});

test('rejects an IPA extension without a ZIP signature', async () => {
  await assert.rejects(validateIpaFile(fakeFile('not-really.ipa', [0x00,0x01,0x02,0x03])), /ZIP archive signature/i);
});
