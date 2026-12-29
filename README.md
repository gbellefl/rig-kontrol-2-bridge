# Rig Kontrol 2 Bridge 0.6.1

Use the Native Instruments Rig Kontrol 2 as a USB audio interface and MIDI controller on Apple Silicon Macs running macOS 13 or later.

The **Core Audio driver** provides two inputs and two outputs at **44.1 or 48 kHz**. The bridge creates a virtual MIDI input named **Rig Kontrol 2 Bridge**.

<img src="bridge-screenshot.jpg" width="400" alt="Bridge window with six footswitch indicators and an expression pedal meter">

## Setup

1. Quit the bridge and your audio apps, then open **Rig-Kontrol-2-Bridge-0.6.1.pkg** from the download ZIP. Approve the administrator prompt. The installer puts **Rig Kontrol 2 Bridge.app** in **Applications**, installs the driver and background service, then restarts Core Audio. It replaces any existing copy at that path.
2. Connect the board by USB and open **Rig Kontrol 2 Bridge.app** from Applications. Click **Reconnect** if needed. Keep the bridge open while using the board.
3. In your DAW, select **Rig Kontrol 2** for input and output. Start with a 64- or 128-sample buffer. After changing the sample rate, wait for the bridge to show the new rate before playing.

The **0.6.1 installer is signed with Developer ID and notarized by Apple**. The notarization ticket is attached to the package for offline verification.

## MIDI controls

- **Switches 1–6** send CC 20–25 on channel 1. Each press toggles between 0 and 127. Select **Always On** for any switch to send 127 on every press.
- **Expression pedal** sends CC 27 on channel 1. Rock the pedal back and click **Set Heel**, then move it forward without pressing the toe switch and click **Set Toe**.
- **LED feedback** uses the **Rig Kontrol 2 Bridge LEDs** destination. Send CC 20–25 on channel 16 with values 0 or 127 to update the corresponding toggle indicators.

In Ableton Live, enable **Remote** for the bridge input under **Settings → Link, Tempo & MIDI**. Press **Command-M**, select a control, then press a switch or move the pedal. Press **Command-M** again and save the Set.

## Build from source

Install Xcode Command Line Tools and run these commands from the repository root.

```sh
cd source
sh ./build-driver.sh
```

The script builds the app and packages it with the Core Audio driver and service. Local builds use ad hoc code signatures and produce an unsigned installer.

## References

[Audio measurements](AUDIO.md) · [MIT License](LICENSE)

USB protocol references from the Linux [snd-usb-caiaq driver](https://github.com/torvalds/linux/tree/master/sound/usb/caiaq). Related project by aFunkyBass [rk2-modep-control](https://github.com/aFunkyBass/rk2-modep-control).
