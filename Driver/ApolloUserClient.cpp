#include <os/log.h>
#include <string.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IOService.h>
#include <DriverKit/OSData.h>
#include <DriverKit/IOUserClient.h>
#include <PCIDriverKit/PCIDriverKit.h>

#include "ApolloUserClient.h"
#include "ApolloDriver.h"
#include "ApolloShared.h"

// BAR0 offsets — match ApolloDriver::ReadDeviceIdentity / ApolloHardware.h
static constexpr uint32_t kRegSerialBase  = 0x0020;
static constexpr uint32_t kRegFpgaRev     = 0x2218;
static constexpr uint32_t kRegExtCaps     = 0x2234;
static constexpr uint32_t kRegDmaCtrl     = 0x2200;
static constexpr uint32_t kRegTransport   = 0x2220;
static constexpr uint32_t kRegAxSamplePos = 0x2244;
static constexpr uint32_t kRegAxControl   = 0x2248;
static constexpr uint32_t kRegAxFrameCtr  = 0x2254;
static constexpr uint32_t kRegSeqWr       = 0x3808;
static constexpr uint32_t kRegSeqRd       = 0x380C;
static constexpr uint32_t kRegNotifBase   = 0xC000;
// Bank-relative notif sub-offsets (see PORTING-NOTES / ApolloHardware.h)
static constexpr uint32_t kNotifOffStatus = 0x08;
static constexpr uint32_t kNotifOffClock  = 0x4C;

struct ApolloUserClient_IVars
{
    ApolloDriver *driver;
};

bool
ApolloUserClient::init(void)
{
    if (!super::init()) {
        return false;
    }
    ivars = IONewZero(ApolloUserClient_IVars, 1);
    if (ivars == nullptr) {
        return false;
    }
    return true;
}

void
ApolloUserClient::free(void)
{
    if (ivars != nullptr && ivars->driver != nullptr) {
        ivars->driver->release();
        ivars->driver = nullptr;
    }
    IOSafeDeleteNULL(ivars, ApolloUserClient_IVars, 1);
    super::free();
}

kern_return_t
IMPL(ApolloUserClient, Start)
{
    kern_return_t ret;

    ret = Start(provider, SUPERDISPATCH);
    if (ret != kIOReturnSuccess) {
        return ret;
    }

    ivars->driver = OSDynamicCast(ApolloDriver, provider);
    if (ivars->driver == nullptr) {
        os_log(OS_LOG_DEFAULT, "ApolloUserClient: provider is not ApolloDriver");
        return kIOReturnBadArgument;
    }
    ivars->driver->retain();
    return kIOReturnSuccess;
}

kern_return_t
IMPL(ApolloUserClient, Stop)
{
    if (ivars != nullptr && ivars->driver != nullptr) {
        ivars->driver->release();
        ivars->driver = nullptr;
    }
    return Stop(provider, SUPERDISPATCH);
}

