// Shared between ApolloDriver.cpp and ApolloUserClient.cpp (not IIG).
// Swift mirrors ApolloDiag layout in Tools/apollodiag.swift — keep in sync.

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <DriverKit/IOReturn.h>

class ApolloDriver;

// ApolloDiag — selector 0 (kApolloDiagGet) structureOutput payload.
struct ApolloDiag {
    uint64_t barBase;
    uint64_t barLen;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t commandReg;
    uint32_t fpgaRev;
    uint32_t extCaps;
    uint32_t seqWr;
    uint32_t seqRd;
    uint32_t transport;
    uint32_t dmaCtrl;
    uint32_t samplePos;
    uint32_t frameCtr;
    uint32_t axControl;
    uint32_t bankProbeStatus[16];
    uint32_t bankProbeClock[16];
    char     serial[20];
    char     audioFailReason[128];
    uint32_t audioDeviceCreated;   // 1 if AddObject succeeded, else 0
    uint32_t audioStreamCreated;   // 1 if the output stream was created and added
    // Bring-up diag (after existing fields)
    uint32_t samplePosA;
    uint32_t samplePosB;
    uint32_t numDsps;
    uint32_t fwV2;
    uint32_t bringupStage;         // last completed step 1..11
    uint32_t notifDump[128];       // BAR0 0xC000 .. 0xC1FC, 128 consecutive dwords
    uint32_t dspRingPos[8];        // ring POSITION for DSP i: BAR0 (i<4 ? 0x2000+i*0x80 : 0x5E00+(i-4)*0x80) + 0x28
    uint32_t bankShiftUsed;        // the shift the driver actually used
    // ACEFACE / post-start diag (append at END)
    uint32_t acefaceStatus;
    uint32_t acefaceRet;
    uint32_t frameCtrAfterStart;
    uint32_t notifStatusFinal;
    // Audio timing path diag (append at END)
    uint32_t startIOCount;
    uint32_t stopIOCount;
    uint32_t timerFireCount;
    uint32_t ztsUpdateCount;
    uint32_t startIOResult;
    uint32_t timerStartResult;
    uint64_t lastZtsSampleTime;
    uint64_t lastZtsHostTime;
    // Playback DMA ring sample stats (append at END)
    uint32_t ringPeak[8];
    uint32_t ringNonZeroFrames;
    // Multi-rate diag (append at END)
    uint32_t reportedClockHz;   // notif(0x5C) device-reported locked rate
    uint32_t currentRateIndex;  // 1..6 (44100..192000), 0 if unknown
    // Rate-change instrumentation (append at END)
    uint32_t rateChangeCount;
    uint32_t lastRateRequestedHz;
    uint32_t lastRateResult;
    uint32_t lastRateStage;         // 1..9 fail step, 0=success
    uint32_t reportedHzAfterChange;
};

// Audio timing counters (filled from ApolloAudioDevice ivars).
struct ApolloAudioCounters {
    uint32_t startIOCount;
    uint32_t stopIOCount;
    uint32_t timerFireCount;
    uint32_t ztsUpdateCount;
    uint32_t startIOResult;
    uint32_t timerStartResult;
    uint64_t lastZtsSampleTime;
    uint64_t lastZtsHostTime;
};

enum {
    kApolloDiagGet = 0
};

uint64_t apolloDriverBarBase(ApolloDriver *drv);
uint64_t apolloDriverBarLen(ApolloDriver *drv);
uint32_t apolloDriverBarRead32(ApolloDriver *drv, uint32_t off);
uint32_t apolloDriverSamplePos(ApolloDriver *drv);   // AX_SAMPLE_POS 0x2244
bool     apolloDriverReadPciIds(ApolloDriver *drv, uint16_t *vendor,
                                uint16_t *device, uint16_t *command);
const char *apolloDriverAudioFailReason(ApolloDriver *drv);
uint32_t apolloDriverAudioFlags(ApolloDriver *drv);   // bit0 deviceCreated, bit1 streamCreated
void     apolloDriverGetBringupDiag(ApolloDriver *drv,
                                    uint32_t *samplePosA, uint32_t *samplePosB,
                                    uint32_t *numDsps, uint32_t *fwV2,
                                    uint32_t *bringupStage);
void     apolloDriverGetAcefaceDiag(ApolloDriver *drv,
                                    uint32_t *acefaceStatus, uint32_t *acefaceRet,
                                    uint32_t *frameCtrAfterStart,
                                    uint32_t *notifStatusFinal);
uint32_t apolloDriverBankShift(ApolloDriver *drv);
void     apolloDriverAudioCounters(ApolloDriver *drv, ApolloAudioCounters *out);
void     apolloDriverRingStats(ApolloDriver *drv, uint32_t *peakPerCh,
                               uint32_t *nonZeroFrames);
void     apolloDriverZeroRing(ApolloDriver *drv);
kern_return_t apolloDriverChangeRate(ApolloDriver *drv, double hz);
uint32_t apolloDriverCurrentRateIndex(ApolloDriver *drv);
void     apolloDriverGetRateChangeDiag(ApolloDriver *drv,
                                       uint32_t *rateChangeCount,
                                       uint32_t *lastRateRequestedHz,
                                       uint32_t *lastRateResult,
                                       uint32_t *lastRateStage,
                                       uint32_t *reportedHzAfterChange);
void     apolloDriverSetLastRateResult(ApolloDriver *drv, kern_return_t ret);
