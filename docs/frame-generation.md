# Frame generation (experimental, off by default)

`PS4_FRAMEGEN=1` makes the presenter show one generated picture before every real frame while the game
runs slowly (from the first frame of 45 ms or more, below about 22 fps, until the frames have been faster
for 2 s). It is meant for Macs that cannot hold a
title's 30 fps cap (for example a base M1/M2 with 8 GB). The game itself is not changed: it renders, flips and
keeps its game time exactly as before; only the display gets more pictures.

## How it works

A PS4 title does not hand its motion vectors or depth to the presenter, so the presenter estimates the
motion itself:

1. Every flipped frame is scaled to the working size (720 lines by default) and turned into a luma
   pyramid (1/2, 1/4, 1/8, 1/16 of the working size).
2. Block matching from the coarsest level down (+-70 working pixels reach, sub-pixel at the finest
   searched level (1/4 size by default), a 3 x 3 median per level, a zero-motion candidate always tried so the HUD and static
   screens stay still) gives a motion vector per pixel: where the pixel was in the previous frame.
3. MetalFX frame interpolation (`MTLFXFrameInterpolator`, macOS 26 or later) gets the previous and the
   current picture, the motion and a flat depth, and makes the picture halfway between them.
4. A frame that took `k` display refreshes (k >= 2) is shown as the generated picture after `floor(k/2)`
   refreshes and then the real frame after the rest.

MetalFX frame interpolation keeps its own history: an evaluation after a frame it did not see gives the
current or a wrong picture. So while generation is on every frame is interpolated (the GPU cost is per
real frame, not per slow frame), and a frame left out starts a new history.

The generated picture includes the HUD (the title draws it into the same picture); the motion search
keeps still HUD parts still, moving HUD parts can smear. A camera cut or a pause of 250 ms or more
starts a new history; the interpolator's first three pictures after that are not shown (measured: 2-3 are wrong).

What it costs: one extra picture's latency for a slow frame (the real frame waits `ceil(k/2)`
refreshes behind the generated one), the GPU time of the motion search and the interpolation per real
frame while on, and about 55 MiB of GPU memory at 720 lines (33 MiB at 540).

## Measured (M2 8 GB, 60 Hz display, two titles that run below 30 fps, 170 s runs)

- Real frames per second in play: unchanged within run-to-run noise (about 17-28 with and without).
- Shown pictures per second with generation on (free mode): 34-54.
- GPU time per generated frame: 6.4-8.9 ms at 720 lines, 4.1-5.8 ms at 540 lines.

The GPU time is measured on the presenter's queue next to the game's work, so it is longer than the
idle-GPU cost (M2: 5.5 ms at 720 lines, 4.0 at 540). Memory: 42-87 MiB counted by the device.

## Settings

| Variable | Use |
|---|---|
| `PS4_FRAMEGEN=1` | Turns it on (default off). Needs macOS 26 and `PS4_PRESENT_MODE=vsync` (the default). |
| `PS4_FRAMEGEN_LINES=n` | Working height, 360..1080 (default 720). The generated picture has this height. |
| `PS4_FRAMEGEN_TARGET=fps` | Locked shown rate (default 30; 0 = the free mode: a generated frame in every slow frame's refreshes). With a target the display gets one picture per target period (33.3 ms at 30): the real frame whenever it can make its period, a generated frame only for a period the next real frame would miss (estimated from the expected frame interval). Never more pictures than the target, no two pictures closer than a period; real frames at the target rate get nothing added. Pictures are up to one period later than without generation. |
| `PS4_FRAMEGEN_MIN_MS=ms` | A real frame this long or longer turns generation on (default 45; with a target 1.05 periods = 35 ms at 30). |
| `PS4_FRAMEGEN_LOG=0` | No `[framegen]` line every 10 s. |
| `PS4_FRAMEGEN_DUMP=dir:skip:count` | Test word: previous, generated and current picture of `count` generations after `skip` s (raw BGRA). |

The 10 s line: `[framegen] 10.0 s: 200 real, 190 generated (39.0 shown/s), warm-up 3, fast 7, cuts 1,
refused 0; GPU 3.10 ms median, ... ; 55.2 MiB` (GPU = motion search + interpolation + the generated
picture's present, sampled every 8th).

## Tests

`go test ./pkg/hosttest -run TestFrameGenPolicy` (words, plan on 60 Hz and ProMotion displays, cuts,
warm-up) and `go test ./pkg/runtime -run TestMetalFrameGen` (the GPU part on synthetic pans: motion to within 0.5 pixels,
the generated picture against the true middle frame).
