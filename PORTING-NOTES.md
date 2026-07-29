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
| 0x2240..0x2270 | AX transport block | AX_CONTROL, AX_SAMPLE_POS 0x2244, AX_CONNECT 0x2260, AX_TIMER_CFG 0x2270, FRAME_CFG, BUF_SIZE, DMA_BLKSZ, PLAY_CH, REC_CH, P2P_ROUTE, FRAME_CTR (exact offsets: see ua_apollo.h 0x2240 block) |
| 0x22C0 | fence-read reg | read = ordering fence in sequences |
| 0x2000 + i*0x80 (i=0..3), 0x5E00 + i*0x80 (i=4..7) | DSP ring banks | cmd ring @+0x00 (WRITE_PTR +0x20, DOORBELL +0x24), resp ring @+0x40 |
| 0x3800..0x3A5C | Mixer settings SRAM | 52 slots × 8B; SEQ_WR 0x3808, SEQ_RD 0x380C, readback status 0x3810 (+40 words @0x3814). Offset formula is 3-range non-contiguous (ua_apollo.h:858) |
| 0x8000 + i*8 | Playback SG table | 1024 entries, write-only |
| 0xA000 + i*8 | Capture SG table | 1024 entries |
| 0xC000 + shift*4 + off | Notification block | **bank shift = 0x0A on x4 — UNKNOWN for Twin X, must be probed.** x4 values: status 0xC028 (95 dwords), connect-ack 0xC030, clock cfg 0xC074, rate 0xC07C, transport 0xC080, clock 0xC084. Config-write area 0xC000 and IO-desc arrays 0xC1A4/0xC2C4 are NOT bank-shifted |
| 0xC3F4..0xC4FF | ARM CLI mailbox | **DEAD — do not port.** CLI commands freeze the ARM MCU |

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

## DSP ring protocol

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
