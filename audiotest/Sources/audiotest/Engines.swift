import AudioToolbox
import AVFoundation
import CoreAudio
import Darwin
import Foundation

enum TimeConv {
    static let timebase: mach_timebase_info_data_t = {
        var info = mach_timebase_info_data_t()
        mach_timebase_info(&info)
        return info
    }()

    static func hostToSeconds(_ ticks: UInt64) -> Double {
        Double(ticks) * Double(timebase.numer) / Double(timebase.denom) / 1e9
    }

    static func secondsToHostTicks(_ seconds: Double) -> UInt64 {
        UInt64(max(0, seconds) * 1e9 * Double(timebase.denom) / Double(timebase.numer))
    }

    static func hostDeltaSeconds(_ a: UInt64, _ b: UInt64) -> Double {
        a >= b ? hostToSeconds(a - b) : -hostToSeconds(b - a)
    }
}

func setCurrentDevice(_ id: AudioDeviceID, on node: AVAudioIONode, label: String) throws {
    guard let unit = node.audioUnit else {
        throw ToolError(message: "Could not access the underlying audio unit for the \(label) node.")
    }
    var device = id
    let status = AudioUnitSetProperty(unit, kAudioOutputUnitProperty_CurrentDevice,
                                      kAudioUnitScope_Global, 0,
                                      &device, UInt32(MemoryLayout<AudioDeviceID>.size))
    guard status == noErr else {
        throw ToolError(message: "Failed to select \(label) device (AudioUnitSetProperty error \(status)).")
    }
}

/// Blocks until microphone permission is resolved. Returns false if denied.
func ensureMicAccess() -> Bool {
    switch AVCaptureDevice.authorizationStatus(for: .audio) {
    case .authorized:
        return true
    case .notDetermined:
        FileHandle.standardError.write("Waiting for microphone permission — click Allow in the system dialog…\n".data(using: .utf8)!)
        let semaphore = DispatchSemaphore(value: 0)
        var granted = false
        AVCaptureDevice.requestAccess(for: .audio) { ok in
            granted = ok
            semaphore.signal()
        }
        semaphore.wait()
        return granted
    default:
        return false
    }
}

// MARK: - Recorder

private func recorderInputProc(inRefCon: UnsafeMutableRawPointer,
                               ioActionFlags: UnsafeMutablePointer<AudioUnitRenderActionFlags>,
                               inTimeStamp: UnsafePointer<AudioTimeStamp>,
                               inBusNumber: UInt32,
                               inNumberFrames: UInt32,
                               ioData: UnsafeMutablePointer<AudioBufferList>?) -> OSStatus {
    let recorder = Unmanaged<Recorder>.fromOpaque(inRefCon).takeUnretainedValue()
    return recorder.render(flags: ioActionFlags, timestamp: inTimeStamp, frames: inNumberFrames)
}

/// Records from a specific input device via a raw input-only AUHAL unit —
/// no AVAudioEngine graph, so the input device is fully independent of any
/// output device. Keeps per-IO-cycle HAL timestamps so capture-side
/// discontinuities (dropped/overlapped buffers) can be detected.
final class Recorder {
    struct ChunkMeta {
        let sampleTime: Int64   // device clock sample time of first frame, -1 if invalid
        let hostTime: UInt64    // host time of first frame, 0 if invalid
        let startIndex: Int     // index of first frame in `samples`
        let frames: Int
    }

    private var unit: AudioUnit?
    private let lock = NSLock()
    private var _samples: [Float] = []
    private var _chunks: [ChunkMeta] = []
    private(set) var sampleRate: Double = 0
    private var channels: UInt32 = 1
    private var maxFrames: UInt32 = 4096
    private var bufferList: UnsafeMutableAudioBufferListPointer?
    private var started = false

