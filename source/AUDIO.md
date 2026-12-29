# Rig Kontrol 2 Bridge 0.6.1 audio measurements

The Core Audio driver supports **44.1 and 48 kHz** with two inputs and two outputs. The bridge uses 24-bit USB audio and presents 32-bit floating-point streams to Core Audio.

## Round-trip latency

At **48 kHz and 64 samples**, a cable connected output 1 to input 1. Across 12 signal attacks, the median round trip was **16.35 ms** (range 16.33–16.46 ms). The measurement covers the hardware and audio driver. Effects can add latency.

The 30-second loopback recorded zero buffer gaps, USB errors or recoveries. A separate guitar monitoring session at the same settings ran for over two minutes with no audible ticks or dropouts.
