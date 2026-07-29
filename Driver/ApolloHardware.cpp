// Apollo Twin X — BAR0 hardware-sequence implementation.
// Spec: PORTING-NOTES.md. Ordering rules are mandatory.

#include "ApolloHardware.h"

#include <os/log.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IOReturn.h>
#include <string.h>

uint32_t
ApolloHW::rd(uint32_t off) const
{
    if (bar == nullptr || (uint64_t)off + sizeof(uint32_t) > barLen) {
        return 0xFFFFFFFFu;
    }
    return bar[off / 4];
}

void
ApolloHW::wr(uint32_t off, uint32_t v)
{
    if (bar == nullptr || (uint64_t)off + sizeof(uint32_t) > barLen) {
        return;
    }
    bar[off / 4] = v;
}

uint32_t
ApolloHW::notif(uint32_t off) const
{
    return kRegNotifBase + bankShift * 4 + off;
}

uint32_t
ApolloHW::dspBank(uint32_t dspIndex)
{
    if (dspIndex < 4) {
        return kDspBank0 + dspIndex * kDspBankStride;
    }
    return kDspBankHi0 + (dspIndex - 4) * kDspBankStride;
}

kern_return_t
ApolloHW::probeIdentity(uint32_t *devTypeOut, char serial[17])
{
    uint32_t devType = 0;

    if (bar == nullptr || barLen < 0x40) {
        os_log(OS_LOG_DEFAULT, "ApolloHW: probeIdentity: no BAR");
        return kIOReturnNoDevice;
    }
    if (devTypeOut == nullptr || serial == nullptr) {
        return kIOReturnBadArgument;
    }

    for (uint32_t i = 0; i < 4; i++) {
        uint32_t w = rd(kRegSerialBase + i * 4);
        serial[i * 4 + 0] = (char)(w & 0xff);
        serial[i * 4 + 1] = (char)((w >> 8) & 0xff);
        serial[i * 4 + 2] = (char)((w >> 16) & 0xff);
        serial[i * 4 + 3] = (char)((w >> 24) & 0xff);
    }
    serial[16] = '\0';

    // Model prefix = digits 5–8 (indices 4..7), not 1–4.
    if (memcmp(serial + 4, "2020", 4) == 0) {
        devType = kDevTwinX;
    } else if (memcmp(serial + 4, "2089", 4) == 0) {
        devType = kDevTwinXGen2;
    } else {
        uint32_t fpga = rd(kRegFpgaRev);
        if ((int32_t)fpga >= 0) {
            devType = (fpga >> 28) - 1;
        } else {
            devType = ((rd(kRegExtCaps) >> 20) & 0x3F) - 1;
        }
    }

    os_log(OS_LOG_DEFAULT,
           "ApolloHW: probeIdentity serial='%.16s' devType=0x%x FPGA=0x%08x",
           serial, devType, rd(kRegFpgaRev));
    *devTypeOut = devType;
    return kIOReturnSuccess;
}

kern_return_t
ApolloHW::detectBankShift(uint32_t *shiftOut)
{
    uint32_t best = kDefaultBankShift;
    bool found = false;

    if (bar == nullptr) {
        os_log(OS_LOG_DEFAULT, "ApolloHW: detectBankShift: no BAR");
        return kIOReturnNoDevice;
    }
    if (shiftOut == nullptr) {
        return kIOReturnBadArgument;
    }

    for (uint32_t shift = 0; shift < 16; shift++) {
        uint32_t vStat = rd(kRegNotifBase + shift * 4 + kNotifOffStatus);
        uint32_t vClk  = rd(kRegNotifBase + shift * 4 + kNotifOffClockCfg);
        bool ok = (vStat != 0u && vStat != 0xFFFFFFFFu) &&
                  (vClk  != 0u && vClk  != 0xFFFFFFFFu);

        os_log(OS_LOG_DEFAULT,
               "ApolloHW: bankprobe shift=%u status=0x%08x clock=0x%08x %s",
               shift, vStat, vClk, ok ? "plausible" : "skip");

        if (ok && !found) {
            best = shift;
            found = true;
        }
    }

    if (!found) {
        os_log(OS_LOG_DEFAULT,
               "ApolloHW: detectBankShift: none, default 0x%02x",
               kDefaultBankShift);
        best = kDefaultBankShift;
    } else {
        os_log(OS_LOG_DEFAULT, "ApolloHW: detectBankShift: shift=%u", best);
    }

    bankShift = best;
    *shiftOut = best;
    return kIOReturnSuccess;
}

