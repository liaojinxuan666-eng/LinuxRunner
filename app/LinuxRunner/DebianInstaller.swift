import Foundation
import CryptoKit
import SwiftUI

struct DebianPackage: Decodable, Sendable {
    let Package: String
    let Version: String
    let Architecture: String
    let Filename: String
    let Size: String
    let SHA256: String
}

struct DebianManifest: Decodable, Sendable {
    let schema: Int
    let id: String
    let name: String
    let version: String
    let architecture: String
    let repository: String
    let downloadBytes: Int64
    let installedBytes: Int64
    let packages: [DebianPackage]
    static func load() throws -> Self {
        guard let bundle = Bundle.main.url(forResource: "DebianSupport", withExtension: "bundle") else { throw DebianInstallError.failure("Bundled authenticated Debian manifest is missing.") }
        let data = try Data(contentsOf: bundle.appendingPathComponent("manifest.json"))
        let digest = SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
        let pin = try String(contentsOf: bundle.appendingPathComponent("manifest.sha256")).trimmingCharacters(in: .whitespacesAndNewlines)
        guard digest == pin else { throw DebianInstallError.failure("Debian manifest integrity mismatch.") }
        let manifest = try JSONDecoder().decode(Self.self, from: data)
        guard manifest.schema == 1, manifest.architecture == "arm64", manifest.repository == "https://deb.debian.org/debian/", !manifest.packages.isEmpty,
              manifest.packages.allSatisfy({ $0.Filename.hasPrefix("pool/") && !$0.Filename.split(separator: "/").contains("..") && ["arm64", "all"].contains($0.Architecture) && $0.SHA256.count == 64 && Int64($0.Size) != nil && $0.Package.range(of: "^[a-z0-9][a-z0-9+.-]+$", options: .regularExpression) != nil }) else { throw DebianInstallError.failure("Unsupported Debian manifest.") }
        return manifest
    }
}

enum DebianInstallError: LocalizedError {
    case failure(String)
    var errorDescription: String? { switch self { case .failure(let text): return text } }
}

private final class InstallCancellation: @unchecked Sendable {
    private let lock = NSLock(); private var stopped = false
    func cancel() { lock.lock(); stopped = true; lock.unlock() }
    func check() -> Bool { lock.lock(); defer { lock.unlock() }; return stopped }
}

/// Resolves live Debian 13 (trixie) package metadata from official/mirror
/// Packages.gz indexes so point-release updates never cause HTTP 404 errors,
/// while retaining snapshot.debian.org as an exact fallback for the bundled manifest.
private enum DebianMirrorResolver {
    static let liveMirrors: [String] = [
        "https://deb.debian.org/debian/",
        "https://mirrors.tuna.tsinghua.edu.cn/debian/",
        "https://mirrors.ustc.edu.cn/debian/",
    ]
    static let snapshotMirror = "https://snapshot.debian.org/archive/debian/20260912T075541Z/"

    static func makeSession() -> URLSession {
        let config = URLSessionConfiguration.ephemeral
        config.requestCachePolicy = .reloadIgnoringLocalCacheData
        config.waitsForConnectivity = true
        config.timeoutIntervalForRequest = 45
        config.timeoutIntervalForResource = 600
        config.httpMaximumConnectionsPerHost = 6
        return URLSession(configuration: config)
    }

