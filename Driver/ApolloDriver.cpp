#include <os/log.h>
#include <string.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IOMemoryDescriptor.h>
#include <DriverKit/IOMemoryMap.h>
#include <DriverKit/IOService.h>
#include <DriverKit/OSArray.h>
#include <DriverKit/OSDictionary.h>
#include <DriverKit/OSNumber.h>
#include <DriverKit/OSSharedPtr.h>
#include <DriverKit/OSString.h>
#include <PCIDriverKit/PCIDriverKit.h>
#include <AudioDriverKit/AudioDriverKit.h>

#include "ApolloDriver.h"
#include "ApolloAudioDevice.h"
#include "ApolloDMA.h"
#include "ApolloHardware.h"
#include "ApolloShared.h"

using namespace AudioDriverKit;

static constexpr uint32_t kRingFrames = 8192;
static constexpr uint64_t kRingBytes  = 256ull * 1024; // ring = 8192 frames * 8ch * 4B
static constexpr uint32_t kSgPages    = 1024;

struct ApolloDriver_IVars
{
    IOPCIDevice  *pciDevice;
    IOMemoryMap  *barMap;
    uint64_t      barBase;
    uint64_t      barLength;

    ApolloDMABuffer                     playBuf;
    ApolloDMABuffer                     recBuf;
    ApolloDMABuffer                     cmdRingBufs[kMaxDsps];
    ApolloRing                          cmdRings[kMaxDsps];
    uint32_t                            numDsps;
    uint32_t                            fwV2;
    uint32_t                            bringupStage;
    uint32_t                            samplePosA;
    uint32_t                            samplePosB;
    uint32_t                            bankShift;
    uint32_t                            acefaceStatus;
    uint32_t                            acefaceRet;
    uint32_t                            frameCtrAfterStart;
    uint32_t                            notifStatusFinal;
    OSSharedPtr<ApolloAudioDevice>      audioDevice;
    OSSharedPtr<IOUserAudioStream>      playStream;
    char                                audioFailReason[128];
    uint32_t                            audioDeviceCreated;
    uint32_t                            audioStreamCreated;
    uint32_t                            currentRateIndex; // 1..6 after bring-up / rate change
    // Rate-change instrumentation (ApolloDiag)
    uint32_t                            rateChangeCount;
    uint32_t                            lastRateRequestedHz;
    uint32_t                            lastRateResult;
    uint32_t                            lastRateStage;
    uint32_t                            reportedHzAfterChange;
};

static inline uint32_t
bar_read32(ApolloDriver_IVars *ivars, uint32_t off)
{
    if (ivars == nullptr || ivars->barBase == 0 ||
        (uint64_t)off + sizeof(uint32_t) > ivars->barLength) {
        return 0xFFFFFFFFu;
    }
    return *(volatile uint32_t *)(uintptr_t)(ivars->barBase + off);
}

static inline void __attribute__((unused))
bar_write32(ApolloDriver_IVars *ivars, uint32_t off, uint32_t val)
{
    if (ivars == nullptr || ivars->barBase == 0 ||
        (uint64_t)off + sizeof(uint32_t) > ivars->barLength) {
        return;
    }
    *(volatile uint32_t *)(uintptr_t)(ivars->barBase + off) = val;
}

uint64_t
apolloDriverBarBase(ApolloDriver *drv)
{
    if (drv == nullptr || drv->ivars == nullptr) {
        return 0;
    }
    return drv->ivars->barBase;
}

uint64_t
apolloDriverBarLen(ApolloDriver *drv)
{
    if (drv == nullptr || drv->ivars == nullptr) {
        return 0;
    }
    return drv->ivars->barLength;
}

uint32_t
apolloDriverBarRead32(ApolloDriver *drv, uint32_t off)
{
    if (drv == nullptr || drv->ivars == nullptr) {
        return 0xFFFFFFFFu;
    }
    return bar_read32(drv->ivars, off);
}

uint32_t
apolloDriverSamplePos(ApolloDriver *drv)
{
    if (drv == nullptr || drv->ivars == nullptr) {
        return 0xFFFFFFFFu;
    }
    return bar_read32(drv->ivars, 0x2244u);
}

bool
apolloDriverReadPciIds(ApolloDriver *drv, uint16_t *vendor,
                       uint16_t *device, uint16_t *command)
{
    if (drv == nullptr || drv->ivars == nullptr ||
        drv->ivars->pciDevice == nullptr ||
        vendor == nullptr || device == nullptr || command == nullptr) {
        return false;
    }
    drv->ivars->pciDevice->ConfigurationRead16(kIOPCIConfigurationOffsetVendorID, vendor);
    drv->ivars->pciDevice->ConfigurationRead16(kIOPCIConfigurationOffsetDeviceID, device);
    drv->ivars->pciDevice->ConfigurationRead16(kIOPCIConfigurationOffsetCommand, command);
    return true;
}

const char *
apolloDriverAudioFailReason(ApolloDriver *drv)
{
    if (drv == nullptr || drv->ivars == nullptr) {
        return "";
    }
    return drv->ivars->audioFailReason;
}

uint32_t
apolloDriverAudioFlags(ApolloDriver *drv)
{
    uint32_t flags = 0;
    if (drv == nullptr || drv->ivars == nullptr) {
        return 0;
    }
    if (drv->ivars->audioDeviceCreated) {
        flags |= 1u;
    }
    if (drv->ivars->audioStreamCreated) {
        flags |= 2u;
    }
    return flags;
}