// HOST-memory ring: program page addrs into BAR ring regs; never DOORBELL=0.
kern_return_t
ApolloHW::ringProgram(uint32_t ringBase, ApolloRing *r)
{
    if (bar == nullptr || r == nullptr) {
        return kIOReturnNoDevice;
    }
    if (r->numPages == 0 || r->numPages > 4) {
        return kIOReturnBadArgument;
    }

    for (uint32_t i = 0; i < 4; i++) {
        uint64_t addr = (i < r->numPages) ? r->pageAddrs[i] : 0;
        wr(ringBase + i * 8,     (uint32_t)(addr & 0xFFFFFFFFu));
        wr(ringBase + i * 8 + 4, (uint32_t)(addr >> 32));
    }

    // WRITE_PTR=0 ONLY — never write DOORBELL=0 (wedges the FPGA).
    wr(ringBase + kRingWritePtr, 0);
    r->writePtr = 0;

    // Read back page addrs to verify, then zero the host pages.
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t lo = rd(ringBase + i * 8);
        uint32_t hi = rd(ringBase + i * 8 + 4);
        if (lo == 0xFFFFFFFFu || hi == 0xFFFFFFFFu) {
            os_log(OS_LOG_DEFAULT, "ApolloHW: ringProgram link-lost @0x%x",
                   ringBase);
            return kIOReturnNoDevice;
        }
        uint64_t expect = (i < r->numPages) ? r->pageAddrs[i] : 0;
        uint64_t got = ((uint64_t)hi << 32) | lo;
        if (got != expect) {
            os_log(OS_LOG_DEFAULT,
                   "ApolloHW: ringProgram page%u mismatch got=0x%llx exp=0x%llx",
                   i, (unsigned long long)got, (unsigned long long)expect);
        }
    }

    for (uint32_t i = 0; i < r->numPages; i++) {
        if (r->pages[i] != nullptr) {
            memset((void *)r->pages[i], 0, kPageBytes);
        }
    }

    os_log(OS_LOG_DEFAULT, "ApolloHW: ringProgram base=0x%x pages=%u",
           ringBase, r->numPages);
    return kIOReturnSuccess;
}

kern_return_t
ApolloHW::ringPutEntry(ApolloRing *r, uint32_t w0, uint32_t w1,
                       uint32_t w2, uint32_t w3)
{
    uint32_t pageIdx, slot;
    volatile uint32_t *entry;

    if (r == nullptr || r->numPages == 0) {
        return kIOReturnBadArgument;
    }

    pageIdx = r->writePtr / kRingEntriesPerPage;
    slot    = r->writePtr % kRingEntriesPerPage;
    if (pageIdx >= r->numPages || r->pages[pageIdx] == nullptr) {
        os_log(OS_LOG_DEFAULT, "ApolloHW: ringPutEntry: wp=%u out of range",
               r->writePtr);
        return kIOReturnOverrun;
    }

    entry = r->pages[pageIdx] + slot * 4; // 16 bytes = 4 uint32s
    entry[0] = w0;
    entry[1] = w1;
    entry[2] = w2;
    entry[3] = w3;
    (void)entry[0]; // fence host write before doorbell
    r->writePtr++;
    return kIOReturnSuccess;
}

// Order mandatory: DOORBELL (+0x24) then WRITE_PTR (+0x20).
void
ApolloHW::ringDoorbell(uint32_t ringBase, ApolloRing *r)
{
    if (bar == nullptr || r == nullptr) {
        return;
    }
    wr(ringBase + kRingDoorbell, r->writePtr);
    wr(ringBase + kRingWritePtr, r->writePtr);
}

uint32_t
ApolloHW::ringPosition(uint32_t ringBase)
{
    return rd(ringBase + kRingPosition);
}

