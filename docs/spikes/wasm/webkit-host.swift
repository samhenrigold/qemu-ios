// A page in the system's WebKit, without a visible window, Dock icon or focus: run-chrome.mjs starts it when WEBKIT names it.
//   swiftc -O webkit-host.swift -o webkit-host; webkit-host URL
// Prints "pid N" for the page's process and its GPU process as they appear, and says why the page's process ended.
// Private API, so for tests only: _setWindowOcclusionDetectionEnabled: and _setHiddenPageDOMTimerThrottlingEnabled:,
// _setPageVisibilityBasedProcessSuppressionEnabled: keep a page nobody sees at full speed; _webProcessIdentifier and
// _gpuProcessIdentifier name the processes. A JavaScriptCore option NAME is set with __XPC_JSC_NAME in the environment.
import AppKit
import WebKit

final class Host: NSObject, NSApplicationDelegate, WKNavigationDelegate {
    private var window: NSWindow!
    private var web: WKWebView!
    private var activity: NSObjectProtocol!
    private var pids: Set<Int32> = []

    func applicationDidFinishLaunching(_ notification: Notification) {
        activity = ProcessInfo.processInfo.beginActivity(
            options: [.userInitiatedAllowingIdleSystemSleep, .latencyCritical], reason: "wasm benchmark")
        let configuration = WKWebViewConfiguration()
        configuration.websiteDataStore = .nonPersistent()
        configuration.preferences.inactiveSchedulingPolicy = .none
        configuration.preferences.setValue(false, forKey: "hiddenPageDOMTimerThrottlingEnabled")
        configuration.preferences.setValue(false, forKey: "pageVisibilityBasedProcessSuppressionEnabled")
        let size = NSRect(x: 0, y: 0, width: 400, height: 560)
        web = WKWebView(frame: size, configuration: configuration)
        web.navigationDelegate = self
        web.setValue(false, forKey: "windowOcclusionDetectionEnabled")
        window = NSWindow(
            contentRect: size.offsetBy(dx: -20000, dy: -20000), styleMask: .borderless, backing: .buffered, defer: false)
        window.contentView = web
        window.ignoresMouseEvents = true
        window.orderBack(nil)
        web.load(URLRequest(url: URL(string: CommandLine.arguments[1])!))
        Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [self] _ in
            if getppid() == 1 {
                exit(1)
            }
            for key in ["_webProcessIdentifier", "_gpuProcessIdentifier"] {
                if let pid = web.value(forKey: key) as? Int32, pid > 0, pids.insert(pid).inserted {
                    print("pid \(pid)")
                    fflush(stdout)
                }
            }
        }
    }

    // Reasons: 0 memory limit, 1 CPU limit, 2 asked for, 3 crash.
    @objc(_webView:webContentProcessDidTerminateWithReason:)
    func ended(_ web: WKWebView, reason: Int) {
        FileHandle.standardError.write(Data("page: WebContent ended, reason \(reason)\n".utf8))
        exit(1)
    }

    func webView(_ web: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: any Error) {
        FileHandle.standardError.write(Data("page: \(error)\n".utf8))
        exit(1)
    }
}

let app = NSApplication.shared
let host = Host()
app.delegate = host
app.setActivationPolicy(.prohibited)
app.run()
