import Foundation

// audiotest — speaker/mic loopback tester for validating macOS audio drivers.
//
// Exit codes:
//   0  pass
//   1  usage error
//   2  tone/chirp not detected in the recording
//   3  tone detected but stutters/glitches/gaps found
//   4  environment error (device not found, mic permission denied, engine failure)

let preRollSeconds = 0.4

struct Options {
    var outQuery: String?
    var inQuery: String?
    var freq: Double = 997
    var duration: Double = 5
    var amplitude: Double = 0.5
    var json = false
    var setVolume: Float?
    var saveWav: String?
    var injectStutter = false
}

func parseOptions(_ args: [String]) -> Options? {
    var options = Options()
    var i = 0
    func value(for flag: String) -> String? {
        i += 1
        guard i < args.count else {
            FileHandle.standardError.write("error: \(flag) requires a value\n".data(using: .utf8)!)
            return nil
        }
        return args[i]
    }
    while i < args.count {
        let arg = args[i]
        switch arg {
        case "--out":
            guard let v = value(for: arg) else { return nil }
            options.outQuery = v
        case "--in":
            guard let v = value(for: arg) else { return nil }
            options.inQuery = v
        case "--freq":
            guard let v = value(for: arg), let f = Double(v), f >= 20, f <= 20000 else {
                FileHandle.standardError.write("error: --freq must be 20–20000 Hz\n".data(using: .utf8)!)
                return nil
            }
            options.freq = f
        case "--dur":
            guard let v = value(for: arg), let d = Double(v), d >= 0.5, d <= 120 else {
                FileHandle.standardError.write("error: --dur must be 0.5–120 seconds\n".data(using: .utf8)!)
                return nil
            }
            options.duration = d
        case "--amp":
            guard let v = value(for: arg), let a = Double(v), a > 0, a <= 1 else {
                FileHandle.standardError.write("error: --amp must be in (0, 1]\n".data(using: .utf8)!)
                return nil
            }
            options.amplitude = a
        case "--set-volume":
            guard let v = value(for: arg), let vol = Float(v), vol >= 0, vol <= 1 else {
                FileHandle.standardError.write("error: --set-volume must be 0–1\n".data(using: .utf8)!)
                return nil
            }
            options.setVolume = vol
        case "--save-wav":
            guard let v = value(for: arg) else { return nil }
            options.saveWav = v
        case "--json":
            options.json = true
        case "--inject-stutter":
            options.injectStutter = true
        default:
            FileHandle.standardError.write("error: unknown option \(arg)\n".data(using: .utf8)!)
            return nil
        }
        i += 1
    }
    return options
}

func printHelp() {
    print("""
    audiotest — play a signal on one audio device, record it on another, and verify
    that it arrived cleanly. Built for validating audio drivers by ear-of-machine:
    it detects missing audio, dropouts, buffer stutters, and timestamp gaps.

    USAGE
      audiotest list [--json]              List audio devices
      audiotest check [options]            Play a tone, record it, analyze
      audiotest latency [options]          Measure round-trip latency with a chirp
      audiotest help                       Show this help

    OPTIONS (check, latency)
      --out <query>       Output device: name substring, exact UID, or numeric ID
                          (default: built-in speaker)
      --in <query>        Input device (default: built-in microphone)
      --freq <hz>         Tone frequency, check only (default 997)
      --dur <seconds>     Tone duration, check only (default 5)
      --amp <0..1>        Signal amplitude (default 0.5)
      --set-volume <0..1> Set output device volume for the test, restore after
      --save-wav <path>   Save the recording as a 32-bit float WAV for inspection
      --json              Machine-readable output on stdout
      --inject-stutter    Self-test: deliberately corrupt the played tone with
                          periodic silences and buffer skips; check MUST fail
                          with exit 3 if the detectors are working

    WHAT check LOOKS FOR
      tone detected     the played frequency is present in the mic signal (SNR)
      dropouts          envelope collapses >5 ms (silence/starvation)
      phase glitches    discontinuities in tone phase (repeated/skipped buffers,
                        catches stutters too short to silence the envelope)
      capture gaps      input timestamp discontinuities reported by the HAL
      render gaps       output timestamp discontinuities in the render callback
      overloads         kAudioDeviceProcessorOverload notifications per device

    EXIT CODES
      0 pass   1 usage   2 signal not detected   3 stutters detected   4 setup error

    EXAMPLES
      audiotest check
      audiotest check --dur 15 --json
      audiotest check --out "Apollo" --in "MacBook Pro Microphone" --dur 10
      audiotest latency --json
    """)
}

