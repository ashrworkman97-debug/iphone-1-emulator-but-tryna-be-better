/* Browser camera input for the original-iPhone emulator.
 * Permission is requested only after the user presses Connect webcam.
 * The host preview is cropped to 4:3 and sampled at the MT9D112's documented
 * 24 fps preview rate. This is a 320 x 240 preview feed, not a 2 MP still.
 */
export const CAMERA_WIDTH = 320;
export const CAMERA_HEIGHT = 240;
export const CAMERA_FPS = 24;
const FRAME_INTERVAL_MS = 1000 / CAMERA_FPS;

export class WebcamCamera {
  constructor(video, {onFrame = () => {}, onState = () => {}} = {}) {
    if (!video) throw new TypeError('A preview video element is required');
    this.video = video;
    this.onFrame = onFrame;
    this.onState = onState;
    this.canvas = document.createElement('canvas');
    this.canvas.width = CAMERA_WIDTH;
    this.canvas.height = CAMERA_HEIGHT;
    this.context = this.canvas.getContext('2d', {willReadFrequently:true});
    if (!this.context) throw new Error('The browser could not create a camera frame buffer');
    this.stream = null;
    this.running = false;
    this.pending = false;
    this.generation = 0;
    this.frameRequest = 0;
    this.lastFrameAt = -Infinity;
    this.video.dataset.connected = 'false';
  }

  get active() {
    return this.running;
  }

  get busy() {
    return this.running || this.pending;
  }

  async start() {
    if (this.busy) return;
    if (!globalThis.isSecureContext) {
      throw new Error('Webcam access requires HTTPS or localhost.');
    }
    const media = globalThis.navigator?.mediaDevices;
    if (!media?.getUserMedia) {
      throw new Error('This browser does not provide webcam access.');
    }

    const generation = ++this.generation;
    this.pending = true;
    let stream = null;
    try {
      stream = await media.getUserMedia({
        audio:false,
        video:{
          facingMode:{ideal:'environment'},
          width:{ideal:1600},
          height:{ideal:1200},
          frameRate:{ideal:CAMERA_FPS}
        }
      });
      if (generation !== this.generation) {
        for (const track of stream.getTracks()) track.stop();
        this.pending = false;
        return;
      }

      this.stream = stream;
      this.video.muted = true;
      this.video.autoplay = true;
      this.video.playsInline = true;
      this.video.srcObject = stream;
      if (!this.video.videoWidth || !this.video.videoHeight) {
        await new Promise((resolve, reject) => {
          const timeout = setTimeout(() => reject(
            new Error('The webcam did not provide a video frame.')
          ), 10000);
          this.video.addEventListener('loadedmetadata', () => {
            clearTimeout(timeout);
            resolve();
          }, {once:true});
        });
      }
      if (!this.video.videoWidth || !this.video.videoHeight)
        throw new Error('The webcam returned an empty video stream.');
      await this.video.play();
      if (generation !== this.generation) return;

      this.video.dataset.connected = 'true';
      this.running = true;
      this.pending = false;
      this.lastFrameAt = -Infinity;
      for (const track of stream.getVideoTracks()) {
        track.addEventListener('ended', () => {
          if (this.stream === stream) this.stop('The webcam stream ended.');
        }, {once:true});
      }
      this.onState(true, 'Webcam connected. Sending 320 × 240 preview frames at 24 fps.');
      this.frameRequest = requestAnimationFrame(this.pump);
    } catch (error) {
      this.pending = false;
      for (const track of stream?.getTracks() || []) track.stop();
      if (this.stream === stream) this.stream = null;
      this.video.pause();
      this.video.srcObject = null;
      this.video.dataset.connected = 'false';
      if (generation === this.generation) this.onState(false, 'Webcam connection failed.');
      throw error;
    }
  }

  pump = now => {
    if (!this.running) return;
    if (now - this.lastFrameAt >= FRAME_INTERVAL_MS && this.video.readyState >= 2) {
      const sourceWidth = this.video.videoWidth;
      const sourceHeight = this.video.videoHeight;
      const targetRatio = CAMERA_WIDTH / CAMERA_HEIGHT;
      const sourceRatio = sourceWidth / sourceHeight;
      let sx = 0, sy = 0, sw = sourceWidth, sh = sourceHeight;
      if (sourceRatio > targetRatio) {
        sw = sourceHeight * targetRatio;
        sx = (sourceWidth - sw) / 2;
      } else if (sourceRatio < targetRatio) {
        sh = sourceWidth / targetRatio;
        sy = (sourceHeight - sh) / 2;
      }
      this.context.drawImage(
        this.video, sx, sy, sw, sh, 0, 0, CAMERA_WIDTH, CAMERA_HEIGHT
      );
      const frame = this.context.getImageData(0, 0, CAMERA_WIDTH, CAMERA_HEIGHT);
      this.onFrame(frame.data.buffer);
      this.lastFrameAt = now;
    }
    this.frameRequest = requestAnimationFrame(this.pump);
  };

  stop(message = 'Webcam disconnected. Camera access has been released.') {
    const hadResources = Boolean(this.stream || this.running || this.pending);
    this.generation++;
    this.pending = false;
    this.running = false;
    if (this.frameRequest) cancelAnimationFrame(this.frameRequest);
    this.frameRequest = 0;
    const stream = this.stream;
    this.stream = null;
    for (const track of stream?.getTracks() || []) track.stop();
    this.video.pause();
    this.video.srcObject = null;
    this.video.dataset.connected = 'false';
    if (hadResources) {
      this.onFrame(null);
      this.onState(false, message);
    }
  }
}