    init(deviceID: AudioDeviceID, expectedSeconds: Double) throws {
        func check(_ status: OSStatus, _ what: String) throws {
            guard status == noErr else {
                throw ToolError(message: "Capture setup failed: \(what) (error \(status)).")
            }
        }

        var description = AudioComponentDescription(
            componentType: kAudioUnitType_Output,
            componentSubType: kAudioUnitSubType_HALOutput,
            componentManufacturer: kAudioUnitManufacturer_Apple,
            componentFlags: 0, componentFlagsMask: 0)
        guard let component = AudioComponentFindNext(nil, &description) else {
            throw ToolError(message: "AUHAL component not found.")
        }
        var newUnit: AudioUnit?
        try check(AudioComponentInstanceNew(component, &newUnit), "create AUHAL instance")
        guard let unit = newUnit else { throw ToolError(message: "AUHAL instance was nil.") }
        self.unit = unit

        var one: UInt32 = 1
        var zero: UInt32 = 0
        try check(AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO,
                                       kAudioUnitScope_Input, 1, &one, 4), "enable input")
        try check(AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO,
                                       kAudioUnitScope_Output, 0, &zero, 4), "disable output")

        var device = deviceID
        try check(AudioUnitSetProperty(unit, kAudioOutputUnitProperty_CurrentDevice,
                                       kAudioUnitScope_Global, 0,
                                       &device, UInt32(MemoryLayout<AudioDeviceID>.size)), "select input device")

        var hwFormat = AudioStreamBasicDescription()
        var size = UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
        try check(AudioUnitGetProperty(unit, kAudioUnitProperty_StreamFormat,
                                       kAudioUnitScope_Input, 1, &hwFormat, &size), "read hardware format")
        guard hwFormat.mSampleRate > 0, hwFormat.mChannelsPerFrame > 0 else {
            throw ToolError(message: "Input device reports no usable format.")
        }
        sampleRate = hwFormat.mSampleRate
        channels = hwFormat.mChannelsPerFrame

        var clientFormat = AudioStreamBasicDescription(
            mSampleRate: hwFormat.mSampleRate,
            mFormatID: kAudioFormatLinearPCM,
            mFormatFlags: kAudioFormatFlagsNativeFloatPacked | kAudioFormatFlagIsNonInterleaved,
            mBytesPerPacket: 4, mFramesPerPacket: 1, mBytesPerFrame: 4,
            mChannelsPerFrame: channels, mBitsPerChannel: 32, mReserved: 0)
        try check(AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat,
                                       kAudioUnitScope_Output, 1,
                                       &clientFormat, UInt32(MemoryLayout<AudioStreamBasicDescription>.size)),
                  "set client format")

        size = 4
        var frames: UInt32 = 4096
        if AudioUnitGetProperty(unit, kAudioUnitProperty_MaximumFramesPerSlice,
                                kAudioUnitScope_Global, 0, &frames, &size) == noErr, frames > 0 {
            maxFrames = frames
        }

        var callback = AURenderCallbackStruct(
            inputProc: recorderInputProc,
            inputProcRefCon: Unmanaged.passUnretained(self).toOpaque())
        try check(AudioUnitSetProperty(unit, kAudioOutputUnitProperty_SetInputCallback,
                                       kAudioUnitScope_Global, 0,
                                       &callback, UInt32(MemoryLayout<AURenderCallbackStruct>.size)),
                  "install input callback")

        try check(AudioUnitInitialize(unit), "initialize AUHAL")

        let list = AudioBufferList.allocate(maximumBuffers: Int(channels))
        for i in 0..<Int(channels) {
            list[i] = AudioBuffer(
                mNumberChannels: 1,
                mDataByteSize: maxFrames * 4,
                mData: UnsafeMutableRawPointer.allocate(byteCount: Int(maxFrames) * 4, alignment: 16))
        }
        bufferList = list

        _samples.reserveCapacity(Int((expectedSeconds + 2) * sampleRate))
        _chunks.reserveCapacity(8192)
    }

    deinit {
        stop()
        if let unit {
            AudioUnitUninitialize(unit)
            AudioComponentInstanceDispose(unit)
        }
        if let list = bufferList {
            for buffer in list where buffer.mData != nil {
                buffer.mData!.deallocate()
            }
            free(list.unsafeMutablePointer)
        }
    }

    fileprivate func render(flags: UnsafeMutablePointer<AudioUnitRenderActionFlags>,
                            timestamp: UnsafePointer<AudioTimeStamp>,
                            frames: UInt32) -> OSStatus {
        guard let unit, let list = bufferList, frames <= maxFrames else { return noErr }
        for i in 0..<Int(channels) {
            list[i].mDataByteSize = maxFrames * 4
        }
        let status = AudioUnitRender(unit, flags, timestamp, 1, frames, list.unsafeMutablePointer)
        guard status == noErr, let data = list[0].mData else { return status }

        let ts = timestamp.pointee
        let pointer = data.assumingMemoryBound(to: Float.self)
        lock.lock()
        let start = _samples.count
        _samples.append(contentsOf: UnsafeBufferPointer(start: pointer, count: Int(frames)))
        _chunks.append(ChunkMeta(
            sampleTime: ts.mFlags.contains(.sampleTimeValid) ? Int64(ts.mSampleTime.rounded()) : -1,
            hostTime: ts.mFlags.contains(.hostTimeValid) ? ts.mHostTime : 0,
            startIndex: start,
            frames: Int(frames)))
        lock.unlock()
        return noErr
    }

    func start() throws {
        guard let unit else { throw ToolError(message: "Capture unit not initialized.") }
        let status = AudioOutputUnitStart(unit)
        guard status == noErr else {
            throw ToolError(message: "Could not start capture (AudioOutputUnitStart error \(status)).")
        }
        started = true
        // Confirm audio is actually flowing.
        let deadline = Date().addingTimeInterval(2.0)
        while Date() < deadline {
            Thread.sleep(forTimeInterval: 0.05)
            lock.lock(); let chunkCount = _chunks.count; lock.unlock()
            if chunkCount > 0 { return }
        }
        throw ToolError(message: "Capture started but no audio buffers arrived within 2 s. Check microphone permission for your terminal app (System Settings → Privacy & Security → Microphone).")
    }

    func stop() {
        if started, let unit {
            AudioOutputUnitStop(unit)
            started = false
        }
    }

    var samples: [Float] {
        lock.lock(); defer { lock.unlock() }
        return _samples
    }

    var chunks: [ChunkMeta] {
        lock.lock(); defer { lock.unlock() }
        return _chunks
    }

    /// Host time of an absolute sample index in the recording, using the chunk
    /// whose range contains it. Returns nil if that chunk had no valid host time.
    func hostTime(ofSampleIndex index: Int) -> UInt64? {
        let chunks = self.chunks
        guard let chunk = chunks.first(where: { index >= $0.startIndex && index < $0.startIndex + $0.frames }),
              chunk.hostTime != 0 else { return nil }
        let offsetSeconds = Double(index - chunk.startIndex) / sampleRate
        return chunk.hostTime + TimeConv.secondsToHostTicks(offsetSeconds)
    }
}