void
apolloDriverGetBringupDiag(ApolloDriver *drv,
                           uint32_t *samplePosA, uint32_t *samplePosB,
                           uint32_t *numDsps, uint32_t *fwV2,
                           uint32_t *bringupStage)
{
    if (samplePosA != nullptr) {
        *samplePosA = 0;
    }
    if (samplePosB != nullptr) {
        *samplePosB = 0;
    }
    if (numDsps != nullptr) {
        *numDsps = 0;
    }
    if (fwV2 != nullptr) {
        *fwV2 = 0;
    }
    if (bringupStage != nullptr) {
        *bringupStage = 0;
    }
    if (drv == nullptr || drv->ivars == nullptr) {
        return;
    }
    if (samplePosA != nullptr) {
        *samplePosA = drv->ivars->samplePosA;
    }
    if (samplePosB != nullptr) {
        *samplePosB = drv->ivars->samplePosB;
    }
    if (numDsps != nullptr) {
        *numDsps = drv->ivars->numDsps;
    }
    if (fwV2 != nullptr) {
        *fwV2 = drv->ivars->fwV2;
    }
    if (bringupStage != nullptr) {
        *bringupStage = drv->ivars->bringupStage;
    }
}

void
apolloDriverGetAcefaceDiag(ApolloDriver *drv,
                           uint32_t *acefaceStatus, uint32_t *acefaceRet,
                           uint32_t *frameCtrAfterStart,
                           uint32_t *notifStatusFinal)
{
    if (acefaceStatus != nullptr) {
        *acefaceStatus = 0;
    }
    if (acefaceRet != nullptr) {
        *acefaceRet = 0;
    }
    if (frameCtrAfterStart != nullptr) {
        *frameCtrAfterStart = 0;
    }
    if (notifStatusFinal != nullptr) {
        *notifStatusFinal = 0;
    }
    if (drv == nullptr || drv->ivars == nullptr) {
        return;
    }
    if (acefaceStatus != nullptr) {
        *acefaceStatus = drv->ivars->acefaceStatus;
    }
    if (acefaceRet != nullptr) {
        *acefaceRet = drv->ivars->acefaceRet;
    }
    if (frameCtrAfterStart != nullptr) {
        *frameCtrAfterStart = drv->ivars->frameCtrAfterStart;
    }
    if (notifStatusFinal != nullptr) {
        *notifStatusFinal = drv->ivars->notifStatusFinal;
    }
}

uint32_t
apolloDriverBankShift(ApolloDriver *drv)
{
    if (drv == nullptr || drv->ivars == nullptr) {
        return 0;
    }
    return drv->ivars->bankShift;
}

void
apolloDriverAudioCounters(ApolloDriver *drv, ApolloAudioCounters *out)
{
    if (out == nullptr) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (drv == nullptr || drv->ivars == nullptr || !drv->ivars->audioDevice) {
        return;
    }
    drv->ivars->audioDevice->CopyAudioCounters(out);
}

void
apolloDriverRingStats(ApolloDriver *drv, uint32_t *peakPerCh,
                      uint32_t *nonZeroFrames)
{
    if (peakPerCh != nullptr) {
        for (uint32_t i = 0; i < 8; i++) {
            peakPerCh[i] = 0;
        }
    }
    if (nonZeroFrames != nullptr) {
        *nonZeroFrames = 0;
    }
    if (drv == nullptr || drv->ivars == nullptr) {
        return;
    }
    const int32_t *samples = (const int32_t *)drv->ivars->playBuf.cpu;
    if (samples == nullptr) {
        return;
    }

    uint32_t peaks[8] = {};
    uint32_t nz = 0;
    for (uint32_t f = 0; f < kRingFrames; f++) {
        bool any = false;
        for (uint32_t ch = 0; ch < 8; ch++) {
            int32_t s = samples[f * 8u + ch];
            uint32_t absVal;
            if (s == (int32_t)0x80000000) {
                absVal = 0x80000000u;
            } else if (s < 0) {
                absVal = (uint32_t)(-s);
            } else {
                absVal = (uint32_t)s;
            }
            if (absVal > peaks[ch]) {
                peaks[ch] = absVal;
            }
            if (s != 0) {
                any = true;
            }
        }
        if (any) {
            nz++;
        }
    }
    if (peakPerCh != nullptr) {
        for (uint32_t i = 0; i < 8; i++) {
            peakPerCh[i] = peaks[i];
        }
    }
    if (nonZeroFrames != nullptr) {
        *nonZeroFrames = nz;
    }
}

void
apolloDriverZeroRing(ApolloDriver *drv)
{
    if (drv == nullptr || drv->ivars == nullptr) {
        return;
    }
    void *cpu = drv->ivars->playBuf.cpu;
    if (cpu == nullptr) {
        return;
    }
    memset(cpu, 0, drv->ivars->playBuf.length);
}

kern_return_t
apolloDriverChangeRate(ApolloDriver *drv, double hz)
{
    ApolloHW hw = {};
    uint32_t rateIndex, stage = 0, reported = 0;
    uint32_t previousRateIndex;
    kern_return_t ret;

    if (drv == nullptr || drv->ivars == nullptr || drv->ivars->barBase == 0) {
        return kIOReturnNoDevice;
    }

    drv->ivars->rateChangeCount++;
    drv->ivars->lastRateRequestedHz = (uint32_t)(hz + 0.5);

    rateIndex = ApolloHW::rateIndexForHz(hz);
    if (rateIndex == 0) {
        os_log(OS_LOG_DEFAULT, "ApolloDriver: changeRate unsupported hz=%.1f", hz);
        drv->ivars->lastRateResult = (uint32_t)kIOReturnUnsupported;
        drv->ivars->lastRateStage = 0;
        drv->ivars->reportedHzAfterChange = 0;
        return kIOReturnUnsupported;
    }

    hw.bar        = (volatile uint32_t *)(uintptr_t)drv->ivars->barBase;
    hw.barLen     = drv->ivars->barLength;
    hw.bankShift  = drv->ivars->bankShift != 0 ? drv->ivars->bankShift
                                               : kDefaultBankShift;
    hw.playCh     = 8;
    hw.recCh      = 8;
    hw.ringFrames = kRingFrames;

    previousRateIndex = drv->ivars->currentRateIndex;
    ret = hw.changeSampleRate(rateIndex, previousRateIndex, &stage, &reported);
    drv->ivars->lastRateResult = (uint32_t)ret;
    drv->ivars->lastRateStage = stage;
    drv->ivars->reportedHzAfterChange = reported;
    if (ret == kIOReturnSuccess) {
        drv->ivars->currentRateIndex = rateIndex;
    }
    return ret;
}

