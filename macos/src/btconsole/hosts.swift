// SPDX-License-Identifier: GPL-2.0-or-later
// ~/.btconsole/hosts, as on Linux and Windows: a line per box, "name key=value ...".
//
//   nanopi   classic=AA:BB:CC:DD:EE:FF channel=22 le=6F1C...-UUID last=l2cap l2cap_ms=310 rfcomm_ms=1150
//
// classic= the box's Bluetooth address (RFCOMM, on channel=, 22 by default); le= the ID CoreBluetooth gives
// it, on this Mac only; profile= a serial adapter's kind; last= the race's last winner (rfcomm, l2cap or
// gatt), and rfcomm_ms= and l2cap_ms= how long each takes to connect; user= and identity=[USER:]FILE (several)
// who logs in, with which key first (Target.identity(for:)). Keys this doesn't know are kept, and so
// is a "# comment". Names compare case-insensitively.
// Also read: lines "name ADDRESS [channel]" here, and ~/.bleconsole/hosts, "name ID [profile]" lines, which
// is never written. An entry here wins; what it lacks comes from there.
import Foundation

let hostsDir = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent(".btconsole")
let hostsFile = hostsDir.appendingPathComponent("hosts")
let bleHostsFile = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent(".bleconsole/hosts")

struct Host {
    var name: String
    var fields: [(key: String, value: String)] = []
    var comment = ""

    subscript(key: String) -> String? {
        get { fields.first { $0.key == key }?.value }
        set {
            if let i = fields.firstIndex(where: { $0.key == key }) {
                if let v = newValue { fields[i].value = v } else { fields.remove(at: i) }
            } else if let v = newValue {
                fields.append((key, v))
            }
        }
    }

    var line: String {
        name.padding(toLength: max(16, name.count), withPad: " ", startingAt: 0) + " "
            + fields.map { "\($0.key)=\($0.value)" }.joined(separator: " ") + (comment.isEmpty ? "" : "    # \(plainName(comment))")
    }
}

func isAddress(_ s: String) -> Bool {
    s.range(of: "^([0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}$", options: .regularExpression) != nil
}

// Address as Linux writes it: AA:BB:CC:DD:EE:FF
func linuxAddress(_ s: String) -> String { s.replacingOccurrences(of: "-", with: ":").uppercased() }

// A line of ~/.btconsole/hosts (BLE false) or ~/.bleconsole/hosts (true); nil for a comment or blank line.
func parseHost<S: StringProtocol>(_ line: S, ble: Bool) -> Host? {
    let parts = String(line).split(separator: "#", maxSplits: 1, omittingEmptySubsequences: false)
    let f = parts[0].split(whereSeparator: { $0 == " " || $0 == "\t" }).map(String.init)
    guard let name = f.first else { return nil }
    var h = Host(name: name)
    if parts.count > 1 { h.comment = parts[1].trimmingCharacters(in: .whitespaces) }
    if f.count > 1 && !f[1].contains("=") {
        if ble {   // name ID [profile]
            guard UUID(uuidString: f[1]) != nil else { return nil }
            h["le"] = f[1].uppercased()
            // a profile found by itself, not one that makes the device a serial adapter: nus is a btconsole box's too
            if f.count > 2, f[2] != "nus", profiles.contains(where: { $0.name == f[2] }) { h["profile"] = f[2] }
        } else {   // name ADDRESS [channel]
            guard isAddress(f[1]) else { return nil }
            h["classic"] = linuxAddress(f[1])
            if f.count > 2, let c = Int(f[2]) { h["channel"] = String(c) }
        }
        return h
    }
    for kv in f.dropFirst() {
        let p = kv.split(separator: "=", maxSplits: 1)
        if p.count == 2 { h.fields.append((String(p[0]), String(p[1]))) }
    }
    return h
}

func readHostsFile(_ url: URL, ble: Bool) -> [Host] {
    guard let text = try? String(contentsOf: url, encoding: .utf8) else { return [] }
    return text.split(whereSeparator: \.isNewline).compactMap { parseHost($0, ble: ble) }   // "\r\n" too
}

// The entries of both files.
func readHosts() -> [Host] {
    var hosts = readHostsFile(hostsFile, ble: false)
    for b in readHostsFile(bleHostsFile, ble: true) {
        if let i = hosts.firstIndex(where: { $0.name.lowercased() == b.name.lowercased() }) {
            for f in b.fields where hosts[i][f.key] == nil { hosts[i][f.key] = f.value }
        } else {
            hosts.append(b)
        }
    }
    return hosts
}

// NAME as saved: whitespace is "-" there
func findHost(_ name: String) -> Host? {
    let n = String(name.map { $0.isWhitespace ? "-" : $0 }).lowercased()
    return readHosts().first { $0.name.lowercased() == n }
}

// Change NAME's entry, or add one (with COMMENT): its line in ~/.btconsole/hosts is replaced, or appended;
// the other lines stay as they are.
func saveHost(_ name: String, comment: String = "", _ change: (inout Host) -> Void) {
    let clean = String(name.map { $0.isWhitespace ? "-" : $0 })
    let text = (try? String(contentsOf: hostsFile, encoding: .utf8)) ?? "# btconsole hosts: name  key=value ...\n"
    var lines = text.replacingOccurrences(of: "\r\n", with: "\n").components(separatedBy: "\n")
    if lines.last == "" { lines.removeLast() }
    let i = lines.firstIndex { parseHost($0, ble: false)?.name.lowercased() == clean.lowercased() }
    var h = findHost(clean) ?? Host(name: clean, comment: comment)
    let before = h.line
    change(&h)
    if i != nil && h.line == before { return }
    if let i = i { lines[i] = h.line } else { lines.append(h.line) }
    try? FileManager.default.createDirectory(at: hostsDir, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    do {
        try (lines.joined(separator: "\n") + "\n").write(to: hostsFile, atomically: true, encoding: .utf8)   // a temp file, renamed
    } catch {
        err("btconsole: \(hostsFile.path): \(error.localizedDescription)\r\n"); return
    }
    if i == nil { err("[btconsole] saved as \"\(h.name)\" in \(hostsFile.path)\r\n") } else { dbg("hosts: \(h.line)") }
}