// MARK: - Signal player

struct RenderGapEvent: Codable {
    let timeSeconds: Double
    let frames: Double
}

/// Plays a generated signal (tone or chirp) on a specific output device,
/// watching the render timestamps for output-side discontinuities.
final class SignalPlayer {
    enum Signal {
        case tone(freq: Double, amp: Double, injectStutter: Bool)
        case chirp(leadInSeconds: Double, durationSeconds: Double, f0: Double, f1: Double, amp: Double)
    }

    private struct Generator {
        let fs: Double
        let isChirp: Bool
        let freq: Double
        let amp: Double
        let leadFrames: Int64
        let chirpFrames: Int64
        let fadeFrames: Int64
        let f0: Double
        let f1: Double
        let chirpDuration: Double
        let injectStutter: Bool

        func sample(at n: Int64) -> Float {
            if !isChirp {
                var index = n
                if injectStutter {
                    // Self-test corruption: every 1.2 s a 150 ms silence (dropout
                    // detector — long enough to outlast room reverb), every 0.6 s
                    // a 24-sample skip (~π phase jump at 997 Hz — phase-glitch
                    // detector, invisible to the envelope).
                    let dropPeriod = Int64(fs * 1.2)
                    if n % dropPeriod < Int64(fs * 0.15) { return 0 }
                    let skipPeriod = Int64(fs * 0.6)
                    index = n + 24 * (n / skipPeriod)
                }
                return Float(amp * sin(2.0 * Double.pi * freq * Double(index) / fs))
            }
            let k = n - leadFrames
            guard k >= 0, k < chirpFrames else { return 0 }
            let t = Double(k) / fs
            let phase = 2.0 * Double.pi * (f0 * t + (f1 - f0) * t * t / (2.0 * chirpDuration))
            var envelope = 1.0
            if k < fadeFrames {
                envelope = 0.5 - 0.5 * cos(Double.pi * Double(k) / Double(fadeFrames))
            } else if k >= chirpFrames - fadeFrames {
                envelope = 0.5 - 0.5 * cos(Double.pi * Double(chirpFrames - k) / Double(fadeFrames))
            }
            return Float(amp * envelope * sin(phase))
        }
    }

