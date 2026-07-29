#include <os/log.h>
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
    ret = CreateActionZtsTimerOccurred(sizeof(void*), &action);
    if (ret != kIOReturnSuccess || action == nullptr) {
        os_log(OS_LOG_DEFAULT, "ApolloAudio: CreateActionZtsTimerOccurred failed: 0x%x", ret);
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

    if (ivars != nullptr) {
        uint32_t pos = 0;
        if (ivars->apolloDriver != nullptr &&
            apolloDriverBarBase(ivars->apolloDriver) != 0) {
            uint32_t raw = apolloDriverSamplePos(ivars->apolloDriver);
            if (raw != 0xFFFFFFFFu) {
                pos = raw % kRingFrames;
            }
        }
        ivars->lastPos = pos;
        ivars->wrapCount = 0;
        UpdateCurrentZeroTimestamp(0, 0);
        (void)StartTimers();
    }

    return super::StartIO(flags);
}

kern_return_t
ApolloAudioDevice::StopIO(IOUserAudioStartStopFlags flags)
{
    os_log(OS_LOG_DEFAULT, "ApolloAudio: StopIO");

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

kern_return_t
ApolloAudioDevice::StartTimers()
{
    kern_return_t error = kIOReturnSuccess;

    UpdateTimers();

    if (ivars != nullptr && ivars->timer != nullptr) {
        // Clear the device's timestamps.
        UpdateCurrentZeroTimestamp(0, 0);
        auto current_time = mach_absolute_time();

        // Start the timer. The first timestamp occurs when the timer goes off.
        ivars->timer->WakeAtTime(kIOTimerClockMachAbsoluteTime,
                                 current_time + ivars->zts_host_ticks_per_buffer, 0);
        ivars->timer->SetEnable(true);
    } else {
        error = kIOReturnNoResources;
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

    // Read live hardware position and advance wrapCount on wrap.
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

    auto host_ticks_per_buffer = ivars->zts_host_ticks_per_buffer;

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

    UpdateCurrentZeroTimestamp(sample_time, host_time);

    // Reschedule one buffer later (not a repeating SetTimeout).
    ivars->timer->WakeAtTime(kIOTimerClockMachAbsoluteTime,
                             host_time + host_ticks_per_buffer, 0);
}