uint32_t
apolloDriverCurrentRateIndex(ApolloDriver *drv)
{
    if (drv == nullptr || drv->ivars == nullptr) {
        return 0;
    }
    return drv->ivars->currentRateIndex;
}

void
apolloDriverGetRateChangeDiag(ApolloDriver *drv,
                              uint32_t *rateChangeCount,
                              uint32_t *lastRateRequestedHz,
                              uint32_t *lastRateResult,
                              uint32_t *lastRateStage,
                              uint32_t *reportedHzAfterChange)
{
    if (rateChangeCount != nullptr) {
        *rateChangeCount = 0;
    }
    if (lastRateRequestedHz != nullptr) {
        *lastRateRequestedHz = 0;
    }
    if (lastRateResult != nullptr) {
        *lastRateResult = 0;
    }
    if (lastRateStage != nullptr) {
        *lastRateStage = 0;
    }
    if (reportedHzAfterChange != nullptr) {
        *reportedHzAfterChange = 0;
    }
    if (drv == nullptr || drv->ivars == nullptr) {
        return;
    }
    if (rateChangeCount != nullptr) {
        *rateChangeCount = drv->ivars->rateChangeCount;
    }
    if (lastRateRequestedHz != nullptr) {
        *lastRateRequestedHz = drv->ivars->lastRateRequestedHz;
    }
    if (lastRateResult != nullptr) {
        *lastRateResult = drv->ivars->lastRateResult;
    }
    if (lastRateStage != nullptr) {
        *lastRateStage = drv->ivars->lastRateStage;
    }
    if (reportedHzAfterChange != nullptr) {
        *reportedHzAfterChange = drv->ivars->reportedHzAfterChange;
    }
}

void
apolloDriverSetLastRateResult(ApolloDriver *drv, kern_return_t ret)
{
    if (drv == nullptr || drv->ivars == nullptr) {
        return;
    }
    drv->ivars->lastRateResult = (uint32_t)ret;
}

static void
PublishProbeDict(ApolloDriver *self, OSDictionary *dict)
{
    if (self == nullptr || dict == nullptr) {
        return;
    }
    self->SetProperties(dict);
    dict->release();
}

static void
PublishProbeStatusOnly(ApolloDriver *self, const char *status)
{
    OSDictionary *dict;
    OSString *str;

    if (self == nullptr || status == nullptr) {
        return;
    }
    dict = OSDictionary::withCapacity(1);
    if (dict == nullptr) {
        return;
    }
    str = OSString::withCString(status);
    if (str != nullptr) {
        dict->setObject("ApolloProbeStatus", str);
        str->release();
    }
    PublishProbeDict(self, dict);
}

// Plain (non-IIG) private helper — identity dump is read-only beyond PCI command.
// Also publishes probe results as IOKit registry properties for ioreg.
static kern_return_t
ReadDeviceIdentity(ApolloDriver *self, ApolloDriver_IVars *ivars,
                   uint16_t vendorID, uint16_t deviceID, uint16_t command)
{
    char serial[17];
    uint32_t fpga, extCaps, seqWr, seqRd, transport, dmaCtrl;
    OSDictionary *dict;
    OSNumber *num;
    OSString *str;
    OSArray *bankProbe;
    OSArray *bankProbeClock;
    uint32_t shift;

    if (ivars == nullptr || ivars->barMap == nullptr || ivars->barBase == 0) {
        os_log(OS_LOG_DEFAULT, "ApolloDriver: ReadDeviceIdentity: no BAR mapping");
        PublishProbeStatusOnly(self, "no BAR mapping");
        return kIOReturnNoDevice;
    }

    fpga      = bar_read32(ivars, 0x2218);
    extCaps   = bar_read32(ivars, 0x2234);
    seqWr     = bar_read32(ivars, 0x3808);
    seqRd     = bar_read32(ivars, 0x380C);
    transport = bar_read32(ivars, 0x2220);
    dmaCtrl   = bar_read32(ivars, 0x2200);
    os_log(OS_LOG_DEFAULT, "ApolloDriver: FPGA rev=0x%08x EXT_CAPS=0x%08x", fpga, extCaps);
    os_log(OS_LOG_DEFAULT, "ApolloDriver: mixer SEQ_WR=0x%08x SEQ_RD=0x%08x", seqWr, seqRd);

    for (uint32_t i = 0; i < 4; i++) {
        uint32_t w = bar_read32(ivars, 0x0020 + i * 4);
        serial[i * 4 + 0] = (char)(w & 0xff);
        serial[i * 4 + 1] = (char)((w >> 8) & 0xff);
        serial[i * 4 + 2] = (char)((w >> 16) & 0xff);
        serial[i * 4 + 3] = (char)((w >> 24) & 0xff);
    }
    serial[16] = '\0';
    os_log(OS_LOG_DEFAULT, "ApolloDriver: serial='%s'", serial);

    dict = OSDictionary::withCapacity(16);
    bankProbe = OSArray::withCapacity(16);
    bankProbeClock = OSArray::withCapacity(16);
    if (dict == nullptr || bankProbe == nullptr || bankProbeClock == nullptr) {
        if (dict != nullptr) {
            dict->release();
        }
        if (bankProbe != nullptr) {
            bankProbe->release();
        }
        if (bankProbeClock != nullptr) {
            bankProbeClock->release();
        }
        PublishProbeStatusOnly(self, "dict alloc failed");
        return kIOReturnNoMemory;
    }

    for (shift = 0; shift < 16; shift++) {
        // Bank-relative: status +0x08, clockCfg +0x4C
        uint32_t val = bar_read32(ivars, 0xC000 + shift * 4 + 0x08);
        uint32_t clk = bar_read32(ivars, 0xC000 + shift * 4 + 0x4C);
        os_log(OS_LOG_DEFAULT, "ApolloDriver: bankprobe shift=%u val=0x%08x", shift, val);

        num = OSNumber::withNumber((uint64_t)val, 32);
        if (num != nullptr) {
            bankProbe->setObject(num);
            num->release();
        }
        num = OSNumber::withNumber((uint64_t)clk, 32);
        if (num != nullptr) {
            bankProbeClock->setObject(num);
            num->release();
        }
    }

    num = OSNumber::withNumber(ivars->barBase, 64);
    if (num != nullptr) {
        dict->setObject("ApolloBAR0Base", num);
        num->release();
    }
    num = OSNumber::withNumber(ivars->barLength, 64);
    if (num != nullptr) {
        dict->setObject("ApolloBAR0Length", num);
        num->release();
    }
    num = OSNumber::withNumber((uint64_t)vendorID, 32);
    if (num != nullptr) {
        dict->setObject("ApolloVendorID", num);
        num->release();
    }
    num = OSNumber::withNumber((uint64_t)deviceID, 32);
    if (num != nullptr) {
        dict->setObject("ApolloDeviceID", num);
        num->release();
    }
    num = OSNumber::withNumber((uint64_t)command, 32);
    if (num != nullptr) {
        dict->setObject("ApolloCommandReg", num);
        num->release();
    }
    num = OSNumber::withNumber((uint64_t)fpga, 32);
    if (num != nullptr) {
        dict->setObject("ApolloFPGARev", num);
        num->release();
    }
    num = OSNumber::withNumber((uint64_t)extCaps, 32);
    if (num != nullptr) {
        dict->setObject("ApolloExtCaps", num);
        num->release();
    }
    num = OSNumber::withNumber((uint64_t)seqWr, 32);
    if (num != nullptr) {
        dict->setObject("ApolloSeqWr", num);
        num->release();
    }
    num = OSNumber::withNumber((uint64_t)seqRd, 32);
    if (num != nullptr) {
        dict->setObject("ApolloSeqRd", num);
        num->release();
    }
    num = OSNumber::withNumber((uint64_t)transport, 32);
    if (num != nullptr) {
        dict->setObject("ApolloTransport", num);
        num->release();
    }
    num = OSNumber::withNumber((uint64_t)dmaCtrl, 32);
    if (num != nullptr) {
        dict->setObject("ApolloDMACtrl", num);
        num->release();
    }
    str = OSString::withCString(serial);
    if (str != nullptr) {
        dict->setObject("ApolloSerial", str);
        str->release();
    }
    dict->setObject("ApolloBankProbe", bankProbe);
    bankProbe->release();
    dict->setObject("ApolloBankProbeClock", bankProbeClock);
    bankProbeClock->release();
    str = OSString::withCString("ok");
    if (str != nullptr) {
        dict->setObject("ApolloProbeStatus", str);
        str->release();
    }

    PublishProbeDict(self, dict);
    return kIOReturnSuccess;
}

