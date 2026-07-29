#include <os/log.h>
#include <string.h>
#include <time.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IODispatchQueue.h>
#include <DriverKit/IOTimerDispatchSource.h>
#include <DriverKit/OSSharedPtr.h>
#include <DriverKit/OSAction.h>
#include <DriverKit/DriverKit.h>

#include "ApolloAudioDevice.h"
#include "ApolloShared.h"

static constexpr uint32_t kRingFrames = 8192;
static constexpr uint32_t kSampleRate = 48000;
static constexpr int64_t  kDriftResyncFrames = 256;

struct ApolloAudioDevice_IVars
{
    ApolloDriver          *apolloDriver;
    IODispatchQueue       *timerQueue;
    IOTimerDispatchSource *timer;
    uint32_t               lastPos;
    uint64_t               wrapCount;
    uint64_t               zts_host_ticks_per_buffer;
    // Audio timing path counters (exposed via ApolloDiag)
    uint32_t               startIOCount;
    uint32_t               stopIOCount;
    uint32_t               timerFireCount;
    uint32_t               ztsUpdateCount;
    uint32_t               startIOResult;
    uint32_t               timerStartResult;
    uint64_t               lastZtsSampleTime;
    uint64_t               lastZtsHostTime;
};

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

    // Create timer once in init (Apple SimpleAudioDevice: GetWorkQueue + Create).
    OSSharedPtr<IODispatchQueue> work_queue = GetWorkQueue();
    if (!work_queue) {
        os_log(OS_LOG_DEFAULT, "ApolloAudio: GetWorkQueue failed");
        return true; // device still usable; ZTS timer optional until StartIO
    }

    IOTimerDispatchSource *timer = nullptr;
    kern_return_t ret = IOTimerDispatchSource::Create(work_queue.get(), &timer);
    if (ret != kIOReturnSuccess || timer == nullptr) {
        os_log(OS_LOG_DEFAULT, "ApolloAudio: IOTimerDispatchSource::Create failed: 0x%x", ret);
        return true;
    }

    OSAction *action = nullptr;
    ret = CreateActionZtsTimerOccurred(sizeof(void*), &action);
    if (ret != kIOReturnSuccess || action == nullptr) {
        os_log(OS_LOG_DEFAULT, "ApolloAudio: CreateActionZtsTimerOccurred failed: 0x%x", ret);
        timer->release();
        return true;
    }

    ret = timer->SetHandler(action);
    action->release();
    action = nullptr;
    if (ret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "ApolloAudio: timer SetHandler failed: 0x%x", ret);
        timer->release();
        return true;
    }

    ivars->timerQueue = work_queue.get();
    ivars->timerQueue->retain();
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

    // Never block: super first, then timer setup; no hardware polling.
    kern_return_t error = super::StartIO(flags);

    if (ivars != nullptr) {
        ivars->startIOCount++;
        ivars->startIOResult = (uint32_t)error;
        if (error == kIOReturnSuccess) {
            ivars->lastPos = 0;
            ivars->wrapCount = 0;
            (void)StartTimers();
        }
    }

    return error;
}