func runList(json: Bool) -> Int32 {
    let devices = HAL.allDevices()
    let defaultOut = HAL.defaultDeviceID(input: false)
    let defaultIn = HAL.defaultDeviceID(input: true)

    if json {
        struct ListEntry: Codable {
            let id: UInt32
            let name: String
            let uid: String
            let transport: String
            let inputChannels: Int
            let outputChannels: Int
            let sampleRateHz: Double
            let isDefaultOutput: Bool
            let isDefaultInput: Bool
        }
        let entries = devices.map {
            ListEntry(id: $0.id, name: $0.name, uid: $0.uid, transport: $0.transportName,
                      inputChannels: $0.inputChannels, outputChannels: $0.outputChannels,
                      sampleRateHz: $0.nominalSampleRate,
                      isDefaultOutput: $0.id == defaultOut, isDefaultInput: $0.id == defaultIn)
        }
        emitJSON(entries)
        return 0
    }

    func pad(_ s: String, _ width: Int, right: Bool = false) -> String {
        if s.count >= width { return s }
        let fill = String(repeating: " ", count: width - s.count)
        return right ? fill + s : s + fill
    }
    print("\(pad("ID", 4, right: true))  \(pad("Name", 36)) \(pad("Transport", 12)) \(pad("In", 3, right: true)) \(pad("Out", 4, right: true))  \(pad("Rate", 8, right: true))")
    for d in devices {
        var markers: [String] = []
        if d.id == defaultOut { markers.append("default-out") }
        if d.id == defaultIn { markers.append("default-in") }
        let suffix = markers.isEmpty ? "" : "  [\(markers.joined(separator: ", "))]"
        print("\(pad(String(d.id), 4, right: true))  \(pad(d.name, 36)) \(pad(d.transportName, 12)) \(pad(String(d.inputChannels), 3, right: true)) \(pad(String(d.outputChannels), 4, right: true))  \(pad(String(Int(d.nominalSampleRate)), 8, right: true))\(suffix)")
    }
    return 0
}

func failSetup(_ message: String, json: Bool) -> Int32 {
    if json {
        struct SetupError: Codable {
            let pass: Bool
            let exitCode: Int32
            let error: String
        }
        emitJSON(SetupError(pass: false, exitCode: 4, error: message))
    } else {
        FileHandle.standardError.write("error: \(message)\n".data(using: .utf8)!)
    }
    return 4
}

