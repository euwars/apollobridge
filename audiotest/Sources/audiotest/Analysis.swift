import Accelerate
import Foundation

struct DropoutEvent: Codable {
    let timeSeconds: Double
    let durationMs: Double
    let depthDB: Double
}

struct GlitchEvent: Codable {
    let timeSeconds: Double
    let phaseJumpRadians: Double
}

struct CaptureGapEvent: Codable {
    let timeSeconds: Double
    let frames: Double
}

struct ToneAnalysis {
    var detected = false
    var reason: String?
    var measuredFreqHz = 0.0
    var snrDB = 0.0
    var levelDBFS = -120.0
    var noiseFloorDBFS = -120.0
    var toneVsPrerollDB = 0.0
    var dropouts: [DropoutEvent] = []
    var glitches: [GlitchEvent] = []
    var steadyStartSeconds = 0.0
    var steadyEndSeconds = 0.0
}

private func dB(_ x: Double) -> Double {
    20.0 * log10(max(x, 1e-9))
}

private func powerDB(_ x: Double) -> Double {
    10.0 * log10(max(x, 1e-18))
}

func median(_ values: [Float]) -> Float {
    guard !values.isEmpty else { return 0 }
    let sorted = values.sorted()
    let mid = sorted.count / 2
    return sorted.count % 2 == 1 ? sorted[mid] : (sorted[mid - 1] + sorted[mid]) / 2
}

func median(_ values: [Double]) -> Double {
    guard !values.isEmpty else { return 0 }
    let sorted = values.sorted()
    let mid = sorted.count / 2
    return sorted.count % 2 == 1 ? sorted[mid] : (sorted[mid - 1] + sorted[mid]) / 2
}

private func wrapPi(_ x: Double) -> Double {
    atan2(sin(x), cos(x))
}

private func rmsWindows(_ samples: [Float], windowLength: Int) -> [Float] {
    let count = samples.count / windowLength
    var result = [Float](repeating: 0, count: count)
    samples.withUnsafeBufferPointer { buf in
        for w in 0..<count {
            var meanSquare: Float = 0
            vDSP_measqv(buf.baseAddress! + w * windowLength, 1, &meanSquare, vDSP_Length(windowLength))
            result[w] = sqrt(meanSquare)
        }
    }
    return result
}

/// Mean-square power of the frequency component `freq` over `samples` (Goertzel).
private func goertzelPower(_ samples: ArraySlice<Float>, fs: Double, freq: Double) -> Double {
    let n = samples.count
    guard n > 8 else { return 0 }
    let omega = 2.0 * Double.pi * freq / fs
    let coeff = 2.0 * cos(omega)
    var s1 = 0.0, s2 = 0.0
    for v in samples {
        let s0 = Double(v) + coeff * s1 - s2
        s2 = s1
        s1 = s0
    }
    let magnitudeSquared = s1 * s1 + s2 * s2 - coeff * s1 * s2
    // |X|^2 ≈ (N·A/2)^2 for a full-scale bin; mean-square power of the tone = A^2/2.
    return 2.0 * magnitudeSquared / (Double(n) * Double(n))
}

