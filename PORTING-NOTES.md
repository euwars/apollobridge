# Apollo Twin X — macOS DriverKit port notes

Distilled from `/Users/farzad/gits/open-apollo` (GPL-2.0 Linux driver, treat as
SPECIFICATION — reimplement, don't copy code). Canonical references:
`driver/ua_apollo.h` (register map, ~95% portable facts),
`docs/register-map/page.md`, `docs/initialization/page.md`,
`docs/dsp-protocol/page.md`, `docs/sample-rates/page.md`.

## Target hardware (this machine)

- Apollo Twin X, Thunderbolt 3, enumerated as IOPCIDevice `pci1a00,2`:
  vendor `0x1A00`, device `0x0002`, subsystem `0x1a00:0x0019`, one interrupt vector.
- Single **BAR0**, 64 KiB MMIO window. No other BARs.
- Device type: Twin X `0x23` (serial prefix `2020`) or Twin X Gen2 `0x3A`
  (prefix `2089`). Serial = 16 ASCII bytes at BAR0 `0x0020..0x002C`;
  **model prefix is digits 5–8** of the string, not 1–4.
- Channels: **8 playback / 8 capture**, 2 preamps, 2 HiZ. S32_LE interleaved,
  4 bytes/sample, full hardware frame width always (unused channels zeroed).
- Rates 44.1/48/88.2/96/176.4/192k; rate index 1..6 in that order.

## Key registers (BAR0 offsets)

| Offset | Name | Notes |
|---|---|---|
| 0x0000..0x0034 | ID block | FW version, serial @0x0020, HW UID |
| 0x2218 | FPGA rev | bit31 set ⇒ v2 firmware; v1: type = bits[31:28]-1 |
| 0x2234 | EXT_CAPS | DSP count = bits[15:8] (v2 only) |
| 0x2200 | DMA_CTRL | reset strobes bits [16:9] |
| 0x2204 / 0x2208 | IMR / ISR (low) | mask ISR with IMR before acting; **ack only handled bits** (acking DSP noise bits 0x18c63 ⇒ MSI storm ⇒ TB link death) |
| 0x2264 / 0x2268 | ISR_HI / IMR_HI | vectors 32..63 |
| 0x2220 | TRANSPORT | 0 = stop |
| 0x2240 | AX_BUF_SIZE | buffer frame size **minus 1** |
| 0x2244 | AX_SAMPLE_POS | current sample position (the position source) |
| 0x2248 | AX_CONTROL | 0 = stop, 1 = arm, 0xF = start |
| 0x224C | AX_P2P_ROUTE | `0x100 \| (play_ch-1)`, written AFTER dma enable |
| 0x2250 | AX_PLAY_CH | total playback channel count |
| 0x2254 | AX_FRAME_CTR | frame counter (read; poll for advance) |
| 0x2258 | AX_FRAME_CFG | pos_offset 0x08/0x10/0x20 for 1x/2x/4x rates |
| 0x225C | AX_REC_CH | total record channel count |
| 0x2260 | AX_CONNECT | 1 = connect, 4 = clock doorbell, 0x10 = disconnect |
| 0x226C | AX_DMA_BLKSZ | `((frames-1) * play_ch) >> 10` |
| 0x2270 | AX_TIMER_CFG | periodic timer interval (period frames) |
| 0x22C0 | AX_STATUS | read-only ordering fence |
| 0x22C0 | fence-read reg | read = ordering fence in sequences |
| 0x2000 + i*0x80 (i=0..3), 0x5E00 + i*0x80 (i=4..7) | DSP ring banks | stride 0x80; cmd ring @+0x00 (WRITE_PTR +0x20, DOORBELL +0x24), resp ring @+0x40. Ring connect cmds: CONNECT `0x00230002`, FINALIZE `0x00100002` |
| 0x3800..0x3A5C | Mixer settings SRAM | 52 slots × 8B; SEQ_WR 0x3808, SEQ_RD 0x380C, readback status 0x3810 (+40 words @0x3814). Offset formula is 3-range non-contiguous (ua_apollo.h:858) |
| 0x8000 + i*8 | Playback SG table | 1024 entries, write-only |
| 0xA000 + i*8 | Capture SG table | 1024 entries |
| 0xC000 + shift*4 + off | Notification block | **bank shift = 0x0A on x4 (byte offset 0x28) — UNKNOWN for Twin X, must be probed.** Sub-offsets within the bank: readback +0x00 (=0xC028 on x4, 95 dwords), ACEFACE +0x04 (0xC02C), status/connect-ack +0x08 (0xC030), clock cfg +0x4C (0xC074), rate info +0x54 (0xC07C), transport info +0x58 (0xC080), clock info +0x5C (0xC084). Config-write area 0xC000 and IO-desc arrays 0xC1A4/0xC2C4 are NOT bank-shifted |
| 0xC3F4..0xC4FF | ARM CLI mailbox | **DEAD — do not port.** CLI commands freeze the ARM MCU |

## EXACT DMA / transport facts (verified against Linux source)

### SG table programming (`ua_audio_program_sg`)
```
for i in 0..1023:
    a = play_phys + i*0x1000;  wr(0x8000 + i*8, lo32(a)); wr(0x8000 + i*8 + 4, hi32(a))
    b = rec_phys  + i*0x1000;  wr(0xA000 + i*8, lo32(b)); wr(0xA000 + i*8 + 4, hi32(b))
```
Raw addresses, **no shift/mask**. All 1024 entries always written (buffer is one
contiguous 4 MiB alloc). SG SRAM is write-only (reads return 0). **No doorbell.**
Immediately after the loop, re-assert per-engine DMA enables (reset_dma cleared
them): `dma = rd(0x2200); wr(0x2200, (dma | 0x1FF) & ~0x1FE00)` for fw_v2
(v1: `(dma | 0x1F) & ~0x1E00`). Then enable the notification vector.

### DMA_CTRL 0x2200 bit layout
bit 0 = global DMA enable; bits [8:1] = per-engine enables; bits [16:9] = per-engine
**reset strobes** (pulse high to reset). fw_v2 uses all 8 engines, v1 only 4.

`ua_reset_dma`: `clean = (val & ~0x1FFFE) | 1`, `reset = clean | 0x1FE00`;
write reset, write clean, read back to flush (no delay between), then
`wr(0x2208, 0xFFFFFFFF)` and `wr(0x2264, 0xFFFFFFFF)`.

**Re-clear stale strobes at every prepare**, not just once — on ring-connect models
the strobes get re-asserted later and silently hold the engines in reset (transport
arms and acks but SAMPLE_POS/FRAME_CTR never advance).

### Frame layout — CONFIRMED
One frame = `play_ch * 4` bytes, channel `i` at byte offset `i*4`, S32_LE,
fully interleaved, no padding or reordering. Position = frame index in ring.

**Playback channel 0 = MON L, channel 1 = MON R** (main monitor outputs).
So a stereo stream written to channels 0/1 with all other channels zeroed feeds
the monitor outs directly. (Capture differs: MON L/R are record channels 14/15.)

### Twin X sizing (8 play / 8 rec)
```
frames = rounddown_pow2(0x400000 / (8*4) / 2) = 65536 → clamp 8192
AX_BUF_SIZE  0x2240 = 8191
AX_DMA_BLKSZ 0x226C = ((8192-1) * 8) >> 10 = 63
AX_FRAME_CFG 0x2258 = 0x08 at 44.1/48k (0x10 at 88.2/96k, 0x20 at 176.4/192k)
AX_PLAY_CH   0x2250 = 8 ; AX_REC_CH 0x225C = 8
AX_P2P_ROUTE 0x224C = 0x100 | 7 = 0x107
```
Playback footprint 8192*8*4 = 256 KiB of the 4 MiB region; SG still maps all 4 MiB.

### boot_transport_start exact order
BUF_SIZE → DMA_BLKSZ → SAMPLE_POS=0 → AX_CONTROL=0 → FRAME_CFG → PLAY_CH → REC_CH
→ P2P_ROUTE → **AX_CONTROL=1 (arm)** → read fence 0x22C0 → **sleep 1–2 ms** →
**AX_CONTROL=0x20F (start)** → poll FRAME_CTR non-zero (10 tries, 1–2 ms apart) →
[connect handshake] → DMA reset pulse `wr(0x2200, dma|0x1FE00); wr(0x2200, dma)`
→ **sleep 50 ms** → re-program DSP rings (the pulse deactivates the ring engine).

In the *runtime* prepare path P2P_ROUTE moves to AFTER dma-enable + status fence.

### Post-transport clock write (enables routing)
`wr(NOTIF_CLOCK_CFG, (rate_index << 8) | 0x0C)` then `wr(0x2260, 4)`, **after**
transport start. Poll notif status for BIT(22)|BIT(4)|BIT(5), 2 s timeout.

### Interrupt vectors (fw_v2 only)
Driver keeps shadow masks; writes whole word. notification 0x28 → `irq_mask_hi |= BIT(0)`,
periodic 0x46 → `BIT(30)`, end-of-buffer 0x47 → `BIT(31)`, all written to IMR_HI 0x2268.
ISR: read `0x2208 & mask_lo` and `0x2264 & mask_hi`; ack by writing back **only those
bits**. Periodic + end-of-buffer are **one-shot** — hardware clears the enable on fire,
so re-enable in the handler or DMA stalls after one cycle.

### Survival rules
- `rd()` returning `0xFFFFFFFF` means the Thunderbolt link is gone — abort, don't retry.
- PCIe hardening (do at Start, never on the audio thread): disable ASPM on device and
  upstream bridges, set completion timeout range D.
- Prepare-churn against a transport whose SAMPLE_POS never advances wedges the PCIe link
  (hard freeze, no panic). Guard: refuse repeated prepares when position stays frozen.

## Streaming model

- Two DMA buffers, 4 MiB each (play/capture), allocated once for device
  lifetime. Hardware sees them via the 1024×4KiB-page SG tables written
  directly into BAR0 (0x8000/0xA000). Program `dma_addr >> 12`-style entries
  per the Linux `ua_audio_program_sg` layout (lo/hi pairs at i*8).
- **32-bit DMA only** — FPGA truncates addresses. On macOS: verify the DART
  IOVAs from PrepareForDMA/IODMACommand fit in 32 bits; log and abort if not.
- Ring size: `rounddown_pow2(4MiB / (8ch*4B) / 2)` capped 8192 → **8192 frames**
  for Twin X (8 ch). Host buffer must equal hardware ring exactly.
- Position: read `AX_SAMPLE_POS 0x2244`, value mod ring frames. Do NOT rely on
  period interrupts (Linux found the periodic vector fires once then stops);
  poll position on a ~1 ms timer. Audio IRQ vectors are one-shot (re-arm after
  each fire) — but plan A is timer polling only, like AudioDriverKit wants.
- `AX_TIMER_CFG 0x2270` = period frames if period IRQs are ever wanted.

## Init sequence (adapted for Twin X ring-connect path)

Twin X (type 0x23) is **NOT** an AudioExtension/ACEFACE device (that's x4).
Its connect path is DSP ring commands: `CONNECT 0x00230002` then
`FINALIZE 0x00100002` (Linux `ua_dsp_connect_all`). Less battle-tested;
x8p on this path needed SG-table and reset-strobe fixes (issue #46).

Master order (from `ua_dsp_init_and_load`, `docs/initialization`):
1. Liveness: check SEQ_WR/SEQ_RD 0x3808/0x380C; re-arm readback (write 0 →
   0x3810), poll ≤300 ms for status 1. Dead ⇒ needs cold boot (power cycle;
   TRY: PCIe FLR / D3→D0 via IOPCIDevice as a substitute — worth testing early).
2. Cold: verify FPGA rev, TRANSPORT 0x2220 = 0, DMA reset (assert+deassert
   strobes [16:9] of 0x2200, clear ISR), probe DSP ring banks.
3. **Pre-init DMA before any transport start** — program SG tables first or the
   FPGA DMAs to address 0 ⇒ IOMMU fault ⇒ fatal PCIe error.
4. Ring connect (Twin X path), then transport start sequence.
5. Firmware upload (`ua-apollo-mixer.bin`, magic UAFM, cmd 0x120000 param
   0x80040000 to DSP0 via ring DMA) — try WITHOUT first; add if silent.
6. Clock write comes **AFTER transport start** (before ⇒ silence):
   `(0x0C | rate_idx<<8)` → clock cfg reg (bank-shifted!), then doorbell
   `4 → AX_CONNECT 0x2260`, poll connect-ack for BIT(22)|BIT(4)|BIT(5), 2 s.
   Clock source MUST be 0x0C, not 0.
7. PrepareTransport (15 steps, order-sensitive, from `ua_audio_prepare_transport`):
   BUF_SIZE=frames-1 → DMA_BLKSZ=((frames-1)*play_ch)>>10 → clear SAMPLE_POS →
   enable timer vector → clear SAMPLE_POS again → fence read → AX_CONTROL=0 →
   FRAME_CFG pos_offset (0x08/0x10/0x20 for 1x/2x/4x) → PLAY_CH → REC_CH →
   AX_CONTROL=1 → fence read 0x22C0 → P2P_ROUTE=0x100|(play_ch-1) → poll
   FRAME_CTR advancing → enable end-of-buffer vector.
8. FPGA needs ≥1 ms between ARM write (CTRL=1) and START write — back-to-back
   register writes are silently ignored. 50 ms settle after DMA reset pulses.

## DSP ring protocol — CORRECTED (entries live in HOST memory, not BAR0)

The BAR0 bank block (0x2000 + i*0x80 for DSP 0-3) is only a *register* block that
points at host DMA pages. Layout within a ring register block:
```
+0x00/04 PAGE0 lo/hi   +0x08/0C PAGE1   +0x10/14 PAGE2   +0x18/1C PAGE3
+0x20    WRITE_PTR     +0x24    DOORBELL          +0x28   POSITION (HW, read)
cmd ring = bank + 0x00 ; resp ring = bank + 0x40
```
Each ring needs up to 4 host DMA pages of 4 KiB; entries are 16 bytes, so
256 entries/page. `ring_program(ring_base)`:
1. write page addrs lo/hi for pages 0..3 (zero for unused),
2. write **WRITE_PTR = 0 only — never write DOORBELL=0 during init**, that wedges
   the FPGA so it ignores all later entries,
3. read back page addrs to verify, then zero the pages.

`put_entry`: write the 16-byte entry into host page
`page[write_ptr / 256] + (write_ptr % 256)*16`, then `write_ptr++`.

`doorbell`: memory barrier, then **DOORBELL (+0x24) = write_ptr**, then
**WRITE_PTR (+0x20) = write_ptr** (that order; reversed order resets the DMA
engine mid-transfer and permanently stalls the ring).

`POSITION (+0x28)` reads back how many entries the DSP consumed — after a
connect it should read 1. This is our success signal.

### Ring allocation sizes
- entry = 16 B, page = 4096 B ⇒ **256 entries/page**, max 4 pages/ring.
- DSP 0 cmd ring = **4 pages** (firmware DMA refs); all other cmd rings and every
  response ring = **1 page**.
- DSP count comes from `EXT_CAPS 0x2234` bits [15:8] on fw_v2 (bit 31 of FPGA rev
  0x2218 set). On fw_v1 it is 4 for x4-QUAD, else 1. **Read it, don't assume** —
  Twin X's count is unverified.

### Ring-connect (Twin X path), from `ua_dsp_connect_all`
```
Phase 1, for each DSP i:  ring_program(cmd ring)
                          put_entry {0x00230002, 1, 0, 0}
                          doorbell ; sleep 5-10 ms ; POSITION should read 1
sleep 1-2 ms
Phase 2, DSP 0 only:      ring_program(cmd ring)
                          put_entry {0x00100002, 0, 0, 0}
                          doorbell ; sleep 5-10 ms ; POSITION should read 1
```

## DSP ring protocol (legacy summary)

16-byte entries: inline `{cmd, param, 0, 0}` or DMA-ref
`{size|BIT31, 0, addr_lo, addr_hi}`. **Doorbell order:** entries → barrier →
DOORBELL (+0x24) → THEN WRITE_PTR (+0x20). Reverse order corrupts transfers.
Host must service DSP readback ~10 Hz or the DSP halts (Linux
`ua_dsp_service_handler`; macOS kext does 103–300 Hz).

## Mixer settings batch (needed later for monitor volume; maybe not for v1)

Poll SEQ_RD == SEQ_WR → write all 38 settings (wordA=(mask&0xFFFF)<<16|val_lo,
wordB=high halves) → bump SEQ_WR **once** (per-setting bumps crash the DSP).
mask==0 ⇒ preserved. **Never write setting[2]** (monitor core) during init.

## Twin X unknowns (expect to derive empirically)

1. NOTIF_BANK_SHIFT (probe 0xC000-region reads across candidate shifts 0..15
   looking for the 95-dword status block / sane clock values; READS ONLY first).
2. Routing/IO-descriptor tables — none exist for Twin X; FPGA default routing
   may or may not pass DMA playback to monitor outs.
3. Whether FW upload is required for audible monitor output.
4. Monitor topology / setting-index map differences vs x4.

## macOS-side decisions

- One dext: PCIDriverKit (match IOPCIPrimaryMatch `0x00021a00`) +
  AudioDriverKit (IOUserAudioDriver/Device/Stream) in the same driver.
- BAR0 access: map via _CopyDeviceMemoryWithIndex/IOMemoryMap for hot paths;
  MemoryRead32/Write32 fine for init. Always enable BusLeader + MemorySpace in
  the PCI command register first.
- Zero-timestamps for CoreAudio from SAMPLE_POS + mach_absolute_time on the
  polling timer.
- SIP is disabled + systemextensionsctl developer on ⇒ restricted DriverKit
  entitlements load without Apple-issued profiles.
- Danger inherited from Linux notes: register churn against a wedged transport
  hard-freezes the TB link (no panic, just death). Guard: if SAMPLE_POS frozen
  across N prepares, stop and require device power cycle.

---

# WORKING DRIVER — findings that made it play (2026-07-29)

Verified end-to-end: `audiotest check --out "Apollo" --dur 15` → **PASS**,
997.00 Hz detected, SNR 22 dB, zero dropouts/glitches/gaps/overloads.
Round-trip latency 5.98 ms.

## Twin X differs from the Linux driver's assumptions

1. **ACEFACE is REQUIRED on Twin X.** The Linux bitmask says type 0x23 uses the
   ring-connect path and skips ACEFACE. That is wrong for this unit: without the
   handshake the DSP ring POSITION registers stay 0 and nothing streams. With it,
   `acefaceStatus` returns BIT(21) and DMA runs. Linux even documents the symptom
   ("ring engine appears gated behind the ACEFACE handshake") but gates the code
   off for this model.
2. **Bank shift 0x0A is correct for Twin X**, not just x4. Confirmed by reading
   BAR0 0xC000 = 0x0000000A and 0xC004 = 0x0000005F (95 = readback word count)
   directly out of the device before writing anything.
3. **Model detection**: this unit's PCI subsystem is 0x0019 (absent from the Linux
   table) and its serial digits 5-8 are "2024", which that table maps to Apollo
   *Solo*. Trust `EXT_CAPS 0x2234` bits[15:8] (= 2 DSPs) and the subsystem ID.

## macOS/DriverKit specifics with no Linux analogue

4. **`PrepareForDMA` carries at most 32 segments per call** — the header declares
   `IOAddressSegment segments[32]`. Any larger capacity returns
   `kIOReturnOverrun` no matter the buffer size. Map in <=32-segment chunks.
5. DMA must be constrained to 32-bit addresses (FPGA truncates), and the DART on
   this machine maps in 16 KiB pages.
6. **dext packaging**: `CFBundlePackageType` must be `DEXT`, the personality needs
   `IOPCITunnelCompatible=true` for Thunderbolt-tunnelled PCI, and the binary must
   be **arm64e** — an arm64 dext stages, activates, reports success, and silently
   never launches.
7. **IIG rules** (cost several build cycles): do not mark the class `LOCALONLY`, or
   TYPE() methods get no dispatch and the class stays abstract. Static factories and
   non-virtual helpers must be `LOCALONLY`. Name the timer handler something other
   than `TimerOccurred` (Apple uses `ZtsTimerOccurred`) and implement `<name>_Impl`.
8. `SetProperties` cannot publish registry properties from a dext — the header says
   it fails by default. Use an `IOUserClient` + CLI for driver telemetry.

## The bug that caused all the audio glitches

9. **Timestamp aliasing.** The ZTS timer originally fired once per ring period
   (8192 frames = 170 ms) — the same rate the hardware position wraps. Sampling a
   wrapping counter at its own wrap rate misses/double-counts wraps, so published
   sample times jumped by more than a full ring (tester saw +11131 frames) and
   CoreAudio wrote at wrong offsets: 29 phase glitches, dropouts, overloads.
   Fix: sample `AX_SAMPLE_POS` every **5 ms** (~34x oversampling), count wraps from
   position decreases, and publish exactly **one** zero timestamp per wrap with the
   host time smoothed by a single-pole DLL (coefficient 1/16) anchored to the
   hardware clock. Result: all stutter counters went to zero.

## Physical/system notes
- macOS auto-selects the Apollo as default output once published; system audio
  follows it.
- coreaudiod holds an `IOUserAudioDriverUserClient` on the dext and pins the old
  copy, so in-place upgrades wedge in "terminating for upgrade". Reliable reload =
  kill coreaudiod, `systemextensionsctl uninstall`, then activate.