bool
ApolloDriver::init(void)
{
    if (!super::init()) {
        return false;
    }
    ivars = IONewZero(ApolloDriver_IVars, 1);
    if (ivars == nullptr) {
        return false;
    }
    return true;
}

void
ApolloDriver::free(void)
{
    if (ivars != nullptr) {
        ivars->audioDevice.reset();
        ivars->playStream.reset();
        apolloDMAFree(&ivars->playBuf);
        apolloDMAFree(&ivars->recBuf);
        for (uint32_t i = 0; i < kMaxDsps; i++) {
            apolloDMAFree(&ivars->cmdRingBufs[i]);
        }
    }
    IOSafeDeleteNULL(ivars, ApolloDriver_IVars, 1);
    super::free();
}

// Fill ApolloRing host pointers from an allocated DMA buffer (nPages pages).
static void
fillCmdRing(ApolloRing *r, ApolloDMABuffer *buf, uint32_t nPages)
{
    uint8_t *cpu;

    memset(r, 0, sizeof(*r));
    if (buf == nullptr || buf->cpu == nullptr || nPages == 0 || nPages > 4) {
        return;
    }
    cpu = (uint8_t *)buf->cpu;
    r->numPages = nPages;
    r->writePtr = 0;
    for (uint32_t i = 0; i < nPages; i++) {
        r->pages[i]     = (volatile uint32_t *)(cpu + (uint64_t)i * kPageBytes);
        r->pageAddrs[i] = (i < buf->segCount) ? buf->segAddrs[i] : 0;
    }
}