/// Analyze a recording that should contain a steady tone at `freq`.
/// The first `prerollSeconds` of the recording are assumed to be pre-tone
/// ambience and are used for the noise floor.
func analyzeToneCapture(samples: [Float], fs: Double, freq: Double, prerollSeconds: Double) -> ToneAnalysis {
    var result = ToneAnalysis()

    guard samples.count > Int(fs * 1.0) else {
        result.reason = "recording too short (\(samples.count) samples)"
        return result
    }

    // 5 ms RMS envelope.
    let win = max(16, Int(fs * 0.005))
    let winSeconds = Double(win) / fs
    let rms = rmsWindows(samples, windowLength: win)
    guard rms.count > 20 else {
        result.reason = "recording too short for envelope analysis"
        return result
    }

    let prerollWindows = max(1, min(rms.count / 3, Int(prerollSeconds / winSeconds)))
    let noiseRMS = median(Array(rms[0..<prerollWindows]))
    result.noiseFloorDBFS = dB(Double(noiseRMS))

    // Tone onset/offset.
    let onsetThreshold = max(noiseRMS * 4, 3e-4)
    guard let firstActive = rms.firstIndex(where: { $0 > onsetThreshold }),
          let lastActive = rms.lastIndex(where: { $0 > onsetThreshold }) else {
        result.reason = "no signal above noise floor (is the output muted or volume near zero?)"
        return result
    }

    let pad = Int(0.15 / winSeconds)
    let steadyFirst = firstActive + pad
    let steadyLast = lastActive - pad
    guard steadyLast - steadyFirst >= Int(0.5 / winSeconds) else {
        result.reason = "signal too brief or unstable to analyze (heard \(String(format: "%.2f", Double(lastActive - firstActive) * winSeconds)) s above noise floor)"
        return result
    }

    result.steadyStartSeconds = Double(steadyFirst) * winSeconds
    result.steadyEndSeconds = Double(steadyLast + 1) * winSeconds

    let segStart = steadyFirst * win
    let segEnd = (steadyLast + 1) * win
    let segment = Array(samples[segStart..<segEnd])

    // Overall level.
    var meanSquare: Float = 0
    segment.withUnsafeBufferPointer { vDSP_measqv($0.baseAddress!, 1, &meanSquare, vDSP_Length(segment.count)) }
    result.levelDBFS = dB(Double(sqrt(meanSquare)))

    // SNR: Goertzel tone power vs residual, median across 50 ms blocks.
    let block = Int(fs * 0.05)
    var snrs: [Double] = []
    var tonePowers: [Double] = []
    var blockStart = 0
    while blockStart + block <= segment.count {
        let slice = segment[blockStart..<(blockStart + block)]
        let tonePower = goertzelPower(slice, fs: fs, freq: freq)
        var blockMS: Float = 0
        slice.withUnsafeBufferPointer { vDSP_measqv($0.baseAddress!, 1, &blockMS, vDSP_Length(slice.count)) }
        let residual = max(Double(blockMS) - tonePower, 1e-18)
        snrs.append(powerDB(tonePower) - powerDB(residual))
        tonePowers.append(tonePower)
        blockStart += block
    }
    result.snrDB = min(median(snrs), 80)

    // Tone energy at `freq` during playback vs during preroll (contamination check).
    let prerollSlice = samples[0..<(prerollWindows * win)]
    let prerollTonePower = goertzelPower(prerollSlice, fs: fs, freq: freq)
    result.toneVsPrerollDB = powerDB(median(tonePowers)) - powerDB(max(prerollTonePower, 1e-18))

    result.detected = result.snrDB >= 6
    if !result.detected {
        result.reason = "tone SNR too low (\(String(format: "%.1f", result.snrDB)) dB at \(Int(freq)) Hz)"
    }

    // Phase continuity: quadrature demodulation at `freq` over 2 ms windows.
    // A dropped or repeated buffer shows up as a step in the demodulated phase
    // even when it is too short to dent the RMS envelope.
    let pw = max(8, Int(fs * 0.002))
    let pwSeconds = Double(pw) / fs
    let windowCount = segment.count / pw
    guard windowCount > 10 else { return result }

    var amps = [Double](repeating: 0, count: windowCount)
    var phases = [Double](repeating: 0, count: windowCount)
    let omega = 2.0 * Double.pi * freq / fs
    for k in 0..<windowCount {
        var i = 0.0, q = 0.0
        let base = k * pw
        for j in 0..<pw {
            let globalIndex = Double(segStart + base + j)
            let x = Double(segment[base + j])
            i += x * cos(omega * globalIndex)
            q += x * sin(omega * globalIndex)
        }
        amps[k] = 2.0 * sqrt(i * i + q * q) / Double(pw)
        phases[k] = atan2(q, i)
    }

    var increments = [Double](repeating: 0, count: windowCount - 1)
    for k in 1..<windowCount {
        increments[k - 1] = wrapPi(phases[k] - phases[k - 1])
    }
    let medianIncrement = median(increments)
    // Clock drift between output and input shows up as a constant phase slope;
    // subtracting the median increment removes it and yields the true frequency.
    result.measuredFreqHz = freq - medianIncrement / (2.0 * Double.pi * pwSeconds)

    // Dropouts: the demodulated tone-band amplitude collapsing for >=8 ms.
    // Broadband RMS is useless here in a real room — ambient noise and the
    // reverb tail mask short silences — but the energy inside a narrow band
    // around the tone falls fast when the output actually stops.
    let medianAmp = median(amps)
    let dropThreshold = medianAmp * 0.3
    let minDropWindows = max(2, Int(0.008 / pwSeconds))
    var d = 0
    while d < windowCount {
        if amps[d] < Double(dropThreshold) {
            let start = d
            var minAmp = amps[d]
            while d < windowCount && amps[d] < Double(dropThreshold) {
                minAmp = min(minAmp, amps[d])
                d += 1
            }
            if d - start >= minDropWindows && result.dropouts.count < 200 {
                result.dropouts.append(DropoutEvent(
                    timeSeconds: Double(segStart + start * pw) / fs,
                    durationMs: Double(d - start) * pwSeconds * 1000,
                    depthDB: dB(minAmp) - dB(medianAmp)))
            }
        } else {
            d += 1
        }
    }

    let ampFloor = medianAmp * 0.25
    var k = 1
    var glitchCount = 0
    while k < windowCount {
        let deviation = wrapPi(increments[k - 1] - medianIncrement)
        let valid = amps[k] > ampFloor && amps[k - 1] > ampFloor
        if valid && abs(deviation) > 0.6 {
            // Merge a run of consecutive glitchy windows into one event.
            var worst = deviation
            let startK = k
            while k < windowCount {
                let d = wrapPi(increments[k - 1] - medianIncrement)
                let v = amps[k] > ampFloor && amps[k - 1] > ampFloor
                guard v && abs(d) > 0.6 else { break }
                if abs(d) > abs(worst) { worst = d }
                k += 1
            }
            glitchCount += 1
            if result.glitches.count < 200 {
                result.glitches.append(GlitchEvent(
                    timeSeconds: Double(segStart + startK * pw) / fs,
                    phaseJumpRadians: worst))
            }
        } else {
            k += 1
        }
    }
    _ = glitchCount
    return result
}

