// Apollo Twin X — DMA buffer allocation (audio rings + DSP command-ring pages).
// Spec: PORTING-NOTES.md § EXACT DMA / transport facts.
// FPGA truncates DMA addresses to low 32 bits — prefer maxAddressBits 32;
// fall back to 64 and reject pages >= 4 GiB if that is what maps.
//
// DriverKit IODMACommand::PrepareForDMA RPC carries at most 32 IOAddressSegment
// entries. Mapping is chunked; each active preparation needs its own IODMACommand.

#include "ApolloDMA.h"

#include <os/log.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IOMemoryDescriptor.h>
#include <string.h>
#include <stdio.h>

static constexpr uint64_t kPageSize       = 4096;
static constexpr uint64_t kDartPageSize   = 16384;       // IOPCIDeviceMapperPageSize
static constexpr uint32_t kMaxPrepSegs    = 32;          // PrepareForDMA RPC limit
static constexpr uint64_t kInitChunkLen   = 32 * 16384;  // 512 KiB
static constexpr uint64_t kMinChunkLen    = 16384;
static constexpr uint32_t kMaxChunks      = 16;
static constexpr uint32_t kMaxSegPages    = 1024;
static constexpr uint64_t kMaxDmaAddr     = 0x100000000ULL; // 4 GiB

char gApolloDMALastError[128] = {0};

static void
apolloDMAReleaseCmds(ApolloDMABuffer *buf)
{
    if (buf == nullptr) {
        return;
    }
    for (uint32_t i = 0; i < buf->dmaCmdCount; i++) {
        if (buf->dmaCmds[i] != nullptr) {
            buf->dmaCmds[i]->CompleteDMA(kIODMACommandCompleteDMANoOptions);
            buf->dmaCmds[i]->release();
            buf->dmaCmds[i] = nullptr;
        }
    }
    buf->dmaCmdCount = 0;
    buf->dma = nullptr;
}

void
apolloDMAFree(ApolloDMABuffer *buf)
{
    if (buf == nullptr) {
        return;
    }
    apolloDMAReleaseCmds(buf);
    if (buf->md != nullptr) {
        buf->md->release();
        buf->md = nullptr;
    }
    memset(buf, 0, sizeof(*buf));
}

