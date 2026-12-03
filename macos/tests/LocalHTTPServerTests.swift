import Foundation
import Network
import Darwin

private enum TestFailure: Error, CustomStringConvertible {
    case assertion(String)
    var description: String {
        if case .assertion(let message) = self { return message }
    }
}

private struct HTTPResult {
    let data: Data
    let status: Int
}

private final class HTTPResultBox {
    private let lock = NSLock()
    private var stored: Result<HTTPResult, Error>?

    func set(_ value: Result<HTTPResult, Error>) {
        lock.lock()
        stored = value
        lock.unlock()
    }

    func get() -> Result<HTTPResult, Error>? {
        lock.lock()
        defer { lock.unlock() }
        return stored
    }
}

@main
private struct LocalHTTPServerTests {
    static func main() {
        do {
            try testBundledFirmwareAndStableLoopbackOrigin()
            print("PASS Mac app server binds its stable loopback origin and serves bundled firmware")
        } catch {
            fputs("FAIL Mac app local HTTP server: \(error)\n", stderr)
            exit(EXIT_FAILURE)
        }
    }

    private static func require(_ condition: @autoclosure () -> Bool, _ message: String) throws {
        guard condition() else { throw TestFailure.assertion(message) }
    }

    private static func fetch(_ url: URL) throws -> HTTPResult {
        let completed = DispatchSemaphore(value: 0)
        let result = HTTPResultBox()
        URLSession.shared.dataTask(with: url) { data, response, error in
            if let error = error {
                result.set(.failure(error))
            } else if let response = response as? HTTPURLResponse, let data = data {
                result.set(.success(HTTPResult(data: data, status: response.statusCode)))
            } else {
                result.set(.failure(TestFailure.assertion("HTTP response was incomplete")))
            }
            completed.signal()
        }.resume()

        guard completed.wait(timeout: .now() + 15) == .success,
              let response = result.get() else {
            throw TestFailure.assertion("Timed out requesting \(url.absoluteString)")
        }
        return try response.get()
    }

    private static func testBundledFirmwareAndStableLoopbackOrigin() throws {
        let filenames = [
            "kernel_1A543a.macho",
            "devicetree_m68ap.bin",
            "rootfs_1A543a_act.img.gz.part0",
            "rootfs_1A543a_act.img.gz.part1",
            "home_1A543a.snap.gz.part0",
            "home_1A543a.snap.gz.part1"
        ]

        let root = FileManager.default.temporaryDirectory
            .appendingPathComponent("iphone1-local-server-\(UUID().uuidString)", isDirectory: true)
        let firmware = root.appendingPathComponent("firmware", isDirectory: true)
        try FileManager.default.createDirectory(at: firmware, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: root) }

        var assetHashes: [String: String] = [:]
        var assetSizes: [String: Int] = [:]
        var fileContents: [String: Data] = [:]
        for (index, filename) in filenames.enumerated() {
            let bytes = Data("fixture-\(index)-\(filename)".utf8)
            try bytes.write(to: firmware.appendingPathComponent(filename))
            fileContents[filename] = bytes
            let remote = "https://iphone.files.garden/\(filename)"
            assetHashes[remote] = "fixture-hash-\(index)"
            assetSizes[remote] = bytes.count
        }

        let manifest: [String: Any] = [
            "kernel": "https://iphone.files.garden/\(filenames[0])",
            "devicetree": "https://iphone.files.garden/\(filenames[1])",
            "rootfs": [
                "https://iphone.files.garden/\(filenames[2])",
                "https://iphone.files.garden/\(filenames[3])"
            ],
            "snapshot": [
                "https://iphone.files.garden/\(filenames[4])",
                "https://iphone.files.garden/\(filenames[5])"
            ],
            "assetSha256": assetHashes,
            "assetBytes": assetSizes
        ]
        let originalManifest = try JSONSerialization.data(withJSONObject: manifest, options: [.sortedKeys])
        try originalManifest.write(to: root.appendingPathComponent("manifest.json"))
        try Data("<html>server test</html>".utf8).write(to: root.appendingPathComponent("index.html"))

