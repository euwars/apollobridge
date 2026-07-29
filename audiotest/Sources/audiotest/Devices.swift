import CoreAudio
import Foundation

struct ToolError: Error, CustomStringConvertible {
    let message: String
    var description: String { message }
}

struct AudioDeviceInfo {
    let id: AudioDeviceID
    let name: String
    let uid: String
    let transport: UInt32
    let inputChannels: Int
    let outputChannels: Int
    let nominalSampleRate: Double

    var isBuiltIn: Bool { transport == kAudioDeviceTransportTypeBuiltIn }

    var transportName: String {
        switch transport {
        case kAudioDeviceTransportTypeBuiltIn: return "built-in"
        case kAudioDeviceTransportTypeUSB: return "usb"
        case kAudioDeviceTransportTypeThunderbolt: return "thunderbolt"
        case kAudioDeviceTransportTypeBluetooth, kAudioDeviceTransportTypeBluetoothLE: return "bluetooth"
        case kAudioDeviceTransportTypeAggregate: return "aggregate"
        case kAudioDeviceTransportTypeVirtual: return "virtual"
        case kAudioDeviceTransportTypeAirPlay: return "airplay"
        case kAudioDeviceTransportTypeHDMI: return "hdmi"
        case kAudioDeviceTransportTypeDisplayPort: return "displayport"
        case kAudioDeviceTransportTypePCI: return "pci"
        case kAudioDeviceTransportTypeFireWire: return "firewire"
        default: return fourCC(transport)
        }
    }
}

func fourCC(_ v: UInt32) -> String {
    let bytes = [UInt8((v >> 24) & 0xff), UInt8((v >> 16) & 0xff), UInt8((v >> 8) & 0xff), UInt8(v & 0xff)]
    if bytes.allSatisfy({ $0 >= 32 && $0 < 127 }), let s = String(bytes: bytes, encoding: .ascii) {
        return s
    }
    return String(format: "0x%08x", v)
}

enum HAL {
    static func address(_ selector: AudioObjectPropertySelector,
                        scope: AudioObjectPropertyScope = kAudioObjectPropertyScopeGlobal,
                        element: AudioObjectPropertyElement = kAudioObjectPropertyElementMain) -> AudioObjectPropertyAddress {
        AudioObjectPropertyAddress(mSelector: selector, mScope: scope, mElement: element)
    }

    static func getPOD<T>(_ obj: AudioObjectID, _ selector: AudioObjectPropertySelector,
                          scope: AudioObjectPropertyScope = kAudioObjectPropertyScopeGlobal,
                          element: AudioObjectPropertyElement = kAudioObjectPropertyElementMain,
                          initial: T) -> T? {
        var addr = address(selector, scope: scope, element: element)
        guard AudioObjectHasProperty(obj, &addr) else { return nil }
        var value = initial
        var size = UInt32(MemoryLayout<T>.size)
        let status = withUnsafeMutablePointer(to: &value) {
            AudioObjectGetPropertyData(obj, &addr, 0, nil, &size, $0)
        }
        return status == noErr ? value : nil
    }

    @discardableResult
    static func setPOD<T>(_ obj: AudioObjectID, _ selector: AudioObjectPropertySelector,
                          scope: AudioObjectPropertyScope = kAudioObjectPropertyScopeGlobal,
                          element: AudioObjectPropertyElement = kAudioObjectPropertyElementMain,
                          value: T) -> Bool {
        var addr = address(selector, scope: scope, element: element)
        guard AudioObjectHasProperty(obj, &addr) else { return false }
        var settable = DarwinBoolean(false)
        guard AudioObjectIsPropertySettable(obj, &addr, &settable) == noErr, settable.boolValue else { return false }
        var v = value
        let size = UInt32(MemoryLayout<T>.size)
        return withUnsafePointer(to: &v) {
            AudioObjectSetPropertyData(obj, &addr, 0, nil, size, $0)
        } == noErr
    }

    static func getString(_ obj: AudioObjectID, _ selector: AudioObjectPropertySelector) -> String? {
        var addr = address(selector)
        guard AudioObjectHasProperty(obj, &addr) else { return nil }
        var value: CFString? = nil
        var size = UInt32(MemoryLayout<CFString?>.size)
        let status = withUnsafeMutablePointer(to: &value) {
            AudioObjectGetPropertyData(obj, &addr, 0, nil, &size, $0)
        }
        guard status == noErr, let s = value else { return nil }
        return s as String
    }

    static func channelCount(_ device: AudioDeviceID, scope: AudioObjectPropertyScope) -> Int {
        var addr = address(kAudioDevicePropertyStreamConfiguration, scope: scope)
        var size: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(device, &addr, 0, nil, &size) == noErr, size > 0 else { return 0 }
        let raw = UnsafeMutableRawPointer.allocate(byteCount: Int(size), alignment: MemoryLayout<AudioBufferList>.alignment)
        defer { raw.deallocate() }
        guard AudioObjectGetPropertyData(device, &addr, 0, nil, &size, raw) == noErr else { return 0 }
        let abl = UnsafeMutableAudioBufferListPointer(raw.assumingMemoryBound(to: AudioBufferList.self))
        return abl.reduce(0) { $0 + Int($1.mNumberChannels) }
    }

    static func allDeviceIDs() -> [AudioDeviceID] {
        var addr = address(kAudioHardwarePropertyDevices)
        let sys = AudioObjectID(kAudioObjectSystemObject)
        var size: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(sys, &addr, 0, nil, &size) == noErr, size > 0 else { return [] }
        var ids = [AudioDeviceID](repeating: 0, count: Int(size) / MemoryLayout<AudioDeviceID>.size)
        guard AudioObjectGetPropertyData(sys, &addr, 0, nil, &size, &ids) == noErr else { return [] }
        return ids
    }

