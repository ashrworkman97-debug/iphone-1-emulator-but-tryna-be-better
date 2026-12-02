import assert from 'node:assert/strict';
import {test} from 'node:test';
import {WebcamCamera, CAMERA_WIDTH, CAMERA_HEIGHT, CAMERA_FPS} from '../camera.js';

function replaceGlobal(name, value) {
  const previous = Object.getOwnPropertyDescriptor(globalThis, name);
  Object.defineProperty(globalThis, name, {
    configurable:true, enumerable:true, writable:true, value
  });
  return () => {
    if (previous) Object.defineProperty(globalThis, name, previous);
    else delete globalThis[name];
  };
}

function makeHarness({resolvePermission} = {}) {
  let permissionCalls = 0;
  let request;
  const track = {
    stopped:false,
    stop() { this.stopped = true; },
    addEventListener() {}
  };
  const stream = {
    getTracks:() => [track],
    getVideoTracks:() => [track]
  };
  const frames = [], states = [], drawCalls = [];
  const video = {
    dataset:{}, videoWidth:640, videoHeight:480, readyState:4,
    muted:false, autoplay:false, playsInline:false, srcObject:null,
    async play() {}, pause() {},
    addEventListener() {}
  };
  const canvasContext = {
    drawImage(...args) { drawCalls.push(args); },
    getImageData() {
      return {data:new Uint8ClampedArray(CAMERA_WIDTH * CAMERA_HEIGHT * 4)};
    }
  };
  const restore = [
    replaceGlobal('isSecureContext', true),
    replaceGlobal('navigator', {mediaDevices:{
      getUserMedia(options) {
        permissionCalls++;
        request = options;
        return resolvePermission ? resolvePermission(stream) : Promise.resolve(stream);
      }
    }}),
    replaceGlobal('document', {createElement(name) {
      assert.equal(name, 'canvas');
      return {width:0,height:0,getContext:() => canvasContext};
    }}),
    replaceGlobal('requestAnimationFrame', () => 17),
    replaceGlobal('cancelAnimationFrame', () => {})
  ];
  const camera = new WebcamCamera(video, {
    onFrame:buffer => frames.push(buffer),
    onState:(connected,message) => states.push({connected,message})
  });
  return {
    camera, video, track, stream, frames, states, drawCalls,
    permissionCalls:() => permissionCalls,
    request:() => request,
    restore:() => restore.reverse().forEach(fn => fn())
  };
}

test('webcam permission is requested only when start is called', async () => {
  const h = makeHarness();
  try {
    assert.equal(h.permissionCalls(), 0);
    await h.camera.start();
    assert.equal(h.permissionCalls(), 1);
    assert.equal(h.request().audio, false);
    assert.equal(h.request().video.facingMode.ideal, 'environment');
    assert.equal(h.request().video.width.ideal, 1600);
    assert.equal(h.request().video.height.ideal, 1200);
    assert.equal(h.request().video.frameRate.ideal, CAMERA_FPS);
    assert.equal(h.camera.active, true);
    assert.equal(h.video.dataset.connected, 'true');
  } finally {
    h.camera.stop();
    h.restore();
  }
});

test('preview is 4:3 RGBA at the configured 24 fps sampling interval', async () => {
  const h = makeHarness();
  try {
    await h.camera.start();
    h.camera.pump(0);
    h.camera.pump(30);
    h.camera.pump(42);
    assert.equal(h.frames.length, 2);
    assert.equal(h.frames[0].byteLength, CAMERA_WIDTH * CAMERA_HEIGHT * 4);
    assert.equal(h.frames[1].byteLength, CAMERA_WIDTH * CAMERA_HEIGHT * 4);
    assert.equal(CAMERA_WIDTH / CAMERA_HEIGHT, 4 / 3);
    assert.equal(h.drawCalls.length, 2);
  } finally {
    h.camera.stop();
    h.restore();
  }
});

test('stop releases the media track and clears the preview source', async () => {
  const h = makeHarness();
  try {
    await h.camera.start();
    h.camera.stop();
    assert.equal(h.track.stopped, true);
    assert.equal(h.camera.active, false);
    assert.equal(h.video.srcObject, null);
    assert.equal(h.video.dataset.connected, 'false');
    assert.equal(h.frames.at(-1), null);
  } finally {
    h.camera.stop();
    h.restore();
  }
});

test('a permission prompt cancelled by stop cannot activate the webcam later', async () => {
  let releasePermission;
  const h = makeHarness({
    resolvePermission:() => new Promise(resolve => { releasePermission = resolve; })
  });
  try {
    const starting = h.camera.start();
    assert.equal(h.camera.busy, true);
    h.camera.stop('Permission request cancelled.');
    assert.equal(h.camera.busy, false);
    releasePermission(h.stream);
    await starting;
    assert.equal(h.track.stopped, true);
    assert.equal(h.camera.active, false);
    assert.equal(h.video.dataset.connected, 'false');
    assert.equal(h.states.some(state => state.connected), false);
  } finally {
    h.camera.stop();
    h.restore();
  }
});