kern_return_t
ApolloHW::connectDSPs(ApolloRing *cmdRings, uint32_t numDsps)
{
    kern_return_t ret;
    uint32_t pos;

    if (bar == nullptr || cmdRings == nullptr || numDsps == 0 ||
        numDsps > kMaxDsps) {
        return kIOReturnBadArgument;
    }

    // Phase 1: CONNECT on every DSP cmd ring.
    for (uint32_t i = 0; i < numDsps; i++) {
        uint32_t base = dspBank(i);
        ret = ringProgram(base, &cmdRings[i]);
        if (ret != kIOReturnSuccess) {
            return ret;
        }
        ret = ringPutEntry(&cmdRings[i], kDspCmdConnect, 1, 0, 0);
        if (ret != kIOReturnSuccess) {
            return ret;
        }
        ringDoorbell(base, &cmdRings[i]);
        IOSleep(8);
        pos = ringPosition(base);
        if (pos == 0xFFFFFFFFu) {
            return kIOReturnNoDevice;
        }
        os_log(OS_LOG_DEFAULT,
               "ApolloHW: connectDSP[%u] CONNECT pos=%u (expect 1)", i, pos);
    }

    IOSleep(2);

    // Phase 2: FINALIZE on DSP0 only.
    {
        uint32_t base = dspBank(0);
        ret = ringProgram(base, &cmdRings[0]);
        if (ret != kIOReturnSuccess) {
            return ret;
        }
        ret = ringPutEntry(&cmdRings[0], kDspCmdFinalize, 0, 0, 0);
        if (ret != kIOReturnSuccess) {
            return ret;
        }
        ringDoorbell(base, &cmdRings[0]);
        IOSleep(8);
        pos = ringPosition(base);
        if (pos == 0xFFFFFFFFu) {
            return kIOReturnNoDevice;
        }
        os_log(OS_LOG_DEFAULT,
               "ApolloHW: connectDSP[0] FINALIZE pos=%u (expect 1)", pos);
    }

    return kIOReturnSuccess;
}

kern_return_t
ApolloHW::programSG(uint32_t tableBase, const uint64_t *pageAddrs,
                    uint32_t availableCount, uint32_t totalEntriesToWrite)
{
    if (bar == nullptr) {
        return kIOReturnNoDevice;
    }
    if (pageAddrs == nullptr || availableCount == 0 ||
        totalEntriesToWrite == 0 || totalEntriesToWrite > kMaxSgEntries) {
        return kIOReturnBadArgument;
    }

    os_log(OS_LOG_DEFAULT,
           "ApolloHW: programSG base=0x%x available=%u total=%u first=0x%llx",
           tableBase, availableCount, totalEntriesToWrite,
           (unsigned long long)pageAddrs[0]);

    for (uint32_t i = 0; i < totalEntriesToWrite; i++) {
        uint64_t addr = pageAddrs[i % availableCount];
        wr(tableBase + i * 8,     (uint32_t)(addr & 0xFFFFFFFFu));
        wr(tableBase + i * 8 + 4, (uint32_t)(addr >> 32));
    }
    return kIOReturnSuccess;
}

kern_return_t
ApolloHW::enableDmaEngines(bool fwV2)
{
    uint32_t dma;

    if (bar == nullptr) {
        return kIOReturnNoDevice;
    }

    dma = rd(kRegDmaCtrl);
    if (dma == 0xFFFFFFFFu) {
        return kIOReturnNoDevice;
    }
    if (fwV2) {
        wr(kRegDmaCtrl, (dma | 0x1FFu) & ~0x1FE00u);
    } else {
        wr(kRegDmaCtrl, (dma | 0x1Fu) & ~0x1E00u);
    }
    os_log(OS_LOG_DEFAULT, "ApolloHW: enableDmaEngines before=0x%08x after=0x%08x v2=%d",
           dma, rd(kRegDmaCtrl), (int)fwV2);
    return kIOReturnSuccess;
}

kern_return_t
ApolloHW::resetDMA(bool fwV2)
{
    uint32_t val, clean, reset;

    if (bar == nullptr) {
        return kIOReturnNoDevice;
    }

    val = rd(kRegDmaCtrl);
    if (val == 0xFFFFFFFFu) {
        return kIOReturnNoDevice;
    }
    os_log(OS_LOG_DEFAULT, "ApolloHW: resetDMA before=0x%08x v2=%d", val, (int)fwV2);

    clean = (val & ~0x1FFFEu) | 1u;
    reset = clean | 0x1FE00u;
    wr(kRegDmaCtrl, reset);
    wr(kRegDmaCtrl, clean);
    (void)rd(kRegDmaCtrl);

    wr(kRegIsr, 0xFFFFFFFFu);
    if (fwV2) {
        wr(kRegIsrHi, 0xFFFFFFFFu);
    }

    os_log(OS_LOG_DEFAULT, "ApolloHW: resetDMA after=0x%08x", rd(kRegDmaCtrl));
    return kIOReturnSuccess;
}

