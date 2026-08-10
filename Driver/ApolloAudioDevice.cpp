#include <os/log.h>
#include <math.h>
#include <string.h>
#include <time.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IODispatchQueue.h>
#include <DriverKit/IOTimerDispatchSource.h>
#include <DriverKit/OSSharedPtr.h>
#include <DriverKit/OSAction.h>
#include <DriverKit/OSString.h>
#include <DriverKit/DriverKit.h>
#include <AudioDriverKit/AudioDriverKit.h>

#include "ApolloAudioDevice.h"
#include "ApolloShared.h"

using namespace AudioDriverKit;

static constexpr uint32_t kRingFrames = 8192;
static constexpr uint32_t kRingChannels = 8;
static constexpr uint32_t kSampleRate = 48000;
static constexpr uint64_t kTimerIntervalNs = 5ull * 1000ull * 1000ull; // 5 ms
static constexpr uint32_t kUnityScaleQ15 = 32768u;
// HAL must stay this many frames ahead of the DMA read head. Timestamps are
// sampled on a 5 ms timer, so the HAL's idea of the read position can be a
// full timer period + scheduling jitter stale; without this margin the
// hardware occasionally reads frames before they land (tiny crackles).
static constexpr uint32_t kOutputSafetyOffsetFrames = 256; // ~5.3 ms @ 48k

// Single-device owner for ApolloVolumeControl HandleChange* callbacks.
static ApolloAudioDevice *sVolumeOwner = nullptr;

void
apolloVolumeOwnerSet(ApolloAudioDevice *device)
{
    sVolumeOwner = device;
}

ApolloAudioDevice *
apolloVolumeOwnerGet(void)
{
    return sVolumeOwner;
}

struct ApolloAudioDevice_IVars
{
    ApolloDriver          *apolloDriver;
    IODispatchQueue       *timerQueue;
    IOTimerDispatchSource *timer;
    uint32_t               lastPos;
    uint64_t               wrapCount;
    uint64_t               publishedWraps;
    uint64_t               anchorHost;
    double                 ticksPerFrame;
    uint64_t               timerIntervalTicks; // 5 ms in mach absolute time
    // Audio timing path counters (exposed via ApolloDiag)
    uint32_t               startIOCount;
    uint32_t               stopIOCount;
    uint32_t               timerFireCount;
    uint32_t               ztsUpdateCount;
    uint32_t               startIOResult;
    uint32_t               timerStartResult;
    uint64_t               lastZtsSampleTime;
    uint64_t               lastZtsHostTime;
    // Output volume (linear scale + Q15 for RT path)
    OSSharedPtr<ApolloVolumeControl> volumeControl;
    float                  volumeScale;      // default 1.0
    uint32_t               volumeScaleQ15;   // volumeScale * 32768
    uint32_t               ioOpWriteEndCount;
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

    ivars->volumeScale = 1.0f;
    ivars->volumeScaleQ15 = kUnityScaleQ15;

