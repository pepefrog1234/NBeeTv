// 官方 GitHub 發行包。下載、展開與驗簽可以在背景進行，只有最後交換兩個 bundle 時需要收發閒置。
import Foundation
import CryptoKit
import Darwin

struct UpdateProblem: LocalizedError {
    let message: String
    init(_ message: String) { self.message = message }
    var errorDescription: String? { message }
}

enum MacRelease {
    static let api = URL(string: "https://api.github.com/repos/pepefrog1234/NBeeTv/releases/latest")!
    static let page = URL(string: "https://github.com/pepefrog1234/NBeeTv/releases/latest")!
    static let downloadBase = "https://github.com/pepefrog1234/NBeeTv/releases/download/"
    static let identifier = "tw.hf-nbtv.mac"
    // Developer ID Application 用於已公證的 v0.3.0 與 v0.3.1；即使執行中的開發副本是 ad-hoc，也要驗證更新的簽章。
    static let requirement = #"anchor apple generic and identifier "tw.hf-nbtv.mac" and certificate 1[field.1.2.840.113635.100.6.2.6] exists and certificate leaf[field.1.2.840.113635.100.6.1.13] exists and certificate leaf[subject.OU] = "828724JC93""#
    #if arch(arm64)
    static let arch = "arm64"
    static let cpu = CPU_TYPE_ARM64
    #elseif arch(x86_64)
    static let arch = "x86_64"
    static let cpu = CPU_TYPE_X86_64
    #else
    static let arch = "unsupported"
    static let cpu: Int32 = 0
    #endif

    struct Item {
        let version: String
        let url: URL
        let digest: String
        let size: Int64
    }

    private struct Reply: Decodable {
        struct Asset: Decodable {
            let name: String
            let state: String
            let size: Int64
            let digest: String?
            let browser_download_url: String
        }
        let tag_name: String
        let draft: Bool
        let prerelease: Bool
        let assets: [Asset]
    }

    static func version(_ string: String) -> [Int]? {
        let parts = string.split(separator: ".", omittingEmptySubsequences: false)
        guard parts.count == 3 else { return nil }
        let values = parts.compactMap { Int($0) }
        guard values.count == 3 && values.allSatisfy({ $0 >= 0 }) &&
                values.map(String.init).joined(separator: ".") == string else { return nil }
        return values
    }

    static func newer(_ data: Data, than current: String) throws -> Item? {
        guard let here = version(current) else { throw UpdateProblem(L("無法辨識目前的版本。")) }
        let reply = try JSONDecoder().decode(Reply.self, from: data)
        guard !reply.draft, !reply.prerelease, reply.tag_name.hasPrefix("v") else { return nil }
        let number = String(reply.tag_name.dropFirst())
        guard let next = version(number), here.lexicographicallyPrecedes(next) else { return nil }
        let filename = "NBeeTv-\(number)-macos-\(arch)-app.zip"
        let expected = downloadBase + reply.tag_name + "/" + filename
        let matches = reply.assets.filter { $0.name == filename }
        guard matches.count == 1, let asset = matches.first, asset.state == "uploaded",
              asset.browser_download_url == expected, let url = URL(string: expected),
              asset.size > 0, let hash = asset.digest, hash.hasPrefix("sha256:"),
              hash.dropFirst(7).count == 64, hash.dropFirst(7).utf8.allSatisfy({ (48...57).contains($0) || (97...102).contains($0) }) else {
            throw UpdateProblem(L("這個版本沒有可驗證、適用於目前處理器的 Mac 更新包。"))
        }
        return Item(version: number, url: url, digest: String(hash.dropFirst(7)), size: asset.size)
    }

    static func validateHTTP(_ response: URLResponse) throws {
        guard let http = response as? HTTPURLResponse, http.statusCode == 200, http.url?.scheme == "https" else {
            throw UpdateProblem(L("GitHub 沒有傳回預期的檔案。請稍後再試。"))
        }
    }