    /// Decompresses an RFC 1952 gzip payload using Foundation's built-in raw deflate decoder.
    static func gunzip(_ data: Data) throws -> Data {
        let bytes = [UInt8](data)
        guard bytes.count >= 18, bytes[0] == 0x1f, bytes[1] == 0x8b, bytes[2] == 0x08 else {
            throw DebianInstallError.failure("Invalid gzip header in Debian package index.")
        }
        let flags = bytes[3]
        var offset = 10
        if (flags & 0x04) != 0 { // FEXTRA
            guard offset + 2 <= bytes.count else { throw DebianInstallError.failure("Truncated gzip FEXTRA header.") }
            let xlen = Int(bytes[offset]) | (Int(bytes[offset + 1]) << 8)
            offset += 2 + xlen
        }
        if (flags & 0x08) != 0 { // FNAME
            while offset < bytes.count && bytes[offset] != 0 { offset += 1 }
            offset += 1
        }
        if (flags & 0x10) != 0 { // FCOMMENT
            while offset < bytes.count && bytes[offset] != 0 { offset += 1 }
            offset += 1
        }
        if (flags & 0x02) != 0 { // FHCRC
            offset += 2
        }
        guard offset < bytes.count - 8 else {
            throw DebianInstallError.failure("Truncated gzip payload in Debian package index.")
        }
        let rawDeflate = data.subdata(in: offset..<(bytes.count - 8))
        return try (rawDeflate as NSData).decompressed(using: .zlib) as Data
    }

    static func parsePackagesIndex(_ text: String, wanted: Set<String>) -> [String: DebianPackage] {
        var resolved: [String: DebianPackage] = [:]
        var pkg = "", ver = "", arch = "", file = "", size = "", sha = ""
        func flush() {
            guard !pkg.isEmpty, wanted.contains(pkg),
                  file.hasPrefix("pool/"), !file.split(separator: "/").contains(".."),
                  ["arm64", "all"].contains(arch), sha.count == 64, Int64(size) != nil else { return }
            resolved[pkg] = DebianPackage(Package: pkg, Version: ver, Architecture: arch, Filename: file, Size: size, SHA256: sha)
        }
        for line in text.split(separator: "\n", omittingEmptySubsequences: false) {
            if line.isEmpty {
                flush()
                pkg = ""; ver = ""; arch = ""; file = ""; size = ""; sha = ""
                continue
            }
            if line.hasPrefix("Package: ") { pkg = String(line.dropFirst(9)).trimmingCharacters(in: .whitespaces) }
            else if line.hasPrefix("Version: ") { ver = String(line.dropFirst(9)).trimmingCharacters(in: .whitespaces) }
            else if line.hasPrefix("Architecture: ") { arch = String(line.dropFirst(14)).trimmingCharacters(in: .whitespaces) }
            else if line.hasPrefix("Filename: ") { file = String(line.dropFirst(10)).trimmingCharacters(in: .whitespaces) }
            else if line.hasPrefix("Size: ") { size = String(line.dropFirst(6)).trimmingCharacters(in: .whitespaces) }
            else if line.hasPrefix("SHA256: ") { sha = String(line.dropFirst(8)).trimmingCharacters(in: .whitespaces) }
        }
        flush()
        return resolved
    }

    /// Fetches the live trixie arm64 Packages.gz index from the first reachable mirror
    /// and updates package entries whose versions moved forward since the bundled snapshot.
    static func resolvePackages(from manifest: DebianManifest, session: URLSession) async -> (packages: [DebianPackage], mirrors: [String]) {
        let wanted = Set(manifest.packages.map(\.Package))
        for (idx, mirror) in liveMirrors.enumerated() {
            guard let url = URL(string: mirror + "dists/trixie/main/binary-arm64/Packages.gz") else { continue }
            do {
                let (data, response) = try await session.data(from: url)
                guard (response as? HTTPURLResponse)?.statusCode == 200, !data.isEmpty else { continue }
                let plain = try gunzip(data)
                guard let text = String(data: plain, encoding: .utf8) else { continue }
                let liveMap = parsePackagesIndex(text, wanted: wanted)
                // Require high coverage so we never mix mismatched dependency sets.
                guard liveMap.count >= max(1, manifest.packages.count * 9 / 10) else { continue }
                let merged = manifest.packages.map { liveMap[$0.Package] ?? $0 }
                // Put the mirror that answered first at the head of the mirror list.
                var orderedMirrors = [mirror]
                for (i, m) in liveMirrors.enumerated() where i != idx { orderedMirrors.append(m) }
                orderedMirrors.append(snapshotMirror)
                DiagnosticCenter.installer(2, message: "stage=debian_live_index mirror=\(mirror) resolved=\(liveMap.count)/\(manifest.packages.count)")
                return (merged, orderedMirrors)
            } catch {
                DiagnosticCenter.installer(1, message: "stage=debian_live_index mirror=\(mirror) error=\(error.localizedDescription)")
                continue
            }
        }
        // Fallback: use bundled manifest against snapshot.debian.org + live mirrors.
        return (manifest.packages, [snapshotMirror] + liveMirrors)
    }