    kern_return_t sret = SetOutputSafetyOffset(kOutputSafetyOffsetFrames);
    if (sret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "ApolloAudio: SetOutputSafetyOffset failed: 0x%x", sret);
    }

    // Output volume control (macOS Sound / AMS slider) + RT gain on WriteEnd.
    {
        IOUserAudioLevelControlRange range = { -96.0f, 0.0f };
        ivars->volumeControl = ApolloVolumeControl::Create(
            in_driver,
            true,
            0.0f,
            range,
            IOUserAudioObjectPropertyElementMain,
            IOUserAudioObjectPropertyScope::Output,
            IOUserAudioClassID::VolumeControl);
        if (ivars->volumeControl) {
            OSSharedPtr<OSString> volName =
                OSSharedPtr(OSString::withCString("Apollo Output Volume"), OSNoRetain);
            if (volName) {
                ivars->volumeControl->SetName(volName.get());
            }
            kern_return_t cret = AddControl(ivars->volumeControl.get());
            if (cret != kIOReturnSuccess) {
                os_log(OS_LOG_DEFAULT, "ApolloAudio: AddControl volume failed: 0x%x", cret);
                ivars->volumeControl.reset();
            } else {
                apolloVolumeOwnerSet(this);
            }
        } else {
            os_log(OS_LOG_DEFAULT, "ApolloAudio: volume control Create failed");
        }

        IOOperationHandler io_operation =
            ^kern_return_t(IOUserAudioObjectID in_device,
                           IOUserAudioIOOperation in_io_operation,
                           uint32_t in_io_buffer_frame_size,
                           uint64_t in_sample_time,
                           uint64_t in_host_time)
        {
            (void)in_device;
            (void)in_host_time;
            if (in_io_operation != IOUserAudioIOOperationWriteEnd) {
                return kIOReturnSuccess;
            }
            if (ivars == nullptr) {
                return kIOReturnSuccess;
            }
            ivars->ioOpWriteEndCount++;

            const uint32_t scaleQ15 = ivars->volumeScaleQ15;
            if (scaleQ15 == kUnityScaleQ15) {
                return kIOReturnSuccess;
            }

            uint64_t ringLen = 0;
            void *cpu = apolloDriverRingCpu(ivars->apolloDriver, &ringLen);
            if (cpu == nullptr) {
                return kIOReturnSuccess;
            }

            int32_t *samples = static_cast<int32_t *>(cpu);
            const uint32_t startFrame =
                static_cast<uint32_t>(in_sample_time % static_cast<uint64_t>(kRingFrames));
            const int32_t scale = static_cast<int32_t>(scaleQ15);

            for (uint32_t f = 0; f < in_io_buffer_frame_size; f++) {
                uint32_t frame = (startFrame + f) % kRingFrames;
                int32_t *base = samples + static_cast<size_t>(frame) * kRingChannels;
                for (uint32_t ch = 0; ch < kRingChannels; ch++) {
                    int64_t tmp = (static_cast<int64_t>(base[ch]) * scale) >> 15;
                    if (tmp > 2147483647LL) {
                        tmp = 2147483647LL;
                    } else if (tmp < -2147483648LL) {
                        tmp = -2147483648LL;
                    }
                    base[ch] = static_cast<int32_t>(tmp);
                }
            }
            return kIOReturnSuccess;
        };
        (void)this->SetIOOperationHandler(io_operation);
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
    if (apolloVolumeOwnerGet() == this) {
        apolloVolumeOwnerSet(nullptr);
    }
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
        ivars->volumeControl.reset();
    }
    IOSafeDeleteNULL(ivars, ApolloAudioDevice_IVars, 1);
    super::free();
}