kern_return_t
ApolloAudioDevice::StopIO(IOUserAudioStartStopFlags flags)
{
    os_log(OS_LOG_DEFAULT, "ApolloAudio: StopIO");

    if (ivars != nullptr) {
        ivars->stopIOCount++;
    }

    StopTimers();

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
ApolloAudioDevice::CopyAudioCounters(void *out)
{
    auto *c = static_cast<ApolloAudioCounters *>(out);
    if (c == nullptr) {
        return;
    }
    memset(c, 0, sizeof(*c));
    if (ivars == nullptr) {
        return;
    }
    c->startIOCount      = ivars->startIOCount;
    c->stopIOCount       = ivars->stopIOCount;
    c->timerFireCount    = ivars->timerFireCount;
    c->ztsUpdateCount    = ivars->ztsUpdateCount;
    c->startIOResult     = ivars->startIOResult;
    c->timerStartResult  = ivars->timerStartResult;
    c->lastZtsSampleTime = ivars->lastZtsSampleTime;
    c->lastZtsHostTime   = ivars->lastZtsHostTime;
}

kern_return_t
ApolloAudioDevice::StartTimers()
{
    kern_return_t error = kIOReturnSuccess;

    UpdateTimers();

    if (ivars != nullptr && ivars->timer != nullptr) {
        // Publish the first zero timestamp immediately so the HAL has a series
        // before the first timer fire (stalls here hang CoreAudio).
        auto current_time = mach_absolute_time();
        UpdateCurrentZeroTimestamp(0, current_time);
        ivars->ztsUpdateCount++;
        ivars->lastZtsSampleTime = 0;
        ivars->lastZtsHostTime = current_time;

        // Next timestamp one buffer later.
        ivars->timer->WakeAtTime(kIOTimerClockMachAbsoluteTime,
                                 current_time + ivars->zts_host_ticks_per_buffer, 0);
        ivars->timer->SetEnable(true);
        ivars->timerStartResult = (uint32_t)kIOReturnSuccess;
    } else {
        error = kIOReturnNoResources;
        if (ivars != nullptr) {
            ivars->timerStartResult = (uint32_t)error;
        }
    }

    return error;
}

void
ApolloAudioDevice::StopTimers()
{
    if (ivars != nullptr && ivars->timer != nullptr) {
        ivars->timer->SetEnable(false);
    }
}

void
ApolloAudioDevice::UpdateTimers()
{
    if (ivars == nullptr) {
        return;
    }

    struct mach_timebase_info timebase_info = {};
    mach_timebase_info(&timebase_info);

    double sample_rate = static_cast<double>(kSampleRate);
    double host_ticks_per_buffer =
        static_cast<double>(kRingFrames * NSEC_PER_SEC) / sample_rate;
    host_ticks_per_buffer =
        (host_ticks_per_buffer * static_cast<double>(timebase_info.denom)) /
        static_cast<double>(timebase_info.numer);
    ivars->zts_host_ticks_per_buffer = static_cast<uint64_t>(host_ticks_per_buffer);
}

void
ApolloAudioDevice::ZtsTimerOccurred_Impl(OSAction *action, uint64_t time)
{
    (void)action;

    if (ivars == nullptr) {
        return;
    }

    ivars->timerFireCount++;

    auto host_ticks_per_buffer = ivars->zts_host_ticks_per_buffer;
    if (host_ticks_per_buffer == 0) {
        // Avoid a stalled series if UpdateTimers never ran.
        UpdateTimers();
        host_ticks_per_buffer = ivars->zts_host_ticks_per_buffer;
        if (host_ticks_per_buffer == 0) {
            host_ticks_per_buffer = 1;
        }
    }

    // Read live hardware position only when driver is non-null.
    uint32_t pos = ivars->lastPos;
    ApolloDriver *drv = ivars->apolloDriver;
    if (drv != nullptr && apolloDriverBarBase(drv) != 0) {
        uint32_t raw = apolloDriverSamplePos(drv);
        if (raw != 0xFFFFFFFFu) {
            pos = raw % kRingFrames;
            if (pos < ivars->lastPos) {
                ivars->wrapCount++;
            }
            ivars->lastPos = pos;
        }
    }

    // sampleTime is always at a ring zero: wrapCount * 8192 + 0.
    uint64_t sample_time = ivars->wrapCount * (uint64_t)kRingFrames;
    uint64_t hw_absolute = sample_time + (uint64_t)pos;

    uint64_t last_sample_time = 0;
    uint64_t last_host_time = 0;
    GetCurrentZeroTimestamp(&last_sample_time, &last_host_time);

    // Sample scheme for host time; first fire seeds from the timer argument.
    uint64_t host_time;
    uint64_t predicted_sample;
    if (last_host_time != 0) {
        host_time = last_host_time + host_ticks_per_buffer;
        predicted_sample = last_sample_time + (uint64_t)kRingFrames;
    } else {
        host_time = time;
        predicted_sample = 0;
    }

    // If hardware drifts more than 256 frames from the predicted position, resync.
    // Only when driver is present (hw path active).
    if (drv != nullptr) {
        int64_t drift = (int64_t)hw_absolute - (int64_t)predicted_sample;
        if (drift < 0) {
            drift = -drift;
        }
        if (drift > kDriftResyncFrames) {
            uint64_t now = mach_absolute_time();
            uint64_t pos_ticks =
                (host_ticks_per_buffer * (uint64_t)pos) / (uint64_t)kRingFrames;
            host_time = (pos_ticks < now) ? (now - pos_ticks) : now;
        }
    }

    UpdateCurrentZeroTimestamp(sample_time, host_time);
    ivars->ztsUpdateCount++;
    ivars->lastZtsSampleTime = sample_time;
    ivars->lastZtsHostTime = host_time;

    // Always reschedule so the timestamp series never stalls (CoreAudio hangs).
    if (ivars->timer != nullptr) {
        ivars->timer->WakeAtTime(kIOTimerClockMachAbsoluteTime,
                                 host_time + host_ticks_per_buffer, 0);
    }
}