kern_return_t
apolloDMAAlloc(IOPCIDevice *pci, uint64_t byteLength, ApolloDMABuffer *out)
{
    kern_return_t ret = kIOReturnError;
    IOBufferMemoryDescriptor *md = nullptr;
    IOAddressSegment range = {};
    uint32_t outCount = 0;
    uint32_t totalSegs = 0;
    uint32_t winBits = 0;
    uint32_t winChunks = 0;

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

    // Attempt 32-bit first; if the first chunk fails, restart whole mapping at 64.
    static const uint32_t kBits[] = { 32, 64 };
    bool mapped = false;

    for (uint32_t bi = 0; bi < 2 && !mapped; bi++) {
        const uint32_t bits = kBits[bi];

        apolloDMAReleaseCmds(out);
        outCount  = 0;
        totalSegs = 0;

        IODMACommandSpecification spec = {};
        spec.options        = kIODMACommandSpecificationNoOptions;
        spec.maxAddressBits = bits;

        IODMACommand *dma = nullptr;
        ret = IODMACommand::Create(pci, kIODMACommandCreateNoOptions, &spec, &dma);
        if (ret != kIOReturnSuccess || dma == nullptr) {
            snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
                     "chunk off=0 len=%llu ret=0x%x", byteLength, ret);
            os_log(OS_LOG_DEFAULT, "ApolloDMA: IODMACommand::Create bits=%u failed: 0x%x",
                   bits, ret);
            dma = nullptr;
            if (bits == 32) {
                continue; // restart with 64
            }
            break;
        }

        out->dmaCmds[0]  = dma;
        out->dmaCmdCount = 1;
        out->dma         = dma;

        IOAddressSegment segs[kMaxPrepSegs];
        uint64_t offset     = 0;
        uint64_t chunkLen   = kInitChunkLen;
        bool     cmdPrepared = false;
        bool     attemptOk   = true;

        while (offset < byteLength) {
            uint64_t remaining = byteLength - offset;
            uint64_t tryLen    = (chunkLen < remaining) ? chunkLen : remaining;

            // Prepare this offset, handling overrun (shrink) and stateful re-prepare (new cmd).
            for (;;) {
                uint32_t count = kMaxPrepSegs;
                uint64_t flags = 0;
                ret = dma->PrepareForDMA(kIODMACommandPrepareForDMANoOptions, md,
                                         offset, tryLen, &flags, &count, segs);

                if (ret == kIOReturnOverrun) {
                    if (tryLen <= kMinChunkLen) {
                        snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
                                 "chunk off=%llu len=%llu ret=0x%x",
                                 offset, tryLen, ret);
                        attemptOk = false;
                        break;
                    }
                    chunkLen = tryLen / 2;
                    if (chunkLen < kMinChunkLen) {
                        chunkLen = kMinChunkLen;
                    }
                    tryLen = (chunkLen < remaining) ? chunkLen : remaining;
                    continue;
                }

                if (ret != kIOReturnSuccess) {
                    // One preparation already active on this IODMACommand: new cmd per chunk.
                    if (cmdPrepared && out->dmaCmdCount < kMaxChunks) {
                        IODMACommand *newDma = nullptr;
                        kern_return_t cr = IODMACommand::Create(
                            pci, kIODMACommandCreateNoOptions, &spec, &newDma);
                        if (cr == kIOReturnSuccess && newDma != nullptr) {
                            out->dmaCmds[out->dmaCmdCount++] = newDma;
                            dma         = newDma;
                            cmdPrepared = false;
                            continue;
                        }
                        ret = (cr != kIOReturnSuccess) ? cr : kIOReturnNoMemory;
                    }
                    snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
                             "chunk off=%llu len=%llu ret=0x%x",
                             offset, tryLen, ret);
                    attemptOk = false;
                    break;
                }

                // Success: expand returned segments into 4 KiB page addresses.
                for (uint32_t i = 0; i < count && outCount < kMaxSegPages; i++) {
                    uint64_t addr = segs[i].address;
                    uint64_t len  = segs[i].length;
                    for (uint64_t off = 0; off < len && outCount < kMaxSegPages;
                         off += kPageSize) {
                        out->segAddrs[outCount++] = addr + off;
                    }
                }
                totalSegs += count;
                cmdPrepared = true;
                offset     += tryLen;
                break;
            }

            if (!attemptOk) {
                break;
            }

            if (outCount >= kMaxSegPages && offset < byteLength) {
                snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
                         "chunk off=%llu len=%llu ret=0x%x",
                         offset, tryLen, kIOReturnOverrun);
                attemptOk = false;
                break;
            }
        }

        if (!attemptOk) {
            apolloDMAReleaseCmds(out);
            // First chunk failure with 32 bits → restart whole mapping at 64.
            if (bits == 32 && offset == 0) {
                continue;
            }
            md->release();
            return (ret != kIOReturnSuccess) ? ret : kIOReturnError;
        }

        // 64-bit map: every device page must still fit in 32-bit FPGA DMA.
        if (bits == 64) {
            for (uint32_t i = 0; i < outCount; i++) {
                if (out->segAddrs[i] >= kMaxDmaAddr) {
                    snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
                             "chunk off=0 len=%llu ret=0x%x",
                             byteLength, kIOReturnDMAError);
                    os_log(OS_LOG_DEFAULT,
                           "ApolloDMA: address 0x%llx exceeds 32-bit DMA (page %u)",
                           out->segAddrs[i], i);
                    apolloDMAReleaseCmds(out);
                    md->release();
                    return kIOReturnDMAError;
                }
            }
        }

        mapped    = true;
        winBits   = bits;
        winChunks = out->dmaCmdCount;
    }

    if (!mapped) {
        os_log(OS_LOG_DEFAULT, "ApolloDMA: PrepareForDMA failed all attempts: 0x%x", ret);
        apolloDMAReleaseCmds(out);
        md->release();
        return (ret != kIOReturnSuccess) ? ret : kIOReturnError;
    }

    out->md       = md;
    out->cpu      = reinterpret_cast<void *>(range.address);
    out->length   = byteLength;
    out->segCount = outCount;

    snprintf(gApolloDMALastError, sizeof(gApolloDMALastError),
             "ok bits=%u chunks=%u segs=%u pages=%u first=0x%llx",
             winBits, winChunks, totalSegs, outCount,
             outCount > 0 ? out->segAddrs[0] : 0ULL);
    os_log(OS_LOG_DEFAULT,
           "ApolloDMA: allocated length=%llu bits=%u chunks=%u pages=%u page0=0x%llx",
           byteLength, winBits, winChunks, outCount,
           outCount > 0 ? out->segAddrs[0] : 0ULL);

    return kIOReturnSuccess;
}
