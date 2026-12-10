# NGS2 custom audio effects

The NGS2 HLE supports the custom sampler FX2 module (`0x1f`) and the custom submixer reverb
module (`0x1b`). FX2 setup, process, and cleanup callbacks run through guest dispatch. Processing
uses the guest's per-voice parameter, work, and state buffers and stages channel data in the
system's preallocated context buffer. A nonzero process callback result is returned from
`sceNgs2SystemRender`.

The PS4 FX2 probe verified the process callback's context pointer, the callback-visible input and
output mutation, and return-value propagation. The context layout beyond the locally verified
fields and most setup/cleanup semantics follow the public
[AnyPS5 NGS2 implementation](https://github.com/boykopovar/AnyPS5/tree/ef79ae8df3493660129cc0bb358b09e05973d89a/core/libs/prx/libSceNgs2.native).
This is a provisional compatibility reference, not evidence that the implementation is bit-exact
or behaviorally equivalent on PS4. The FX2 control callback is not supported.

The custom submixer reverb is an allocation-free, preallocated software model with early
reflections and comb/allpass delay stages, using I3DL2-style parameters. Its DSP is an approximation
based on the same PS5 reference; PS4-specific rendering behavior has not been established. Standalone
reverb racks (`0x2001`) use the same model with `PS4_NGS2_REVERB=1`; by default they stay silent.

The custom submixer delay module (`0x1d`) has up to 8 taps, feedback into the line, an optional
one-pole low pass on the delayed signal, and per-channel input levels. The LFE and the channels in
the parameter's mask get the dry level and no delayed part. Tap times are taken as milliseconds;
the first 16 parameter sets are logged, so that a title can show whether that is right. A loop gain
over 1 is held just under it. `PS4_NGS2_DELAY=0` restores the silent rack.

Waveform type `0x1C` is VAG, including HE-VAG (`ps4_vag.h`): a predictor index of 7 bits, whose high
half is in the frame's second byte, and 4 history samples. `PS4_NGS2_VAG=0` makes such voices silent.

A submixer's user effect (parameter `0x20000004`) is guest code that runs on the bus on every
render. `PS4_NGS2_USERFX=1` enables it, and makes a submixer's second input its side chain instead
of part of its mix. The handler receives 16 channel pointers: 8 of the bus and 8 of the side chain.
Unlike FX2 callbacks it runs with the NGS2 lock held, so that other threads' voice controls wait
rather than fail; a handler that calls NGS2 back gets an error. A handler that waits for a lock of
the title's own, held by a thread that waits for the NGS2 lock, stops both threads: this is why the
switch is off by default. Output that is not finite is dropped. The perf line counts the calls and
their cost.

To hear a change without playing it, capture two runs with `PS4_AUDIO_NULL=1` and
`PS4_AUDIO_DUMP=<file.wav>`.

Core Audio remains the host output backend. It is not used to implement these NGS2 effects, so the
HLE remains independent of the host operating system's effect APIs.

Custom sampler ATRAC9 decoder and channel-work limits are treated as rack-wide pools. Voices reserve
those resources when configured for ATRAC9 and release them when reconfigured to another waveform
format or when the rack is destroyed. If the pool is exhausted, that voice's ATRAC9 setup is rejected
with a diagnostic; the whole rack is not disabled just because the pool is smaller than its voice
count. The exact PS4 allocation and reuse semantics remain unverified.

For diagnosing missing sounds, launch the recompiled game with `PS4_NGS2_TRACE=1`. The trace logs
sampler setup, queued block metadata and playback, then cumulative source, custom-module and
matrix/port-send peaks when a voice ends or its queue becomes empty. It also logs custom envelope
points. Decoder values are 0 for none,
1 for PCM16, 2 for PCM24, 3 for ATRAC9 and 4 for VAG. Module activity is reported at the time of the summary.
Tracing adds processing and logging on the audio thread; leave it disabled during normal play.

The native NGS2 harness covers FX2 lifecycle and process callbacks, callback errors, render-time
allocations, and custom reverb dry/wet behavior. These tests do not verify audible output in Pang
Adventures; that still requires an in-game run.
