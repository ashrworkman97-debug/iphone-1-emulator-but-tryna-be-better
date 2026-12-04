# Browser camera input

## 2026-12-03 — first CAMIN MMIO integration

The original 1A543a kernel contains the genuine `AppleH1CamIn` driver, and the
M68 device tree exposes `camin,s5l8900x` at `0x39700000` with interrupt 15
and power gate 3. The original driver maps resource index 0 and touches the
register range through `+0x15c`.

`core/src/soc/camin.c` now retains that driver-accessed range as a word
register bank and routes the `0x39700000` aperture through the SoC bus.
Unknown offsets are counted and recorded instead of silently returning a
generic zero. Snapshot v50 saves this bank; v49 saves remain readable.

This is only the MMIO/register foundation. It does **not** yet implement
Preview/Codec status semantics, capture-completion interrupts, CIF pixel
processing, guest-buffer DMA, or Camera Roll writes. No undocumented status
bits or synthetic completion events are fabricated. The original Camera app
does not yet receive live webcam frames.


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

The sensor only ACKs I²C when all of its documented board prerequisites are met:

- SoC power domain 3 is ungated through the S5L8900 power controller.
- Clock1 CL2 gates `0x15`, `0x16`, `0x17`, and `0x18` are enabled. OpeniBoot
  documents CL2_GATES at `0x3c500048`; bit clear means enabled.
- MCLK is selected on GPIO `0xA00`.
- GPIO `0x605` is powered on, standby `0xA01` is released, and reset
  `0xA02` is released in the OpeniBoot sequence.

The clock1 register model currently assumes its gate words reset to all ones
(all gates disabled) because the original 1A543a clock-gate reset value has not
been recovered. This assumption is explicit in `core/src/soc/clock.c`.

Sensor state, pin state, power-domain state, and clock1 registers are included
in snapshot v50. Legacy v39, v45, v46, v47, v48, and v49 saves remain readable; for
older formats the newly introduced hardware state is reset or re-derived from
the saved power state. I²C callback pointers remain destination-machine wiring.

## Host-to-WASM bridge

The page transfers frames to the emulator worker. The worker calls
`emu_camera_set_frame()`, which copies the newest 320 × 240 RGBA image into the
host-frame input owned by `machine.camera_sensor` (the actual M68 MT9D112 model),
not into a detached global buffer. `emu_camera_frame_data()` now exposes that
sensor-owned frame for the future CIF receiver. The model only reports its
parallel output active when the guest has powered and clocked the sensor and set
both the documented parallel-enable and stream-enable bits in register `0x301A`.
The host frame and sequence are transient device input and are intentionally not
written into snapshots. Disconnect clears the sensor-owned image.

## Remaining guest-side work

The iPhone device tree identifies `camin@1700000`, compatible
`camin,s5l8900x`, at physical `0x39700000`, with interrupt 15 and power gate 3.
The board schematic confirms that the MT9D112 data and clock/sync signals reach
the S5L8900 CAMIN pins.

The remaining implementation is the AppleH1CamIn/S5L8900 CIF receiver semantics:
Preview and Codec status, interrupt mask/acknowledge behavior, frame-completion
ordering, the two buffer sets, and guest-visible DMA. The current model is only a
register bank for offsets through +0x15c; it does not claim that those operations
are understood or running. Early iPhone reverse-engineering notes explicitly listed reversing
[AppleH1CameraInterface](https://github.com/planetbeing/iphonelinux/blob/4f5978c271d9bf913c94870380e305992f23bfb8/WISHLIST)
as unfinished work. This is why this branch does not infer register offsets
from a different Samsung CIF generation.
A later Samsung FIMC register map is not treated as proof of equivalence.

After the CIF path is understood, captured pixels must be exposed to the guest
and written through the original Camera Roll path. The unmodified Camera app
therefore remains unverified and does not yet receive webcam frames. The 2007
Camera app had no zoom control, so no zoom control is added to the original UI.