static kern_return_t
FillDiag(ApolloDriver *drv, ApolloDiag *diag)
{
    uint16_t vendor = 0, device = 0, command = 0;
    uint32_t shift;

    if (drv == nullptr || diag == nullptr) {
        return kIOReturnBadArgument;
    }

    memset(diag, 0, sizeof(*diag));

    diag->barBase = apolloDriverBarBase(drv);
    diag->barLen  = apolloDriverBarLen(drv);
    if (diag->barBase == 0 || diag->barLen == 0) {
        return kIOReturnNoDevice;
    }

    if (apolloDriverReadPciIds(drv, &vendor, &device, &command)) {
        diag->vendorID   = vendor;
        diag->deviceID   = device;
        diag->commandReg = command;
    }

    diag->fpgaRev   = apolloDriverBarRead32(drv, kRegFpgaRev);
    diag->extCaps   = apolloDriverBarRead32(drv, kRegExtCaps);
    diag->seqWr     = apolloDriverBarRead32(drv, kRegSeqWr);
    diag->seqRd     = apolloDriverBarRead32(drv, kRegSeqRd);
    diag->transport = apolloDriverBarRead32(drv, kRegTransport);
    diag->dmaCtrl   = apolloDriverBarRead32(drv, kRegDmaCtrl);
    diag->samplePos = apolloDriverBarRead32(drv, kRegAxSamplePos);
    diag->frameCtr  = apolloDriverBarRead32(drv, kRegAxFrameCtr);
    diag->axControl = apolloDriverBarRead32(drv, kRegAxControl);

    for (uint32_t i = 0; i < 4; i++) {
        uint32_t w = apolloDriverBarRead32(drv, kRegSerialBase + i * 4);
        diag->serial[i * 4 + 0] = (char)(w & 0xff);
        diag->serial[i * 4 + 1] = (char)((w >> 8) & 0xff);
        diag->serial[i * 4 + 2] = (char)((w >> 16) & 0xff);
        diag->serial[i * 4 + 3] = (char)((w >> 24) & 0xff);
    }
    diag->serial[16] = '\0';

    for (shift = 0; shift < 16; shift++) {
        diag->bankProbeStatus[shift] =
            apolloDriverBarRead32(drv, kRegNotifBase + shift * 4 + kNotifOffStatus);
        diag->bankProbeClock[shift] =
            apolloDriverBarRead32(drv, kRegNotifBase + shift * 4 + kNotifOffClock);
    }

    {
        const char *reason = apolloDriverAudioFailReason(drv);
        uint32_t flags = apolloDriverAudioFlags(drv);
        if (reason != nullptr) {
            strlcpy(diag->audioFailReason, reason, sizeof(diag->audioFailReason));
        }
        diag->audioDeviceCreated = (flags & 1u) ? 1u : 0u;
        diag->audioStreamCreated = (flags & 2u) ? 1u : 0u;
        apolloDriverGetBringupDiag(drv,
                                   &diag->samplePosA, &diag->samplePosB,
                                   &diag->numDsps, &diag->fwV2,
                                   &diag->bringupStage);
        apolloDriverGetAcefaceDiag(drv,
                                   &diag->acefaceStatus, &diag->acefaceRet,
                                   &diag->frameCtrAfterStart,
                                   &diag->notifStatusFinal);
        ApolloAudioCounters ac = {};
        apolloDriverAudioCounters(drv, &ac);
        diag->startIOCount      = ac.startIOCount;
        diag->stopIOCount       = ac.stopIOCount;
        diag->timerFireCount    = ac.timerFireCount;
        diag->ztsUpdateCount    = ac.ztsUpdateCount;
        diag->startIOResult     = ac.startIOResult;
        diag->timerStartResult  = ac.timerStartResult;
        diag->lastZtsSampleTime = ac.lastZtsSampleTime;
        diag->lastZtsHostTime   = ac.lastZtsHostTime;
        apolloDriverRingStats(drv, diag->ringPeak, &diag->ringNonZeroFrames);
    }

    for (uint32_t i = 0; i < 128; i++) {
        diag->notifDump[i] = apolloDriverBarRead32(drv, 0xC000u + i * 4u);
    }
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t base = (i < 4)
            ? (0x2000u + i * 0x80u)
            : (0x5E00u + (i - 4u) * 0x80u);
        diag->dspRingPos[i] = apolloDriverBarRead32(drv, base + 0x28u);
    }
    diag->bankShiftUsed = apolloDriverBankShift(drv);

    // Multi-rate: device-reported locked clock + driver's current rate index.
    {
        uint32_t shift = diag->bankShiftUsed;
        diag->reportedClockHz =
            apolloDriverBarRead32(drv, kRegNotifBase + shift * 4u + 0x5Cu);
        diag->currentRateIndex = apolloDriverCurrentRateIndex(drv);
        apolloDriverGetRateChangeDiag(drv,
                                      &diag->rateChangeCount,
                                      &diag->lastRateRequestedHz,
                                      &diag->lastRateResult,
                                      &diag->lastRateStage,
                                      &diag->reportedHzAfterChange);
    }

    return kIOReturnSuccess;
}

kern_return_t
ApolloUserClient::ExternalMethod(uint64_t selector,
                                 IOUserClientMethodArguments *args,
                                 const IOUserClientMethodDispatch *dispatch,
                                 OSObject *target,
                                 void *reference)
{
    ApolloDiag diag;
    OSData *out;
    kern_return_t ret;

    (void)dispatch;
    (void)target;
    (void)reference;

    if (selector != kApolloDiagGet) {
        return kIOReturnUnsupported;
    }
    if (args == nullptr) {
        return kIOReturnBadArgument;
    }
    if (ivars == nullptr || ivars->driver == nullptr) {
        return kIOReturnNotAttached;
    }

    ret = FillDiag(ivars->driver, &diag);
    if (ret != kIOReturnSuccess) {
        return ret;
    }

    out = OSData::withBytes(&diag, sizeof(diag));
    if (out == nullptr) {
        return kIOReturnNoMemory;
    }
    args->structureOutput = out;
    return kIOReturnSuccess;
}
