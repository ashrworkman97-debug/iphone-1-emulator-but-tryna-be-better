import Cocoa
import WebKit
import Network

final class StaticHTTPServer {
    private let root: URL
    private let queue = DispatchQueue(label: "iphone1.http.server")
    private var listener: NWListener?
    var onReady: ((URL) -> Void)?
    var onFailure: ((Error) -> Void)?

    init(root: URL) { self.root = root }

    func start() {
        do {
            let server = try NWListener(using: .tcp, on: .any)
            listener = server
            server.newConnectionHandler = { [weak self] connection in
                guard let self = self else { connection.cancel(); return }
                connection.start(queue: self.queue)
                self.receive(connection, data: Data())
            }
            server.stateUpdateHandler = { [weak self] state in
                switch state {
                case .ready:
                    if let port = server.port {
                        self?.onReady?(URL(string: "http://127.0.0.1:\(port.rawValue)/")!)
                    }
                case .failed(let error): self?.onFailure?(error)
                default: break
                }
            }
            server.start(queue: queue)
        } catch { onFailure?(error) }
    }

    private func receive(_ connection: NWConnection, data: Data) {
        connection.receive(minimumIncompleteLength: 1, maximumLength: 65536) { [weak self] chunk, _, complete, error in
            guard let self = self else { connection.cancel(); return }
            var request = data
            if let chunk = chunk { request.append(chunk) }
            if let text = String(data: request, encoding: .utf8), text.contains("\r\n\r\n") {
                self.respond(connection, request: text)
            } else if complete || error != nil || request.count > 65536 {
                connection.cancel()
            } else {
                self.receive(connection, data: request)
            }
        }
    }

    private func respond(_ connection: NWConnection, request: String) {
        let first = request.components(separatedBy: "\r\n").first ?? ""
        let parts = first.split(separator: " ")
        guard parts.count >= 2, parts[0] == "GET" || parts[0] == "HEAD" else {
            send(connection, status: "405 Method Not Allowed", mime: "text/plain", body: Data("Method not allowed".utf8), head: false)
            return
        }
        let rawPath = String(parts[1]).components(separatedBy: "?").first ?? "/"
        guard let decoded = rawPath.removingPercentEncoding,
              !decoded.contains("\0"), !decoded.split(separator: "/").contains("..") else {
            send(connection, status: "400 Bad Request", mime: "text/plain", body: Data(), head: false)
            return
        }
        let relative = decoded == "/" ? "index.html" : String(decoded.drop(while: { $0 == "/" }))
        let file = root.appendingPathComponent(relative).standardizedFileURL
        guard file.path.hasPrefix(root.standardizedFileURL.path + "/"),
              let body = try? Data(contentsOf: file) else {
            send(connection, status: "404 Not Found", mime: "text/plain", body: Data("Not found".utf8), head: parts[0] == "HEAD")
            return
        }
        let ext = file.pathExtension.lowercased()
        let mime: String
        switch ext {
        case "html": mime = "text/html; charset=utf-8"
        case "js", "mjs": mime = "text/javascript; charset=utf-8"
        case "wasm": mime = "application/wasm"
        case "json", "webmanifest": mime = "application/json"
        case "css": mime = "text/css; charset=utf-8"
        case "svg": mime = "image/svg+xml"
        case "png": mime = "image/png"
        case "jpg", "jpeg": mime = "image/jpeg"
        case "webp": mime = "image/webp"
        case "ico": mime = "image/x-icon"
        case "snap", "gz": mime = "application/octet-stream"
        default: mime = "application/octet-stream"
        }
        send(connection, status: "200 OK", mime: mime, body: body, head: parts[0] == "HEAD")
    }

    private func send(_ connection: NWConnection, status: String, mime: String, body: Data, head: Bool) {
        let header = "HTTP/1.1 \(status)\r\nContent-Type: \(mime)\r\nContent-Length: \(body.count)\r\nConnection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n"
        var response = Data(header.utf8)
        if !head { response.append(body) }
        connection.send(content: response, completion: .contentProcessed { _ in connection.cancel() })
    }

    func stop() { listener?.cancel(); listener = nil }
}

final class AppDelegate: NSObject, NSApplicationDelegate {
    private var window: NSWindow!
    private var webView: WKWebView!
    private var server: StaticHTTPServer?

    func applicationDidFinishLaunching(_ notification: Notification) {
        let configuration = WKWebViewConfiguration()
        configuration.preferences.javaScriptCanOpenWindowsAutomatically = false
        webView = WKWebView(frame: .zero, configuration: configuration)
        webView.autoresizingMask = [.width, .height]
        webView.setValue(false, forKey: "drawsBackground")

        window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 460, height: 980),
                          styleMask: [.titled, .closable, .miniaturizable, .resizable],
                          backing: .buffered, defer: false)
        window.title = "iPhone OS 1.0"
        window.center()
        window.contentView = webView
        window.minSize = NSSize(width: 390, height: 700)
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)

        guard let root = Bundle.main.resourceURL?.appendingPathComponent("WebRoot", isDirectory: true) else {
            showError("The app bundle is missing WebRoot.")
            return
        }
        let server = StaticHTTPServer(root: root)
        self.server = server
        server.onReady = { [weak self] url in
            DispatchQueue.main.async { self?.webView.load(URLRequest(url: url)) }
        }
        server.onFailure = { [weak self] error in
            DispatchQueue.main.async { self?.showError("Could not start the local emulator server: \(error.localizedDescription)") }
        }
        server.start()
    }

    private func showError(_ message: String) {
        let alert = NSAlert()
        alert.messageText = "iPhone OS 1.0 could not start"
        alert.informativeText = message
        alert.alertStyle = .critical
        alert.runModal()
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
    func applicationWillTerminate(_ notification: Notification) { server?.stop() }
}

let app = NSApplication.shared
let delegate = AppDelegate()
app.delegate = delegate
app.setActivationPolicy(.regular)
app.run()
