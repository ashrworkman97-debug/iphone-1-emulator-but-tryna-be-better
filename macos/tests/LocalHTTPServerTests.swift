import Cocoa
import WebKit
import Foundation
import Darwin

@main
private struct LocalHTTPServerTests {
    static func main() {
        guard CommandLine.arguments.count == 2 else {
            fputs("Usage: local-http-server-tests /path/to/web\n", stderr)
            exit(EXIT_FAILURE)
        }
        let root = URL(fileURLWithPath: CommandLine.arguments[1], isDirectory: true)
        let application = NSApplication.shared
        let probe = StartupProbe(root: root)
        application.delegate = probe
        application.setActivationPolicy(.regular)
        application.run()
        exit(probe.exitCode)
    }
}

private final class StartupProbe: NSObject, NSApplicationDelegate, WKNavigationDelegate, WKScriptMessageHandler {
    private let root: URL
    private var server: LocalHTTPServer?
    private var origin: URL?
    private var window: NSWindow?
    private var webView: WKWebView?
    private var phase = 0
    private var finished = false
    private let marker = "__iphone1_mac_origin_probe_v1"
    var exitCode: Int32 = EXIT_FAILURE

    init(root: URL) {
        self.root = root.standardizedFileURL
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        guard LocalHTTPServer.origin.host == "127.0.0.1",
              LocalHTTPServer.origin.port == Int(LocalHTTPServer.portNumber) else {
            finish(1, "Stable loopback origin configuration is invalid")
            return
        }

        let server = LocalHTTPServer(root: root)
        self.server = server
        server.onReady = { [weak self] url in
            DispatchQueue.main.async {
                guard let self = self else { return }
                self.verifyManifest(at: url)
            }
        }
        server.onFailure = { [weak self] error in
            DispatchQueue.main.async {
                self?.finish(1, "Local server failed: \(error.localizedDescription)")
            }
        }
        server.start()

        DispatchQueue.main.asyncAfter(deadline: .now() + 240) { [weak self] in
            self?.finish(1, "Timed out waiting for iPhone OS 1.0 to reach its home screen")
        }
    }

    private func verifyManifest(at url: URL) {
        guard url == LocalHTTPServer.origin else {
            finish(1, "Server published an unstable origin: \(url.absoluteString)")
            return
        }
        origin = url
        URLSession.shared.dataTask(with: url.appendingPathComponent("manifest.json")) { [weak self] data, response, error in
            DispatchQueue.main.async {
                guard let self = self, !self.finished else { return }
                if let error = error {
                    self.finish(1, "Could not fetch the bundled manifest: \(error.localizedDescription)")
                    return
                }
                guard let response = response as? HTTPURLResponse,
                      response.statusCode == 200,
                      let data = data else {
                    self.finish(1, "Bundled manifest did not return HTTP 200")
                    return
                }
                do {
                    try self.validateManifest(data)
                    self.startWebView()
                } catch {
                    self.finish(1, "Bundled firmware validation failed: \(error.localizedDescription)")
                }
            }
        }.resume()
    }

    private func validateManifest(_ data: Data) throws {
        guard let manifest = try JSONSerialization.jsonObject(with: data) as? [String: Any] else {
            throw ProbeError.invalidManifest
        }

        func stringList(_ value: Any?) -> [String] {
            if let value = value as? String { return [value] }
            if let value = value as? [String] { return value }
            return []
        }

        let references = ["kernel", "devicetree", "rootfs", "snapshot"]
            .flatMap { stringList(manifest[$0]) }
        guard references.count == 6,
              references.allSatisfy({ $0.hasPrefix("/firmware/") }),
              !String(data: data, encoding: .utf8)!.contains("iphone.files.garden") else {
            throw ProbeError.manifestStillUsesRemoteFirmware
        }

        guard let hashes = manifest["assetSha256"] as? [String: String],
              let sizes = manifest["assetBytes"] as? [String: Int],
              Set(hashes.keys) == Set(references),
              Set(sizes.keys) == Set(references) else {
            throw ProbeError.manifestIntegrityMapsDoNotMatch
        }

        let firmwareRoot = root.appendingPathComponent("firmware", isDirectory: true)
        for reference in references {
            let filename = String(reference.dropFirst("/firmware/".count))
            guard !filename.isEmpty, !filename.contains("/"),
                  hashes[reference]?.count == 64,
                  sizes[reference, default: 0] > 0 else {
                throw ProbeError.invalidFirmwareEntry(reference)
            }
            var isDirectory: ObjCBool = false
            let file = firmwareRoot.appendingPathComponent(filename)
            guard FileManager.default.fileExists(atPath: file.path, isDirectory: &isDirectory),
                  !isDirectory.boolValue else {
                throw ProbeError.missingFirmware(filename)
            }
        }
        print("PASS Mac app manifest points to all six bundled firmware files")
    }