// boot_transport_start exact order (PORTING-NOTES).
kern_return_t
ApolloHW::bootTransportStart(uint32_t rateIndex)
{
    uint32_t frames, blockSize, posOffset, fence, frameCtr;

    if (bar == nullptr) {
        return kIOReturnNoDevice;
    }
    if (playCh == 0 || recCh == 0) {
        return kIOReturnBadArgument;
    }

    frames = ringFrames != 0 ? ringFrames : 8192;
    os_log(OS_LOG_DEFAULT,
           "ApolloHW: bootTransportStart rateIdx=%u play=%u rec=%u frames=%u",
           rateIndex, playCh, recCh, frames);

    // BUF_SIZE → DMA_BLKSZ → SAMPLE_POS=0 → AX_CONTROL=0 → FRAME_CFG
    wr(kRegAxBufSize, frames - 1);
    blockSize = ((frames - 1) * playCh) >> 10;
    wr(kRegAxDmaBlksz, blockSize);
    wr(kRegAxSamplePos, 0);
    wr(kRegAxControl, 0);

    if (rateIndex <= 2) {
        posOffset = 0x08;
    } else if (rateIndex <= 4) {
        posOffset = 0x10;
    } else {
        posOffset = 0x20;
    }
    wr(kRegAxFrameCfg, posOffset);

    // PLAY_CH → REC_CH → P2P_ROUTE
    wr(kRegAxPlayCh, playCh);
    wr(kRegAxRecCh, recCh);
    wr(kRegAxP2pRoute, 0x100u | (playCh - 1));

    // ARM (AX_CONTROL=1) → fence 0x22C0 → sleep → START (0x20F)
    wr(kRegAxControl, kAxCtrlDmaEn);
    fence = rd(kRegAxFence);
    if (fence == 0xFFFFFFFFu) {
        return kIOReturnNoDevice;
    }
    IOSleep(2);
    wr(kRegAxControl, kAxCtrlStartExt);

    // Poll FRAME_CTR up to 10 times with IOSleep(2) until non-zero.
    frameCtr = 0;
    for (uint32_t i = 0; i < 10; i++) {
        frameCtr = rd(kRegAxFrameCtr);
        if (frameCtr == 0xFFFFFFFFu) {
            return kIOReturnNoDevice;
        }
        if (frameCtr != 0) {
            break;
        }
        IOSleep(2);
    }
    if (frameCtr == 0) {
        os_log(OS_LOG_DEFAULT, "ApolloHW: bootTransportStart FRAME_CTR timeout");
        return kIOReturnTimeout;
    }

    os_log(OS_LOG_DEFAULT,
           "ApolloHW: bootTransportStart ok FRAME_CTR=0x%08x BLKSZ=%u",
           frameCtr, blockSize);
    return kIOReturnSuccess;
}

// ACEFACE notification handshake (Linux ua_aceface_handshake +
// ua_audio_write_connect_config + ua_audio_read_connect_readback).
// Gates the FPGA ring engine on Twin X; without it DSP ring POSITION stays 0.
kern_return_t
ApolloHW::acefaceHandshake(uint32_t *statusOut)
{
    uint32_t status = 0;

    if (bar == nullptr) {
        if (statusOut != nullptr) {
            *statusOut = 0;
        }
        return kIOReturnNoDevice;
    }
    if (statusOut == nullptr) {
        return kIOReturnBadArgument;
    }

    for (uint32_t retry = 0; retry < 2; retry++) {
        wr(notif(kNotifOffAceface), 0x0ACEFACEu);
        wr(kRegAxConnect, 1); // AX_CONNECT = connect

        for (uint32_t poll = 0; poll < 20; poll++) {
            status = rd(notif(kNotifOffStatus));
            if (status == 0xFFFFFFFFu) {
                *statusOut = status;
                return kIOReturnNoDevice;
            }
            if (status & (1u << 21)) { // connect ack
                // Config write to 0xC000 — NOT bank shifted.
                wr(0xC000 + 0, 0x0A);      // bank shift
                wr(0xC000 + 4, 0x17C);     // readback word count
                for (uint32_t i = 2; i <= 9; i++) {
                    wr(0xC000 + i * 4, 0);
                }
                // Readback is required: firmware treats it as acknowledgement.
                uint32_t rb = 0;
                for (uint32_t i = 0; i < 95; i++) {
                    rb = rd(notif(kNotifOffReadback) + i * 4);
                }
                (void)rb;
                wr(notif(kNotifOffStatus), 0); // clear status (write 0, not W1C)
                *statusOut = status;
                os_log(OS_LOG_DEFAULT,
                       "ApolloHW: acefaceHandshake ok status=0x%08x retry=%u",
                       status, retry);
                return kIOReturnSuccess;
            }
            IOSleep(50);
        }
    }

    *statusOut = status;
    os_log(OS_LOG_DEFAULT,
           "ApolloHW: acefaceHandshake timeout status=0x%08x", status);
    return kIOReturnTimeout;
}

