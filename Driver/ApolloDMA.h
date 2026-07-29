// Apollo Twin X — DMA buffer allocation helpers (plain C++, no IIG/IOService).
// Spec: PORTING-NOTES.md § EXACT DMA / transport facts (32-bit DMA only).

#pragma once

#include <stdint.h>
#include <DriverKit/IOReturn.h>
#include <DriverKit/IOBufferMemoryDescriptor.h>
#include <DriverKit/IODMACommand.h>
#include <PCIDriverKit/PCIDriverKit.h>

struct ApolloDMABuffer {
    IOBufferMemoryDescriptor *md;
    IODMACommand             *dma;          // alias of dmaCmds[0] when mapped
    IODMACommand             *dmaCmds[16];  // one IODMACommand per PrepareForDMA chunk
    uint32_t                  dmaCmdCount;
    void                     *cpu;
    uint64_t                  length;
    uint64_t                  segAddrs[1024]; // device addresses of each 4KiB page
    uint32_t                  segCount;
};

// Last DMA failure/success breadcrumb (visible without os_log).
extern char gApolloDMALastError[128];

kern_return_t apolloDMAAlloc(IOPCIDevice *pci, uint64_t byteLength, ApolloDMABuffer *out);
void          apolloDMAFree(ApolloDMABuffer *buf);