        let server = LocalHTTPServer(root: root)
        defer { server.stop() }
        let ready = DispatchSemaphore(value: 0)
        let state = HTTPResultBox()
        var origin: URL?
        server.onReady = { url in
            origin = url
            ready.signal()
        }
        server.onFailure = { error in
            state.set(.failure(error))
            ready.signal()
        }
        server.start()

        guard ready.wait(timeout: .now() + 15) == .success else {
            throw TestFailure.assertion("Server did not become ready")
        }
        if let startupResult = state.get() {
            _ = try startupResult.get()
        }

        guard let origin = origin else {
            throw TestFailure.assertion("Server started without publishing its origin")
        }
        try require(origin == LocalHTTPServer.origin, "Server origin changed between launches")
        try require(origin.host == "127.0.0.1", "Server is not bound to IPv4 loopback")
        try require(origin.port == Int(LocalHTTPServer.portNumber), "Server did not use its fixed port")

        let index = try fetch(origin)
        try require(index.status == 200, "Root route did not return HTTP 200")
        try require(String(data: index.data, encoding: .utf8) == "<html>server test</html>", "Root route returned the wrong file")

        let manifestResponse = try fetch(origin.appendingPathComponent("manifest.json"))
        try require(manifestResponse.status == 200, "Manifest route did not return HTTP 200")
        guard let localized = try JSONSerialization.jsonObject(with: manifestResponse.data) as? [String: Any] else {
            throw TestFailure.assertion("Localized manifest was not JSON")
        }

        func checkPath(_ value: Any, _ expected: String) throws {
            if let actual = value as? String {
                try require(actual == expected, "Expected \(expected), got \(actual)")
            } else {
                throw TestFailure.assertion("Manifest field did not contain a local path")
            }
        }
        try checkPath(localized["kernel"]!, "/firmware/\(filenames[0])")
        try checkPath(localized["devicetree"]!, "/firmware/\(filenames[1])")
        try require((localized["rootfs"] as? [String]) == [
            "/firmware/\(filenames[2])", "/firmware/\(filenames[3])"
        ], "Root filesystem parts were not localized")
        try require((localized["snapshot"] as? [String]) == [
            "/firmware/\(filenames[4])", "/firmware/\(filenames[5])"
        ], "Snapshot parts were not localized")

        let localizedHashes = localized["assetSha256"] as? [String: String]
        let localizedSizes = localized["assetBytes"] as? [String: Int]
        try require(localizedHashes?.count == filenames.count, "SHA-256 map was not preserved")
        try require(localizedSizes?.count == filenames.count, "Asset-size map was not preserved")
        for (index, filename) in filenames.enumerated() {
            let localPath = "/firmware/\(filename)"
            try require(localizedHashes?[localPath] == "fixture-hash-\(index)", "SHA-256 entry was not remapped")
            try require(localizedSizes?[localPath] == fileContents[filename]?.count, "Asset size was not remapped")

            let assetURL = URL(string: localPath, relativeTo: origin)!.absoluteURL
            let asset = try fetch(assetURL)
            try require(asset.status == 200, "Bundled firmware \(filename) was not served")
            try require(asset.data == fileContents[filename], "Bundled firmware \(filename) was corrupted")
        }

        let manifestText = String(data: manifestResponse.data, encoding: .utf8) ?? ""
        try require(!manifestText.contains("iphone.files.garden"), "Mac app manifest still references the remote firmware host")
        let sourceAfterRequest = try Data(contentsOf: root.appendingPathComponent("manifest.json"))
        try require(sourceAfterRequest == originalManifest, "Server modified the source manifest on disk")

        let missing = try fetch(origin.appendingPathComponent("missing-file.bin"))
        try require(missing.status == 404, "Missing file did not return HTTP 404")
    }
}