// Hardware bring-up after audio device is published. Ordering is mandatory.
static void
RunHardwareBringup(ApolloDriver_IVars *ivars)
{
    ApolloHW hw = {};
    kern_return_t ret;
    uint32_t fpga, ext, n;

    if (ivars == nullptr || ivars->barBase == 0 || ivars->pciDevice == nullptr) {
        return;
    }

    hw.bar        = (volatile uint32_t *)(uintptr_t)ivars->barBase;
    hw.barLen     = ivars->barLength;
    hw.bankShift  = kDefaultBankShift;
    ivars->bankShift = hw.bankShift;
    hw.playCh     = 8;
    hw.recCh      = 8;
    hw.ringFrames = kRingFrames;

    // --- 1. fpga / fwV2 / numDsps ---
    strlcpy(ivars->audioFailReason, "bringup:1-fpga", sizeof(ivars->audioFailReason));
    fpga = hw.rd(kRegFpgaRev);
    if (fpga == 0xFFFFFFFFu) {
        strlcpy(ivars->audioFailReason, "link-lost:1-fpga",
                sizeof(ivars->audioFailReason));
        return;
    }
    ivars->fwV2 = ((fpga & 0x80000000u) != 0) ? 1u : 0u;
    if (ivars->fwV2) {
        ext = hw.rd(kRegExtCaps);
        if (ext == 0xFFFFFFFFu) {
            strlcpy(ivars->audioFailReason, "link-lost:1-fpga",
                    sizeof(ivars->audioFailReason));
            return;
        }
        n = (ext >> 8) & 0xFFu;
    } else {
        n = 1;
    }
    if (n < 1) {
        n = 1;
    }
    if (n > kMaxDsps) {
        n = kMaxDsps;
    }
    ivars->numDsps = n;
    ivars->bringupStage = 1;
    os_log(OS_LOG_DEFAULT, "ApolloDriver: bringup1 fpga=0x%08x fwV2=%u numDsps=%u",
           fpga, ivars->fwV2, ivars->numDsps);

    // --- 2. TRANSPORT=0 + resetDMA ---
    strlcpy(ivars->audioFailReason, "bringup:2-resetDMA", sizeof(ivars->audioFailReason));
    hw.wr(kRegTransport, 0);
    ret = hw.resetDMA(ivars->fwV2 != 0);
    if (ret != kIOReturnSuccess) {
        if (ret == kIOReturnNoDevice) {
            strlcpy(ivars->audioFailReason, "link-lost:2-resetDMA",
                    sizeof(ivars->audioFailReason));
        } else {
            strlcpy(ivars->audioFailReason, "bringup:2-resetDMA-fail",
                    sizeof(ivars->audioFailReason));
        }
        return;
    }
    ivars->bringupStage = 2;

    // --- 3. allocate DSP cmd rings ---
    strlcpy(ivars->audioFailReason, "bringup:3-cmdRings", sizeof(ivars->audioFailReason));
    for (uint32_t i = 0; i < ivars->numDsps; i++) {
        uint64_t bytes = (i == 0) ? (4ull * kPageBytes) : (uint64_t)kPageBytes;
        uint32_t pages = (i == 0) ? 4u : 1u;
        ret = apolloDMAAlloc(ivars->pciDevice, bytes, &ivars->cmdRingBufs[i]);
        if (ret != kIOReturnSuccess || ivars->cmdRingBufs[i].cpu == nullptr ||
            ivars->cmdRingBufs[i].segCount < pages) {
            os_log(OS_LOG_DEFAULT, "ApolloDriver: cmd ring %u alloc failed: 0x%x",
                   i, ret);
            snprintf(ivars->audioFailReason, sizeof(ivars->audioFailReason),
                     "cmd%u:%s", i, gApolloDMALastError);
            return;
        }
        fillCmdRing(&ivars->cmdRings[i], &ivars->cmdRingBufs[i], pages);
    }
    ivars->bringupStage = 3;

    // --- 4. allocate capture ring (play already 4 MiB) ---
    strlcpy(ivars->audioFailReason, "bringup:4-recBuf", sizeof(ivars->audioFailReason));
    if (ivars->playBuf.segCount < 1) {
        os_log(OS_LOG_DEFAULT, "ApolloDriver: playBuf segs=%u need >= 1",
               ivars->playBuf.segCount);
        strlcpy(ivars->audioFailReason, "bringup:4-playSegs-fail",
                sizeof(ivars->audioFailReason));
        return;
    }
    os_log(OS_LOG_DEFAULT, "ApolloDriver: playBuf segs=%u",
           ivars->playBuf.segCount);
    ret = apolloDMAAlloc(ivars->pciDevice, kRingBytes, &ivars->recBuf);
    if (ret != kIOReturnSuccess || ivars->recBuf.segCount < 1) {
        os_log(OS_LOG_DEFAULT, "ApolloDriver: rec ring alloc failed: 0x%x segs=%u",
               ret, ivars->recBuf.segCount);
        snprintf(ivars->audioFailReason, sizeof(ivars->audioFailReason),
                 "rec:%s", gApolloDMALastError);
        return;
    }
    os_log(OS_LOG_DEFAULT, "ApolloDriver: recBuf segs=%u",
           ivars->recBuf.segCount);
    ivars->bringupStage = 4;

    // --- 5. programSG + enableDmaEngines ---
    snprintf(ivars->audioFailReason, sizeof(ivars->audioFailReason),
             "bringup:5-sg play=%u rec=%u",
             ivars->playBuf.segCount, ivars->recBuf.segCount);
    ret = hw.programSG(kRegPlaySgBase, ivars->playBuf.segAddrs,
                       ivars->playBuf.segCount, kSgPages);
    if (ret != kIOReturnSuccess) {
        strlcpy(ivars->audioFailReason, "bringup:5-playSG-fail",
                sizeof(ivars->audioFailReason));
        return;
    }
    ret = hw.programSG(kRegRecSgBase, ivars->recBuf.segAddrs,
                       ivars->recBuf.segCount, kSgPages);
    if (ret != kIOReturnSuccess) {
        strlcpy(ivars->audioFailReason, "bringup:5-recSG-fail",
                sizeof(ivars->audioFailReason));
        return;
    }
    ret = hw.enableDmaEngines(ivars->fwV2 != 0);
    if (ret != kIOReturnSuccess) {
        if (ret == kIOReturnNoDevice) {
            strlcpy(ivars->audioFailReason, "link-lost:5-sg",
                    sizeof(ivars->audioFailReason));
        } else {
            strlcpy(ivars->audioFailReason, "bringup:5-enableDma-fail",
                    sizeof(ivars->audioFailReason));
        }
        return;
    }
    ivars->bringupStage = 5;

    // --- 6. bootTransportStart(48kHz index 2) ---
    strlcpy(ivars->audioFailReason, "bringup:6-transport", sizeof(ivars->audioFailReason));
    ret = hw.bootTransportStart(2);
    if (ret != kIOReturnSuccess) {
        if (ret == kIOReturnNoDevice) {
            strlcpy(ivars->audioFailReason, "link-lost:6-transport",
                    sizeof(ivars->audioFailReason));
        } else {
            strlcpy(ivars->audioFailReason, "bringup:6-transport-fail",
                    sizeof(ivars->audioFailReason));
        }
        return;
    }
    ivars->frameCtrAfterStart = hw.rd(kRegAxFrameCtr);
    ivars->bringupStage = 6;

    // --- 7. ACEFACE notification handshake (do not abort on timeout) ---
    strlcpy(ivars->audioFailReason, "bringup:7-aceface", sizeof(ivars->audioFailReason));
    {
        uint32_t aceStatus = 0;
        ret = hw.acefaceHandshake(&aceStatus);
        ivars->acefaceStatus = aceStatus;
        ivars->acefaceRet = (uint32_t)ret;
        if (ret == kIOReturnNoDevice) {
            // Link lost is fatal; timeouts are recorded and bring-up continues.
            strlcpy(ivars->audioFailReason, "link-lost:7-aceface",
                    sizeof(ivars->audioFailReason));
            return;
        }
        if (ret != kIOReturnSuccess) {
            os_log(OS_LOG_DEFAULT,
                   "ApolloDriver: acefaceHandshake ret=0x%x status=0x%08x (continuing)",
                   ret, aceStatus);
            strlcpy(ivars->audioFailReason, "bringup:7-aceface-timeout",
                    sizeof(ivars->audioFailReason));
        }
    }
    ivars->bringupStage = 7;

    // --- 8. connectDSPs ---
    strlcpy(ivars->audioFailReason, "bringup:8-connectDSPs", sizeof(ivars->audioFailReason));
    ret = hw.connectDSPs(ivars->cmdRings, ivars->numDsps);
    if (ret != kIOReturnSuccess) {
        if (ret == kIOReturnNoDevice) {
            strlcpy(ivars->audioFailReason, "link-lost:8-connectDSPs",
                    sizeof(ivars->audioFailReason));
        } else {
            strlcpy(ivars->audioFailReason, "bringup:8-connectDSPs-fail",
                    sizeof(ivars->audioFailReason));
        }
        return;
    }
    ivars->bringupStage = 8;

    // --- 9. dmaResetPulse + re-program every cmd ring ---
    strlcpy(ivars->audioFailReason, "bringup:9-dmaPulse", sizeof(ivars->audioFailReason));
    ret = hw.dmaResetPulse();
    if (ret != kIOReturnSuccess) {
        if (ret == kIOReturnNoDevice) {
            strlcpy(ivars->audioFailReason, "link-lost:9-dmaPulse",
                    sizeof(ivars->audioFailReason));
        } else {
            strlcpy(ivars->audioFailReason, "bringup:9-dmaPulse-fail",
                    sizeof(ivars->audioFailReason));
        }
        return;
    }
    for (uint32_t i = 0; i < ivars->numDsps; i++) {
        ret = hw.ringProgram(ApolloHW::dspBank(i), &ivars->cmdRings[i]);
        if (ret != kIOReturnSuccess) {
            if (ret == kIOReturnNoDevice) {
                strlcpy(ivars->audioFailReason, "link-lost:9-dmaPulse",
                        sizeof(ivars->audioFailReason));
            } else {
                strlcpy(ivars->audioFailReason, "bringup:9-reprogram-fail",
                        sizeof(ivars->audioFailReason));
            }
            return;
        }
    }
    ivars->bringupStage = 9;

    // --- 10. setClockAfterTransport(48kHz) ---
    strlcpy(ivars->audioFailReason, "bringup:10-clock", sizeof(ivars->audioFailReason));
    ret = hw.setClockAfterTransport(2);
    if (ret != kIOReturnSuccess) {
        if (ret == kIOReturnNoDevice) {
            strlcpy(ivars->audioFailReason, "link-lost:10-clock",
                    sizeof(ivars->audioFailReason));
        } else {
            strlcpy(ivars->audioFailReason, "bringup:10-clock-fail",
                    sizeof(ivars->audioFailReason));
        }
        return;
    }
    ivars->bringupStage = 10;
    ivars->currentRateIndex = 2; // 48 kHz

    // --- 11. samplePos twice with 20 ms gap ---
    strlcpy(ivars->audioFailReason, "bringup:11-samplePos", sizeof(ivars->audioFailReason));
    ivars->samplePosA = hw.samplePos();
    if (ivars->samplePosA == 0xFFFFFFFFu) {
        strlcpy(ivars->audioFailReason, "link-lost:11-samplePos",
                sizeof(ivars->audioFailReason));
        return;
    }
    IOSleep(20);
    ivars->samplePosB = hw.samplePos();
    if (ivars->samplePosB == 0xFFFFFFFFu) {
        strlcpy(ivars->audioFailReason, "link-lost:11-samplePos",
                sizeof(ivars->audioFailReason));
        return;
    }
    ivars->bringupStage = 11;
    ivars->notifStatusFinal = hw.rd(hw.notif(kNotifOffStatus));

    strlcpy(ivars->audioFailReason, "bringup:ok", sizeof(ivars->audioFailReason));
    os_log(OS_LOG_DEFAULT,
           "ApolloDriver: bringup:ok samplePosA=0x%x samplePosB=0x%x stage=%u "
           "aceface=0x%x/0x%x frameCtr=0x%x notif=0x%x",
           ivars->samplePosA, ivars->samplePosB, ivars->bringupStage,
           ivars->acefaceStatus, ivars->acefaceRet,
           ivars->frameCtrAfterStart, ivars->notifStatusFinal);
}

