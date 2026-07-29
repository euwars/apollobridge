// Apollo Twin X — BAR0 hardware-sequence helpers (plain C++, no IIG/IOService).
// Spec: PORTING-NOTES.md (ordering rules are mandatory).

#pragma once

#include <stdint.h>
#include <mach/kern_return.h>

// Key BAR0 offsets from PORTING-NOTES. AX block members without an exact
// offset there use natural 0x2240-block order — VERIFY against ua_apollo.h.
static constexpr uint32_t kRegSerialBase  = 0x0020;
static constexpr uint32_t kRegFpgaRev     = 0x2218;
static constexpr uint32_t kRegExtCaps     = 0x2234;
static constexpr uint32_t kRegDmaCtrl     = 0x2200;
static constexpr uint32_t kRegImr         = 0x2204;
static constexpr uint32_t kRegIsr         = 0x2208;
static constexpr uint32_t kRegTransport   = 0x2220;
static constexpr uint32_t kRegIsrHi       = 0x2264;
static constexpr uint32_t kRegImrHi       = 0x2268;

static constexpr uint32_t kRegAxBufSize   = 0x2240; // VERIFY against ua_apollo.h
static constexpr uint32_t kRegAxSamplePos = 0x2244; // PORTING-NOTES
static constexpr uint32_t kRegAxControl   = 0x2248; // VERIFY against ua_apollo.h
static constexpr uint32_t kRegAxP2pRoute  = 0x224C; // VERIFY against ua_apollo.h
static constexpr uint32_t kRegAxPlayCh    = 0x2250; // VERIFY against ua_apollo.h
static constexpr uint32_t kRegAxFrameCtr  = 0x2254; // VERIFY against ua_apollo.h
static constexpr uint32_t kRegAxFrameCfg  = 0x2258; // VERIFY against ua_apollo.h
static constexpr uint32_t kRegAxRecCh     = 0x225C; // VERIFY against ua_apollo.h
static constexpr uint32_t kRegAxConnect   = 0x2260; // PORTING-NOTES
static constexpr uint32_t kRegAxDmaBlksz  = 0x226C; // VERIFY against ua_apollo.h
static constexpr uint32_t kRegAxTimerCfg  = 0x2270; // PORTING-NOTES
static constexpr uint32_t kRegAxFence     = 0x22C0; // fence-read

static constexpr uint32_t kRegPlaySgBase  = 0x8000;
static constexpr uint32_t kRegRecSgBase   = 0xA000;
static constexpr uint32_t kRegNotifBase   = 0xC000;

// notif(off) = 0xC000 + bankShift*4 + off
static constexpr uint32_t kNotifOffConnectAck = 0x30;
static constexpr uint32_t kNotifOffClockCfg   = 0x74;

static constexpr uint32_t kDspBank0       = 0x2000;
static constexpr uint32_t kRingWritePtr   = 0x20;
static constexpr uint32_t kRingDoorbell   = 0x24;

static constexpr uint32_t kDspCmdConnect  = 0x00230002;
static constexpr uint32_t kDspCmdFinalize = 0x00100002;

static constexpr uint32_t kAxCtrlDmaEn    = 0x1;
static constexpr uint32_t kAxCtrlStartExt = 0x20F;

static constexpr uint32_t kClockSourceInternal = 0x0C; // MUST be 0x0C, not 0
static constexpr uint32_t kAxClockDoorbell     = 4;

static constexpr uint32_t kNotifBitTransport = (1u << 4);
static constexpr uint32_t kNotifBitEvent     = (1u << 5);
static constexpr uint32_t kNotifBitSrate     = (1u << 22);

// Logical 0x46/0x47 → HW bits 62/63 → IMR_HI bits 30/31
static constexpr uint32_t kImrHiBitPeriodic  = (1u << 30);
static constexpr uint32_t kImrHiBitEndBuffer = (1u << 31);

static constexpr uint32_t kDmaResetV2Mask = 0x1FE00;
static constexpr uint32_t kDmaResetV2Clr  = 0x1FFFE;
static constexpr uint32_t kDmaResetV1Mask = 0x1E00;
static constexpr uint32_t kDmaResetV1Clr  = 0x1E1E;

static constexpr uint32_t kDevTwinX         = 0x23;
static constexpr uint32_t kDevTwinXGen2     = 0x3A;
static constexpr uint32_t kDefaultBankShift = 0x0A;
static constexpr uint32_t kMaxSgEntries     = 1024;

struct ApolloHW {
    volatile uint32_t *bar;
    uint64_t           barLen;
    uint32_t           bankShift;
    uint32_t           playCh;
    uint32_t           recCh;
    uint32_t           ringFrames;

    uint32_t rd(uint32_t off) const;
    void     wr(uint32_t off, uint32_t v);
    uint32_t notif(uint32_t off) const; // 0xC000 + bankShift*4 + off

    kern_return_t probeIdentity(uint32_t *devTypeOut, char serial[17]);
    kern_return_t detectBankShift(uint32_t *shiftOut);
    kern_return_t resetDMA();
    kern_return_t programSGTable(uint32_t tableBase, const uint64_t *pageAddrs,
                                 uint32_t pageCount);
    kern_return_t ringConnect();
    kern_return_t prepareTransport(uint32_t rateIndex);
    kern_return_t startTransport();
    kern_return_t stopTransport();
    kern_return_t setClock(uint32_t rateIndex); // MUST be after startTransport
    uint32_t      samplePos() const;           // AX_SAMPLE_POS 0x2244
};