    static func info(for id: AudioDeviceID) -> AudioDeviceInfo {
        AudioDeviceInfo(
            id: id,
            name: getString(id, kAudioObjectPropertyName) ?? "(unnamed)",
            uid: getString(id, kAudioDevicePropertyDeviceUID) ?? "",
            transport: getPOD(id, kAudioDevicePropertyTransportType, initial: UInt32(0)) ?? 0,
            inputChannels: channelCount(id, scope: kAudioObjectPropertyScopeInput),
            outputChannels: channelCount(id, scope: kAudioObjectPropertyScopeOutput),
            nominalSampleRate: getPOD(id, kAudioDevicePropertyNominalSampleRate, initial: Float64(0)) ?? 0
        )
    }

    static func allDevices() -> [AudioDeviceInfo] {
        allDeviceIDs().map(info(for:))
    }

    static func defaultDeviceID(input: Bool) -> AudioDeviceID? {
        let selector = input ? kAudioHardwarePropertyDefaultInputDevice : kAudioHardwarePropertyDefaultOutputDevice
        let id = getPOD(AudioObjectID(kAudioObjectSystemObject), selector, initial: AudioDeviceID(0))
        return (id == nil || id == kAudioObjectUnknown) ? nil : id
    }

    /// Resolve a device query (nil = built-in device for that direction).
    /// Query matching: numeric AudioDeviceID, exact UID, exact name, then case-insensitive substring of name.
    static func resolveDevice(query: String?, input: Bool) throws -> AudioDeviceInfo {
        let direction = input ? "input" : "output"
        let candidates = allDevices().filter { input ? $0.inputChannels > 0 : $0.outputChannels > 0 }

        guard let query else {
            if let builtIn = candidates.first(where: { $0.isBuiltIn }) {
                return builtIn
            }
            if let defaultID = defaultDeviceID(input: input),
               let fallback = candidates.first(where: { $0.id == defaultID }) {
                return fallback
            }
            if let any = candidates.first {
                return any
            }
            throw ToolError(message: "No \(direction) device found. Use --\(input ? "in" : "out") to pick one (see `audiotest list`).")
        }

        if let numeric = UInt32(query), let match = candidates.first(where: { $0.id == numeric }) {
            return match
        }
        if let match = candidates.first(where: { $0.uid == query }) {
            return match
        }
        let lowered = query.lowercased()
        if let match = candidates.first(where: { $0.name.lowercased() == lowered }) {
            return match
        }
        let substrings = candidates.filter { $0.name.lowercased().contains(lowered) }
        if let match = substrings.first {
            return match
        }
        throw ToolError(message: "No \(direction) device matches \"\(query)\". Run `audiotest list` to see devices.")
    }

    // MARK: - Output volume / mute

    static func outputVolume(_ device: AudioDeviceID) -> Float? {
        if let main = getPOD(device, kAudioDevicePropertyVolumeScalar,
                             scope: kAudioObjectPropertyScopeOutput, element: 0, initial: Float(0)) {
            return main
        }
        var values: [Float] = []
        for element: AudioObjectPropertyElement in [1, 2] {
            if let v = getPOD(device, kAudioDevicePropertyVolumeScalar,
                              scope: kAudioObjectPropertyScopeOutput, element: element, initial: Float(0)) {
                values.append(v)
            }
        }
        return values.isEmpty ? nil : values.reduce(0, +) / Float(values.count)
    }

    static func outputMuted(_ device: AudioDeviceID) -> Bool? {
        guard let v = getPOD(device, kAudioDevicePropertyMute,
                             scope: kAudioObjectPropertyScopeOutput, element: 0, initial: UInt32(0)) else { return nil }
        return v != 0
    }

    @discardableResult
    static func setOutputVolume(_ device: AudioDeviceID, _ volume: Float) -> Bool {
        let v = max(0, min(1, volume))
        if setPOD(device, kAudioDevicePropertyVolumeScalar,
                  scope: kAudioObjectPropertyScopeOutput, element: 0, value: v) {
            return true
        }
        var ok = false
        for element: AudioObjectPropertyElement in [1, 2] {
            if setPOD(device, kAudioDevicePropertyVolumeScalar,
                      scope: kAudioObjectPropertyScopeOutput, element: element, value: v) {
                ok = true
            }
        }
        return ok
    }
}

/// Counts kAudioDeviceProcessorOverload notifications (HAL-reported IO overruns) on a device.
final class OverloadCounter {
    private let device: AudioDeviceID
    private var addr = HAL.address(kAudioDeviceProcessorOverload,
                                   scope: kAudioObjectPropertyScopeWildcard,
                                   element: kAudioObjectPropertyElementWildcard)
    private let queue = DispatchQueue(label: "audiotest.overload")
    private var _count = 0
    private var listener: AudioObjectPropertyListenerBlock?
    private var installed = false

    var count: Int { queue.sync { _count } }

    init(device: AudioDeviceID) {
        self.device = device
        let block: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            self?._count += 1
        }
        listener = block
        installed = AudioObjectAddPropertyListenerBlock(device, &addr, queue, block) == noErr
    }

    func stop() {
        if installed, let listener {
            AudioObjectRemovePropertyListenerBlock(device, &addr, queue, listener)
            installed = false
        }
    }
}