    private final class RenderState {
        var frameIndex: Int64 = 0
        var expectedSampleTime: Double = .nan
        var gaps: [RenderGapEvent] = []
        var markerHostTime: UInt64 = 0
        let lock = NSLock()

        init() { gaps.reserveCapacity(512) }
    }

    private let engine = AVAudioEngine()
    private let source: AVAudioSourceNode
    private let state: RenderState
    let sampleRate: Double

    init(deviceID: AudioDeviceID, signal: Signal) throws {
        try setCurrentDevice(deviceID, on: engine.outputNode, label: "output")
        let fs = engine.outputNode.outputFormat(forBus: 0).sampleRate
        guard fs > 0 else {
            throw ToolError(message: "Output device reports no usable sample rate.")
        }
        sampleRate = fs

        let generator: Generator
        switch signal {
        case .tone(let freq, let amp, let injectStutter):
            generator = Generator(fs: fs, isChirp: false, freq: freq, amp: amp,
                                  leadFrames: 0, chirpFrames: 0, fadeFrames: 0,
                                  f0: 0, f1: 0, chirpDuration: 0,
                                  injectStutter: injectStutter)
        case .chirp(let lead, let duration, let f0, let f1, let amp):
            generator = Generator(fs: fs, isChirp: true, freq: 0, amp: amp,
                                  leadFrames: Int64(lead * fs),
                                  chirpFrames: Int64(duration * fs),
                                  fadeFrames: max(1, Int64(0.005 * fs)),
                                  f0: f0, f1: f1, chirpDuration: duration,
                                  injectStutter: false)
        }

        let state = RenderState()
        self.state = state

        guard let format = AVAudioFormat(standardFormatWithSampleRate: fs, channels: 1) else {
            throw ToolError(message: "Could not create a mono render format at \(fs) Hz.")
        }

        source = AVAudioSourceNode(format: format) { isSilence, timestamp, frameCount, audioBufferList in
            let buffers = UnsafeMutableAudioBufferListPointer(audioBufferList)
            guard let data = buffers[0].mData else { return noErr }
            let out = data.assumingMemoryBound(to: Float.self)
            let ts = timestamp.pointee

            if ts.mFlags.contains(.sampleTimeValid) {
                if !state.expectedSampleTime.isNaN,
                   abs(ts.mSampleTime - state.expectedSampleTime) > 0.5 {
                    state.lock.lock()
                    if state.gaps.count < 512 {
                        state.gaps.append(RenderGapEvent(
                            timeSeconds: Double(state.frameIndex) / fs,
                            frames: ts.mSampleTime - state.expectedSampleTime))
                    }
                    state.lock.unlock()
                }
                state.expectedSampleTime = ts.mSampleTime + Double(frameCount)
            }

            let base = state.frameIndex
            for i in 0..<Int(frameCount) {
                out[i] = generator.sample(at: base + Int64(i))
            }

            // Record host time of the chirp's first frame (for latency measurement).
            if generator.isChirp, state.markerHostTime == 0, ts.mFlags.contains(.hostTimeValid) {
                let delta = generator.leadFrames - base
                if delta >= 0 && delta < Int64(frameCount) {
                    let marker = ts.mHostTime + TimeConv.secondsToHostTicks(Double(delta) / fs)
                    state.lock.lock()
                    state.markerHostTime = marker
                    state.lock.unlock()
                }
            }

            state.frameIndex = base + Int64(frameCount)
            isSilence.pointee = false
            return noErr
        }

        engine.attach(source)
        engine.connect(source, to: engine.mainMixerNode, format: format)
        engine.mainMixerNode.outputVolume = 1.0
    }

    func start() throws {
        engine.prepare()
        do {
            try engine.start()
        } catch {
            throw ToolError(message: "Could not start playback engine: \(error.localizedDescription)")
        }
    }

    func stop() {
        engine.stop()
    }

    var renderGaps: [RenderGapEvent] {
        state.lock.lock(); defer { state.lock.unlock() }
        return state.gaps
    }

    var markerHostTime: UInt64 {
        state.lock.lock(); defer { state.lock.unlock() }
        return state.markerHostTime
    }
}
