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
#include "ApolloShared.h"

using namespace AudioDriverKit;

static constexpr uint32_t kRingFrames = 8192;

struct ApolloDriver_IVars
{
    IOPCIDevice  *pciDevice;
    IOMemoryMap  *barMap;
    uint64_t      barBase;
    uint64_t      barLength;

    ApolloDMABuffer                     playBuf;
    OSSharedPtr<ApolloAudioDevice>      audioDevice;
    OSSharedPtr<IOUserAudioStream>      playStream;
    char                                audioFailReason[128];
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
        uint32_t val = bar_read32(ivars, 0xC000 + shift * 4 + 0x30);
        uint32_t clk = bar_read32(ivars, 0xC000 + shift * 4 + 0x74);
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
    }
    IOSafeDeleteNULL(ivars, ApolloDriver_IVars, 1);
    super::free();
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

    // Audio path: publish CoreAudio output device backed by the Twin X DMA ring.
    // Any audio failure is logged but Start still succeeds so PCI/diag keeps working.
    do {
        ret = apolloDMAAlloc(ivars->pciDevice, (uint64_t)kRingFrames * 8u * 4u,
                             &ivars->playBuf);
        if (ret != kIOReturnSuccess || ivars->playBuf.md == nullptr) {
            os_log(OS_LOG_DEFAULT, "ApolloDriver: play ring alloc failed: 0x%x", ret);
            strlcpy(ivars->audioFailReason, "play ring alloc failed",
                    sizeof(ivars->audioFailReason));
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

        IOUserAudioStreamBasicDescription format = {};
        format.mSampleRate       = 48000.0;
        format.mFormatID         = IOUserAudioFormatID::LinearPCM;
        format.mFormatFlags      = static_cast<IOUserAudioFormatFlags>(
            FormatFlagIsSignedInteger |
            FormatFlagsNativeEndian |
            FormatFlagIsPacked);
        format.mBytesPerPacket   = 32;
        format.mFramesPerPacket  = 1;
        format.mBytesPerFrame    = 32;
        format.mChannelsPerFrame = 8;
        format.mBitsPerChannel   = 32;
        format.mReserved         = 0;

        ret = stream->SetAvailableStreamFormats(&format, 1);
        if (ret != kIOReturnSuccess) {
            os_log(OS_LOG_DEFAULT,
                   "ApolloDriver: SetAvailableStreamFormats failed: 0x%x", ret);
            strlcpy(ivars->audioFailReason, "SetAvailableStreamFormats failed",
                    sizeof(ivars->audioFailReason));
            apolloDMAFree(&ivars->playBuf);
            break;
        }
        ret = stream->SetCurrentStreamFormat(&format);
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

        double rates[] = { 48000.0 };
        ret = dev->SetAvailableSampleRates(rates, 1);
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

        ivars->audioDevice = dev;
        ivars->playStream  = stream;
        os_log(OS_LOG_DEFAULT,
               "ApolloDriver: audio device published (8192 frames, 8ch S32 @ 48k)");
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
