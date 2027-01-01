// SPDX-License-Identifier: GPL-3.0-or-later
import Darwin
import Foundation

/// The databases the bootstrap's programs look accounts and passwords up in,
/// which pwd_mkdb makes from master.passwd. iDroid's app tells by the same
/// times whether a password it wrote is in effect (BootstrapAccounts.java).
struct GuestBootstrapAccounts {
    enum State {
        /// No master.passwd yet: a package brings it.
        case absent
        case current
        /// A database was never made.
        case incomplete
        /// A database is older than master.passwd, or passwd disagrees with
        /// master.passwd on account fields, so the databases may be stale.
        case outdated
    }

    private struct Entry: Equatable {
        let name: String
        let uid: UInt32
        let gid: UInt32
        let gecos: String
        let home: String
        let shell: String
    }

    private static let databases = ["pwd.db", "spwd.db"]
    private let etc: String

    init(root: String) {
        etc = root + "/etc/"
    }

    func state() throws -> State {
        guard let master = try modified("master.passwd") else { return .absent }
        let made = try Self.databases.map { try modified($0) }
        if made.contains(where: { $0.map { Self.earlier($0, master) } ?? false }) {
            return .outdated
        }
        if made.contains(where: { $0 == nil }) {
            return .incomplete
        }
        return entriesMatch() ? .current : .outdated
    }

    /// Runs pwd_mkdb, and gives the databases the time of the master.passwd it
    /// started from. Not of the one there afterwards: the app may have written
    /// another meanwhile, which is then the newer one, whatever the clock says.
    func rebuild(_ makeDatabases: () throws -> Void) throws {
        let source = try modified("master.passwd")
        try makeDatabases()
        guard let source else { return }
        for name in Self.databases where try modified(name) != nil {
            guard utimensat(AT_FDCWD, etc + name, [source, source], 0) == 0 else { throw failure(name) }
        }
    }

    /// The jobs of `plists` that may start. A server that asks for a password
    /// would take the one from before a change that is not in the databases.
    func startable(_ plists: [String]) -> [String] {
        // Where the state cannot be told, it is not known to be current.
        guard (try? state()) ?? .outdated == .outdated else { return plists }
        return plists.filter { name in !["ssh", "dropbear"].contains { name.lowercased().contains($0) } }
    }

    private static func earlier(_ a: timespec, _ b: timespec) -> Bool {
        (a.tv_sec, a.tv_nsec) < (b.tv_sec, b.tv_nsec)
    }

    /// Compares the six fields `pwd_mkdb -p` copies from `master.passwd` into
    /// `passwd` (skipping the password field, comments, and blank lines).
    /// Catches drift written while the guest clock lagged behind existing
    /// databases without linking Berkeley DB.
    private func entriesMatch() -> Bool {
        guard let masterData = try? Data(contentsOf: URL(fileURLWithPath: etc + "master.passwd")),
              let masterText = String(bytes: masterData, encoding: .isoLatin1)
        else {
            return false
        }
        let masterEntries = Self.parseMaster(masterText)
        guard let passwdData = try? Data(contentsOf: URL(fileURLWithPath: etc + "passwd")),
              let passwdText = String(bytes: passwdData, encoding: .isoLatin1)
        else {
            return masterEntries.isEmpty
        }
        return masterEntries == Self.parsePasswd(passwdText)
    }

    private static func parseMaster(_ text: String) -> [Entry] {
        accountLines(in: text).compactMap { line in
            let fields = line.components(separatedBy: ":")
            guard fields.count == 10,
                  let uid = parseID(fields[2]),
                  let gid = parseID(fields[3])
            else { return nil }
            return Entry(
                name: fields[0],
                uid: uid,
                gid: gid,
                gecos: fields[7],
                home: fields[8],
                shell: fields[9]
            )
        }
    }

    private static func parsePasswd(_ text: String) -> [Entry] {
        accountLines(in: text).compactMap { line in
            let fields = line.components(separatedBy: ":")
            guard fields.count == 7,
                  let uid = parseID(fields[2]),
                  let gid = parseID(fields[3])
            else { return nil }
            return Entry(
                name: fields[0],
                uid: uid,
                gid: gid,
                gecos: fields[4],
                home: fields[5],
                shell: fields[6]
            )
        }
    }

    private static func accountLines(in text: String) -> [String] {
        text.components(separatedBy: "\n").compactMap { raw in
            let line = raw.hasSuffix("\r") ? String(raw.dropLast()) : raw
            guard !line.isEmpty, !line.hasPrefix("#") else { return nil }
            return line
        }
    }

    private static func parseID(_ text: String) -> UInt32? {
        if text.isEmpty {
            return 0
        }
        if let unsigned = UInt32(text) {
            return unsigned
        }
        if let signed = Int32(text) {
            return UInt32(bitPattern: signed)
        }
        return nil
    }

    private func modified(_ name: String) throws -> timespec? {
        var info = stat()
        guard lstat(etc + name, &info) == 0 else {
            if errno == ENOENT { return nil }
            throw failure(name)
        }
        return info.st_mtimespec
    }

    private func failure(_ name: String) -> any Error {
        GuestAPIError.operationFailed("\(etc)\(name): \(String(cString: strerror(errno)))")
    }
}