kern_return_t
ApolloHW::dmaResetPulse()
{
    uint32_t dma;

    if (bar == nullptr) {
        return kIOReturnNoDevice;
    }

    dma = rd(kRegDmaCtrl);
    if (dma == 0xFFFFFFFFu) {
        return kIOReturnNoDevice;
    }
    wr(kRegDmaCtrl, dma | 0x1FE00u);
    wr(kRegDmaCtrl, dma);
    (void)rd(kRegDmaCtrl);
    IOSleep(50);

    os_log(OS_LOG_DEFAULT, "ApolloHW: dmaResetPulse done dma=0x%08x",
           rd(kRegDmaCtrl));
    return kIOReturnSuccess;
}

kern_return_t
ApolloHW::setClockAfterTransport(uint32_t rateIndex)
{
    uint32_t clockConfig, status, elapsed;

    if (bar == nullptr) {
        return kIOReturnNoDevice;
    }
    if (rateIndex < 1 || rateIndex > 6) {
        return kIOReturnBadArgument;
    }

    clockConfig = (rateIndex << 8) | kClockSourceInternal;
    os_log(OS_LOG_DEFAULT, "ApolloHW: setClockAfterTransport rateIdx=%u cfg=0x%08x",
           rateIndex, clockConfig);

    wr(notif(kNotifOffClockCfg), clockConfig);
    wr(kRegAxConnect, kAxClockDoorbell);

    status = 0;
    for (elapsed = 0; elapsed < 2000; elapsed += 10) {
        status = rd(notif(kNotifOffStatus));
        if (status == 0xFFFFFFFFu) {
            return kIOReturnNoDevice;
        }
        if (status & (kNotifBitSrate | kNotifBitTransport | kNotifBitEvent)) {
            break;
        }
        IOSleep(10);
    }

    if ((status & (kNotifBitSrate | kNotifBitTransport | kNotifBitEvent)) == 0) {
        os_log(OS_LOG_DEFAULT, "ApolloHW: setClockAfterTransport timeout status=0x%08x",
               status);
        return kIOReturnTimeout;
    }

    os_log(OS_LOG_DEFAULT, "ApolloHW: setClockAfterTransport ack=0x%08x after %u ms",
           status, elapsed);
    return kIOReturnSuccess;
}

// Rate index 1..6 → 44100/48000/88200/96000/176400/192000. 0 = unsupported.
uint32_t
ApolloHW::rateIndexForHz(double hz)
{
    static const double kRates[] = {
        44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0
    };

    for (uint32_t i = 0; i < 6; i++) {
        double diff = hz - kRates[i];
        if (diff < 0.0) {
            diff = -diff;
        }
        // Accept within 0.5 Hz (HAL may pass exact doubles).
        if (diff < 0.5) {
            return i + 1;
        }
    }
    return 0;
}

// FRAME_CFG pos_offset: 1x rates → 0x08, 2x → 0x10, 4x → 0x20.
uint32_t
ApolloHW::frameCfgForRateIndex(uint32_t idx)
{
    if (idx <= 2) {
        return 0x08;
    }
    if (idx <= 4) {
        return 0x10;
    }
    return 0x20;
}

// Device-reported locked sample rate (Hz) at notif bank +0x5C.
uint32_t
ApolloHW::reportedClockHz()
{
    return rd(notif(kNotifOffClockHz));
}

