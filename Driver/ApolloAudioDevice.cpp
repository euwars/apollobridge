#include <os/log.h>
#include <time.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IODispatchQueue.h>
#include <DriverKit/IOTimerDispatchSource.h>
#include <DriverKit/OSSharedPtr.h>
#include <DriverKit/OSAction.h>

#include "ApolloAudioDevice.h"
#include "ApolloShared.h"

static constexpr uint32_t kRingFrames       = 8192;
static constexpr uint32_t kSampleRate       = 48000;
static constexpr uint64_t kTimerIntervalNs  = 4ull * 1000ull * 1000ull; // 4 ms

struct ApolloAudioDevice_IVars
{
    ApolloDriver          *apolloDriver;
    IODispatchQueue       *timerQueue;
    IOTimerDispatchSource *timer;
    uint32_t               lastPos;
    uint64_t               wrapCount;
};

static uint64_t
NsToMachTicks(uint64_t ns)
{
    mach_timebase_info_data_t tb = {};
    if (mach_timebase_info(&tb) != KERN_SUCCESS || tb.numer == 0) {
        return ns;
    }
    return (ns * (uint64_t)tb.denom) / (uint64_t)tb.numer;
}

static void
ScheduleNextTimer(ApolloAudioDevice_IVars *ivars)
{
    if (ivars == nullptr || ivars->timer == nullptr) {
        return;
    }
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    (void)ivars->timer->WakeAtTime(kIOTimerClockUptimeRaw,
                                   now + kTimerIntervalNs,
                                   0);
}

static void
PublishZeroTimestamp(ApolloAudioDevice *self, bool detectWrap)
{
    if (self == nullptr || self->ivars == nullptr) {
        return;
    }
    ApolloAudioDevice_IVars *ivars = self->ivars;
    ApolloDriver *drv = ivars->apolloDriver;
    if (drv == nullptr || apolloDriverBarBase(drv) == 0) {
        return;
    }

    uint32_t pos = apolloDriverSamplePos(drv);
    if (pos == 0xFFFFFFFFu) {
        return;
    }
    pos %= kRingFrames;

    if (detectWrap && pos < ivars->lastPos) {
        ivars->wrapCount++;
    }
    ivars->lastPos = pos;

    // sampleTime is the sample index at the last ring zero crossing.
    uint64_t sampleTime = ivars->wrapCount * (uint64_t)kRingFrames;

    // Host time (mach_absolute_time) when the ring last crossed zero.
    uint64_t nowTicks = mach_absolute_time();
    uint64_t ns = (uint64_t)pos * 1000000000ull / (uint64_t)kSampleRate;
    uint64_t posTicks = NsToMachTicks(ns);
    uint64_t zeroHostTime = (posTicks < nowTicks) ? (nowTicks - posTicks) : 0;

    self->UpdateCurrentZeroTimestamp(sampleTime, zeroHostTime);
}

OSSharedPtr<ApolloAudioDevice>
ApolloAudioDevice::Create(IOUserAudioDriver *in_driver,
                          bool in_supports_prewarming,
                          OSString *in_device_uid,
                          OSString *in_model_uid,
                          OSString *in_manufacturer_uid,
                          uint32_t in_zero_timestamp_period)
{
    auto device = OSSharedPtr(OSTypeAlloc(ApolloAudioDevice), OSNoRetain);
    if (!device) {
        return nullptr;
    }
    if (!device->init(in_driver, in_supports_prewarming, in_device_uid,
                      in_model_uid, in_manufacturer_uid, in_zero_timestamp_period)) {
        return nullptr;
    }
    return device;
}