kern_return_t
IMPL(ApolloDriver, Start)
{
    kern_return_t ret;
    IOMemoryDescriptor *memoryDesc = nullptr;
    uint16_t vendorID = 0, deviceID = 0, command = 0;

    ret = Start(provider, SUPERDISPATCH);
    if (ret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "ApolloDriver: super::Start failed: 0x%x", ret);
        return ret;
    }

    ivars->pciDevice = OSDynamicCast(IOPCIDevice, provider);
    if (ivars->pciDevice == nullptr) {
        os_log(OS_LOG_DEFAULT, "ApolloDriver: provider is not IOPCIDevice");
        PublishProbeStatusOnly(this, "provider not IOPCIDevice");
        return kIOReturnNoDevice;
    }
    ivars->pciDevice->retain();

    ret = ivars->pciDevice->Open(this, 0);
    if (ret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "ApolloDriver: Open failed: 0x%x", ret);
        PublishProbeStatusOnly(this, "PCI Open failed");
        ivars->pciDevice->release();
        ivars->pciDevice = nullptr;
        return ret;
    }

    // Config space identity + enable Memory Space + Bus Master (0x0006).
    ivars->pciDevice->ConfigurationRead16(kIOPCIConfigurationOffsetVendorID, &vendorID);
    ivars->pciDevice->ConfigurationRead16(kIOPCIConfigurationOffsetDeviceID, &deviceID);
    os_log(OS_LOG_DEFAULT, "ApolloDriver: vendor=0x%04x device=0x%04x", vendorID, deviceID);

    ivars->pciDevice->ConfigurationRead16(kIOPCIConfigurationOffsetCommand, &command);
    os_log(OS_LOG_DEFAULT, "ApolloDriver: command before=0x%04x", command);
    command |= 0x0006;
    ivars->pciDevice->ConfigurationWrite16(kIOPCIConfigurationOffsetCommand, command);
    ivars->pciDevice->ConfigurationRead16(kIOPCIConfigurationOffsetCommand, &command);
    os_log(OS_LOG_DEFAULT, "ApolloDriver: command after=0x%04x", command);

    ret = ivars->pciDevice->_CopyDeviceMemoryWithIndex(0, &memoryDesc, this);
    if (ret != kIOReturnSuccess || memoryDesc == nullptr) {
        os_log(OS_LOG_DEFAULT, "ApolloDriver: _CopyDeviceMemoryWithIndex failed: 0x%x", ret);
        PublishProbeStatusOnly(this, "BAR0 copy failed");
        ivars->pciDevice->Close(this, 0);
        ivars->pciDevice->release();
        ivars->pciDevice = nullptr;
        return (ret != kIOReturnSuccess) ? ret : kIOReturnNoMemory;
    }

    ret = memoryDesc->CreateMapping(0, 0, 0, 0, 0, &ivars->barMap);
    memoryDesc->release();
    memoryDesc = nullptr;
    if (ret != kIOReturnSuccess || ivars->barMap == nullptr) {
        os_log(OS_LOG_DEFAULT, "ApolloDriver: CreateMapping failed: 0x%x", ret);
        PublishProbeStatusOnly(this, "BAR0 map failed");
        ivars->barMap = nullptr;
        ivars->pciDevice->Close(this, 0);
        ivars->pciDevice->release();
        ivars->pciDevice = nullptr;
        return (ret != kIOReturnSuccess) ? ret : kIOReturnNoMemory;
    }

    strlcpy(ivars->audioFailReason, "stage:bar-mapped", sizeof(ivars->audioFailReason));
    ivars->barBase   = ivars->barMap->GetAddress();
    ivars->barLength = ivars->barMap->GetLength();
    os_log(OS_LOG_DEFAULT, "ApolloDriver: BAR0 base=0x%llx length=0x%llx",
           (unsigned long long)ivars->barBase, (unsigned long long)ivars->barLength);

    ret = ReadDeviceIdentity(this, ivars, vendorID, deviceID, command);
    if (ret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "ApolloDriver: ReadDeviceIdentity failed: 0x%x", ret);
        ivars->barMap->release();
        ivars->barMap = nullptr;
        ivars->barBase = 0;
        ivars->barLength = 0;
        ivars->pciDevice->Close(this, 0);
        ivars->pciDevice->release();
        ivars->pciDevice = nullptr;
        return ret;
    }

    strlcpy(ivars->audioFailReason, "stage:audio-begin", sizeof(ivars->audioFailReason));
    // Audio path: publish CoreAudio output device backed by the Twin X DMA ring.
    // Any audio failure is logged but Start still succeeds so PCI/diag keeps working.
    do {
        strlcpy(ivars->audioFailReason, "stage:dma-alloc", sizeof(ivars->audioFailReason));
        // 4 MiB so SG table covers all 1024 pages; stream uses first 8192 frames.
        ret = apolloDMAAlloc(ivars->pciDevice, kRingBytes, &ivars->playBuf);
        if (ret != kIOReturnSuccess || ivars->playBuf.md == nullptr) {
            os_log(OS_LOG_DEFAULT, "ApolloDriver: play ring alloc failed: 0x%x", ret);
            snprintf(ivars->audioFailReason, sizeof(ivars->audioFailReason),
                     "play:%s", gApolloDMALastError);
            break;
        }

        OSSharedPtr<OSString> deviceUID =
            OSSharedPtr(OSString::withCString("ApolloTwinX"), OSNoRetain);
        OSSharedPtr<OSString> modelUID =
            OSSharedPtr(OSString::withCString("Apollo Twin X"), OSNoRetain);
        OSSharedPtr<OSString> manufacturerUID =
            OSSharedPtr(OSString::withCString("Universal Audio"), OSNoRetain);
        if (!deviceUID || !modelUID || !manufacturerUID) {
            os_log(OS_LOG_DEFAULT, "ApolloDriver: audio string alloc failed");
            strlcpy(ivars->audioFailReason, "audio string alloc failed",
                    sizeof(ivars->audioFailReason));
            apolloDMAFree(&ivars->playBuf);
            break;
        }

        auto dev = ApolloAudioDevice::Create(this, false,
                                             deviceUID.get(),
                                             modelUID.get(),
                                             manufacturerUID.get(),
                                             kRingFrames);
        if (!dev) {
            os_log(OS_LOG_DEFAULT, "ApolloDriver: ApolloAudioDevice::Create failed");
            strlcpy(ivars->audioFailReason, "ApolloAudioDevice::Create failed",
                    sizeof(ivars->audioFailReason));
            apolloDMAFree(&ivars->playBuf);
            break;
        }
        dev->SetApolloDriver(this);

        OSSharedPtr<OSString> deviceName =
            OSSharedPtr(OSString::withCString("Apollo Twin X"), OSNoRetain);
        if (deviceName) {
            dev->SetName(deviceName.get());
        }
        // Thunderbolt so macOS Sound settings show the correct transport type.
        (void)dev->SetTransportType(IOUserAudioTransportType::Thunderbolt);

        auto stream = IOUserAudioStream::Create(this,
                                                IOUserAudioStreamDirection::Output,
                                                ivars->playBuf.md);
        if (!stream) {
            os_log(OS_LOG_DEFAULT, "ApolloDriver: IOUserAudioStream::Create failed");
            strlcpy(ivars->audioFailReason, "IOUserAudioStream::Create failed",
                    sizeof(ivars->audioFailReason));
            apolloDMAFree(&ivars->playBuf);
            break;
        }

        static const double kSampleRates[6] = {
            44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0
        };
        IOUserAudioStreamBasicDescription formats[6] = {};
        for (uint32_t i = 0; i < 6; i++) {
            formats[i].mSampleRate       = kSampleRates[i];
            formats[i].mFormatID         = IOUserAudioFormatID::LinearPCM;
            formats[i].mFormatFlags      = static_cast<IOUserAudioFormatFlags>(
                FormatFlagIsSignedInteger |
                FormatFlagsNativeEndian |
                FormatFlagIsPacked);
            formats[i].mBytesPerPacket   = 32;
            formats[i].mFramesPerPacket  = 1;
            formats[i].mBytesPerFrame    = 32;
            formats[i].mChannelsPerFrame = 8;
            formats[i].mBitsPerChannel   = 32;
            formats[i].mReserved         = 0;
        }

        ret = stream->SetAvailableStreamFormats(formats, 6);
        if (ret != kIOReturnSuccess) {
            os_log(OS_LOG_DEFAULT,
                   "ApolloDriver: SetAvailableStreamFormats failed: 0x%x", ret);
            strlcpy(ivars->audioFailReason, "SetAvailableStreamFormats failed",
                    sizeof(ivars->audioFailReason));
            apolloDMAFree(&ivars->playBuf);
            break;
        }
        // Default to 48 kHz (index 1 in formats[]).
        ret = stream->SetCurrentStreamFormat(&formats[1]);
        if (ret != kIOReturnSuccess) {
            os_log(OS_LOG_DEFAULT,
                   "ApolloDriver: SetCurrentStreamFormat failed: 0x%x", ret);
            strlcpy(ivars->audioFailReason, "SetCurrentStreamFormat failed",
                    sizeof(ivars->audioFailReason));
            apolloDMAFree(&ivars->playBuf);
            break;
        }

        ret = dev->AddStream(stream.get());
        if (ret != kIOReturnSuccess) {
            os_log(OS_LOG_DEFAULT, "ApolloDriver: AddStream failed: 0x%x", ret);
            strlcpy(ivars->audioFailReason, "AddStream failed",
                    sizeof(ivars->audioFailReason));
            apolloDMAFree(&ivars->playBuf);
            break;
        }
        ivars->audioStreamCreated = 1;
        dev->SetOutputStream(stream.get());

        ret = dev->SetAvailableSampleRates(kSampleRates, 6);
        if (ret != kIOReturnSuccess) {
            os_log(OS_LOG_DEFAULT,
                   "ApolloDriver: SetAvailableSampleRates failed: 0x%x", ret);
            strlcpy(ivars->audioFailReason, "SetAvailableSampleRates failed",
                    sizeof(ivars->audioFailReason));
            apolloDMAFree(&ivars->playBuf);
            break;
        }
        ret = dev->SetSampleRate(48000.0);
        if (ret != kIOReturnSuccess) {
            os_log(OS_LOG_DEFAULT, "ApolloDriver: SetSampleRate failed: 0x%x", ret);
            strlcpy(ivars->audioFailReason, "SetSampleRate failed",
                    sizeof(ivars->audioFailReason));
            apolloDMAFree(&ivars->playBuf);
            break;
        }

        ret = AddObject(dev.get());
        if (ret != kIOReturnSuccess) {
            os_log(OS_LOG_DEFAULT, "ApolloDriver: AddObject failed: 0x%x", ret);
            strlcpy(ivars->audioFailReason, "AddObject failed",
                    sizeof(ivars->audioFailReason));
            apolloDMAFree(&ivars->playBuf);
            break;
        }
        ivars->audioDeviceCreated = 1;

        ivars->audioDevice = dev;
        ivars->playStream  = stream;
        strlcpy(ivars->audioFailReason, "stage:audio-published",
                sizeof(ivars->audioFailReason));
        os_log(OS_LOG_DEFAULT,
               "ApolloDriver: audio device published (8192 frames, 8ch S32 @ 48k)");

        // Make-or-break: full hardware bring-up so DMA actually streams.
        RunHardwareBringup(ivars);
    } while (0);

    RegisterService();
    return kIOReturnSuccess;
}