    private func startWebView() {
        guard let origin = origin, !finished else { return }
        let content = WKUserContentController()
        content.add(self, name: "iphoneReady")
        content.add(self, name: "originPersistence")
        let script = """
        (() => {
          const key = "\(marker)";
          try {
            if (localStorage.getItem(key) === "stored") {
              window.webkit.messageHandlers.originPersistence.postMessage("stored");
            }
          } catch (_) {}
          window.addEventListener("iphone-ready", event => {
            window.webkit.messageHandlers.iphoneReady.postMessage(event.detail || {});
          });
        })();
        """
        content.addUserScript(WKUserScript(source: script, injectionTime: .atDocumentStart, forMainFrameOnly: true))

        let configuration = WKWebViewConfiguration()
        configuration.websiteDataStore = .default()
        configuration.userContentController = content
        let view = WKWebView(frame: NSRect(x: 0, y: 0, width: 460, height: 980), configuration: configuration)
        view.navigationDelegate = self
        webView = view

        if window == nil {
            let window = NSWindow(
                contentRect: NSRect(x: 0, y: 0, width: 500, height: 1040),
                styleMask: [.titled, .closable, .miniaturizable, .resizable],
                backing: .buffered,
                defer: false
            )
            window.title = "iPhone OS 1.0 startup test"
            window.center()
            self.window = window
        }
        window?.contentView = view
        window?.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        phase = phase == 0 ? 1 : 2
        view.load(URLRequest(url: origin))
        if phase == 1 {
            print("Testing real WebKit boot using only the app's bundled firmware…")
        }
    }

    func userContentController(_ userContentController: WKUserContentController, didReceive message: WKScriptMessage) {
        guard !finished else { return }
        if message.name == "iphoneReady" {
            guard phase == 1 else {
                finish(1, "The second WebView unexpectedly reached the guest-ready event before the storage probe")
                return
            }
            let detail = message.body as? [String: Any] ?? [:]
            guard let restored = detail["restored"] as? Bool, !restored else {
                finish(1, "The test expected a clean factory boot")
                return
            }
            print("PASS packaged WebKit reached iphone-ready from the bundled firmware")
            webView?.evaluateJavaScript("localStorage.setItem('\(marker)', 'stored'); 'stored';") { [weak self] _, error in
                DispatchQueue.main.async {
                    guard let self = self, !self.finished else { return }
                    if let error = error {
                        self.finish(1, "Could not write the storage-origin probe: \(error.localizedDescription)")
                        return
                    }
                    self.recreateWebViewToCheckPersistence()
                }
            }
        } else if message.name == "originPersistence" {
            guard phase == 2, (message.body as? String) == "stored" else {
                finish(1, "Saved browser storage did not survive WebView recreation")
                return
            }
            print("PASS browser storage survives WebView recreation at the same origin")
            finish(0, "All Mac app startup checks passed")
        }
    }

    private func recreateWebViewToCheckPersistence() {
        guard !finished, let origin = origin else { return }
        webView?.navigationDelegate = nil
        webView = nil
        window?.contentView = nil
        startWebView()
        guard phase == 2, webView != nil else {
            finish(1, "Could not recreate the WebView for the storage test")
            return
        }
        if let current = webView, current.url == nil {
            current.load(URLRequest(url: origin))
        }
    }

    func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
        monitorStartup(webView)
    }

    func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) {
        finish(1, "WebKit navigation failed: \(error.localizedDescription)")
    }

    func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) {
        finish(1, "WebKit could not load the local app: \(error.localizedDescription)")
    }

    private func monitorStartup(_ view: WKWebView) {
        guard !finished, phase == 1 else { return }
        view.evaluateJavaScript("""
          ({
            state: document.getElementById('boot-loader')?.dataset.state || '',
            message: document.getElementById('boot-label')?.textContent || ''
          })
        """) { [weak self, weak view] result, error in
            guard let self = self, let view = view, !self.finished, self.phase == 1 else { return }
            if let error = error {
                self.finish(1, "Could not inspect WebKit startup state: \(error.localizedDescription)")
                return
            }
            if let state = result as? [String: String], state["state"] == "error" {
                self.finish(1, "The emulator reported a startup error: \(state["message"] ?? "unknown error")")
                return
            }
            DispatchQueue.main.asyncAfter(deadline: .now() + 1) { [weak self, weak view] in
                guard let self = self, let view = view else { return }
                self.monitorStartup(view)
            }
        }
    }

    private func finish(_ code: Int32, _ message: String) {
        guard !finished else { return }
        finished = true
        exitCode = code
        if code == 0 { print(message) }
        else { fputs("FAIL \(message)\n", stderr) }
        server?.stop()
        window?.close()
        NSApp.terminate(nil)
    }

    private enum ProbeError: LocalizedError {
        case invalidManifest
        case manifestStillUsesRemoteFirmware
        case manifestIntegrityMapsDoNotMatch
        case invalidFirmwareEntry(String)
        case missingFirmware(String)

        var errorDescription: String? {
            switch self {
            case .invalidManifest: return "Manifest is not a JSON object"
            case .manifestStillUsesRemoteFirmware: return "One or more firmware references were not localized"
            case .manifestIntegrityMapsDoNotMatch: return "SHA-256 and asset-size maps do not match the firmware paths"
            case .invalidFirmwareEntry(let path): return "Invalid firmware entry \(path)"
            case .missingFirmware(let name): return "App bundle is missing firmware/\(name)"
            }
        }
    }
}