bool
ApolloAudioDevice::init(IOUserAudioDriver *in_driver,
                        bool in_supports_prewarming,
                        OSString *in_device_uid,
                        OSString *in_model_uid,
                        OSString *in_manufacturer_uid,
                        uint32_t in_zero_timestamp_period)
{
    if (!super::init(in_driver, in_supports_prewarming, in_device_uid,
                     in_model_uid, in_manufacturer_uid, in_zero_timestamp_period)) {
        return false;
    }
    ivars = IONewZero(ApolloAudioDevice_IVars, 1);
    if (ivars == nullptr) {
        return false;
    }

    IODispatchQueue *queue = nullptr;
    kern_return_t ret = IODispatchQueue::Create("ApolloAudioZTS", 0, 0, &queue);
    if (ret != kIOReturnSuccess || queue == nullptr) {
        os_log(OS_LOG_DEFAULT, "ApolloAudio: IODispatchQueue::Create failed: 0x%x", ret);
        return true; // device still usable; ZTS timer optional until StartIO
    }

    IOTimerDispatchSource *timer = nullptr;
    ret = IOTimerDispatchSource::Create(queue, &timer);
    if (ret != kIOReturnSuccess || timer == nullptr) {
        os_log(OS_LOG_DEFAULT, "ApolloAudio: IOTimerDispatchSource::Create failed: 0x%x", ret);
        queue->release();
        return true;
    }

    OSAction *action = nullptr;
    ret = CreateActionTimerOccurred(0, &action);
    if (ret != kIOReturnSuccess || action == nullptr) {
        os_log(OS_LOG_DEFAULT, "ApolloAudio: CreateActionTimerOccurred failed: 0x%x", ret);
        timer->release();
        queue->release();
        return true;
    }

    ret = timer->SetHandler(action);
    action->release();
    action = nullptr;
    if (ret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "ApolloAudio: timer SetHandler failed: 0x%x", ret);
        timer->release();
        queue->release();
        return true;
    }

    ivars->timerQueue = queue;
    ivars->timer = timer;
    return true;
}

void
ApolloAudioDevice::free(void)
{
    if (ivars != nullptr) {
        if (ivars->timer != nullptr) {
            (void)ivars->timer->SetEnable(false);
            ivars->timer->release();
            ivars->timer = nullptr;
        }
        if (ivars->timerQueue != nullptr) {
            ivars->timerQueue->release();
            ivars->timerQueue = nullptr;
        }
    }
    IOSafeDeleteNULL(ivars, ApolloAudioDevice_IVars, 1);
    super::free();
}

kern_return_t
ApolloAudioDevice::StartIO(IOUserAudioStartStopFlags flags)
{
    os_log(OS_LOG_DEFAULT, "ApolloAudio: StartIO");

    if (ivars != nullptr && ivars->apolloDriver != nullptr &&
        apolloDriverBarBase(ivars->apolloDriver) != 0) {
        uint32_t pos = apolloDriverSamplePos(ivars->apolloDriver);
        if (pos != 0xFFFFFFFFu) {
            pos %= kRingFrames;
        } else {
            pos = 0;
        }
        ivars->lastPos = pos;
        ivars->wrapCount = 0;
        PublishZeroTimestamp(this, false);

        if (ivars->timer != nullptr) {
            (void)ivars->timer->SetEnable(true);
            ScheduleNextTimer(ivars);
        }
    }

    return super::StartIO(flags);
}

kern_return_t
ApolloAudioDevice::StopIO(IOUserAudioStartStopFlags flags)
{
    os_log(OS_LOG_DEFAULT, "ApolloAudio: StopIO");

    if (ivars != nullptr && ivars->timer != nullptr) {
        (void)ivars->timer->SetEnable(false);
    }

    return super::StopIO(flags);
}

void
ApolloAudioDevice::SetApolloDriver(ApolloDriver *driver)
{
    if (ivars != nullptr) {
        ivars->apolloDriver = driver;
    }
}

void
ApolloAudioDevice::TimerOccurred(OSAction *action, uint64_t time)
{
    (void)action;
    (void)time;

    if (ivars == nullptr) {
        return;
    }

    PublishZeroTimestamp(this, true);
    ScheduleNextTimer(ivars);
}