func runCheck(_ options: Options) -> Int32 {
    let outDevice: AudioDeviceInfo
    let inDevice: AudioDeviceInfo
    do {
        outDevice = try HAL.resolveDevice(query: options.outQuery, input: false)
        inDevice = try HAL.resolveDevice(query: options.inQuery, input: true)
    } catch {
        return failSetup("\(error)", json: options.json)
    }

    var warnings: [String] = []

    if !options.json {
        print("Audio loopback check")
        print("  Output: \(describeDevice(outDevice))")
        print("  Input:  \(describeDevice(inDevice))")
        print("  Signal: \(Int(options.freq)) Hz tone, \(options.duration) s, amplitude \(options.amplitude)")
        print("")
    }

    guard ensureMicAccess() else {
        return failSetup("Microphone access denied. Enable it for your terminal app in System Settings → Privacy & Security → Microphone.", json: options.json)
    }

    // Optional volume override, restored on every exit path of this function.
    var savedVolume: Float?
    if let target = options.setVolume {
        savedVolume = HAL.outputVolume(outDevice.id)
        if !HAL.setOutputVolume(outDevice.id, target) {
            warnings.append("output device does not expose a settable volume; --set-volume ignored")
        }
    }
    defer {
        if let saved = savedVolume {
            HAL.setOutputVolume(outDevice.id, saved)
        }
    }

    if let muted = HAL.outputMuted(outDevice.id), muted {
        warnings.append("output device reports muted — unmute it or the tone cannot be heard")
    }
    if let volume = HAL.outputVolume(outDevice.id), volume < 0.1 {
        warnings.append(String(format: "output device volume is very low (%.2f) — consider --set-volume 0.5", volume))
    }

    let overloadIn = OverloadCounter(device: inDevice.id)
    let overloadOut = OverloadCounter(device: outDevice.id)
    defer {
        overloadIn.stop()
        overloadOut.stop()
    }

    let recorder: Recorder
    let player: SignalPlayer
    do {
        recorder = try Recorder(deviceID: inDevice.id, expectedSeconds: options.duration + 1)
        try recorder.start()
        Thread.sleep(forTimeInterval: preRollSeconds)
        player = try SignalPlayer(deviceID: outDevice.id,
                                  signal: .tone(freq: options.freq, amp: options.amplitude,
                                                injectStutter: options.injectStutter))
        try player.start()
    } catch {
        return failSetup("\(error)", json: options.json)
    }

    Thread.sleep(forTimeInterval: options.duration)
    player.stop()
    Thread.sleep(forTimeInterval: 0.25)
    recorder.stop()

    let samples = recorder.samples
    let chunks = recorder.chunks
    let fs = recorder.sampleRate

    if let wavPath = options.saveWav {
        do {
            try writeWavFloat32(samples: samples, sampleRate: fs, to: wavPath)
        } catch {
            warnings.append("could not save WAV to \(wavPath): \(error.localizedDescription)")
        }
    }

    var tone = analyzeToneCapture(samples: samples, fs: fs, freq: options.freq,
                                  prerollSeconds: preRollSeconds - 0.05)
    tone.measuredFreqHz = round2(tone.measuredFreqHz)

    let captureGaps = detectCaptureGaps(chunks: chunks, fs: fs)
    let renderGaps = player.renderGaps

    if tone.detected && tone.toneVsPrerollDB < 10 {
        warnings.append(String(format: "energy at %.0f Hz was already present before playback (+%.1f dB during) — result may be contaminated by ambient noise", options.freq, tone.toneVsPrerollDB))
    }
    if tone.dropouts.count >= 200 || tone.glitches.count >= 200 || captureGaps.count >= 200 {
        warnings.append("event lists truncated at 200 entries")
    }

    let stutters = StutterJSON(
        dropouts: tone.dropouts,
        phaseGlitches: tone.glitches,
        captureGaps: captureGaps,
        renderGaps: renderGaps,
        overloadsInput: overloadIn.count,
        overloadsOutput: overloadOut.count)

    let exitCode: Int32
    if !tone.detected {
        exitCode = 2
    } else if stutters.totalEvents > 0 {
        exitCode = 3
    } else {
        exitCode = 0
    }

    if options.json {
        emitJSON(CheckJSON(
            mode: "check",
            pass: exitCode == 0,
            exitCode: exitCode,
            outputDevice: DeviceJSON(outDevice),
            inputDevice: DeviceJSON(inDevice),
            params: CheckParamsJSON(
                freqHz: options.freq,
                durationSeconds: options.duration,
                amplitude: options.amplitude,
                outputSampleRateHz: player.sampleRate,
                captureSampleRateHz: fs,
                framesCaptured: samples.count),
            tone: ToneJSON(
                detected: tone.detected,
                reason: tone.reason,
                measuredFreqHz: tone.measuredFreqHz,
                snrDb: round2(tone.snrDB),
                levelDbfs: round2(tone.levelDBFS),
                noiseFloorDbfs: round2(tone.noiseFloorDBFS),
                toneVsPrerollDb: round2(tone.toneVsPrerollDB)),
            stutters: stutters,
            warnings: warnings))
        return exitCode
    }

    print("Results")
    if tone.detected {
        print(String(format: "  Tone detected:   YES  (measured %.2f Hz, SNR %.1f dB)", tone.measuredFreqHz, tone.snrDB))
    } else {
        print("  Tone detected:   NO   (\(tone.reason ?? "unknown"))")
    }
    print(String(format: "  Signal level:    %.1f dBFS  (noise floor %.1f dBFS)", tone.levelDBFS, tone.noiseFloorDBFS))
    printEventList("Dropouts", tone.dropouts) {
        String(format: "at %.3f s, %.1f ms, %.1f dB deep", $0.timeSeconds, $0.durationMs, $0.depthDB)
    }
    printEventList("Phase glitches", tone.glitches) {
        String(format: "at %.3f s, jump %.2f rad", $0.timeSeconds, $0.phaseJumpRadians)
    }
    printEventList("Capture gaps", captureGaps) {
        String(format: "at %.3f s, %+.0f frames", $0.timeSeconds, $0.frames)
    }
    printEventList("Render gaps", renderGaps) {
        String(format: "at %.3f s, %+.0f frames", $0.timeSeconds, $0.frames)
    }
    print("  Overloads:       \(overloadIn.count) input / \(overloadOut.count) output")
    for warning in warnings {
        print("  warning: \(warning)")
    }
    print("")
    switch exitCode {
    case 0: print("PASS")
    case 2: print("FAIL — tone not detected")
    default: print("FAIL — audio arrived but with \(stutters.totalEvents) stutter event(s)")
    }
    return exitCode
}

