// Shared between ApolloDriver.cpp and ApolloUserClient.cpp (not IIG).
// Swift mirrors ApolloDiag layout in Tools/apollodiag.swift — keep in sync.

#pragma once

#include <stdint.h>
#include <stdbool.h>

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
};

enum {
    kApolloDiagGet = 0
};

uint64_t apolloDriverBarBase(ApolloDriver *drv);
uint64_t apolloDriverBarLen(ApolloDriver *drv);
uint32_t apolloDriverBarRead32(ApolloDriver *drv, uint32_t off);
bool     apolloDriverReadPciIds(ApolloDriver *drv, uint16_t *vendor,
                                uint16_t *device, uint16_t *command);
