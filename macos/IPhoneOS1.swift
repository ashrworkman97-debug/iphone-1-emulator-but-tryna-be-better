import Cocoa
import WebKit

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
        let server = LocalHTTPServer(root: root)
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
