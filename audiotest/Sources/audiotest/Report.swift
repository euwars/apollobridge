import Foundation

func round2(_ x: Double) -> Double { (x * 100).rounded() / 100 }
func round3(_ x: Double) -> Double { (x * 1000).rounded() / 1000 }

struct DeviceJSON: Codable {
    let id: UInt32
    let name: String
    let uid: String
    let transport: String
    let sampleRateHz: Double

    init(_ d: AudioDeviceInfo) {
        id = d.id
        name = d.name
        uid = d.uid
        transport = d.transportName
        sampleRateHz = d.nominalSampleRate
    }
}

struct ToneJSON: Codable {
    let detected: Bool
    let reason: String?
    let measuredFreqHz: Double
    let snrDb: Double
    let levelDbfs: Double
    let noiseFloorDbfs: Double
    let toneVsPrerollDb: Double
}

struct StutterJSON: Codable {
    let dropouts: [DropoutEvent]
    let phaseGlitches: [GlitchEvent]
    let captureGaps: [CaptureGapEvent]
    let renderGaps: [RenderGapEvent]
    let overloadsInput: Int
    let overloadsOutput: Int

    var totalEvents: Int {
        dropouts.count + phaseGlitches.count + captureGaps.count + renderGaps.count
            + overloadsInput + overloadsOutput
    }
}

struct CheckParamsJSON: Codable {
    let freqHz: Double
    let durationSeconds: Double
    let amplitude: Double
    let outputSampleRateHz: Double
    let captureSampleRateHz: Double
    let framesCaptured: Int
}

struct CheckJSON: Codable {
    let mode: String
    let pass: Bool
    let exitCode: Int32
    let outputDevice: DeviceJSON
    let inputDevice: DeviceJSON
    let params: CheckParamsJSON
    let tone: ToneJSON
    let stutters: StutterJSON
    let warnings: [String]
}

struct LatencyJSON: Codable {
    let mode: String
    let pass: Bool
    let exitCode: Int32
    let outputDevice: DeviceJSON
    let inputDevice: DeviceJSON
    let roundTripMs: Double?
    let chirpConfidence: Double?
    let chirpFoundAtSeconds: Double?
    let warnings: [String]
}

func emitJSON<T: Encodable>(_ value: T) {
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
    encoder.keyEncodingStrategy = .convertToSnakeCase
    if let data = try? encoder.encode(value), let text = String(data: data, encoding: .utf8) {
        print(text)
    }
}

func describeDevice(_ d: AudioDeviceInfo) -> String {
    "\(d.name) [\(d.transportName), id \(d.id), \(Int(d.nominalSampleRate)) Hz]"
}

func printEventList<T>(_ label: String, _ events: [T], format: (T) -> String) {
    print("  \(label): \(events.count)")
    for event in events.prefix(10) {
        print("      \(format(event))")
    }
    if events.count > 10 {
        print("      … and \(events.count - 10) more")
    }
}

// MARK: - WAV output (32-bit float, mono)

func writeWavFloat32(samples: [Float], sampleRate: Double, to path: String) throws {
    var data = Data()
    func appendUInt32(_ v: UInt32) { withUnsafeBytes(of: v.littleEndian) { data.append(contentsOf: $0) } }
    func appendUInt16(_ v: UInt16) { withUnsafeBytes(of: v.littleEndian) { data.append(contentsOf: $0) } }

    let byteCount = samples.count * 4
    let sr = UInt32(sampleRate)

    data.append(contentsOf: Array("RIFF".utf8))
    appendUInt32(UInt32(4 + 26 + 12 + 8 + byteCount))
    data.append(contentsOf: Array("WAVE".utf8))

    data.append(contentsOf: Array("fmt ".utf8))
    appendUInt32(18)
    appendUInt16(3)          // IEEE float
    appendUInt16(1)          // mono
    appendUInt32(sr)
    appendUInt32(sr * 4)     // byte rate
    appendUInt16(4)          // block align
    appendUInt16(32)         // bits per sample
    appendUInt16(0)          // extension size

    data.append(contentsOf: Array("fact".utf8))
    appendUInt32(4)
    appendUInt32(UInt32(samples.count))

    data.append(contentsOf: Array("data".utf8))
    appendUInt32(UInt32(byteCount))
    samples.withUnsafeBufferPointer { buf in
        data.append(UnsafeRawBufferPointer(buf).bindMemory(to: UInt8.self))
    }

    let url = URL(fileURLWithPath: (path as NSString).expandingTildeInPath)
    try data.write(to: url)
}