// One-shot disconnect/reconnect sequence. Sets *stageOut to failing step (1..9)
// or 0 on success. Does not recurse (caller may restore once).
static kern_return_t
changeSampleRateSequence(ApolloHW *hw, uint32_t rateIndex, uint32_t *stageOut)
{
    static const double kExpectedHz[] = {
        0.0, 44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0
    };
    uint32_t frames, frameCtr, reported, fence, status, aceStatus;
    kern_return_t ret;
    double expected, err;

    if (stageOut != nullptr) {
        *stageOut = 0;
    }
    if (hw == nullptr || hw->bar == nullptr) {
        if (stageOut != nullptr) {
            *stageOut = 1;
        }
        return kIOReturnNoDevice;
    }
    if (rateIndex < 1 || rateIndex > 6) {
        if (stageOut != nullptr) {
            *stageOut = 1;
        }
        return kIOReturnBadArgument;
    }

    frames = hw->ringFrames != 0 ? hw->ringFrames : 8192;

    // 1+2. Soft disconnect, mirroring Linux ua_audio_disconnect(): stop the
    // transport and interrupts FIRST, and only send the hard AX_DISCONNECT when
    // the mixer DSP is NOT alive. Per the Linux source, AX_DISCONNECT "kills the
    // mixer DSP readback, and reconnect alone can't restart it without a full
    // firmware reload" — and we do not implement firmware loading, so an
    // unguarded disconnect would need a physical power cycle to recover.
    if (stageOut != nullptr) {
        *stageOut = 2;
    }
    hw->wr(kRegAxControl, 0);           // stop transport, clear all control bits
    hw->wr(kRegImr, 0);                 // disable interrupts
    hw->wr(kRegImrHi, 0);
    IOSleep(50);                        // let firmware quiesce DMA

    {
        uint32_t seqWr = hw->rd(kRegMixerSeqWr);
        uint32_t seqRd = hw->rd(kRegMixerSeqRd);
        bool mixerAlive = (seqRd > 0) && (seqRd == seqWr);
        if (!mixerAlive) {
            if (stageOut != nullptr) {
                *stageOut = 1;
            }
            hw->wr(kRegAxConnect, 0x10);
            IOSleep(50);
        }
    }

    // 3. frame cfg + re-write BUF_SIZE / DMA_BLKSZ (restart re-reads them)
    if (stageOut != nullptr) {
        *stageOut = 3;
    }
    hw->wr(kRegAxFrameCfg, ApolloHW::frameCfgForRateIndex(rateIndex));
    hw->wr(kRegAxBufSize, frames - 1);
    hw->wr(kRegAxDmaBlksz, ((frames - 1) * 8u) >> 10);

    // 4. arm + fence + >=1 ms
    if (stageOut != nullptr) {
        *stageOut = 4;
    }
    hw->wr(kRegAxControl, kAxCtrlDmaEn);
    fence = hw->rd(kRegAxFence);
    if (fence == 0xFFFFFFFFu) {
        return kIOReturnNoDevice;
    }
    IOSleep(2);

    // 5. start
    if (stageOut != nullptr) {
        *stageOut = 5;
    }
    hw->wr(kRegAxControl, kAxCtrlStartExt);

    // 6. poll FRAME_CTR non-zero
    if (stageOut != nullptr) {
        *stageOut = 6;
    }
    frameCtr = 0;
    for (uint32_t i = 0; i < 10; i++) {
        frameCtr = hw->rd(kRegAxFrameCtr);
        if (frameCtr == 0xFFFFFFFFu) {
            return kIOReturnNoDevice;
        }
        if (frameCtr != 0) {
            break;
        }
        IOSleep(2);
    }
    if (frameCtr == 0) {
        os_log(OS_LOG_DEFAULT,
               "ApolloHW: changeSampleRate FRAME_CTR timeout rateIdx=%u",
               rateIndex);
        return kIOReturnTimeout;
    }

    // 7. ACEFACE — required to gate DSP/ring. Timeout non-fatal only if already
    // connected (status bit21 set).
    if (stageOut != nullptr) {
        *stageOut = 7;
    }
    aceStatus = 0;
    ret = hw->acefaceHandshake(&aceStatus);
    if (ret == kIOReturnNoDevice) {
        return kIOReturnNoDevice;
    }
    if (ret != kIOReturnSuccess) {
        status = hw->rd(hw->notif(kNotifOffStatus));
        if (status == 0xFFFFFFFFu) {
            return kIOReturnNoDevice;
        }
        if ((status & (1u << 21)) == 0) {
            os_log(OS_LOG_DEFAULT,
                   "ApolloHW: changeSampleRate aceface fail status=0x%08x",
                   status);
            return ret;
        }
        os_log(OS_LOG_DEFAULT,
               "ApolloHW: changeSampleRate aceface timeout but connected "
               "status=0x%08x (continuing)",
               status);
    }

    // 8. clock cfg + doorbell + status poll
    if (stageOut != nullptr) {
        *stageOut = 8;
    }
    ret = hw->setClockAfterTransport(rateIndex);
    if (ret != kIOReturnSuccess) {
        return ret;
    }

    // 9. settle + verify reported clock within 1%
    if (stageOut != nullptr) {
        *stageOut = 9;
    }
    IOSleep(30);
    reported = hw->reportedClockHz();
    if (reported == 0xFFFFFFFFu) {
        return kIOReturnNoDevice;
    }
    expected = kExpectedHz[rateIndex];
    err = static_cast<double>(reported) - expected;
    if (err < 0.0) {
        err = -err;
    }
    if (expected <= 0.0 || (err / expected) > 0.01) {
        os_log(OS_LOG_DEFAULT,
               "ApolloHW: changeSampleRate verify fail reported=%u expected=%.0f",
               reported, expected);
        return kIOReturnIOError;
    }

    if (stageOut != nullptr) {
        *stageOut = 0;
    }
    os_log(OS_LOG_DEFAULT,
           "ApolloHW: changeSampleRate ok rateIdx=%u reported=%u FRAME_CTR=0x%08x",
           rateIndex, reported, frameCtr);
    return kIOReturnSuccess;
}