    static func downloadVerified(_ package: DebianPackage, to destination: URL, mirrors: [String], session: URLSession, cancel: InstallCancellation) async throws {
        var lastError = "no mirror reachable"
        for mirror in mirrors {
            guard let url = URL(string: mirror + package.Filename) else { continue }
            for attempt in 0..<3 {
                try Task.checkCancellation()
                if cancel.check() { throw CancellationError() }
                do {
                    let (download, response) = try await session.download(from: url)
                    defer { try? FileManager.default.removeItem(at: download) }
                    let http = (response as? HTTPURLResponse)?.statusCode ?? -1
                    if http == 404 || http == 403 {
                        lastError = "HTTP \(http) from \(url.host ?? mirror)"
                        break // Try next mirror immediately on 404/403.
                    }
                    guard http == 200 else {
                        lastError = "HTTP \(http) from \(url.host ?? mirror)"
                        if attempt < 2 { try await Task.sleep(nanoseconds: UInt64(1 << attempt) * 500_000_000) }
                        continue
                    }
                    let checked = try DebianInstaller.verification(download, package: package)
                    guard checked.valid else {
                        lastError = "integrity mismatch from \(url.host ?? mirror) (expected \(package.Size) B, got \(checked.size) B)"
                        break // Try next mirror on corrupted/stale file.
                    }
                    try? FileManager.default.removeItem(at: destination)
                    try FileManager.default.moveItem(at: download, to: destination)
                    return
                } catch is CancellationError {
                    throw CancellationError()
                } catch {
                    lastError = error.localizedDescription
                    if attempt < 2 { try await Task.sleep(nanoseconds: UInt64(1 << attempt) * 500_000_000) }
                }
            }
        }
        throw DebianInstallError.failure("Download failed for \(package.Package): \(lastError).")
    }
}