    static func check(_ current: String) async throws -> Item? {
        var request = URLRequest(url: api, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 20)
        request.setValue("application/vnd.github+json", forHTTPHeaderField: "Accept")
        let (data, response) = try await URLSession.shared.data(for: request)
        try validateHTTP(response)
        return try newer(data, than: current)
    }

    static func validateArchive(_ url: URL, item: Item) throws {
        let file = try FileHandle(forReadingFrom: url)
        defer { try? file.close() }
        var hash = SHA256()
        var size: Int64 = 0
        while let data = try file.read(upToCount: 1 << 20), !data.isEmpty {
            size += Int64(data.count)
            hash.update(data: data)
        }
        let actual = hash.finalize().map { String(format: "%02x", $0) }.joined()
        guard size == item.size && actual == item.digest else {
            throw UpdateProblem(L("下載檔的大小或 SHA-256 與官方紀錄不符。"))
        }
    }

    static func process(_ path: String, _ args: [String], failure: String) throws {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: path)
        process.arguments = args
        process.standardOutput = FileHandle.nullDevice
        process.standardError = FileHandle.nullDevice
        try process.run()
        process.waitUntilExit()
        guard process.terminationStatus == 0 else {
            throw UpdateProblem(failure)
        }
    }

    static func verifyBundle(_ app: URL, version: String) throws {
        // 用新的 plist 讀磁碟，避免 Bundle 的快取把交換前的版本帶過來。
        let plist = try Data(contentsOf: app.appendingPathComponent("Contents/Info.plist"))
        let info = try PropertyListSerialization.propertyList(from: plist, format: nil) as? [String: Any]
        guard info?["CFBundleIdentifier"] as? String == identifier, info?["CFBundleShortVersionString"] as? String == version,
              info?["CFBundleVersion"] as? String == version, info?["CFBundleExecutable"] as? String == "NBTV",
              Bundle(url: app)?.executableArchitectures?.contains(NSNumber(value: cpu)) == true else {
            throw UpdateProblem(L("更新包的 App 識別碼、版本或處理器不符。"))
        }
        try process("/usr/bin/codesign", ["--verify", "--deep", "--strict", "--all-architectures", "-R=" + requirement, app.path],
                    failure: L("更新包的 Apple 簽章無效，或簽署團隊與官方版本不符。"))
    }
}

struct UpdateLocation {
    let target: URL
    let relocated: Bool

    static func choose(for source: URL, version: String, userApps: URL? = nil) throws -> Self {
        let fm = FileManager.default
        let dir = source.deletingLastPathComponent()
        let readOnly = (try? dir.resourceValues(forKeys: [.volumeIsReadOnlyKey]).volumeIsReadOnly) == true
        if !source.path.contains("/AppTranslocation/"), !readOnly, fm.isWritableFile(atPath: dir.path) {
            return Self(target: source, relocated: false)
        }
        let applications = userApps ?? fm.homeDirectoryForCurrentUser.appendingPathComponent("Applications", isDirectory: true)
        // 不覆蓋使用者放在相同位置的無關檔案；也不降級已裝好的正式 App。
        for i in 0..<100 {
            let name = i == 0 ? "NBTV.app" : (i == 1 ? "NBeeTV.app" : "NBeeTV \(i).app")
            let candidate = applications.appendingPathComponent(name, isDirectory: true)
            var old = stat()
            if lstat(candidate.path, &old) != 0 {
                if errno == ENOENT { return Self(target: candidate, relocated: true) }
                throw UpdateProblem(L("無法讀取使用者的應用程式資料夾。"))
            }
            if old.st_mode & S_IFMT == S_IFDIR, canReplaceOfficial(candidate, with: version) {
                return Self(target: candidate, relocated: true)
            }
        }
        throw UpdateProblem(L("找不到可安全安裝更新的位置。"))
    }

    static func canReplaceOfficial(_ target: URL, with version: String) -> Bool {
        guard let data = try? Data(contentsOf: target.appendingPathComponent("Contents/Info.plist")),
              let info = (try? PropertyListSerialization.propertyList(from: data, format: nil)) as? [String: Any],
              let installed = info["CFBundleShortVersionString"] as? String,
              let a = MacRelease.version(installed), let b = MacRelease.version(version), !b.lexicographicallyPrecedes(a) else { return false }
        do { try MacRelease.verifyBundle(target, version: installed); return true } catch { return false }
    }
}

