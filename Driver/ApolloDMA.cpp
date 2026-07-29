// Apollo Twin X — DMA buffer allocation (audio rings + DSP command-ring pages).
// Spec: PORTING-NOTES.md § EXACT DMA / transport facts.
// FPGA truncates DMA addresses to low 32 bits — maxAddressBits MUST be 32.

#include "ApolloDMA.h"

#include <os/log.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IOMemoryDescriptor.h>
#include <string.h>
#include <stdio.h>

static constexpr uint64_t kPageSize     = 4096;
static constexpr uint32_t kMaxSegPages  = 1024;
static constexpr uint32_t kMaxSegCap    = 8192;
static constexpr uint64_t kMaxDmaAddr   = 0x100000000ULL; // 4 GiB

char gApolloDMALastError[128] = {0};

void
apolloDMAFree(ApolloDMABuffer *buf)
{
    if (buf == nullptr) {
        return;
    }
    if (buf->dma != nullptr) {
        buf->dma->CompleteDMA(kIODMACommandCompleteDMANoOptions);
        buf->dma->release();
        buf->dma = nullptr;
    }
    if (buf->md != nullptr) {
        buf->md->release();
        buf->md = nullptr;
    }
    memset(buf, 0, sizeof(*buf));
}

kern_return_t
apolloDMAAlloc(IOPCIDevice *pci, uint64_t byteLength, ApolloDMABuffer *out)
{
    kern_return_t ret;
    IOBufferMemoryDescriptor *md = nullptr;
    IODMACommand *dma = nullptr;
    IOAddressSegment range = {};
    IOAddressSegment *segments = nullptr;
    uint32_t capacity = 0;
    uint32_t prepSegCount = 0;
    uint64_t flags = 0;
    uint32_t pageCount = 0;
    uint32_t outCount = 0;

    if (pci == nullptr || out == nullptr || byteLength == 0) {
        snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
                 "bad arg pci=%p out=%p len=%llu", pci, out, byteLength);
        return kIOReturnBadArgument;
    }

    memset(out, 0, sizeof(*out));

    ret = IOBufferMemoryDescriptor::Create(kIOMemoryDirectionInOut, byteLength,
                                           kPageSize, &md);
    if (ret != kIOReturnSuccess || md == nullptr) {
        snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
                 "Create ret=0x%x", ret);
        os_log(OS_LOG_DEFAULT, "ApolloDMA: Create failed: 0x%x", ret);
        return (ret != kIOReturnSuccess) ? ret : kIOReturnNoMemory;
    }

    ret = md->SetLength(byteLength);
    if (ret != kIOReturnSuccess) {
        snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
                 "SetLength ret=0x%x", ret);
        os_log(OS_LOG_DEFAULT, "ApolloDMA: SetLength failed: 0x%x", ret);
        md->release();
        return ret;
    }

    ret = md->GetAddressRange(&range);
    if (ret != kIOReturnSuccess || range.address == 0 || range.length < byteLength) {
        snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
                 "GetAddressRange ret=0x%x", ret);
        os_log(OS_LOG_DEFAULT, "ApolloDMA: GetAddressRange failed: 0x%x", ret);
        md->release();
        return (ret != kIOReturnSuccess) ? ret : kIOReturnNoMemory;
    }

    memset(reinterpret_cast<void *>(range.address), 0, (size_t)byteLength);

    IODMACommandSpecification spec = {};
    spec.options        = kIODMACommandSpecificationNoOptions;
    spec.maxAddressBits = 32; // MANDATORY — FPGA truncates to low 32 bits

    ret = IODMACommand::Create(pci, kIODMACommandCreateNoOptions, &spec, &dma);
    if (ret != kIOReturnSuccess || dma == nullptr) {
        snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
                 "IODMACommand::Create ret=0x%x", ret);
        os_log(OS_LOG_DEFAULT, "ApolloDMA: IODMACommand::Create failed: 0x%x", ret);
        md->release();
        return (ret != kIOReturnSuccess) ? ret : kIOReturnNoMemory;
    }

    pageCount = (uint32_t)((byteLength + kPageSize - 1) / kPageSize);
    if (pageCount == 0) {
        pageCount = 1;
    }

    capacity = pageCount;
    segments = IONewZero(IOAddressSegment, capacity);
    if (segments == nullptr) {
        snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
                 "IONewZero segs fail cap=%u", capacity);
        dma->release();
        md->release();
        return kIOReturnNoMemory;
    }

    prepSegCount = capacity;
    ret = dma->PrepareForDMA(kIODMACommandPrepareForDMANoOptions, md, 0, byteLength,
                             &flags, &prepSegCount, segments);
    os_log(OS_LOG_DEFAULT,
           "ApolloDMA: PrepareForDMA attempt1 ret=0x%x cap=%u got=%u len=%llu",
           ret, capacity, prepSegCount, byteLength);

    if (ret == kIOReturnOverrun) {
        uint32_t returnedCount = prepSegCount;
        uint32_t newCap = capacity * 4;
        if (returnedCount > newCap) {
            newCap = returnedCount;
        }
        if (newCap > kMaxSegCap) {
            newCap = kMaxSegCap;
        }

        IOSafeDeleteNULL(segments, IOAddressSegment, capacity);
        capacity = newCap;
        segments = IONewZero(IOAddressSegment, capacity);
        if (segments == nullptr) {
            snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
                     "IONewZero segs retry fail cap=%u", capacity);
            dma->release();
            md->release();
            return kIOReturnNoMemory;
        }

        prepSegCount = capacity;
        ret = dma->PrepareForDMA(kIODMACommandPrepareForDMANoOptions, md, 0, byteLength,
                                 &flags, &prepSegCount, segments);
        os_log(OS_LOG_DEFAULT,
               "ApolloDMA: PrepareForDMA attempt2 ret=0x%x cap=%u got=%u len=%llu",
               ret, capacity, prepSegCount, byteLength);
    }

    if (ret != kIOReturnSuccess) {
        snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
                 "PrepareForDMA ret=0x%x cap=%u got=%u len=%llu",
                 ret, capacity, prepSegCount, byteLength);
        os_log(OS_LOG_DEFAULT, "ApolloDMA: PrepareForDMA failed: 0x%x", ret);
        IOSafeDeleteNULL(segments, IOAddressSegment, capacity);
        dma->release();
        md->release();
        return ret;
    }

    // Expand coarse segments into per-4KiB page device addresses.
    outCount = 0;
    for (uint32_t i = 0; i < prepSegCount && outCount < kMaxSegPages; i++) {
        uint64_t addr = segments[i].address;
        uint64_t len  = segments[i].length;
        for (uint64_t off = 0; off < len && outCount < kMaxSegPages; off += kPageSize) {
            uint64_t pageAddr = addr + off;
            if (pageAddr >= kMaxDmaAddr) {
                snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
                         "addr>4G page=%u addr=0x%llx", outCount, pageAddr);
                os_log(OS_LOG_DEFAULT,
                       "ApolloDMA: address 0x%llx exceeds 32-bit DMA (page %u)",
                       pageAddr, outCount);
                IOSafeDeleteNULL(segments, IOAddressSegment, capacity);
                dma->CompleteDMA(kIODMACommandCompleteDMANoOptions);
                dma->release();
                md->release();
                return kIOReturnDMAError;
            }
            out->segAddrs[outCount++] = pageAddr;
        }
    }

    out->md       = md;
    out->dma      = dma;
    out->cpu      = reinterpret_cast<void *>(range.address);
    out->length   = byteLength;
    out->segCount = outCount;

    snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
             "ok segs=%u pages=%u", prepSegCount, outCount);
    os_log(OS_LOG_DEFAULT,
           "ApolloDMA: allocated length=%llu segCount=%u page0=0x%llx page1=0x%llx",
           byteLength, outCount,
           outCount > 0 ? out->segAddrs[0] : 0ULL,
           outCount > 1 ? out->segAddrs[1] : 0ULL);

    IOSafeDeleteNULL(segments, IOAddressSegment, capacity);
    return kIOReturnSuccess;
}
