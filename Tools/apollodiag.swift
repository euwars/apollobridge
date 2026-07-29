import Foundation
import IOKit

// Mirrors Driver/ApolloShared.h ApolloDiag — keep layouts in sync.
struct ApolloDiag {
    var barBase: UInt64 = 0
    var barLen: UInt64 = 0
    var vendorID: UInt32 = 0
    var deviceID: UInt32 = 0
    var commandReg: UInt32 = 0
    var fpgaRev: UInt32 = 0
    var extCaps: UInt32 = 0
    var seqWr: UInt32 = 0
    var seqRd: UInt32 = 0
    var transport: UInt32 = 0
    var dmaCtrl: UInt32 = 0
    var samplePos: UInt32 = 0
    var frameCtr: UInt32 = 0
    var axControl: UInt32 = 0
    var bankProbeStatus: (
        UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32
    ) = (0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
    var bankProbeClock: (
        UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32
    ) = (0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
    var serial: (
        CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar
    ) = (0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
    // 128 CChar — mirrors ApolloDiag.audioFailReason[128]
    var audioFailReason: (
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar,
        CChar, CChar, CChar, CChar, CChar, CChar, CChar, CChar
    ) = (
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
    )
    var audioDeviceCreated: UInt32 = 0
    var audioStreamCreated: UInt32 = 0
    // Bring-up diag (after existing fields) — keep in sync with ApolloShared.h
    var samplePosA: UInt32 = 0
    var samplePosB: UInt32 = 0
    var numDsps: UInt32 = 0
    var fwV2: UInt32 = 0
    var bringupStage: UInt32 = 0
    // 128 UInt32 — BAR0 0xC000 .. 0xC1FC
    var notifDump: (
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32
    ) = (
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
    )
    var dspRingPos: (
        UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32
    ) = (0, 0, 0, 0, 0, 0, 0, 0)
    var bankShiftUsed: UInt32 = 0
    // ACEFACE / post-start diag (append at END — keep in sync with ApolloShared.h)
    var acefaceStatus: UInt32 = 0
    var acefaceRet: UInt32 = 0
    var frameCtrAfterStart: UInt32 = 0
    var notifStatusFinal: UInt32 = 0
    // Audio timing path diag (append at END — keep in sync with ApolloShared.h)
    var startIOCount: UInt32 = 0
    var stopIOCount: UInt32 = 0
    var timerFireCount: UInt32 = 0
    var ztsUpdateCount: UInt32 = 0
    var startIOResult: UInt32 = 0
    var timerStartResult: UInt32 = 0
    var lastZtsSampleTime: UInt64 = 0
    var lastZtsHostTime: UInt64 = 0
    // Playback DMA ring sample stats (append at END — keep in sync with ApolloShared.h)
    var ringPeak: (
        UInt32, UInt32, UInt32, UInt32,
        UInt32, UInt32, UInt32, UInt32
    ) = (0, 0, 0, 0, 0, 0, 0, 0)
    var ringNonZeroFrames: UInt32 = 0
    // Multi-rate diag (append at END — keep in sync with ApolloShared.h)
    var reportedClockHz: UInt32 = 0
    var currentRateIndex: UInt32 = 0
    // Rate-change instrumentation (append at END — keep in sync with ApolloShared.h)
    var rateChangeCount: UInt32 = 0
    var lastRateRequestedHz: UInt32 = 0
    var lastRateResult: UInt32 = 0
    var lastRateStage: UInt32 = 0
    var reportedHzAfterChange: UInt32 = 0
}

private let kApolloDiagGet: UInt32 = 0

private func fail(_ msg: String) -> Never {
    fputs("ERROR: \(msg)\n", stderr)
    exit(1)
}

private func words16<T>(_ value: T) -> [UInt32] {
    withUnsafeBytes(of: value) { raw in
        Array(raw.bindMemory(to: UInt32.self))
    }
}

private func cString20(_ tuple: (
    CChar, CChar, CChar, CChar, CChar,
    CChar, CChar, CChar, CChar, CChar,
    CChar, CChar, CChar, CChar, CChar,
    CChar, CChar, CChar, CChar, CChar
)) -> String {
    withUnsafeBytes(of: tuple) { raw in
        let bytes = raw.bindMemory(to: CChar.self)
        var end = 0
        while end < 20 && bytes[end] != 0 {
            end += 1
        }
        return String(bytes: bytes.prefix(end).map { UInt8(bitPattern: $0) }, encoding: .ascii) ?? ""
    }
}

private func cString128<T>(_ tuple: T) -> String {
    withUnsafeBytes(of: tuple) { raw in
        let bytes = raw.bindMemory(to: CChar.self)
        let limit = min(128, raw.count)
        var end = 0
        while end < limit && bytes[end] != 0 {
            end += 1
        }
        return String(bytes: bytes.prefix(end).map { UInt8(bitPattern: $0) }, encoding: .ascii) ?? ""
    }
}

func main() {
    let matching = IOServiceNameMatching("ApolloDriver")
    var iterator: io_iterator_t = 0
    let krMatch = IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iterator)
    guard krMatch == KERN_SUCCESS else {
        fail("IOServiceGetMatchingServices failed: 0x\(String(krMatch, radix: 16))")
    }
    defer { IOObjectRelease(iterator) }

    let service = IOIteratorNext(iterator)
    guard service != 0 else {
        fail("no ApolloDriver service found")
    }
    defer { IOObjectRelease(service) }

    var conn: io_connect_t = 0
    let krOpen = IOServiceOpen(service, mach_task_self_, 0, &conn)
    guard krOpen == KERN_SUCCESS else {
        fail("IOServiceOpen failed: 0x\(String(krOpen, radix: 16))")
    }
    defer { IOServiceClose(conn) }

    var diag = ApolloDiag()
    var outSize = MemoryLayout<ApolloDiag>.stride
    let krCall = IOConnectCallStructMethod(conn, kApolloDiagGet, nil, 0, &diag, &outSize)
    guard krCall == KERN_SUCCESS else {
        fail("IOConnectCallStructMethod(kApolloDiagGet) failed: 0x\(String(krCall, radix: 16))")
    }

    print("structSize=\(outSize) expected=\(MemoryLayout<ApolloDiag>.stride)")
    withUnsafeBytes(of: &diag) { raw in
        var run = ""
        var runs: [String] = []
        for b in raw {
            let c = Character(UnicodeScalar(b))
            if b >= 32 && b < 127 { run.append(c) }
            else { if run.count >= 4 { runs.append(run) }; run = "" }
        }
        if run.count >= 4 { runs.append(run) }
        print("asciiRuns=\(runs)")
    }
    print("barBase=0x\(String(diag.barBase, radix: 16))")
    print("barLen=0x\(String(diag.barLen, radix: 16))")
    print("vendorID=0x\(String(diag.vendorID, radix: 16))")
    print("deviceID=0x\(String(diag.deviceID, radix: 16))")
    print("commandReg=0x\(String(diag.commandReg, radix: 16))")
    print("fpgaRev=0x\(String(diag.fpgaRev, radix: 16))")
    print("extCaps=0x\(String(diag.extCaps, radix: 16))")
    print("seqWr=0x\(String(diag.seqWr, radix: 16))")
    print("seqRd=0x\(String(diag.seqRd, radix: 16))")
    print("transport=0x\(String(diag.transport, radix: 16))")
    print("dmaCtrl=0x\(String(diag.dmaCtrl, radix: 16))")
    print("samplePos=0x\(String(diag.samplePos, radix: 16))")
    print("frameCtr=0x\(String(diag.frameCtr, radix: 16))")
    print("axControl=0x\(String(diag.axControl, radix: 16))")
    print("serial=\(cString20(diag.serial))")

    let status = words16(diag.bankProbeStatus)
    let clocks = words16(diag.bankProbeClock)
    for i in 0..<16 {
        let s = i < status.count ? status[i] : 0
        print(String(format: "bankprobe[%02d]=0x%08x", i, s))
    }
    for i in 0..<16 {
        let c = i < clocks.count ? clocks[i] : 0
        print(String(format: "bankprobeClock[%02d]=0x%08x", i, c))
    }

    print("audioFailReason=\(cString128(diag.audioFailReason))")
    print("audioDeviceCreated=\(diag.audioDeviceCreated)")
    print("audioStreamCreated=\(diag.audioStreamCreated)")
    print("samplePosA=0x\(String(diag.samplePosA, radix: 16))")
    print("samplePosB=0x\(String(diag.samplePosB, radix: 16))")
    print("numDsps=\(diag.numDsps)")
    print("fwV2=\(diag.fwV2)")
    print("bringupStage=\(diag.bringupStage)")
    print("bankShiftUsed=\(diag.bankShiftUsed)")
    let ringPos = words16(diag.dspRingPos)
    for i in 0..<8 {
        let p = i < ringPos.count ? ringPos[i] : 0
        print(String(format: "dspRingPos[%d]=0x%x", i, p))
    }
    let notifs = words16(diag.notifDump)
    for i in 0..<min(128, notifs.count) {
        let v = notifs[i]
        if v != 0 {
            let addr = 0xC000 + i * 4
            print(String(format: "notif[0x%04X]=0x%08x", addr, v))
        }
    }
    print("acefaceStatus=0x\(String(diag.acefaceStatus, radix: 16))")
    print("acefaceRet=0x\(String(diag.acefaceRet, radix: 16))")
    print("frameCtrAfterStart=0x\(String(diag.frameCtrAfterStart, radix: 16))")
    print("notifStatusFinal=0x\(String(diag.notifStatusFinal, radix: 16))")
    print("startIOCount=\(diag.startIOCount)")
    print("stopIOCount=\(diag.stopIOCount)")
    print("timerFireCount=\(diag.timerFireCount)")
    print("ztsUpdateCount=\(diag.ztsUpdateCount)")
    print("startIOResult=0x\(String(diag.startIOResult, radix: 16))")
    print("timerStartResult=0x\(String(diag.timerStartResult, radix: 16))")
    print("lastZtsSampleTime=\(diag.lastZtsSampleTime)")
    print("lastZtsHostTime=\(diag.lastZtsHostTime)")
    let peaks = words16(diag.ringPeak)
    for i in 0..<8 {
        let p = i < peaks.count ? peaks[i] : 0
        print("ringPeak[\(i)]=\(p)")
    }
    print("ringNonZeroFrames=\(diag.ringNonZeroFrames)")
    print("reportedClockHz=\(diag.reportedClockHz)")
    print("currentRateIndex=\(diag.currentRateIndex)")
    print("rateChangeCount=\(diag.rateChangeCount)")
    print("lastRateRequestedHz=\(diag.lastRateRequestedHz)")
    print("lastRateResult=0x\(String(diag.lastRateResult, radix: 16))")
    print("lastRateStage=\(diag.lastRateStage)")
    print("reportedHzAfterChange=\(diag.reportedHzAfterChange)")
}

main()