kern_return_t
IMPL(ApolloDriver, Stop)
{
    if (ivars != nullptr) {
        if (ivars->audioDevice) {
            RemoveObject(ivars->audioDevice.get());
            ivars->audioDevice.reset();
        }
        ivars->playStream.reset();
        apolloDMAFree(&ivars->playBuf);
        apolloDMAFree(&ivars->recBuf);
        for (uint32_t i = 0; i < kMaxDsps; i++) {
            apolloDMAFree(&ivars->cmdRingBufs[i]);
        }

        if (ivars->barMap != nullptr) {
            ivars->barMap->release();
            ivars->barMap = nullptr;
            ivars->barBase = 0;
            ivars->barLength = 0;
        }
        if (ivars->pciDevice != nullptr) {
            ivars->pciDevice->Close(this, 0);
            ivars->pciDevice->release();
            ivars->pciDevice = nullptr;
        }
    }

    return Stop(provider, SUPERDISPATCH);
}

kern_return_t
IMPL(ApolloDriver, NewUserClient)
{
    IOService *client = nullptr;
    kern_return_t ret;

    // CoreAudio host connection — required for IOUserAudioDriver.
    if (type == kIOUserAudioDriverUserClientType) {
        return NewUserClient(type, userClient, SUPERDISPATCH);
    }

    ret = IOService::Create(this, "UserClientProperties", &client);
    if (ret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "ApolloDriver: NewUserClient Create failed: 0x%x", ret);
        return ret;
    }

    *userClient = OSDynamicCast(IOUserClient, client);
    if (*userClient == nullptr) {
        os_log(OS_LOG_DEFAULT, "ApolloDriver: NewUserClient cast failed");
        client->release();
        return kIOReturnError;
    }
    return kIOReturnSuccess;
}
