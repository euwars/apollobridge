import Foundation
import SystemExtensions

private let extensionIdentifier = "com.nazifi.apollobridge.driver"

final class ExtensionRequestDelegate: NSObject, OSSystemExtensionRequestDelegate {
    func request(
        _ request: OSSystemExtensionRequest,
        actionForReplacingExtension existing: OSSystemExtensionProperties,
        withExtension ext: OSSystemExtensionProperties
    ) -> OSSystemExtensionRequest.ReplacementAction {
        print("actionForReplacingExtension: existing=\(existing.bundleIdentifier) version=\(existing.bundleVersion) -> new=\(ext.bundleIdentifier) version=\(ext.bundleVersion)")
        return .replace
    }

    func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) {
        print("needsUserApproval: identifier=\(request.identifier)")
    }

    func request(_ request: OSSystemExtensionRequest, didFinishWithResult result: OSSystemExtensionRequest.Result) {
        print("didFinishWithResult: \(result.rawValue)")
        // Stay alive: replacing an active dext needs this process (the request
        // delegate) around while the old copy is torn down. Exiting here leaves
        // the previous version wedged in "terminating for upgrade via delegate".
        DispatchQueue.main.asyncAfter(deadline: .now() + 20) { exit(0) }
    }

    func request(_ request: OSSystemExtensionRequest, didFailWithError error: Error) {
        let nsError = error as NSError
        print("didFailWithError: \(error)")
        print("  domain=\(nsError.domain) code=\(nsError.code)")
        print("  userInfo=\(nsError.userInfo)")
        print("  localizedDescription=\(nsError.localizedDescription)")
        exit(1)
    }
}

let delegate = ExtensionRequestDelegate()
let queue = DispatchQueue.main

let request: OSSystemExtensionRequest
if CommandLine.arguments.contains("deactivate") {
    print("Submitting deactivationRequest for \(extensionIdentifier)")
    request = OSSystemExtensionRequest.deactivationRequest(
        forExtensionWithIdentifier: extensionIdentifier,
        queue: queue
    )
} else {
    print("Submitting activationRequest for \(extensionIdentifier)")
    request = OSSystemExtensionRequest.activationRequest(
        forExtensionWithIdentifier: extensionIdentifier,
        queue: queue
    )
}

request.delegate = delegate
OSSystemExtensionManager.shared.submitRequest(request)
RunLoop.main.run()