@MainActor final class DebianInstaller: ObservableObject {
    @Published var message = "Debian 13 (trixie) ARM64 · official packages"
    @Published var fraction = 0.0 { didSet { if let longTask { LongTaskCenter.shared.update(longTask, detail: message, fraction: fraction) } } }
    private var longTask: String?
    private func trackLongTask(_ title: String) {
        if running { longTask = LongTaskCenter.shared.begin(title: title, detail: message, userStarted: true) }
        else if let token = longTask { longTask = nil; LongTaskCenter.shared.end(token, success: failure == nil, message: failure ?? message) }
    }
    @Published var running = false { didSet { if running != oldValue { running ? LRRuntimeBridge.beginAwake("debian-install") : LRRuntimeBridge.endAwake("debian-install"); trackLongTask("Installing Debian") } } }
    @Published var failure: String?
    private var operation: Task<Void, Never>?
    private var cancellation = InstallCancellation()
    func cancel() { cancellation.cancel(); operation?.cancel() }
    func install(completion: @escaping (LinuxEnvironment) -> Void) {
        guard !running else { return }; running = true; failure = nil; cancellation = InstallCancellation()
        let token = cancellation
        UserDefaults.standard.set(true, forKey: "InstallerActive")
        operation = Task {
            defer { running = false; UserDefaults.standard.set(false, forKey: "InstallerActive") }
            do {
                let manifest = try DebianManifest.load()
                let base = LRRuntimeBridge.managedStorageURL()
                let available = try base.resourceValues(forKeys: [.volumeAvailableCapacityForImportantUsageKey]).volumeAvailableCapacityForImportantUsage ?? 0
                let required = max(Int64(1024 * 1024 * 1024), manifest.downloadBytes + manifest.installedBytes * 4)
                DiagnosticCenter.installer(2, message: "stage=space_check available_bytes=\(available) required_bytes=\(required) host_page=\(getpagesize()) guest_page=4096 cancelled=\(token.check())")
                guard available >= required else { throw DebianInstallError.failure("At least \(ByteCountFormatter.string(fromByteCount: required, countStyle: .file)) of available storage is required.") }
                let cache = base.appendingPathComponent("downloads/debian-trixie-arm64", isDirectory: true)
                let temporary = base.appendingPathComponent("installer-temporary", isDirectory: true)
                try FileManager.default.createDirectory(at: cache, withIntermediateDirectories: true)
                try FileManager.default.createDirectory(at: temporary, withIntermediateDirectories: true)
                let caseSensitive = try? temporary.resourceValues(forKeys: [.volumeSupportsCaseSensitiveNamesKey]).volumeSupportsCaseSensitiveNames
                DiagnosticCenter.installer(2, message: "stage=paths cache=\(cache.path) output_directory=\(temporary.path) host_case_sensitive=\(String(describing: caseSensitive)) extraction=guest_tar_not_host_paths")
                let root = UUID().uuidString.lowercased()
                let archive = temporary.appendingPathComponent("\(root).tar.gz")
                defer { try? FileManager.default.removeItem(at: archive) }

                let session = DebianMirrorResolver.makeSession()
                defer { session.finishTasksAndInvalidate() }

                message = "Resolving latest Debian 13 (trixie) package index…"
                fraction = 0.02
                let resolved = await DebianMirrorResolver.resolvePackages(from: manifest, session: session)
                let packages = resolved.packages
                let mirrors = resolved.mirrors
                let totalCount = packages.count

                // Download and verify packages with bounded concurrency (5 workers).
                var orderedPaths = Array(repeating: "", count: totalCount)
                var completedCount = 0
                let maxConcurrent = 5
                try await withThrowingTaskGroup(of: (Int, String, String).self) { group in
                    var nextIndex = 0
                    func enqueue(_ index: Int) {
                        let package = packages[index]
                        let destination = cache.appendingPathComponent(package.Package + ".deb")
                        group.addTask {
                            try Task.checkCancellation()
                            if token.check() { throw CancellationError() }
                            let cached = try? DebianInstaller.verification(destination, package: package)
                            if cached?.valid != true {
                                try await DebianMirrorResolver.downloadVerified(package, to: destination, mirrors: mirrors, session: session, cancel: token)
                            }
                            return (index, package.Package, destination.path)
                        }
                    }
                    while nextIndex < min(maxConcurrent, totalCount) {
                        enqueue(nextIndex)
                        nextIndex += 1
                    }
                    while let (index, pkgName, path) = try await group.next() {
                        orderedPaths[index] = path
                        completedCount += 1
                        message = "Downloading/verifying \(pkgName) (\(completedCount)/\(totalCount))"
                        fraction = 0.02 + Double(completedCount) / Double(totalCount) * 0.53
                        if nextIndex < totalCount {
                            enqueue(nextIndex)
                            nextIndex += 1
                        }
                    }
                }
                let paths = orderedPaths

                message = "Assembling verified Debian packages"
                let assemblySpace = try temporary.resourceValues(forKeys: [.volumeAvailableCapacityForImportantUsageKey]).volumeAvailableCapacityForImportantUsage ?? 0
                DiagnosticCenter.installer(2, message: "stage=assemble package_count=\(paths.count) output=\(archive.path) available_bytes=\(assemblySpace) cancelled=\(token.check())")
                try await Task.detached(priority: .utility) {
                    try LRRuntimeBridge.assembleDebianPackages(paths, toArchive: archive, progress: { value in Task { @MainActor in self.fraction = 0.55 + value * 0.2 } }, cancel: { token.check() })
                }.value
                if token.check() { throw CancellationError() }
                message = "Importing isolated Debian filesystem"
                DiagnosticCenter.installer(2, message: "stage=fakefs_import root=\(root) output=\(archive.path) cancelled=\(token.check())")
                let sha = try Self.sha256(archive)
                try await Task.detached(priority: .utility) {
                    try LRRuntimeBridge.importVerifiedEnvironment(archive, root: root, sha256: sha, progress: { value, _ in Task { @MainActor in self.fraction = 0.75 + value * 0.25 } }, cancel: { token.check() })
                }.value
                // Root remains isolated; the running Alpine environment is untouched.
                var environment = LinuxEnvironment(name: "Debian GNU/Linux", rootfsName: root)
                environment.distribution = "Debian GNU/Linux"; environment.distributionID = "debian"; environment.packageManager = "apt"
                environment.rootfsVersion = manifest.version; environment.defaultShell = "/bin/bash"
                environment.installationState = "Imported; package configuration runs on first boot"
                environment.guiAvailability = "Not installed"; environment.desktopAvailability = "Not installed"
                completion(environment)
                message = "Imported. Select Debian for the next launch; package configuration runs automatically."
                fraction = 1
                // Only authenticated, completed installer downloads are removed.
                try? FileManager.default.removeItem(at: cache)
                LRRuntimeBridge.logCategory("INSTALL", event: "Debian verified package import completed")
            } catch {
                failure = error is CancellationError || token.check() ? "Installation cancelled. Verified downloads are retained for retry." : error.localizedDescription
                let ns = error as NSError
                DiagnosticCenter.installer(0, message: "stage=installer_failure domain=\(ns.domain) code=\(ns.code) cancelled=\(token.check()) reason=\(failure ?? error.localizedDescription)")
                DiagnosticCenter.flush()
                LRRuntimeBridge.logCategory("INSTALL", event: failure ?? "Installation failed")
            }
        }
    }
    nonisolated static func sha256(_ url: URL) throws -> String {
        let handle = try FileHandle(forReadingFrom: url); defer { try? handle.close() }
        var hash = SHA256()
        while let data = try handle.read(upToCount: 65536), !data.isEmpty { hash.update(data: data) }
        return hash.finalize().map { String(format: "%02x", $0) }.joined()
    }
    nonisolated static func verification(_ url: URL, package: DebianPackage) throws -> (valid: Bool, size: Int64, sha: String) {
        let info = try url.resourceValues(forKeys: [.isRegularFileKey, .isSymbolicLinkKey, .fileSizeKey])
        let size = Int64(info.fileSize ?? -1)
        guard info.isRegularFile == true, info.isSymbolicLink != true else { return (false, size, "not-regular-file") }
        let hash = try sha256(url)
        return (size == Int64(package.Size) && hash == package.SHA256, size, hash)
    }
}

struct DebianInstallerView: View {
    @StateObject private var installer = DebianInstaller()
    let completion: (LinuxEnvironment) -> Void
    var body: some View {
        List {
            Text("Debian GNU/Linux 13 (trixie) · ARM64")
            Text("Resolves live Debian 13 package indexes with mirror and snapshot fallback, verifying every package's size and SHA-256 checksum. Requires at least 1 GB free space. Alpine remains installed.").font(.footnote)
            Text(installer.message)
            if installer.running { ProgressView(value: installer.fraction); Button("Cancel Installation") { installer.cancel() } }
            else { Button("Install Debian ARM64") { installer.install(completion: completion) } }
            if let failure = installer.failure { Text(failure).foregroundColor(.red) }
            NavigationLink("Export Installer Diagnostics", destination: DeveloperDiagnosticsView())
            Text("Choose Export Full Diagnostic Bundle in diagnostics. It includes a bounded Debian installer log. DEBUG enables per-entry archive tracing.").font(.footnote)
        }.navigationTitle("Install Debian")
    }
}
