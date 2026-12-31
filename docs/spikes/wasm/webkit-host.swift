// A page in the system's WebKit, without a visible window, Dock icon or focus: run-chrome.mjs starts it when WEBKIT names it.
//   swiftc -O webkit-host.swift -o webkit-host; webkit-host URL
// On iOS it is an app that fills the screen. Its page comes from 127.0.0.1, which makes it secure and so cross-origin
// isolated: from the Mac's server in a simulator (webkit-sim.sh) or relayed to an iPhone (webkit-phone.sh, see Relay),
// or without a URL from the "site" folder in its bundle (webkit-app.sh, see SiteServer), whose log is Documents/page.log.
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
import Network
import UIKit

final class Host: PageWatcher {
    let processes = Processes()
}

final class SiteServer {
    private let site = Bundle.main.bundleURL.appending(path: "site")
    private let documents = URL.documentsDirectory
    private let listener: NWListener
    private let queue = DispatchQueue(label: "site", attributes: .concurrent)
    private let types = ["html": "text/html", "js": "text/javascript", "mjs": "text/javascript", "wasm": "application/wasm"]

    init(ready: @escaping (URL) -> Void) throws {
        let parameters = NWParameters.tcp
        parameters.requiredLocalEndpoint = .hostPort(host: "127.0.0.1", port: .any)
        listener = try NWListener(using: parameters)
        listener.newConnectionHandler = { [self] connection in
            connection.start(queue: queue)
            receive(connection, Data())
        }
        listener.stateUpdateHandler = { [self] state in
            if state == .ready {
                ready(URL(string: "http://127.0.0.1:\(listener.port!)/")!)
            }
        }
        try? Data().write(to: documents.appending(path: "page.log"))
        listener.start(queue: queue)
    }

    private func receive(_ connection: NWConnection, _ data: Data) {
        if let end = data.range(of: Data("\r\n\r\n".utf8)) {
            let head = String(decoding: data[..<end.lowerBound], as: UTF8.self).components(separatedBy: "\r\n")
            let fields = Dictionary(head.dropFirst().map { line in
                let colon = line.firstIndex(of: ":") ?? line.endIndex
                return (line[..<colon].lowercased(), line[colon...].dropFirst().trimmingCharacters(in: .whitespaces))
            }, uniquingKeysWith: { $1 })
            let length = Int(fields["content-length"] ?? "") ?? 0
            if data.distance(from: end.upperBound, to: data.endIndex) >= length {
                let rest = data[end.upperBound...]
                let request = head[0].components(separatedBy: " ")
                answer(connection, request[0], request[1].removingPercentEncoding ?? "", fields["range"], rest.prefix(length)) { [self] in
                    receive(connection, Data(rest.dropFirst(length)))
                }
                return
            }
        }
        connection.receive(minimumIncompleteLength: 1, maximumLength: 1 << 20) { [self] more, _, closed, error in
            if closed || error != nil {
                connection.cancel()
            } else {
                receive(connection, data + (more ?? Data()))
            }
        }
    }

    private func answer(_ connection: NWConnection, _ method: String, _ path: String, _ range: String?, _ body: Data,
                        next: @escaping () -> Void) {
        var status = "200 OK"
        var content = Data()
        var type = "application/octet-stream"
        var extra = ""
        if method == "POST" {
            save(path, body)
        } else if path == "/alive" {
            return
        } else {
            let file = site.appending(path: path == "/" ? "index.html" : path).standardizedFileURL
            type = types[file.pathExtension] ?? type
            if file.path.hasPrefix(site.standardizedFileURL.path + "/"), let all = try? Data(contentsOf: file, options: .alwaysMapped) {
                content = all
                let bounds = range?.dropFirst("bytes=".count).split(separator: "-").compactMap { Int($0) } ?? []
                if bounds.count == 2, bounds[0] <= bounds[1], bounds[1] < all.count {
                    status = "206 Partial Content"
                    extra = "Content-Range: bytes \(bounds[0])-\(bounds[1])/\(all.count)\r\n"
                    content = all[bounds[0]...bounds[1]]
                }
            } else {
                status = "404 Not Found"
            }
        }
        let head = "HTTP/1.1 \(status)\r\nContent-Type: \(type)\r\nContent-Length: \(content.count)\r\n\(extra)"
            + "Cross-Origin-Opener-Policy: same-origin\r\nCross-Origin-Embedder-Policy: require-corp\r\n\r\n"
        connection.send(content: Data(head.utf8), completion: .idempotent)
        connection.send(content: content, completion: .contentProcessed { error in
            if error == nil {
                next()
            }
        })
    }

    private func save(_ path: String, _ body: Data) {
        if path == "/log" {
            print(String(decoding: body, as: UTF8.self), terminator: "")
            fflush(stdout)
            if let log = try? FileHandle(forWritingTo: documents.appending(path: "page.log")) {
                _ = try? log.seekToEnd()
                try? log.write(contentsOf: body)
            }
        } else if path != "/done" {
            try? body.write(to: documents.appending(path: path == "/shot" ? "screen.png" : URL(filePath: path).lastPathComponent))
        }
    }
}

/// Serves the page's address on the phone itself, so that WebKit counts it as secure and isolates it. The bytes come
/// from the Mac, which can only connect to the phone and not the other way: usb-relay.mjs keeps some connections open to
/// `macPort`, and each connection the page makes takes one.
final class Relay {
    static let macPort: NWEndpoint.Port = 8124
    private var listeners: [NWListener] = []
    private var idle: [NWConnection] = []
    private var waiting: [NWConnection] = []

    init(pagePort: UInt16) throws {
        try listen(on: Self.macPort) { [self] in
            idle.append($0)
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
            let mac = idle.removeFirst(), page = waiting.removeFirst()
            copy(from: page, to: mac)
            copy(from: mac, to: page)
        }
    }

    private func copy(from source: NWConnection, to sink: NWConnection) {
        source.receive(minimumIncompleteLength: 1, maximumLength: 1 << 18) { [self] data, _, done, error in
            guard let data, !data.isEmpty else {
                source.cancel()
                sink.cancel()
                return
            }
            sink.send(content: data, completion: .contentProcessed { [self] failed in
                if done || error != nil || failed != nil {
                    source.cancel()
                    sink.cancel()
                } else {
                    copy(from: source, to: sink)
                }
            })
        }
    }
}

final class Scene: UIResponder, UIWindowSceneDelegate {
    var window: UIWindow?
    private let host = Host()
    private var server: SiteServer?
    #if !targetEnvironment(simulator)
    private let relay = CommandLine.arguments.count > 1 ? try! Relay(pagePort: UInt16(URL(string: CommandLine.arguments[1])!.port!)) : nil
    #endif

    func scene(_ scene: UIScene, willConnectTo session: UISceneSession, options: UIScene.ConnectionOptions) {
        let web = WKWebView()
        web.navigationDelegate = host
        let controller = UIViewController()
        controller.view = web
        window = UIWindow(windowScene: scene as! UIWindowScene)
        window?.rootViewController = controller
        window?.makeKeyAndVisible()
        UIApplication.shared.isIdleTimerDisabled = true
        host.processes.watch(web)
        if CommandLine.arguments.count > 1 {
            web.load(URLRequest(url: URL(string: CommandLine.arguments[1])!))
        } else {
            server = try? SiteServer { url in
                DispatchQueue.main.async {
                    web.load(URLRequest(url: url))
                }
            }
        }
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