kern_return_t
ApolloAudioDevice::StartIO(IOUserAudioStartStopFlags flags)
{
    os_log(OS_LOG_DEFAULT, "ApolloAudio: StartIO");

    if (ivars != nullptr && ivars->apolloDriver != nullptr) {
        apolloDriverZeroRing(ivars->apolloDriver);
    }

    // Never block: super first, then timer setup; no hardware polling.
    kern_return_t error = super::StartIO(flags);

    if (ivars != nullptr) {
        ivars->startIOCount++;
        ivars->startIOResult = (uint32_t)error;
        if (error == kIOReturnSuccess) {
            UpdateTimers();
            ivars->anchorHost = mach_absolute_time();
            ivars->wrapCount = 0;
            ivars->publishedWraps = 0;

            uint32_t pos = 0;
            ApolloDriver *drv = ivars->apolloDriver;
            if (drv != nullptr) {
                uint32_t raw = apolloDriverSamplePos(drv);
                if (raw != 0xFFFFFFFFu) {
                    pos = raw;
                }
            }
            ivars->lastPos = pos;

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

    kern_return_t error = super::StopIO(flags);

    if (ivars != nullptr && ivars->apolloDriver != nullptr) {
        apolloDriverZeroRing(ivars->apolloDriver);
    }

    return error;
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
    c->volumeScaleQ15    = ivars->volumeScaleQ15;
    c->ioOpWriteEndCount = ivars->ioOpWriteEndCount;
}

void
ApolloAudioDevice::ApplyVolumeDecibel(float dB)
{
    if (ivars == nullptr) {
        return;
    }
    double scale = pow(10.0, static_cast<double>(dB) / 20.0);
    if (scale < 0.0) {
        scale = 0.0;
    } else if (scale > 1.0) {
        scale = 1.0;
    }
    ivars->volumeScale = static_cast<float>(scale);
    ivars->volumeScaleQ15 =
        static_cast<uint32_t>(scale * static_cast<double>(kUnityScaleQ15) + 0.5);
    if (scale >= 1.0) {
        ivars->volumeScaleQ15 = kUnityScaleQ15;
    }
}

void
ApolloAudioDevice::ApplyVolumeScalar(float scalar)
{
    if (ivars == nullptr) {
        return;
    }
    float s = scalar;
    if (s < 0.0f) {
        s = 0.0f;
    } else if (s > 1.0f) {
        s = 1.0f;
    }
    ivars->volumeScale = s;
    ivars->volumeScaleQ15 =
        static_cast<uint32_t>(static_cast<double>(s) * static_cast<double>(kUnityScaleQ15) + 0.5);
    if (s >= 1.0f) {
        ivars->volumeScaleQ15 = kUnityScaleQ15;
    }
}

kern_return_t
ApolloAudioDevice::StartTimers()
{
    kern_return_t error = kIOReturnSuccess;

    UpdateTimers();

    if (ivars != nullptr && ivars->timer != nullptr) {
        // Publish the first zero timestamp immediately so the HAL has a series
        // before the first timer fire (stalls here hang CoreAudio).
        auto current_time = ivars->anchorHost;
        if (current_time == 0) {
            current_time = mach_absolute_time();
            ivars->anchorHost = current_time;
        }
        UpdateCurrentZeroTimestamp(0, current_time);
        ivars->ztsUpdateCount++;
        ivars->lastZtsSampleTime = 0;
        ivars->lastZtsHostTime = current_time;

        // Oversample the ring wrap: fire every 5 ms.
        uint64_t interval = ivars->timerIntervalTicks;
        if (interval == 0) {
            interval = 1;
        }
        ivars->timer->WakeAtTime(kIOTimerClockMachAbsoluteTime,
                                 current_time + interval, 0);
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

    // Host ticks per audio frame at 48000 Hz.
    double ticks_per_frame =
        static_cast<double>(NSEC_PER_SEC) / static_cast<double>(kSampleRate);
    ticks_per_frame =
        (ticks_per_frame * static_cast<double>(timebase_info.denom)) /
        static_cast<double>(timebase_info.numer);
    ivars->ticksPerFrame = ticks_per_frame;

    // 5 ms timer interval in mach absolute time.
    double interval_ticks =
        (static_cast<double>(kTimerIntervalNs) *
         static_cast<double>(timebase_info.denom)) /
        static_cast<double>(timebase_info.numer);
    ivars->timerIntervalTicks = static_cast<uint64_t>(interval_ticks);
    if (ivars->timerIntervalTicks == 0) {
        ivars->timerIntervalTicks = 1;
    }
}

void
ApolloAudioDevice::ZtsTimerOccurred_Impl(OSAction *action, uint64_t time)
{
    (void)action;
    (void)time;

    if (ivars == nullptr) {
        return;
    }

    ivars->timerFireCount++;

    uint64_t now = mach_absolute_time();

    if (ivars->ticksPerFrame == 0.0) {
        UpdateTimers();
    }

    ApolloDriver *drv = ivars->apolloDriver;
    if (drv != nullptr) {
        uint32_t pos = apolloDriverSamplePos(drv);
        if (pos != 0xFFFFFFFFu) {
            // Absolute frame position: detect ring wraps by position decrease.
            if (pos < ivars->lastPos) {
                ivars->wrapCount++;
            }
            ivars->lastPos = pos;

            // DLL: correct clock anchor toward measured ring-zero host time.
            uint64_t measuredZeroHost =
                now - static_cast<uint64_t>(static_cast<double>(pos) * ivars->ticksPerFrame);
            uint64_t predictedZeroHost =
                ivars->anchorHost +
                static_cast<uint64_t>(static_cast<double>(ivars->wrapCount) *
                                      8192.0 * ivars->ticksPerFrame);
            int64_t err = static_cast<int64_t>(measuredZeroHost) -
                          static_cast<int64_t>(predictedZeroHost);
            ivars->anchorHost += static_cast<uint64_t>(err / 16);

            // Publish exactly one ZTS per ring wrap (zero_timestamp_period = 8192).
            if (ivars->wrapCount != ivars->publishedWraps) {
                ivars->publishedWraps = ivars->wrapCount;
                uint64_t sampleTime = ivars->wrapCount * 8192ull;
                uint64_t hostTime =
                    ivars->anchorHost +
                    static_cast<uint64_t>(static_cast<double>(ivars->wrapCount) *
                                          8192.0 * ivars->ticksPerFrame);
                UpdateCurrentZeroTimestamp(sampleTime, hostTime);
                ivars->ztsUpdateCount++;
                ivars->lastZtsSampleTime = sampleTime;
                ivars->lastZtsHostTime = hostTime;
            }
        }
        // else: link lost (0xFFFFFFFF) — skip update, still reschedule below
    }

    // Always reschedule so the timestamp series never stalls (CoreAudio hangs).
    if (ivars->timer != nullptr) {
        uint64_t interval = ivars->timerIntervalTicks;
        if (interval == 0) {
            interval = 1;
        }
        ivars->timer->WakeAtTime(kIOTimerClockMachAbsoluteTime, now + interval, 0);
    }
}
