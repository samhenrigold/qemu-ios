// A page in the system's WebKit, without a visible window, Dock icon or focus: run-chrome.mjs starts it when WEBKIT names it.
//   swiftc -O webkit-host.swift -o webkit-host; webkit-host URL
// In an iPhone simulator it is an app that fills the screen (webkit-sim.sh). On an iPhone it relays the Mac's server for
// Safari (webkit-phone.sh, see Relay).
// Prints "pid N" for the page's process and its GPU process as they appear, and says why the page's process ended.
// Private API, so for tests only: _setWindowOcclusionDetectionEnabled: and _setHiddenPageDOMTimerThrottlingEnabled:,
// _setPageVisibilityBasedProcessSuppressionEnabled: keep a page nobody sees at full speed; _webProcessIdentifier and
// _gpuProcessIdentifier name the processes. A JavaScriptCore option NAME is set with __XPC_JSC_NAME in the environment.
import WebKit

final class Processes {
    private var seen: Set<Int32> = []

    func watch(_ web: WKWebView) {
        Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [self] _ in
            #if os(macOS)
            if getppid() == 1 {
                exit(1)
            }
            #endif
            for key in ["_webProcessIdentifier", "_gpuProcessIdentifier"] {
                if let pid = web.value(forKey: key) as? Int32, pid > 0, seen.insert(pid).inserted {
                    print("pid \(pid)")
                    fflush(stdout)
                }
            }
        }
    }
}

class PageWatcher: NSObject, WKNavigationDelegate {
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

#if os(macOS)
import AppKit

final class Host: PageWatcher, NSApplicationDelegate {
    private let processes = Processes()
    private var window: NSWindow!
    private var web: WKWebView!
    private var activity: NSObjectProtocol!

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
        processes.watch(web)
    }
}

let app = NSApplication.shared
let host = Host()
app.delegate = host
app.setActivationPolicy(.prohibited)
app.run()
#else
import AVFAudio
import Network
import UIKit

final class Host: PageWatcher {
    let processes = Processes()
}

/// Serves the page's address on the phone itself, so that WebKit counts it as secure and isolates it. The bytes come
/// from the Mac, which can only connect to the phone and not the other way: usb-relay.mjs keeps some connections open to
/// `macPort`, and each connection the page makes takes one. The app stays behind Safari from one run to the next: iOS
/// keeps it running while it plays audio, here silence that mixes with whatever else plays.
final class Relay {
    static let macPort: NWEndpoint.Port = 8124

    private final class Tunnel {
        let mac: NWConnection
        var page: NWConnection?

        init(mac: NWConnection) {
            self.mac = mac
        }
    }

    private var listeners: [NWListener] = []
    private var idle: [Tunnel] = []
    private var waiting: [NWConnection] = []
    private let engine = AVAudioEngine()
    private let silence = AVAudioPlayerNode()

    init(pagePort: UInt16) throws {
        try AVAudioSession.sharedInstance().setCategory(.playback, options: .mixWithOthers)
        try AVAudioSession.sharedInstance().setActive(true)
        engine.attach(silence)
        engine.connect(silence, to: engine.mainMixerNode, format: nil)
        engine.mainMixerNode.outputVolume = 0
        try engine.start()
        silence.play()
        try listen(on: Self.macPort) { [self] in
            let tunnel = Tunnel(mac: $0)
            idle.append(tunnel)
            answer(tunnel)
            pair()
        }
        try listen(on: NWEndpoint.Port(rawValue: pagePort)!) { [self] in
            waiting.append($0)
            pair()
        }
    }

    private func listen(on port: NWEndpoint.Port, accept: @escaping (NWConnection) -> Void) throws {
        let parameters = NWParameters.tcp
        parameters.requiredLocalEndpoint = .hostPort(host: "127.0.0.1", port: port)
        parameters.allowLocalEndpointReuse = true
        let listener = try NWListener(using: parameters)
        listener.newConnectionHandler = { connection in
            connection.start(queue: .main)
            accept(connection)
        }
        listener.start(queue: .main)
        listeners.append(listener)
    }

    private func pair() {
        while !idle.isEmpty, !waiting.isEmpty {
            let tunnel = idle.removeFirst()
            tunnel.page = waiting.removeFirst()
            ask(tunnel)
        }
    }

    private func close(_ tunnel: Tunnel) {
        idle.removeAll {
            $0 === tunnel
        }
        tunnel.mac.cancel()
        tunnel.page?.cancel()
    }

    private func ask(_ tunnel: Tunnel) {
        copy(from: tunnel.page!, to: { tunnel.mac }, of: tunnel)
    }

    /// Reads from the Mac before there is a page too: nothing but its end can come then.
    private func answer(_ tunnel: Tunnel) {
        copy(from: tunnel.mac, to: { tunnel.page }, of: tunnel)
    }

    private func copy(from source: NWConnection, to sink: @escaping () -> NWConnection?, of tunnel: Tunnel) {
        source.receive(minimumIncompleteLength: 1, maximumLength: 1 << 18) { [self] data, _, done, error in
            guard let data, !data.isEmpty, let to = sink() else {
                close(tunnel)
                return
            }
            to.send(content: data, completion: .contentProcessed { [self] failed in
                if done || error != nil || failed != nil {
                    close(tunnel)
                } else {
                    copy(from: source, to: sink, of: tunnel)
                }
            })
        }
    }
}

final class Scene: UIResponder, UIWindowSceneDelegate {
    var window: UIWindow?
    private let host = Host()
    private var relay: Relay?

    func scene(_ scene: UIScene, willConnectTo session: UISceneSession, options: UIScene.ConnectionOptions) {
        let url = URL(string: CommandLine.arguments[1])!
        let web = WKWebView()
        let controller = UIViewController()
        controller.view = web
        window = UIWindow(windowScene: scene as! UIWindowScene)
        window?.rootViewController = controller
        window?.makeKeyAndVisible()
        #if targetEnvironment(simulator)
        web.navigationDelegate = host
        web.load(URLRequest(url: url))
        host.processes.watch(web)
        #else
        relay = try! Relay(pagePort: UInt16(url.port!))
        #endif
    }
}

final class App: UIResponder, UIApplicationDelegate {
    func application(_ application: UIApplication, configurationForConnecting session: UISceneSession,
                     options: UIScene.ConnectionOptions) -> UISceneConfiguration {
        let configuration = UISceneConfiguration(name: nil, sessionRole: session.role)
        configuration.delegateClass = Scene.self
        return configuration
    }
}

UIApplicationMain(CommandLine.argc, CommandLine.unsafeArgv, nil, NSStringFromClass(App.self))
#endif
