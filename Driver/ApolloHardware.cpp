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
        uint32_t v30 = rd(kRegNotifBase + shift * 4 + kNotifOffConnectAck);
        uint32_t v74 = rd(kRegNotifBase + shift * 4 + kNotifOffClockCfg);
        bool ok = (v30 != 0u && v30 != 0xFFFFFFFFu) &&
                  (v74 != 0u && v74 != 0xFFFFFFFFu);

        os_log(OS_LOG_DEFAULT,
               "ApolloHW: bankprobe shift=%u off30=0x%08x off74=0x%08x %s",
               shift, v30, v74, ok ? "plausible" : "skip");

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

kern_return_t
ApolloHW::resetDMA()
{
    uint32_t val, valClean, valReset;
    bool v2;

    if (bar == nullptr) {
        return kIOReturnNoDevice;
    }

    v2  = ((int32_t)rd(kRegFpgaRev) < 0); // bit31 set ⇒ v2
    val = rd(kRegDmaCtrl);
    os_log(OS_LOG_DEFAULT, "ApolloHW: resetDMA before=0x%08x v2=%d", val, (int)v2);

    if (v2) {
        valClean = (val & ~kDmaResetV2Clr) | 0x1;
        valReset = valClean | kDmaResetV2Mask;
    } else {
        valClean = (val & ~kDmaResetV1Clr) | 0x1;
        valReset = valClean | kDmaResetV1Mask;
    }

    wr(kRegDmaCtrl, valReset); // assert strobes [16:9]
    wr(kRegDmaCtrl, valClean); // deassert
    (void)rd(kRegDmaCtrl);

    wr(kRegIsr, 0xFFFFFFFFu);
    if (v2) {
        wr(kRegIsrHi, 0xFFFFFFFFu);
    }

    IOSleep(50); // settle after DMA reset pulses

    os_log(OS_LOG_DEFAULT, "ApolloHW: resetDMA after=0x%08x", rd(kRegDmaCtrl));
    return kIOReturnSuccess;
}

kern_return_t
ApolloHW::programSGTable(uint32_t tableBase, const uint64_t *pageAddrs,
                         uint32_t pageCount)
{
    if (bar == nullptr) {
        return kIOReturnNoDevice;
    }
    if (pageAddrs == nullptr || pageCount == 0 || pageCount > kMaxSgEntries) {
        return kIOReturnBadArgument;
    }

    os_log(OS_LOG_DEFAULT,
           "ApolloHW: programSGTable base=0x%x pages=%u first=0x%llx",
           tableBase, pageCount, (unsigned long long)pageAddrs[0]);

    for (uint32_t i = 0; i < pageCount; i++) {
        uint64_t addr = pageAddrs[i];
        if ((addr >> 32) != 0) {
            os_log(OS_LOG_DEFAULT,
                   "ApolloHW: programSGTable page %u exceeds 32-bit DMA", i);
            return kIOReturnDMAError;
        }
        wr(tableBase + i * 8,     (uint32_t)(addr & 0xFFFFFFFFu));
        wr(tableBase + i * 8 + 4, (uint32_t)(addr >> 32));
    }
    return kIOReturnSuccess;
}

// Mandatory order: entries → DOORBELL (+0x24) → THEN WRITE_PTR (+0x20).
static void
ringSubmit(ApolloHW *hw, uint32_t bank, uint32_t cmd, uint32_t param,
           uint32_t writePtr)
{
    hw->wr(bank + 0x00, cmd);
    hw->wr(bank + 0x04, param);
    hw->wr(bank + 0x08, 0);
    hw->wr(bank + 0x0C, 0);
    (void)hw->rd(bank + 0x00); // fence
    hw->wr(bank + kRingDoorbell, writePtr);
    hw->wr(bank + kRingWritePtr, writePtr);
}

kern_return_t
ApolloHW::ringConnect()
{
    if (bar == nullptr) {
        return kIOReturnNoDevice;
    }

    os_log(OS_LOG_DEFAULT, "ApolloHW: ringConnect CONNECT+FINALIZE @0x%04x",
           kDspBank0);

    ringSubmit(this, kDspBank0, kDspCmdConnect, 1, 1);
    IOSleep(5);
    ringSubmit(this, kDspBank0, kDspCmdFinalize, 0, 1);
    IOSleep(5);

    os_log(OS_LOG_DEFAULT, "ApolloHW: ringConnect done");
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
    uint32_t clockConfig, status, elapsed;

    if (bar == nullptr) {
        return kIOReturnNoDevice;
    }
    if (rateIndex < 1 || rateIndex > 6) {
        return kIOReturnBadArgument;
    }

    clockConfig = kClockSourceInternal | (rateIndex << 8);
    os_log(OS_LOG_DEFAULT, "ApolloHW: setClock rateIdx=%u config=0x%08x",
           rateIndex, clockConfig);

    wr(notif(kNotifOffClockCfg), clockConfig);
    wr(kRegAxConnect, kAxClockDoorbell);

    status = 0;
    for (elapsed = 0; elapsed < 2000; elapsed += 10) {
        status = rd(notif(kNotifOffConnectAck));
        if (status == 0xFFFFFFFFu) {
            return kIOReturnNoDevice;
        }
        if (status & (kNotifBitSrate | kNotifBitTransport | kNotifBitEvent)) {
            break;
        }
        IOSleep(10);
    }

    if ((status & (kNotifBitSrate | kNotifBitTransport | kNotifBitEvent)) == 0) {
        os_log(OS_LOG_DEFAULT, "ApolloHW: setClock timeout status=0x%08x",
               status);
        return kIOReturnTimeout;
    }

    os_log(OS_LOG_DEFAULT, "ApolloHW: setClock ack=0x%08x after %u ms",
           status, elapsed);
    return kIOReturnSuccess;
}

uint32_t
ApolloHW::samplePos() const
{
    return rd(kRegAxSamplePos);
}
