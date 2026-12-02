# Browser camera input

## Host capture source

`web/camera.js` owns browser camera permission and capture. It requests access only
after the user presses **Connect webcam**. The request prefers an environment-facing
camera when the device has one, but treats that preference as optional so laptop
webcams still work. Audio is never requested.

The source requests the best available 1600 × 1200 webcam mode, crops the selected camera to 4:3, scales preview frames to 320 × 240 RGBA, and sends them at 24 fps. The Micron MT9D112 sensor identified in the original phone supports 24 fps preview mode; this small host-side preview buffer is not the sensor's 1600 × 1200 still-photo path.
The source is stopped when the user disconnects it or the page becomes hidden.

## Emulator bridge

The page transfers frames to the emulator worker. The worker copies each frame
into the WebAssembly module through `emu_camera_set_frame()`. The C API keeps
one transient frame buffer and exposes its pointer and sequence counter for the
future sensor model. Camera frames are live peripheral input, not checkpoint data,
so they are not serialized into NAND or snapshots.

## Remaining guest-side work

This commit establishes the browser permission and host-to-WASM source path. It
does **not** yet make the unmodified iPhone OS 1.0 Camera app display or capture
those frames. That requires an emulated iPhone camera sensor/controller path
compatible with the guest's camera driver, plus a capture path into the original
Camera Roll. The web page says this explicitly rather than presenting a host
preview as a working guest camera.

The first-generation iPhone had a fixed-focus 2 MP rear camera and its stock
Camera app had no zoom control. No digital or optical zoom control belongs in
the default OS 1.0 Camera UI.