func runLatency(_ options: Options) -> Int32 {
    let outDevice: AudioDeviceInfo
    let inDevice: AudioDeviceInfo
    do {
        outDevice = try HAL.resolveDevice(query: options.outQuery, input: false)
        inDevice = try HAL.resolveDevice(query: options.inQuery, input: true)
    } catch {
        return failSetup("\(error)", json: options.json)
    }

    guard ensureMicAccess() else {
        return failSetup("Microphone access denied. Enable it for your terminal app in System Settings → Privacy & Security → Microphone.", json: options.json)
    }

    if !options.json {
        print("Round-trip latency (chirp)")
        print("  Output: \(describeDevice(outDevice))")
        print("  Input:  \(describeDevice(inDevice))")
        print("")
    }

    let leadIn = 0.3
    let chirpDuration = 0.15
    let chirpF0 = 1000.0
    let chirpF1 = 4000.0
    var warnings: [String] = []

    let recorder: Recorder
    let player: SignalPlayer
    do {
        recorder = try Recorder(deviceID: inDevice.id, expectedSeconds: 3)
        try recorder.start()
        Thread.sleep(forTimeInterval: 0.3)
        player = try SignalPlayer(deviceID: outDevice.id,
                                  signal: .chirp(leadInSeconds: leadIn, durationSeconds: chirpDuration,
                                                 f0: chirpF0, f1: chirpF1,
                                                 amp: min(options.amplitude * 1.2, 0.8)))
        try player.start()
    } catch {
        return failSetup("\(error)", json: options.json)
    }

    Thread.sleep(forTimeInterval: leadIn + chirpDuration + 0.5)
    player.stop()
    Thread.sleep(forTimeInterval: 0.2)
    recorder.stop()

    let samples = recorder.samples
    let fs = recorder.sampleRate

    if let wavPath = options.saveWav {
        do {
            try writeWavFloat32(samples: samples, sampleRate: fs, to: wavPath)
        } catch {
            warnings.append("could not save WAV to \(wavPath): \(error.localizedDescription)")
        }
    }

    var roundTripMs: Double?
    var confidence: Double?
    var foundAtSeconds: Double?
    var exitCode: Int32 = 2

    let marker = player.markerHostTime
    if marker == 0 {
        warnings.append("output render callback provided no host timestamp; cannot anchor playback time")
    } else if let hit = findChirp(in: samples, fs: fs, duration: chirpDuration, f0: chirpF0, f1: chirpF1) {
        confidence = round2(hit.confidence)
        foundAtSeconds = round3(Double(hit.index) / fs)
        if let arrivalHost = recorder.hostTime(ofSampleIndex: hit.index) {
            let ms = TimeConv.hostDeltaSeconds(arrivalHost, marker) * 1000
            roundTripMs = round2(ms)
            exitCode = 0
            if ms < 0 || ms > 500 {
                warnings.append(String(format: "round trip of %.1f ms is outside the plausible range — treat with suspicion", ms))
            }
        } else {
            warnings.append("capture buffers had no host timestamps; chirp found but cannot compute round trip")
        }
    }

    if options.json {
        emitJSON(LatencyJSON(
            mode: "latency",
            pass: exitCode == 0,
            exitCode: exitCode,
            outputDevice: DeviceJSON(outDevice),
            inputDevice: DeviceJSON(inDevice),
            roundTripMs: roundTripMs,
            chirpConfidence: confidence,
            chirpFoundAtSeconds: foundAtSeconds,
            warnings: warnings))
        return exitCode
    }

    if let ms = roundTripMs {
        print(String(format: "  Round trip: %.2f ms  (chirp confidence %.1f)", ms, confidence ?? 0))
        print("  Includes: render→speaker latency + acoustic path + mic→capture-callback latency.")
    } else {
        print("  Chirp not detected in the recording.")
    }
    for warning in warnings {
        print("  warning: \(warning)")
    }
    print("")
    print(exitCode == 0 ? "PASS" : "FAIL — no round-trip measurement")
    return exitCode
}

// MARK: - Entry point

let arguments = Array(CommandLine.arguments.dropFirst())
guard let command = arguments.first else {
    printHelp()
    exit(1)
}
let rest = Array(arguments.dropFirst())

switch command {
case "list":
    exit(runList(json: rest.contains("--json")))
case "check":
    guard let options = parseOptions(rest) else { exit(1) }
    exit(runCheck(options))
case "latency":
    guard let options = parseOptions(rest) else { exit(1) }
    exit(runLatency(options))
case "help", "--help", "-h":
    printHelp()
    exit(0)
default:
    FileHandle.standardError.write("error: unknown command \(command)\n".data(using: .utf8)!)
    printHelp()
    exit(1)
}
