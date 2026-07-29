#include <os/log.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IOMemoryDescriptor.h>
#include <DriverKit/IOMemoryMap.h>
#include <DriverKit/IOService.h>
#include <PCIDriverKit/PCIDriverKit.h>

#include "ApolloDriver.h"

struct ApolloDriver_IVars
{
    IOPCIDevice  *pciDevice;
    IOMemoryMap  *barMap;
    uint64_t      barBase;
    uint64_t      barLength;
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

// Plain (non-IIG) private helper — identity dump is read-only beyond PCI command.
static kern_return_t
ReadDeviceIdentity(ApolloDriver_IVars *ivars)
{
    char serial[17];
    uint32_t fpga, extCaps, seqWr, seqRd;

    if (ivars == nullptr || ivars->barMap == nullptr || ivars->barBase == 0) {
        os_log(OS_LOG_DEFAULT, "ApolloDriver: ReadDeviceIdentity: no BAR mapping");
        return kIOReturnNoDevice;
    }

    fpga    = bar_read32(ivars, 0x2218);
    extCaps = bar_read32(ivars, 0x2234);
    seqWr   = bar_read32(ivars, 0x3808);
    seqRd   = bar_read32(ivars, 0x380C);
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

    for (uint32_t shift = 0; shift < 16; shift++) {
        uint32_t val = bar_read32(ivars, 0xC000 + shift * 4 + 0x30);
        os_log(OS_LOG_DEFAULT, "ApolloDriver: bankprobe shift=%u val=0x%08x", shift, val);
    }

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
        return kIOReturnNoDevice;
    }
    ivars->pciDevice->retain();

    ret = ivars->pciDevice->Open(this, 0);
    if (ret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "ApolloDriver: Open failed: 0x%x", ret);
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

    ret = ReadDeviceIdentity(ivars);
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

    RegisterService();
    return kIOReturnSuccess;
}

kern_return_t
IMPL(ApolloDriver, Stop)
{
    if (ivars != nullptr) {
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