final class StagedMacUpdate {
    let directory: URL
    let app: URL
    let target: URL
    let source: URL
    private let original: stat?
    private let files = FileManager.default

    init(location: UpdateLocation, source: URL, version: String) throws {
        self.source = source.standardizedFileURL
        target = location.target.standardizedFileURL
        let parent = target.deletingLastPathComponent()
        if location.relocated { try files.createDirectory(at: parent, withIntermediateDirectories: true) }
        var old = stat()
        if lstat(target.path, &old) == 0 {
            guard old.st_mode & S_IFMT == S_IFDIR,
                  !location.relocated || UpdateLocation.canReplaceOfficial(target, with: version) else {
                throw UpdateProblem(L("安裝位置已有其他檔案。請重新檢查更新。"))
            }
            original = old
        } else {
            guard errno == ENOENT, location.relocated else { throw UpdateProblem(L("磁碟上的 App 已變更，請重新啟動後檢查更新。")) }
            original = nil
        }
        directory = parent.appendingPathComponent(".NBeeTv-update-" + UUID().uuidString, isDirectory: true)
        app = directory.appendingPathComponent("NBTV.app", isDirectory: true)
        do {
            try files.createDirectory(at: directory, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
        } catch {
            throw UpdateProblem(L("無法寫入 App 所在的資料夾。請把 App 移到可寫入的位置，或從發佈頁下載。"))
        }
    }

    func discard() {
        var stored = stat()
        if let original, lstat(app.path, &stored) == 0, stored.st_dev == original.st_dev, stored.st_ino == original.st_ino { return }
        try? files.removeItem(at: directory)
    }

    func download(_ item: MacRelease.Item) async throws {
        let (archive, response) = try await URLSession.shared.download(from: item.url)
        defer { try? FileManager.default.removeItem(at: archive) }
        try MacRelease.validateHTTP(response)
        try prepare(item, archive: archive)
    }

    func prepare(_ item: MacRelease.Item, archive: URL) throws {
        try MacRelease.validateArchive(archive, item: item)
        try MacRelease.process("/usr/bin/ditto", ["-x", "-k", archive.path, directory.path], failure: L("無法解開更新包。請重新下載。"))
        try MacRelease.verifyBundle(app, version: item.version)
        // 第一次另裝時，原 bundle 可能在舊程序結束後跟著 AppTranslocation 卸載。
        // 在退出前保留真正執行中的舊版，成功開新版後幫手才會清掉它。
        if original == nil {
            let backup = directory.appendingPathComponent("Previous.app", isDirectory: true)
            try files.copyItem(at: source, to: backup)
            guard files.isExecutableFile(atPath: backup.appendingPathComponent("Contents/MacOS/NBTV").path) else {
                throw UpdateProblem(L("無法建立可啟動的舊版備份，更新已停止。"))
            }
        }
    }

    // 只從私有暫存目錄中的舊版副本執行；目的地只能是它上兩層目錄裡、先前選定的 App。
    // 回傳要重新開啟的舊版路徑。若別的檔案搶先佔用安裝位置，直接開暫存副本。
    static func recoverFirstInstall(_ target: URL, installedObject: String) -> URL? {
        let backup = Bundle.main.bundleURL.standardizedFileURL
        let stage = backup.deletingLastPathComponent()
        let prefix = ".NBeeTv-update-"
        guard backup.lastPathComponent == "Previous.app", stage.lastPathComponent.hasPrefix(prefix),
              UUID(uuidString: String(stage.lastPathComponent.dropFirst(prefix.count))) != nil,
              target.deletingLastPathComponent().standardizedFileURL.path == stage.deletingLastPathComponent().path,
              target.pathExtension == "app" else { return nil }
        func identity(_ url: URL) -> String? {
            var value = stat()
            guard lstat(url.path, &value) == 0 else { return nil }
            return "\(value.st_dev):\(value.st_ino)"
        }
        if let occupant = identity(target) {
            guard occupant == installedObject else { return backup }
            let failed = stage.appendingPathComponent("failed.app")
            guard renamex_np(target.path, failed.path, UInt32(RENAME_EXCL)) == 0 else { return backup }
            // 名稱可能在檢查與移動之間被換過。保留意外遇到的檔案，不覆寫新的目的地。
            guard identity(failed) == installedObject else {
                _ = renamex_np(failed.path, target.path, UInt32(RENAME_EXCL))
                return backup
            }
        }
        return renamex_np(backup.path, target.path, UInt32(RENAME_EXCL)) == 0 ? target : backup
    }

    func swap() throws {
        if let original {
            var now = stat()
            guard lstat(target.path, &now) == 0, now.st_dev == original.st_dev, now.st_ino == original.st_ino else {
                throw UpdateProblem(L("磁碟上的 App 已變更，請重新啟動後檢查更新。"))
            }
        }
        let flag = original == nil ? RENAME_EXCL : RENAME_SWAP
        guard renamex_np(app.path, target.path, UInt32(flag)) == 0 else {
            throw UpdateProblem(L("無法替換磁碟上的 App。請確認所在資料夾可寫入。"))
        }
    }

    // 先啟動等候舊程序退出的幫手，再原子交換。交換失敗時不送 go，幫手就直接退出。
    // 管線一直保留到程序退出（applicationWillTerminate 會先正常釋放 PTT 與裝置）。
    func install(launcher: String = "/usr/bin/open") throws -> FileHandle {
        var candidate = stat()
        guard lstat(app.path, &candidate) == 0 else { throw UpdateProblem(L("無法解開更新包。請重新下載。")) }
        let object = "\(candidate.st_dev):\(candidate.st_ino)"
        let pipe = Pipe()
        let helper = Process()
        helper.executableURL = URL(fileURLWithPath: "/bin/sh")
        helper.arguments = ["-c", Self.relaunch, "NBeeTv-update", target.path, directory.path, launcher, source.path, original == nil ? "new" : "swap", object]
        helper.standardInput = pipe
        helper.standardOutput = FileHandle.nullDevice
        helper.standardError = FileHandle.nullDevice
        try helper.run()
        do {
            try swap()
            // 子程序在交換前已啟動；寫入失敗時把舊 bundle 原子換回。
            do { try pipe.fileHandleForWriting.write(contentsOf: Data("go\n".utf8)) }
            catch {
                let rollback = original == nil ? renamex_np(target.path, app.path, UInt32(RENAME_EXCL)) : renamex_np(app.path, target.path, UInt32(RENAME_SWAP))
                guard rollback == 0 else {
                    throw UpdateProblem(L("無法自動復原。原有 App 位於 %@。", app.path))
                }
                throw error
            }
        } catch {
            try? pipe.fileHandleForWriting.close()
            throw error
        }
        return pipe.fileHandleForWriting
    }

    private static let relaunch = #"""
    IFS= read -r command && [ "$command" = go ] || exit 0
    /bin/cat >/dev/null
    if [ "$(/usr/bin/stat -f '%d:%i' "$1")" = "$6" ] && "$3" -n "$1"; then
        /bin/rm -rf "$2"
    elif [ "$5" = new ]; then
        saved="$2/Previous.app"
        restored=$("$saved/Contents/MacOS/NBTV" --recover-first-update "$1" "$6") || restored="$saved"
        "$3" -n "$restored" --args --update-restored
    elif [ "$(/usr/bin/stat -f '%d:%i' "$1")" = "$6" ] && /bin/mv "$1" "$2/failed.app"; then
        if ! /bin/mv -n "$2/NBTV.app" "$1"; then
            /bin/mv -n "$2/failed.app" "$1"
            exit 1
        fi
        "$3" -n "$4" --args --update-restored || "$3" -n "$1" --args --update-restored
    fi
    """#
}
