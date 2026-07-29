# ApolloBridge

An independent, open-source audio driver that lets a **Universal Audio Apollo
Twin X** play sound on a Mac **without installing UA's software**.

> ### Built on the work of [open-apollo](https://github.com/rolotrealanis98/open-apollo)
>
> This driver exists because of the **open-apollo** project — a Linux driver for
> Universal Audio Apollo interfaces, created through years of clean-room reverse
> engineering. Their register maps, initialisation sequences and hard-won notes
> (things like *"the FPGA needs 1 ms between these two writes or it silently
> ignores the second"*) are what made a macOS port possible at all.
>
> ApolloBridge is a **clean reimplementation for macOS** written against their
> documentation as a specification. No code was copied — open-apollo is GPL-2.0
> and this is a different codebase for a different OS — but essentially every
> hardware fact here was discovered by them first. If this project is useful to
> you, go star theirs.

It runs entirely in userspace as a macOS *driver extension* (DriverKit). There is
no kernel extension, so a bug in it cannot crash your Mac.

**Status: it works, but it is a playback-only driver built by reverse
engineering.** Read "What it can and can't do" before installing.

---

## What it can and can't do

### It can

- Play audio out of the Apollo's **monitor outputs** (and headphone jack)
- Show up in macOS as a normal sound device named **"Apollo Twin X"**
- Work with any app — Music, browsers, DAWs, system sounds
- Be controlled by the **macOS volume slider** and the volume keys on your keyboard
  — see the note below: this is *software* volume, not the Apollo's hardware volume
- Run at **48 kHz, 32-bit** — the Apollo's native format, with no conversion
- Connect over **Thunderbolt**, reported correctly in System Settings

### It can't (yet)

- **Record.** There is no input/microphone support at all. Playback only.
- **Change sample rate.** It is fixed at 48 kHz. Changing it in Audio MIDI Setup
  will snap back to 48 kHz.
- **Control anything on the Apollo besides playing audio.** Specifically, this
  driver **cannot**:
  - set **preamp gain**
  - switch **48V phantom power** on or off
  - change **pad, Hi-Z, low cut, or phase**
  - use the Apollo's **hardware monitor mixer**, cue sends, dim, or talkback
  - change the **hardware monitor volume** (the level the Apollo itself applies)
  - run **UAD plugins** — not now, not later

  All of that lives inside the Apollo's onboard DSP, which is programmed with
  Universal Audio's proprietary firmware and control software. This driver
  doesn't have it and can't reproduce it. **If you need any of those, you need
  UA's own software.** There is no workaround in this project.
- **Start a "cold" Apollo reliably.** See "If you get no sound" below.

### Good to know

- **The macOS volume slider is software volume.** The driver multiplies the
  audio samples before handing them to the Apollo. It is *not* controlling the
  Apollo's hardware volume — the driver has no access to that.

  In practice it behaves the way you'd expect: the slider and the volume keys on
  your keyboard work, and so does mute. But because it's digital attenuation,
  turning it far down reduces resolution, exactly like lowering volume in a
  music player rather than on an amplifier. For best quality, leave macOS near
  100% and use the Apollo's front-panel knob for listening level.

- The Apollo's **front panel monitor knob is completely separate** and controls
  the hardware's own analog level. Both work at the same time, independently —
  the driver never touches the knob's setting and the knob never affects the
  macOS slider.
- UA's plugins and Console app do **not** work with this driver. This is a plain
  audio interface driver, nothing more.

---

## What you need

| Requirement | Why |
|---|---|
| Apple Silicon Mac (M1/M2/M3/M4…) | The driver is built for Apple Silicon only |
| macOS 26 or newer | Uses current DriverKit APIs |
| Xcode installed | To build the driver |
| An Apollo Twin X on Thunderbolt | The only model this was tested on |

**Important:** because this driver is not signed by Apple, your Mac must be put
into a developer/testing mode. **This lowers your Mac's security.** Only do this
on a machine where you are comfortable with that.

---

## Install

### Step 1 — Put your Mac in developer mode (one time)

1. **Turn off System Integrity Protection.** Restart holding the power button →
   Options → Utilities → Terminal, then run:
   ```
   csrutil disable
   ```
   Reboot back to macOS.

2. **Allow test driver extensions.** In Terminal:
   ```
   systemextensionsctl developer on
   ```

3. **Allow unsigned entitlements.** In Terminal, then reboot:
   ```
   sudo nvram boot-args=amfi_get_out_of_my_way=1
   ```

> To undo all of this later: `sudo nvram -d boot-args`, `systemextensionsctl
> developer off`, and `csrutil enable` from Recovery.

### Step 2 — Build and install the driver

```
cd apollodrv
make build      # compiles and signs it
make install    # installs and starts it
```

Approve the extension if macOS asks. Then open **System Settings → Sound** and
pick **Apollo Twin X** as the output device.

That's it — play something.

---

## Uninstall

```
make uninstall
```

or, if that doesn't work:

```
sudo systemextensionsctl uninstall J5UK95DSK5 com.nazifi.apollobridge.driver
```

Your Mac goes back to its normal audio devices immediately.

---

## If you get no sound

**Power cycle the Apollo.** Turn it off, wait 5 seconds, turn it back on, then
reload the driver with `make install`.

This is the most common problem and it has a real cause: the Apollo's internal
DSP has to be "woken up" before it will pass audio. UA's own software does this
by uploading firmware to the device. This driver does not have that firmware
(it's UA's proprietary file and isn't included), so it relies on the Apollo
already being in a ready state. Usually a power cycle plus a driver reload gets
it there; sometimes it takes two tries.

Other things to check:

- Is anything **plugged into the monitor outputs** or headphone jack?
- Is the Apollo's **front panel volume knob** turned up?
- Is **Apollo Twin X** actually selected in System Settings → Sound?

---

## Is it actually working? (optional check)

This repo includes `audiotest`, a tool that plays a test tone through the Apollo
and listens with your Mac's microphone to confirm real sound actually came out:

```
cd audiotest
swift build -c release
./.build/release/audiotest check --out "Apollo" --dur 6
```

You need a mic that can hear your speakers. A passing run looks like:

```
Tone detected:   YES  (measured 997.00 Hz, SNR 23.5 dB)
Dropouts: 0    Phase glitches: 0    Render gaps: 0
PASS
```

---

## Troubleshooting for the curious

The driver reports its internal state. This needs no special knowledge to run:

```
make diag
```

Useful lines:

| Line | Meaning |
|---|---|
| `audioFailReason=bringup:ok` | The driver set up the hardware successfully |
| `samplePosA` / `samplePosB` differ | The Apollo is actively reading audio (good) |
| `acefaceRet=0x0` | The Apollo's DSP accepted the connection (good) |
| `acefaceRet=0xe00002d6` | DSP didn't answer — power cycle the Apollo |
| `volumeScaleQ15=32768` | Volume at 100% (16384 ≈ 50%) |
| `ioOpWriteEndCount` rising | Audio is flowing through the driver |

---

## How it works, briefly

The Apollo appears to a Mac as a PCI device over Thunderbolt. The driver:

1. Attaches to that PCI device and maps its registers
2. Allocates a shared memory buffer the Apollo reads from directly
3. Runs the Apollo's start-up sequence (clock, transport, DSP handshake)
4. Publishes itself to macOS as an audio device whose buffer **is** that shared
   memory — so audio goes from your app to the hardware with no extra copies

Hardware details, register maps and the reverse-engineering notes are in
[PORTING-NOTES.md](PORTING-NOTES.md).

---

## Credit

**[open-apollo](https://github.com/rolotrealanis98/open-apollo)** — the Linux
driver project this is built on. Every register offset, the DMA scatter-gather
layout, the transport start-up order, the DSP handshake, the clock protocol, and
a long list of "do this or the hardware silently fails" warnings came from their
reverse-engineering work. Without it this driver would not exist. GPL-2.0.

**Apple's [Creating an Audio Device Driver](https://developer.apple.com/documentation/audiodriverkit/creating_an_audio_device_driver)**
sample — the reference for the AudioDriverKit side (timestamps, IO callbacks,
control objects).

### What is original here

The macOS side: the DriverKit extension, PCIe/DMA handling under Apple's DART
IOMMU, the CoreAudio device and stream, timestamp generation, the volume
control, and the loopback test tool. Plus a few hardware findings from running
on a Twin X that the Linux tables get wrong — documented in
[PORTING-NOTES.md](PORTING-NOTES.md).

## Legal

Not affiliated with, endorsed by, or supported by Universal Audio. "Apollo" and
"Universal Audio" are their trademarks. This software is provided as-is, with no
warranty. Use at your own risk.