// Full disconnect/reconnect rate change with one-shot restore on failure.
kern_return_t
ApolloHW::changeSampleRate(uint32_t rateIndex, uint32_t previousRateIndex,
                           uint32_t *stageOut, uint32_t *reportedHzOut)
{
    uint32_t stage = 0;
    kern_return_t ret;

    if (bar == nullptr) {
        if (stageOut != nullptr) {
            *stageOut = 1;
        }
        if (reportedHzOut != nullptr) {
            *reportedHzOut = 0;
        }
        return kIOReturnNoDevice;
    }
    if (rateIndex < 1 || rateIndex > 6) {
        if (stageOut != nullptr) {
            *stageOut = 1;
        }
        if (reportedHzOut != nullptr) {
            *reportedHzOut = reportedClockHz();
        }
        return kIOReturnBadArgument;
    }

    os_log(OS_LOG_DEFAULT,
           "ApolloHW: changeSampleRate rateIdx=%u prevIdx=%u",
           rateIndex, previousRateIndex);

    ret = changeSampleRateSequence(this, rateIndex, &stage);
    if (stageOut != nullptr) {
        *stageOut = stage;
    }
    if (reportedHzOut != nullptr) {
        *reportedHzOut = reportedClockHz();
    }

    if (ret != kIOReturnSuccess) {
        // One restore attempt only — do not recurse; keep original fail stage.
        if (previousRateIndex >= 1 && previousRateIndex <= 6 &&
            previousRateIndex != rateIndex) {
            uint32_t restoreStage = 0;
            os_log(OS_LOG_DEFAULT,
                   "ApolloHW: changeSampleRate restore prevIdx=%u after stage=%u err=0x%x",
                   previousRateIndex, stage, ret);
            (void)changeSampleRateSequence(this, previousRateIndex, &restoreStage);
            if (reportedHzOut != nullptr) {
                *reportedHzOut = reportedClockHz();
            }
        }
        return ret;
    }

    return kIOReturnSuccess;
}

