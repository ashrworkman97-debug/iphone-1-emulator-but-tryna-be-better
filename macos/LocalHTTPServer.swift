import Foundation
import Network

final class LocalHTTPServer {
    static let host = "127.0.0.1"
    static let portNumber: UInt16 = 18765
    static let origin = URL(string: "http://127.0.0.1:18765/")!

    private let root: URL
    private let queue = DispatchQueue(label: "iphone1.http.server")
    private var listener: NWListener?
    var onReady: ((URL) -> Void)?
    var onFailure: ((Error) -> Void)?

    init(root: URL) {
        self.root = root.standardizedFileURL
    }

    func start() {
        do {
            let port = NWEndpoint.Port(rawValue: Self.portNumber)!
            let parameters = NWParameters.tcp
            parameters.requiredLocalEndpoint = .hostPort(
                host: NWEndpoint.Host(Self.host),
                port: port
            )
            let server = try NWListener(using: parameters)
            listener = server
            server.newConnectionHandler = { [weak self] connection in
                guard let self = self else {
                    connection.cancel()
                    return
                }
                connection.start(queue: self.queue)
                self.receive(connection, data: Data())
            }
            server.stateUpdateHandler = { [weak self] state in
                switch state {
                case .ready:
                    self?.onReady?(Self.origin)
                case .failed(let error):
                    self?.onFailure?(error)
                default:
                    break
                }
            }
            server.start(queue: queue)
        } catch {
            onFailure?(error)
        }
    }

    func stop() {
        listener?.cancel()
        listener = nil
    }

    private func receive(_ connection: NWConnection, data: Data) {
        connection.receive(minimumIncompleteLength: 1, maximumLength: 65536) { [weak self] chunk, _, complete, error in
            guard let self = self else {
                connection.cancel()
                return
            }
            var request = data
            if let chunk = chunk { request.append(chunk) }
            if let text = String(data: request, encoding: .utf8),
               text.contains("\r\n\r\n") {
                self.respond(connection, request: text)
            } else if complete || error != nil || request.count > 65536 {
                connection.cancel()
            } else {
                self.receive(connection, data: request)
            }
        }
    }

    private func localAssetPath(for reference: String) throws -> String {
        guard let url = URL(string: reference),
              url.scheme == "https",
              url.host == "iphone.files.garden" else {
            throw ServerError.invalidManifestAsset(reference)
        }

        let filename = url.lastPathComponent
        guard !filename.isEmpty, filename != ".", filename != "..",
              !filename.contains("/") else {
            throw ServerError.invalidManifestAsset(reference)
        }

        let firmwareRoot = root.appendingPathComponent("firmware", isDirectory: true).standardizedFileURL
        let file = firmwareRoot.appendingPathComponent(filename).standardizedFileURL
        var isDirectory: ObjCBool = false
        guard file.path.hasPrefix(firmwareRoot.path + "/"),
              FileManager.default.fileExists(atPath: file.path, isDirectory: &isDirectory),
              !isDirectory.boolValue else {
            throw ServerError.missingBundledFirmware(filename)
        }
        return "/firmware/\(filename)"
    }

    // Only the response served inside the Mac app is rewritten. The source
    // manifest and the public browser build remain unchanged.
    private func bundledManifest() throws -> Data {
        let manifestURL = root.appendingPathComponent("manifest.json")
        let source = try Data(contentsOf: manifestURL)
        guard var manifest = try JSONSerialization.jsonObject(with: source) as? [String: Any] else {
            throw ServerError.invalidManifest
        }

        func mapReferences(_ value: Any) throws -> Any {
            if let reference = value as? String {
                return try localAssetPath(for: reference)
            }
            if let references = value as? [Any] {
                return try references.map { try mapReferences($0) }
            }
            throw ServerError.invalidManifest
        }

        for field in ["kernel", "devicetree", "rootfs", "snapshot"] {
            guard let value = manifest[field] else {
                throw ServerError.invalidManifest
            }
            manifest[field] = try mapReferences(value)
        }

        for field in ["assetSha256", "assetBytes"] {
            guard let sourceMap = manifest[field] as? [String: Any] else {
                throw ServerError.invalidManifest
            }
            var localMap: [String: Any] = [:]
            for (reference, value) in sourceMap {
                let localPath = try localAssetPath(for: reference)
                guard localMap[localPath] == nil else {
                    throw ServerError.invalidManifest
                }
                localMap[localPath] = value
            }
            manifest[field] = localMap
        }

        return try JSONSerialization.data(withJSONObject: manifest, options: [.sortedKeys])
    }

    private func respond(_ connection: NWConnection, request: String) {
        let first = request.components(separatedBy: "\r\n").first ?? ""
        let parts = first.split(separator: " ", omittingEmptySubsequences: true)
        guard parts.count >= 2 else {
            send(connection, status: "400 Bad Request", mime: "text/plain", body: Data("Bad request".utf8), head: false)
            return
        }

        let method = String(parts[0])
        guard method == "GET" || method == "HEAD" else {
            send(connection, status: "405 Method Not Allowed", mime: "text/plain", body: Data("Method not allowed".utf8), head: false)
            return
        }

        let rawPath = String(parts[1]).components(separatedBy: "?").first ?? "/"
        guard let decoded = rawPath.removingPercentEncoding,
              decoded.hasPrefix("/"),
              !decoded.contains("\0"),
              !decoded.split(separator: "/").contains("..") else {
            send(connection, status: "400 Bad Request", mime: "text/plain", body: Data(), head: method == "HEAD")
            return
        }

        if decoded == "/manifest.json" {
            do {
                let body = try bundledManifest()
                send(connection, status: "200 OK", mime: "application/json", body: body, head: method == "HEAD")
            } catch {
                let message = "Could not prepare bundled iPhone firmware: \(error.localizedDescription)"
                send(connection, status: "500 Internal Server Error", mime: "text/plain", body: Data(message.utf8), head: method == "HEAD")
            }
            return
        }

        let relative = decoded == "/" ? "index.html" : String(decoded.dropFirst())
        let file = root.appendingPathComponent(relative).standardizedFileURL
        guard file.path.hasPrefix(root.path + "/") else {
            send(connection, status: "400 Bad Request", mime: "text/plain", body: Data(), head: method == "HEAD")
            return
        }
        guard let body = try? Data(contentsOf: file) else {
            send(connection, status: "404 Not Found", mime: "text/plain", body: Data("Not found".utf8), head: method == "HEAD")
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
        case "snap", "gz", "bin", "macho": mime = "application/octet-stream"
        default: mime = "application/octet-stream"
        }
        send(connection, status: "200 OK", mime: mime, body: body, head: method == "HEAD")
    }

    private func send(_ connection: NWConnection, status: String, mime: String, body: Data, head: Bool) {
        let header = "HTTP/1.1 \(status)\r\nContent-Type: \(mime)\r\nContent-Length: \(body.count)\r\nConnection: close\r\nCache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\n\r\n"
        var response = Data(header.utf8)
        if !head { response.append(body) }
        connection.send(content: response, completion: .contentProcessed { _ in
            connection.cancel()
        })
    }

    private enum ServerError: LocalizedError {
        case invalidManifest
        case invalidManifestAsset(String)
        case missingBundledFirmware(String)

        var errorDescription: String? {
            switch self {
            case .invalidManifest:
                return "The bundled firmware manifest is invalid."
            case .invalidManifestAsset(let reference):
                return "The firmware manifest contains an unsupported asset URL: \(reference)"
            case .missingBundledFirmware(let filename):
                return "The app bundle is missing firmware/\(filename)."
            }
        }
    }
}