/// Detect capture-side timestamp discontinuities from the recorder's chunk metadata.
func detectCaptureGaps(chunks: [Recorder.ChunkMeta], fs: Double) -> [CaptureGapEvent] {
    var gaps: [CaptureGapEvent] = []
    var previous: Recorder.ChunkMeta?
    for chunk in chunks {
        if let prev = previous, prev.sampleTime >= 0, chunk.sampleTime >= 0 {
            let expected = prev.sampleTime + Int64(prev.frames)
            let delta = chunk.sampleTime - expected
            if delta != 0 && gaps.count < 200 {
                gaps.append(CaptureGapEvent(
                    timeSeconds: Double(chunk.startIndex) / fs,
                    frames: Double(delta)))
            }
        }
        previous = chunk
    }
    return gaps
}

// MARK: - Latency (chirp cross-correlation)

func chirpSignal(fs: Double, duration: Double, f0: Double, f1: Double, amp: Double) -> [Float] {
    let n = Int(fs * duration)
    let fade = max(1, Int(fs * 0.005))
    var out = [Float](repeating: 0, count: n)
    for k in 0..<n {
        let t = Double(k) / fs
        let phase = 2.0 * Double.pi * (f0 * t + (f1 - f0) * t * t / (2.0 * duration))
        var envelope = 1.0
        if k < fade {
            envelope = 0.5 - 0.5 * cos(Double.pi * Double(k) / Double(fade))
        } else if k >= n - fade {
            envelope = 0.5 - 0.5 * cos(Double.pi * Double(n - k) / Double(fade))
        }
        out[k] = Float(amp * envelope * sin(phase))
    }
    return out
}

/// Find the chirp's start position in a recording by cross-correlation.
/// Returns nil if no confident peak is found.
func findChirp(in samples: [Float], fs: Double, duration: Double, f0: Double, f1: Double) -> (index: Int, confidence: Double)? {
    let kernel = chirpSignal(fs: fs, duration: duration, f0: f0, f1: f1, amp: 1.0)
    guard samples.count > kernel.count * 2 else { return nil }
    let outCount = samples.count - kernel.count + 1
    var correlation = [Float](repeating: 0, count: outCount)
    samples.withUnsafeBufferPointer { s in
        kernel.withUnsafeBufferPointer { k in
            vDSP_conv(s.baseAddress!, 1, k.baseAddress!, 1,
                      &correlation, 1, vDSP_Length(outCount), vDSP_Length(kernel.count))
        }
    }
    var peak: Float = 0
    var peakIndex: vDSP_Length = 0
    vDSP_maxmgvi(correlation, 1, &peak, &peakIndex, vDSP_Length(outCount))
    var meanMagnitude: Float = 0
    vDSP_meamgv(correlation, 1, &meanMagnitude, vDSP_Length(outCount))
    let confidence = Double(peak) / Double(max(meanMagnitude, 1e-12))
    guard confidence > 8 else { return nil }
    return (Int(peakIndex), confidence)
}