kern_return_t
ApolloHW::prepareTransport(uint32_t rateIndex)
{
    uint32_t frames, blockSize, posOffset, readback, frameCtr, imrHi, elapsed;

    if (bar == nullptr) {
        return kIOReturnNoDevice;
    }
    if (playCh == 0 || recCh == 0) {
        os_log(OS_LOG_DEFAULT, "ApolloHW: prepareTransport: channels unset");
        return kIOReturnBadArgument;
    }

    frames = ringFrames != 0 ? ringFrames : 8192;
    os_log(OS_LOG_DEFAULT,
           "ApolloHW: prepareTransport rateIdx=%u play=%u rec=%u frames=%u",
           rateIndex, playCh, recCh, frames);

    // 1. BUF_SIZE = frames - 1
    wr(kRegAxBufSize, frames - 1);

    // 2. DMA_BLKSZ = ((frames-1) * play_ch) >> 10
    blockSize = ((frames - 1) * playCh) >> 10;
    wr(kRegAxDmaBlksz, blockSize);

    // 3. clear SAMPLE_POS
    wr(kRegAxSamplePos, 0);

    // 4. enable timer vector (periodic → IMR_HI bit 30)
    imrHi = rd(kRegImrHi);
    wr(kRegImrHi, imrHi | kImrHiBitPeriodic);

    // 5. clear SAMPLE_POS again
    wr(kRegAxSamplePos, 0);

    // 6. fence read SAMPLE_POS
    (void)rd(kRegAxSamplePos);

    // 7. AX_CONTROL = 0
    wr(kRegAxControl, 0);

    // 8. FRAME_CFG pos_offset 0x08/0x10/0x20 for 1x/2x/4x
    if (rateIndex <= 2) {
        posOffset = 0x08;
    } else if (rateIndex <= 4) {
        posOffset = 0x10;
    } else {
        posOffset = 0x20;
    }
    wr(kRegAxFrameCfg, posOffset);

    // 9–10. PLAY_CH / REC_CH
    wr(kRegAxPlayCh, playCh);
    wr(kRegAxRecCh, recCh);

    // 11. ARM — AX_CONTROL = 1
    wr(kRegAxControl, kAxCtrlDmaEn);

    // 12. fence read 0x22C0
    readback = rd(kRegAxFence);

    // 13. P2P_ROUTE = 0x100|(playCh-1) AFTER dma enable
    wr(kRegAxP2pRoute, 0x100u | (playCh - 1));

    os_log(OS_LOG_DEFAULT, "ApolloHW: armed BLKSZ=%u FENCE=0x%x",
           blockSize, readback);

    // 14. poll FRAME_CTR for advancement (bounded)
    frameCtr = 0;
    for (elapsed = 0; elapsed < 100; elapsed++) {
        frameCtr = rd(kRegAxFrameCtr);
        if (frameCtr != 0) {
            break;
        }
        IOSleep(1);
    }
    if (frameCtr == 0) {
        os_log(OS_LOG_DEFAULT, "ApolloHW: FRAME_CTR timeout after %u ms",
               elapsed);
        return kIOReturnTimeout;
    }

    // 15. enable end-of-buffer vector (IMR_HI bit 31)
    imrHi = rd(kRegImrHi);
    wr(kRegImrHi, imrHi | kImrHiBitEndBuffer);

    os_log(OS_LOG_DEFAULT, "ApolloHW: prepareTransport done FRAME_CTR=0x%08x",
           frameCtr);
    return kIOReturnSuccess;
}

kern_return_t
ApolloHW::startTransport()
{
    uint32_t readback;

    if (bar == nullptr) {
        return kIOReturnNoDevice;
    }

    // ≥1 ms between ARM (CTRL=1) and START; back-to-back writes dropped.
    IOSleep(2);

    os_log(OS_LOG_DEFAULT, "ApolloHW: startTransport AX_CONTROL=0x%x",
           kAxCtrlStartExt);
    wr(kRegAxControl, kAxCtrlStartExt);

    readback = rd(kRegAxControl);
    if (readback == 0xFFFFFFFFu) {
        os_log(OS_LOG_DEFAULT, "ApolloHW: startTransport: unreachable");
        return kIOReturnNoDevice;
    }
    os_log(OS_LOG_DEFAULT, "ApolloHW: startTransport CTRL=0x%08x SP=0x%08x",
           readback, rd(kRegAxSamplePos));
    return kIOReturnSuccess;
}

kern_return_t
ApolloHW::stopTransport()
{
    if (bar == nullptr) {
        return kIOReturnNoDevice;
    }
    os_log(OS_LOG_DEFAULT, "ApolloHW: stopTransport");
    wr(kRegAxControl, 0);
    wr(kRegTransport, 0);
    return kIOReturnSuccess;
}

// MUST be called after startTransport. Clock source MUST be 0x0C.
kern_return_t
ApolloHW::setClock(uint32_t rateIndex)
{
    return setClockAfterTransport(rateIndex);
}

uint32_t
ApolloHW::samplePos() const
{
    return rd(kRegAxSamplePos);
}
