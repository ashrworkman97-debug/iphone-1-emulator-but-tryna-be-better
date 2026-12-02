# Browser camera input

## Host capture source

`web/camera.js` owns browser camera permission and capture. It requests access only
after the user presses **Connect webcam**. The request prefers an environment-facing
camera when the device has one, but treats that preference as optional so laptop
webcams still work. Audio is never requested.

The source requests the best available 1600 × 1200 webcam mode, crops the selected
camera to 4:3, scales preview frames to 320 × 240 RGBA, and sends them at 24 fps.
The Micron MT9D112 supports a 24 fps preview mode; this host buffer is not the
sensor's full-resolution still-photo path. The source is stopped when the user
disconnects it or the page becomes hidden.

## Sensor control bus

`core/src/soc/mt9d112.c` models the Micron MT9D112 at seven-bit I²C address
`0x3c` on the original M68 board's I²C1 controller. It implements the 16-bit
register-address / 16-bit data protocol (MSB first), sequential register access,
the `0x3000` model ID (`0x1580`), the documented reset and parallel-output
register state, and the sensor's 16-bit register image.

Sensor state is included in snapshot v46. Legacy v39 and v45 saves remain
readable and restore the sensor to its reset state. I²C callbacks remain
destination-machine wiring rather than copied pointers.

## Host-to-WASM bridge

The page transfers frames to the emulator worker. The worker copies each frame
into the WebAssembly module through `emu_camera_set_frame()`. That API currently
holds a transient 320 × 240 RGBA host frame; it is not yet wired into the SoC's
pixel capture bus.

## Remaining guest-side work

The board schematic confirms that the MT9D112 data and clock/sync signals reach
the S5L8900 CAMIN pins. The remaining implementation is the S5L8900 CIF receiver,
its guest-visible register map and DMA/frame-completion behaviour, and the
original camera driver's exact setup/stream sequence. Then the captured pixels
must be exposed to the guest and written through the original Camera Roll path.

The CIF MMIO register map and interrupt/DMA sequence have not yet been verified
against the 1A543a device tree and driver. The unmodified Camera app therefore
remains unverified and does not yet receive webcam frames. The 2007 Camera app
had no zoom control, so no zoom control is added to the original UI.
