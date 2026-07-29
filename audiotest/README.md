# audiotest

Speaker → microphone loopback tester for macOS. Plays a generated signal on one
audio device, records it on another, and analyzes the recording to answer two
questions automatically:

1. **Did the audio actually come out?** (tone present in the mic signal, with SNR)
2. **Did it come out cleanly?** (no dropouts, buffer stutters, or timestamp gaps)

Built as the validation harness for the Apollo Twin userspace driver work: once
the driver exposes an output device, `audiotest check --out "Apollo" ...` gives a
machine-readable pass/fail verdict without a human in the loop.

## Build

```sh
cd audiotest
swift build -c release
# binary: .build/release/audiotest
```

No dependencies beyond system frameworks (CoreAudio, AVFoundation, Accelerate).

## Commands

```sh
audiotest list                 # enumerate devices (id, uid, transport, channels)
audiotest check [options]      # tone loopback test → pass/fail
audiotest latency [options]    # round-trip latency via chirp cross-correlation
```

### Options (check / latency)

| Flag | Meaning | Default |
|---|---|---|
| `--out <query>` | Output device: name substring, exact UID, or numeric ID | built-in speaker, else default output |
| `--in <query>` | Input device, same matching | built-in mic, else default input |
| `--freq <hz>` | Tone frequency (check) | 997 |
| `--dur <s>` | Tone duration (check) | 5 |
| `--amp <0..1>` | Signal amplitude | 0.5 |
| `--set-volume <0..1>` | Set output device volume for the test, restore after | — |
| `--save-wav <path>` | Save recording as 32-bit float WAV | — |
| `--json` | Machine-readable output | — |
| `--inject-stutter` | Self-test: corrupt the played tone (150 ms silences every 1.2 s, 24-sample skips every 0.6 s). A working detector chain MUST return exit 3 | — |

Validated end-to-end on 2026-07-29 (Mac Studio Speakers → LG UltraFine display
mic): clean run passes (SNR ~16–20 dB, measured 996.95–997.05 Hz showing real
clock drift), `--inject-stutter` fails with exit 3 catching both dropouts and
phase glitches, `--amp 0.002` fails with exit 2, `latency` measured 9.21 ms
round trip at confidence 77.

### Exit codes

| Code | Meaning |
|---|---|
| 0 | pass |
| 1 | usage error |
| 2 | signal not detected in the recording |
| 3 | signal arrived but with stutter/glitch events |
| 4 | setup error (device missing, mic permission denied, engine failure) |

## What `check` detects

The recording is analyzed after the run:

- **Tone presence** — Goertzel power at the target frequency vs residual, median
  over 50 ms blocks. Also reports measured frequency (via demodulated phase
  slope, so output/input clock drift is visible) and level in dBFS.
- **Dropouts** — the demodulated tone-band amplitude collapsing >10 dB for
  ≥8 ms. Tone-band (not broadband RMS) on purpose: in a real room, ambient
  noise and the reverb tail mask short silences from a broadband envelope.
  Note the room's reverb still swallows the leading edge, so measured dropout
  durations are shorter than the true output silence; silences shorter than
  the reverb tail (~tens of ms) are caught by the phase detector instead.
- **Phase glitches** — quadrature demodulation at the tone frequency over 2 ms
  windows; a skipped or repeated buffer causes a phase step even when it is far
  too short to dent the envelope. This is the sensitive stutter detector: a
  24-sample skip at 997 Hz is reliably caught through the acoustic path.
- **Capture gaps** — discontinuities in the recorder's per-IO-cycle HAL
  sample-time stamps (input-side overruns/drops). Capture uses a raw
  input-only AUHAL unit, so any input device works regardless of the output
  device (AVAudioEngine's input path requires matching devices and fails with
  error -10875 otherwise — do not "simplify" back to it).
- **Render gaps** — discontinuities in the output render callback's timestamps
  (output-side stalls).
- **Overloads** — `kAudioDeviceProcessorOverload` notifications counted per
  device during the run.

Warnings (not failures) cover: muted/low output volume, ambient energy already
present at the test frequency before playback, truncated event lists.

## `latency`

Plays a 1→4 kHz, 150 ms chirp, finds it in the recording by cross-correlation,
and anchors both ends with host timestamps (render callback → capture callback).
The reported number includes output device latency + acoustic path + input
device latency, so treat it as a comparative measurement between drivers or
before/after changes, not an absolute driver latency.

## Notes

- First run prompts for microphone access, attributed to the terminal app
  running the tool (System Settings → Privacy & Security → Microphone).
  The tool blocks until the dialog is answered.
- On machines without a built-in mic (e.g. Mac Studio), the default input falls
  back to the system default input device — check `audiotest list` output.
- Driver validation recipe (future Apollo work):
  `audiotest check --out "Apollo" --dur 15 --json` with monitors audible to the
  Mac's mic, or route Apollo output physically back into an Apollo input and use
  `--in "Apollo"` for an electrical loopback that removes room acoustics.

## JSON shape (`check --json`)

```json
{
  "mode": "check",
  "pass": true,
  "exit_code": 0,
  "output_device": { "id": 76, "name": "Mac Studio Speakers", "transport": "built-in", "sample_rate_hz": 48000, "uid": "..." },
  "input_device": { "...": "..." },
  "params": { "freq_hz": 997, "duration_seconds": 5, "amplitude": 0.5, "output_sample_rate_hz": 48000, "capture_sample_rate_hz": 48000, "frames_captured": 264000 },
  "tone": { "detected": true, "reason": null, "measured_freq_hz": 997.01, "snr_db": 28.4, "level_dbfs": -21.7, "noise_floor_dbfs": -58.2, "tone_vs_preroll_db": 41.0 },
  "stutters": {
    "dropouts": [{ "time_seconds": 1.23, "duration_ms": 12.5, "depth_db": -27.1 }],
    "phase_glitches": [{ "time_seconds": 2.05, "phase_jump_radians": 1.9 }],
    "capture_gaps": [{ "time_seconds": 0.9, "frames": 512 }],
    "render_gaps": [],
    "overloads_input": 0,
    "overloads_output": 0
  },
  "warnings": []
}
```
