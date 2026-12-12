// SPDX-License-Identifier: GPL-2.0-or-later
// bleconsole for macOS: connect to a BLE serial adapter (an Airconsole, an HM-10, anything with a Nordic
// UART Service, ...) or to a "bleconsole serve" box, and use it as a terminal.
//
//   bleconsole [options] NAME|ID          interactive; "~." at the start of a line quits
//   bleconsole scan [-a] [-t SECONDS]     BLE serial adapters in range (-a: every device)
//   bleconsole ping [-c N] NAME|ID        is a bleconsole server there? (no login; see src/session.c)
//   bleconsole --list | --profiles | --version
//
// macOS doesn't show a BLE device's address: CoreBluetooth gives each a UUID of its own, valid on this Mac
// only. ~/.bleconsole/hosts therefore holds "name ID [profile]" lines here, where Linux has addresses. A name
// that isn't in it is looked for in a scan, by the name the device advertises, and saved.
//
// The profiles (which service, which characteristic to write to, which notifies) are those of
// src/ble-profiles.inc; keep the two in step. Terminal size and "~." work as in btconsole.swift.
// Bluetooth access needs NSBluetoothAlwaysUsageDescription, so bleconsole.plist is linked into the binary;
// macOS asks once per terminal app. Pairing, where a device wants it, is macOS's own dialog.
// Build: make bleconsole (see Makefile). BLECONSOLE_DEBUG=1 traces.
import CoreBluetooth
import Foundation

setvbuf(stdout, nil, _IONBF, 0)

struct Profile {
    let name: String, service: CBUUID, write: CBUUID, notify: CBUUID
    var telnet = false, writeWithResponse = false, chunk20 = false
    let what: String
}

let profiles: [Profile] = [
    Profile(name: "nus", service: CBUUID(string: "6E400001-B5A3-F393-E0A9-E50E24DCCA9E"),
            write: CBUUID(string: "6E400002-B5A3-F393-E0A9-E50E24DCCA9E"),
            notify: CBUUID(string: "6E400003-B5A3-F393-E0A9-E50E24DCCA9E"),
            what: "Nordic UART Service: bleconsole serve, nRF5x, Adafruit Bluefruit, many others"),
    Profile(name: "airconsole", service: CBUUID(string: "0F1E4B13-16D2-4396-BF25-000000000000"),
            write: CBUUID(string: "0F1E4B13-16D2-4396-BF25-000000000001"),
            notify: CBUUID(string: "0F1E4B13-16D2-4396-BF25-000000000001"),
            telnet: true, writeWithResponse: true, chunk20: true, what: "Get Console Airconsole (LE, 2.0, Mini, TS)"),
    Profile(name: "microchip", service: CBUUID(string: "49535343-FE7D-4AE5-8FA9-9FAFD205E455"),
            write: CBUUID(string: "49535343-8841-43F4-A8D4-ECBE34729BB3"),
            notify: CBUUID(string: "49535343-1E4D-4BD9-BA61-23C647249616"),
            what: "Microchip/ISSC Transparent UART: RN4870/71, BM70/71"),
    Profile(name: "hm10", service: CBUUID(string: "FFE0"), write: CBUUID(string: "FFE1"), notify: CBUUID(string: "FFE1"),
            what: "HM-10, CC254x, JDY-08 and their clones (DSD TECH)"),
    Profile(name: "jdy33", service: CBUUID(string: "FFE0"), write: CBUUID(string: "FFE2"), notify: CBUUID(string: "FFE1"),
            what: "JDY-33"),
    Profile(name: "feasycom", service: CBUUID(string: "FFF0"), write: CBUUID(string: "FFF2"), notify: CBUUID(string: "FFF1"),
            what: "Feasycom modules"),
    Profile(name: "ublox", service: CBUUID(string: "2456E1B9-26E2-8F83-E744-F34F01E9D701"),
            write: CBUUID(string: "2456E1B9-26E2-8F83-E744-F34F01E9D703"),
            notify: CBUUID(string: "2456E1B9-26E2-8F83-E744-F34F01E9D703"),
            what: "u-blox Serial Port Service, without credits"),
    Profile(name: "laird", service: CBUUID(string: "569A1101-B87F-490C-92CB-11BA5EA5167C"),
            write: CBUUID(string: "569A2001-B87F-490C-92CB-11BA5EA5167C"),
            notify: CBUUID(string: "569A2000-B87F-490C-92CB-11BA5EA5167C"),
            what: "Laird/Ezurio Virtual Serial Port"),
    Profile(name: "ti", service: CBUUID(string: "F000C0E0-0451-4000-B000-000000000000"),
            write: CBUUID(string: "F000C0E1-0451-4000-B000-000000000000"),
            notify: CBUUID(string: "F000C0E1-0451-4000-B000-000000000000"),
            what: "TI Serial Port Service (UART-BLE bridge)"),
    Profile(name: "esp", service: CBUUID(string: "ABF0"), write: CBUUID(string: "ABF1"), notify: CBUUID(string: "ABF2"),
            what: "Espressif ble_spp_server example"),
]

func err(_ s: String) { FileHandle.standardError.write(s.data(using: .utf8)!) }
func fail(_ msg: String, _ code: Int32 = 2) -> Never { restoreTerminal(); err(msg + "\n"); exit(code) }
let verbose = ProcessInfo.processInfo.environment["BLECONSOLE_DEBUG"] != nil
func dbg(_ m: String) { if verbose { err("[bleconsole] \(m)\r\n") } }

// ---- CSI sequences in the server's output (as macos/btconsole.swift and src/term.c) ----

struct CSI { var priv: UInt8 = 0; var inter = false; var params: [Int] = []; var final: UInt8 = 0 }

final class CSIScanner {
    var buf: [UInt8] = []
    let onSequence: (CSI) -> Bool   // true: swallow it

    init(_ f: @escaping (CSI) -> Bool) { onSequence = f }

    func feed(_ input: [UInt8]) -> [UInt8] {
        var out: [UInt8] = []
        out.reserveCapacity(input.count + buf.count)
        var i = 0
        while i < input.count {
            let b = input[i]
            if buf.isEmpty {
                if b == 0x1b { buf.append(b) } else { out.append(b) }
            } else if buf.count == 1 {
                guard b == UInt8(ascii: "[") else { out += buf; buf = []; continue }   // this byte again
                buf.append(b)
            } else if b >= 0x20 && b <= 0x3f {
                if buf.count == 40 { out += buf; buf = []; out.append(b) } else { buf.append(b) }
            } else if b >= 0x40 && b <= 0x7e {
                if !onSequence(parse(final: b)) { out += buf; out.append(b) }
                buf = []
            } else {
                out += buf; buf = []; continue   // not a sequence after all; this byte again
            }
            i += 1
        }
        return out
    }

    func flush() -> [UInt8] { defer { buf = [] }; return buf }

    private func parse(final: UInt8) -> CSI {
        var c = CSI(), i = 2, cur = -1
        c.final = final
        if i < buf.count && buf[i] >= 0x3c && buf[i] <= 0x3f { c.priv = buf[i]; i += 1 }
        while i < buf.count {
            let x = buf[i]
            if x >= 0x30 && x <= 0x39 { cur = min(max(cur, 0) * 10 + Int(x - 0x30), 99999) }
            else if x == 0x3b || x == 0x3a { c.params.append(max(cur, 0)); cur = -1 }
            else if x >= 0x20 && x <= 0x2f { c.inter = true }
            i += 1
        }
        if cur >= 0 { c.params.append(cur) }
        return c
    }
}

func sizeReport(_ kind: Int) -> [UInt8]? {
    var ws = winsize()
    guard ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0, ws.ws_row > 0, ws.ws_col > 0 else { return nil }
    let s = kind == 48 ? "\u{1b}[48;\(ws.ws_row);\(ws.ws_col);\(ws.ws_ypixel);\(ws.ws_xpixel)t"
                       : "\u{1b}[8;\(ws.ws_row);\(ws.ws_col)t"
    return Array(s.utf8)
}

// ---- Telnet with RFC 2217, for the Airconsole (as src/telnet.c) ----

final class Telnet {
    let IAC: UInt8 = 255, DONT: UInt8 = 254, DO: UInt8 = 253, WONT: UInt8 = 252, WILL: UInt8 = 251, SB: UInt8 = 250, SE: UInt8 = 240
    var state = 0, cmd: UInt8 = 0
    var us = [UInt8](repeating: 0, count: 256), them = [UInt8](repeating: 0, count: 256)   // 1 asked, 2 agreed

    func wanted(_ o: UInt8) -> Bool { o == 0 || o == 3 || o == 44 }   // binary, suppress go-ahead, com port

    func comport(_ what: UInt8, _ v: [UInt8]) -> [UInt8] {
        var o: [UInt8] = [IAC, SB, 44, what]
        for b in v { if b == IAC { o.append(IAC) }; o.append(b) }
        return o + [IAC, SE]
    }

    func start(baud: Int) -> [UInt8] {
        var o: [UInt8] = [IAC, WILL, 0, IAC, DO, 0, IAC, WILL, 3, IAC, DO, 3, IAC, WILL, 44]
        us[0] = 1; them[0] = 1; us[3] = 1; them[3] = 1; us[44] = 1
        if baud > 0 {
            o += comport(1, [UInt8((baud >> 24) & 0xff), UInt8((baud >> 16) & 0xff), UInt8((baud >> 8) & 0xff), UInt8(baud & 0xff)])
            o += comport(2, [8]) + comport(3, [1]) + comport(4, [1])   // 8 data bits, no parity, 1 stop bit
        }
        return o
    }

    func encode(_ input: [UInt8]) -> [UInt8] {
        var o: [UInt8] = []
        for b in input {
            o.append(b)
            if b == IAC { o.append(IAC) } else if b == 13 && us[0] != 2 { o.append(0) }
        }
        return o
    }

    // The data in INPUT, and what to answer to the far end's negotiation.
    func decode(_ input: [UInt8]) -> (data: [UInt8], reply: [UInt8]) {
        var o: [UInt8] = [], r: [UInt8] = []
        for c in input {
            switch state {
            case 0: if c == IAC { state = 1 } else { o.append(c) }
            case 1:
                if c == IAC { o.append(c); state = 0 } else if c >= WILL { cmd = c; state = 2 } else { state = c == SB ? 3 : 0 }
            case 2:
                let i = Int(c)
                if cmd == DO || cmd == DONT {
                    if us[i] == 1 { us[i] = cmd == DO ? 2 : 0 }
                    else if cmd == DO && us[i] != 2 { r += [IAC, wanted(c) ? WILL : WONT, c]; us[i] = wanted(c) ? 2 : 0 }
                    else if cmd == DONT && us[i] != 0 { r += [IAC, WONT, c]; us[i] = 0 }
                } else {
                    if them[i] == 1 { them[i] = cmd == WILL ? 2 : 0 }
                    else if cmd == WILL && them[i] != 2 { r += [IAC, wanted(c) ? DO : DONT, c]; them[i] = wanted(c) ? 2 : 0 }
                    else if cmd == WONT && them[i] != 0 { r += [IAC, DONT, c]; them[i] = 0 }
                }
                state = 0
            case 3: if c == IAC { state = 4 }
            default: state = c == SE ? 0 : 3
            }
        }
        return (o, r)
    }
}

// ---- ~/.bleconsole/hosts: "name ID [profile]" ----

let bleDir = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent(".bleconsole")
let hostsFile = bleDir.appendingPathComponent("hosts")

func readHosts() -> [(name: String, id: UUID, profile: String?)] {
    guard let text = try? String(contentsOf: hostsFile, encoding: .utf8) else { return [] }
    return text.split(separator: "\n").compactMap { line in
        let f = line.split(separator: "#", maxSplits: 1, omittingEmptySubsequences: false)[0]
            .split(whereSeparator: { $0 == " " || $0 == "\t" }).map(String.init)
        guard f.count >= 2, let id = UUID(uuidString: f[1]) else { return nil }
        return (f[0], id, f.count > 2 ? f[2] : nil)
    }
}

func saveHost(_ name: String, _ id: UUID, _ profile: String, comment: String) {
    let clean = String(name.map { $0.isWhitespace ? "-" : $0 })
    try? FileManager.default.createDirectory(at: bleDir, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    var text = (try? String(contentsOf: hostsFile, encoding: .utf8)) ?? """
        # bleconsole hosts: name  ID  [profile]
        # "bleconsole NAME" connects to the device macOS knows as ID. A name found in a scan is added here.

        """
    text += "\(clean.padding(toLength: max(16, clean.count), withPad: " ", startingAt: 0)) \(id.uuidString) \(profile)    # \(comment)\n"
    try? text.write(to: hostsFile, atomically: true, encoding: .utf8)
    err("[bleconsole] saved as \"\(clean)\" in \(hostsFile.path)\r\n")
}

// ---- the terminal ----

var savedTermios = termios()
var termiosSaved = false
func restoreTerminal() { if termiosSaved { tcsetattr(STDIN_FILENO, TCSANOW, &savedTermios); termiosSaved = false } }
// Killed (kill, the terminal closing): the terminal back as it was first, then the signal's own end.
// Raw mode makes ^C a key for the far end, so these come from outside. tcsetattr is safe in a handler.
func restoreTerminalOnSignals() {
    for sig in [SIGTERM, SIGHUP, SIGINT, SIGQUIT] {
        signal(sig) { s in
            if termiosSaved { tcsetattr(STDIN_FILENO, TCSANOW, &savedTermios) }
            signal(s, SIG_DFL)
            raise(s)
        }
    }
}
var winchSource: DispatchSourceSignal?

let progName = "bleconsole"

// ---- how the link is protected: as src/link.c (keep the two in step) ----
// The server reports it, first thing in a session and in the pong: ESC ] btconsole;link k=v ... BEL. This client
// takes it out of the output, and warns, loudly, when the link isn't encrypted or only weakly.
struct LinkInfo { var le = -1, encrypted = -1, sc = -1, mitm = -1, keysize = 0 }
enum LinkVerdict: Int { case good = 0, weak, none, unsure }

func parseLink(_ s: String) -> LinkInfo {
    var kv: [String: String] = [:]
    for f in s.split(separator: " ") { let p = f.split(separator: "=", maxSplits: 1); if p.count == 2 { kv[String(p[0])] = String(p[1]) } }
    var li = LinkInfo()
    if let v = kv["link"] { li.le = v == "le" ? 1 : v == "classic" ? 0 : -1 }
    if let v = kv["encryption"] { li.encrypted = v == "none" ? 0 : v == "?" ? -1 : 1; li.sc = v == "sc" ? 1 : v == "legacy" ? 0 : -1 }
    if let v = kv["keysize"] { li.keysize = Int(v) ?? 0 }
    if let v = kv["mitm"] { li.mitm = v == "yes" ? 1 : v == "no" ? 0 : -1 }
    return li
}

// What we saw ourselves, completed by the server's report, as link_merge in src/linkreport.c: what we know
// stands, and "not encrypted" from either side is the answer.
func linkMerge(_ ours: LinkInfo, _ theirs: LinkInfo) -> LinkInfo {
    var li = ours
    if li.le < 0 { li.le = theirs.le }
    if li.encrypted < 0 || theirs.encrypted == 0 { li.encrypted = li.encrypted == 0 ? 0 : theirs.encrypted }
    if li.sc < 0 { li.sc = theirs.sc }
    if li.mitm < 0 { li.mitm = theirs.mitm }
    if theirs.keysize > 0 && (li.keysize == 0 || theirs.keysize < li.keysize) { li.keysize = theirs.keysize }
    return li
}

func linkVerdict(_ li: LinkInfo) -> (LinkVerdict, String, String) {
    let key = li.keysize > 0 ? ", \(li.keysize)-byte key" : ""
    if li.encrypted == 0 {
        return (.none, "NOT encrypted", "This connection is not encrypted: anyone within radio range can read it, passwords included.")
    }
    if li.encrypted < 0 {
        return (.unsure, "encryption not known", "This client can't tell whether the connection is encrypted, and the far end "
                + "doesn't say (a btconsole or bleconsole server does). Assume it isn't: don't type a password you use anywhere else.")
    }
    if li.sc == 0 {
        return (.weak, "encrypted, but paired the legacy way\(key)", li.le == 1
            ? "The devices paired with LE legacy pairing: anyone who recorded that pairing over the air can decrypt this "
              + "connection, passwords included. Remove the pairing on both sides and pair again; it takes Secure Connections on both."
            : "The devices paired without Secure Connections (P-192 keys, E0 encryption), which is weak. Remove the pairing "
              + "on both sides and pair again; it takes Secure Connections on both.")
    }
    if li.keysize > 0 && li.keysize < 16 {
        return (.weak, "encrypted, but with a short key\(key)", "The encryption key is only \(li.keysize) bytes, where 16 is normal: "
                + "short keys can be broken (the KNOB attack). One of the two devices asked for it, or someone in between did.")
    }
    if li.sc == 1 { return (.good, "encrypted: Secure Connections\(key), \(li.mitm == 1 ? "authenticated" : "Just Works") pairing", "") }
    return (.good, "encrypted\(key) (how it paired: not known)", "")
}

// The warning on stderr, hard to miss: a box, in red where stderr is a terminal.
func linkWarn(_ v: LinkVerdict, _ why: String) {
    guard v != .good else { return }
    let title = v == .none ? "WARNING: THIS CONNECTION IS NOT ENCRYPTED"
        : v == .weak ? "WARNING: THIS CONNECTION IS ONLY WEAKLY ENCRYPTED" : "WARNING: THIS CONNECTION MAY NOT BE ENCRYPTED"
    let w = 72, on = isatty(STDERR_FILENO) != 0 ? "\u{1b}[1;97;41m" : "", off = on.isEmpty ? "" : "\u{1b}[0m"
    let bar = on + String(repeating: "!", count: w + 6) + off + "\r\n"
    func row(_ s: String) -> String { on + "!!  " + s.padding(toLength: w - 2, withPad: " ", startingAt: 0) + "  !!" + off + "\r\n" }
    var lines: [String] = [], cur = ""
    for word in why.split(separator: " ") {
        if !cur.isEmpty && cur.count + 1 + word.count > w - 2 { lines.append(cur); cur = "" }
        cur += (cur.isEmpty ? "" : " ") + word
    }
    if !cur.isEmpty { lines.append(cur) }
    FileHandle.standardError.write(("\r\n" + bar + row(title) + row("") + lines.map(row).joined() + bar + "\r\n").data(using: .utf8)!)
}

// The report in the output: kept back while it may be one, taken out when it is.
final class LinkScanner {
    static let prefix = Array("\u{1b}]btconsole;link ".utf8)
    var held: [UInt8] = [], report: [UInt8] = [], inReport = false
    var holding: Bool { !held.isEmpty && !inReport }

    func feed(_ input: [UInt8]) -> (out: [UInt8], report: String?) {
        var out: [UInt8] = [], found: String?
        for c in input {
            if inReport {
                if c == 7 { found = String(decoding: report, as: UTF8.self); report = []; inReport = false }
                else if report.count < 159 { report.append(c) }
                continue
            }
            if c == LinkScanner.prefix[held.count] {
                held.append(c)
                if held.count == LinkScanner.prefix.count { inReport = true; held = [] }
                continue
            }
            if !held.isEmpty {   // not ours after all
                out += held; held = []
                if c == LinkScanner.prefix[0] { held.append(c); continue }
            }
            out.append(c)
        }
        return (out, found)
    }

    func flush() -> [UInt8] { defer { held = [] }; return inReport ? [] : held }
}

// Say how the link is protected once the report comes, or the first output without one. LOCAL is what this
// client saw itself, completed by the report (linkMerge). At most one warning of a kind.
final class LinkWatch {
    var local = LinkInfo(), shown = -1, done = false
    func news(_ report: String?) {
        let (v, what, why) = linkVerdict(report.map { linkMerge(local, parseLink($0)) } ?? local)
        if v == .good {
            if report != nil { FileHandle.standardError.write("[\(progName)] link \(what)\r\n".data(using: .utf8)!) }
        } else if v.rawValue != shown {
            linkWarn(v, why)
        }
        shown = v.rawValue
        done = true
    }
    // a chunk of output: the report taken out, the rest returned
    func feed(_ scanner: LinkScanner, _ bytes: [UInt8]) -> [UInt8] {
        let (out, report) = scanner.feed(bytes)
        if let r = report { news(r) } else if !done && !scanner.holding && !scanner.inReport { news(nil) }
        return out
    }
}

// ping: a line on how the link is protected, and a warning if it's weak
func linkPingLines(_ pong: String, _ local: LinkInfo) -> String {
    let report = pong.contains("encryption=") ? parseLink(pong) : nil
    if report == nil && local.encrypted != 0 { return "" }
    let (v, what, why) = linkVerdict(report.map { linkMerge(local, $0) } ?? local)
    return "\n  link: \(what)" + (v == .good ? "" : "\n  WARNING: \(why)")
}

// ---- options ----

let bleVersion = (Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String) ?? "unknown"
let usage = """
    usage: bleconsole [options] NAME|ID       connect ("~." at the start of a line quits)
           bleconsole scan [-a] [-t SECONDS]  BLE serial adapters in range (-a: every device)
           bleconsole ping [-c N] NAME|ID     is a bleconsole server there? (-c, --count: N rounds)
           bleconsole -l, --list              the hosts file
           bleconsole --profiles              the adapters it knows
           bleconsole -V, --version
    NAME is a name from ~/.bleconsole/hosts ("name ID [profile]" lines) or the name a device advertises;
    one found in a scan is added to the hosts file. ID is the UUID macOS gives the device (bleconsole scan).
    options:
      -p, --profile NAME   the adapter's kind (default: found by its services)
      --service UUID --write UUID --notify UUID
                           an adapter it doesn't know: its service and characteristics
      -b, --baud N         Airconsole: set the serial line to N baud, 8N1
      --raw                Airconsole: plain bytes, no Telnet
      --no-cr              don't send a CR on connecting
      --no-channel         a bleconsole server: its GATT service, not its L2CAP channel
      -k, --dmesg          a bleconsole server run with --kmsg: start with the kernel log it
                           has buffered, not only new messages
    """

enum Mode { case connect, scan, ping }
var mode = Mode.connect
var wantProfile: String?, wantService: CBUUID?, wantWrite: CBUUID?, wantNotify: CBUUID?
var baud = 0, raw = false, sendCR = true, dmesg = false, scanAll = false, scanSeconds = 8.0, pingCount = 1
var useChannel = true   // a bleconsole server that names an L2CAP channel: use that, not its service
var who: String?

func parseUUID(_ s: String) -> CBUUID {
    let hex = s.replacingOccurrences(of: "-", with: "")
    guard [4, 8, 32].contains(hex.count), hex.allSatisfy({ $0.isHexDigit }) else {
        fail("bleconsole: a UUID is 4 hex digits (ffe0) or the long form (6e400001-b5a3-f393-e0a9-e50e24dcca9e)")
    }
    return CBUUID(string: s)
}

var args = Array(CommandLine.arguments.dropFirst())
if args.isEmpty { fail(usage) }
switch args[0] {
case "-h", "--help": print(usage); exit(0)
case "--version", "-V": print("bleconsole \(bleVersion) (macOS client)"); exit(0)
case "--profiles":
    for p in profiles { print("\(p.name.padding(toLength: 11, withPad: " ", startingAt: 0)) \(p.what)\n            service \(p.service.uuidString.lowercased())") }
    exit(0)
case "--list", "-l":
    print("\(hostsFile.path):")
    let hosts = readHosts()
    if hosts.isEmpty { print("  (none)") }
    for h in hosts { print("  \(h.name.padding(toLength: max(24, h.name.count), withPad: " ", startingAt: 0)) \(h.id.uuidString)  \(h.profile ?? "")") }
    exit(0)
case "scan": mode = .scan; args.removeFirst()
case "ping": mode = .ping; args.removeFirst()
default: break
}
var i = 0
func value() -> String {
    i += 1
    guard i < args.count else { fail("bleconsole: \(args[i - 1]) needs a value\n" + usage) }
    return args[i]
}
while i < args.count {
    let a = args[i]
    switch a {
    case "-p", "--profile":
        let n = value()
        guard profiles.contains(where: { $0.name == n.lowercased() }) else { fail("bleconsole: no profile \"\(n)\" (bleconsole --profiles lists them)") }
        wantProfile = n.lowercased()
    case "--service": wantService = parseUUID(value())
    case "--write": wantWrite = parseUUID(value())
    case "--notify": wantNotify = parseUUID(value())
    case "-b", "--baud": baud = Int(value()) ?? 0
    case "--raw": raw = true
    case "--no-cr": sendCR = false
    case "-k", "--dmesg": dmesg = true
    case "--no-channel": useChannel = false
    case "-a" where mode == .scan, "--all" where mode == .scan: scanAll = true
    case "-t" where mode == .scan, "--time" where mode == .scan: scanSeconds = Double(value()) ?? 8
    case "-c" where mode == .ping, "--count" where mode == .ping:
        guard let n = Int(value()), n > 0 else { fail("bleconsole: --count takes a number, 1 or more") }
        pingCount = n
    default:
        if a.hasPrefix("-") || who != nil { fail(usage) }
        who = a
    }
    i += 1
}
if wantService != nil || wantWrite != nil || wantNotify != nil {
    guard wantService != nil, wantWrite != nil || wantNotify != nil else {
        fail("bleconsole: --service goes with --write and --notify (one of them, if it's the same characteristic)")
    }
    wantWrite = wantWrite ?? wantNotify
    wantNotify = wantNotify ?? wantWrite
}
if mode != .scan && who == nil { fail(usage) }
if mode == .scan && who != nil { fail(usage) }

// ---- the connection ----

// The characteristic in which a peripheral names the PSM of an L2CAP channel (Apple's UUID for it).
let psmUUID = CBUUID(string: "ABDD3056-28FA-441D-A470-55A75A52553A")

final class Console: NSObject, CBCentralManagerDelegate, CBPeripheralDelegate, StreamDelegate {
    // the console on an L2CAP channel instead of the two characteristics (docs/BLE.md)
    var psmChar: CBCharacteristic?
    var channel: CBL2CAPChannel?
    var channelTries = 0
    var central: CBCentralManager!
    var peripheral: CBPeripheral?          // a strong reference: CoreBluetooth keeps none
    var targetID: UUID?, targetName: String?, savedProfile: String?
    var foundByScan = false
    var seen: [UUID: (p: CBPeripheral, name: String, rssi: Int, services: [CBUUID])] = [:]
    var candidates: [UUID: (CBPeripheral, String)] = [:]
    var pendingServices = 0
    var writeChar: CBCharacteristic?, notifyChar: CBCharacteristic?
    var profileName = "", withResponse = false, chunk = 20
    var telnet: Telnet?
    var outQueue: [UInt8] = [], writing = false, ready = false
    var gotData = false, mode2048 = false, flushGeneration = 0
    let linkScanner = LinkScanner(), link = LinkWatch()   // CoreBluetooth says nothing of encryption: the report does
    var received: [UInt8] = []             // ping: what came back
    var connectStart = Date(), connectedAt = Date()
    var pingRound = 0, pongs = 0, connects: [Int] = [], roundOver = false, betweenRounds = false
    var connectGen = 0
    lazy var scanner: CSIScanner = CSIScanner { [unowned self] c in
        if c.priv == 0 && !c.inter && c.final == UInt8(ascii: "t") && c.params == [18] {
            if let r = sizeReport(8) { self.send(r) }
            return true
        }
        if c.priv == UInt8(ascii: "?") && (c.final == UInt8(ascii: "h") || c.final == UInt8(ascii: "l")) && c.params.contains(2048) {
            self.mode2048 = c.final == UInt8(ascii: "h")
            if self.mode2048, let r = sizeReport(48) { self.send(r) }
            return c.params.count == 1   // combined with other modes: let the terminal have those
        }
        return false
    }

    func start() { central = CBCentralManager(delegate: self, queue: .main) }

    func centralManagerDidUpdateState(_ c: CBCentralManager) {
        dbg("Bluetooth state \(c.state.rawValue)")
        switch c.state {
        case .poweredOn: begin()
        case .poweredOff: fail("bleconsole: Bluetooth is off", 1)
        case .unauthorized: fail("bleconsole: this terminal app isn't allowed to use Bluetooth (System Settings > Privacy & Security > Bluetooth)", 1)
        case .unsupported: fail("bleconsole: this Mac has no Bluetooth Low Energy", 1)
        default: break
        }
    }

    func begin() {
        if mode == .scan {
            err("scanning for \(Int(scanSeconds)) s...\n")
            central.scanForPeripherals(withServices: nil, options: nil)
            DispatchQueue.main.asyncAfter(deadline: .now() + scanSeconds) { self.printScan() }
            return
        }
        let w = who!
        if let id = UUID(uuidString: w) {
            targetID = id
        } else if let h = readHosts().first(where: { $0.name.lowercased() == w.lowercased() }) {
            targetID = h.id; savedProfile = h.profile
        }
        if let id = targetID, let p = central.retrievePeripherals(withIdentifiers: [id]).first {
            connect(p, name: p.name ?? w)
            return
        }
        // Not a device this Mac has seen before (or its ID no longer means anything): look for it.
        targetName = targetID == nil ? w : nil
        if mode == .connect { err("[bleconsole] looking for \"\(w)\"...\r\n") }
        central.scanForPeripherals(withServices: nil, options: nil)
        DispatchQueue.main.asyncAfter(deadline: .now() + 8) {
            guard self.peripheral == nil else { return }
            self.central.stopScan()
            self.pick(final: true)
        }
    }

    func centralManager(_ c: CBCentralManager, didDiscover p: CBPeripheral, advertisementData ad: [String: Any], rssi: NSNumber) {
        let name = (ad[CBAdvertisementDataLocalNameKey] as? String) ?? p.name ?? ""
        let services = (ad[CBAdvertisementDataServiceUUIDsKey] as? [CBUUID]) ?? []
        if mode == .scan {
            let old = seen[p.identifier]
            seen[p.identifier] = (p, name.isEmpty ? (old?.name ?? "") : name, rssi.intValue, services.isEmpty ? (old?.services ?? []) : services)
            return
        }
        guard peripheral == nil else { return }
        if let id = targetID {
            if p.identifier == id { central.stopScan(); connect(p, name: name) }
            return
        }
        guard let want = targetName?.lowercased(), !name.isEmpty else { return }
        if name.lowercased() == want {
            central.stopScan(); foundByScan = true; connect(p, name: name)
        } else if want.count >= 3 && name.lowercased().contains(want) && candidates[p.identifier] == nil {
            candidates[p.identifier] = (p, name)
            // a part of a name: wait a little for others it matches too
            if candidates.count == 1 { DispatchQueue.main.asyncAfter(deadline: .now() + 3) { self.pick(final: false) } }
        }
    }

    func pick(final: Bool) {
        guard peripheral == nil else { return }
        if candidates.count == 1, let (p, name) = candidates.values.first {
            central.stopScan(); foundByScan = true
            err("[bleconsole] \(who!): \(name)\r\n")
            connect(p, name: name)
        } else if candidates.count > 1 {
            fail("bleconsole: \"\(who!)\" matches several devices: " + candidates.values.map { "\"\($0.1)\"" }.joined(separator: " "))
        } else if final {
            if mode == .ping { print("no answer from \(who!): not seen in a scan"); exit(1) }
            fail("bleconsole: don't know \"\(who!)\": not in ~/.bleconsole/hosts, not seen in a scan\n  (bleconsole scan shows what is in range)")
        }
    }

    func printScan() {
        central.stopScan()
        func profile(_ s: [CBUUID]) -> String? { profiles.first(where: { s.contains($0.service) })?.name }
        let rows = seen.values.filter { scanAll || profile($0.services) != nil }.sorted { $0.rssi > $1.rssi }
        if rows.isEmpty {
            print("nothing found" + (scanAll ? "" : " that advertises a serial service (bleconsole scan -a shows every device)"))
            exit(1)
        }
        print("name".padding(toLength: 28, withPad: " ", startingAt: 0) + " " + "ID".padding(toLength: 36, withPad: " ", startingAt: 0) + "  rssi  profile")
        for r in rows {
            let n = r.name.isEmpty ? "-" : r.name
            print(n.padding(toLength: max(28, n.count), withPad: " ", startingAt: 0) + " \(r.p.identifier.uuidString)  " +
                  String(format: "%4d", r.rssi) + "  \(profile(r.services) ?? "-")")
        }
        exit(0)
    }

    func connect(_ p: CBPeripheral, name: String) {
        dbg("connecting to \(p.identifier) \(name)")
        peripheral = p
        targetName = name.isEmpty ? who! : name
        p.delegate = self
        connectStart = Date()
        connectGen += 1
        let gen = connectGen
        central.connect(p, options: nil)
        DispatchQueue.main.asyncAfter(deadline: .now() + 20) {   // a connect never times out by itself
            guard !self.ready, gen == self.connectGen else { return }
            self.central.cancelPeripheralConnection(p)
            if mode == .ping {
                print("no answer from \(self.targetName!): no connection within 20 s")
                self.pingRound += 1
                self.pingDone(ok: false)
                return
            }
            fail("bleconsole: no connection to \(self.targetName!) within 20 s\n  (out of range, switched off, or connected to someone else)", 1)
        }
    }

    func centralManager(_ c: CBCentralManager, didFailToConnect p: CBPeripheral, error: Error?) {
        fail("bleconsole: connect to \(targetName ?? "?"): \(error?.localizedDescription ?? "failed")", 1)
    }

    func centralManager(_ c: CBCentralManager, didConnect p: CBPeripheral) {
        dbg("connected")
        p.discoverServices(nil)
    }

    func peripheral(_ p: CBPeripheral, didDiscoverServices error: Error?) {
        guard error == nil, let services = p.services, !services.isEmpty else {
            fail("bleconsole: \(targetName!): listing its services failed: \(error?.localizedDescription ?? "it has none")", 1)
        }
        pendingServices = services.count
        for s in services { p.discoverCharacteristics(nil, for: s) }
    }

    func peripheral(_ p: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        guard pendingServices > 0 else { return }
        pendingServices -= 1
        if pendingServices == 0 { choose(p) }
    }

    // macOS remembers a paired device's services and their handles. When the device says they have
    // changed (a box whose bluetoothd or bleconsole restarted), what we hold is stale: look again.
    func peripheral(_ p: CBPeripheral, didModifyServices invalidated: [CBService]) {
        guard !ready else { return }
        dbg("its services changed: looking again")
        p.discoverServices(nil)
    }

    // Which service is the serial port: --service; else a profile; else one that looks like one.
    func choose(_ p: CBPeripheral) {
        let services = p.services ?? []
        func chars(_ s: CBService) -> [CBCharacteristic] { s.characteristics ?? [] }
        func writable(_ c: CBCharacteristic) -> Bool { !c.properties.intersection([.write, .writeWithoutResponse]).isEmpty }
        func notifies(_ c: CBCharacteristic) -> Bool { !c.properties.intersection([.notify, .indicate]).isEmpty }
        var w: CBCharacteristic?, n: CBCharacteristic?, prof: Profile?

        if let ws = wantService {
            guard let s = services.first(where: { $0.uuid == ws }) else { fail("bleconsole: the device has no service \(ws.uuidString)", 1) }
            w = chars(s).first { $0.uuid == wantWrite! && writable($0) }
            n = chars(s).first { $0.uuid == wantNotify! && notifies($0) }
            guard w != nil, n != nil else { fail("bleconsole: service \(ws.uuidString) has no such \(w == nil ? "writable" : "notifying") characteristic", 1) }
            profileName = "custom"
        } else {
            let asked = wantProfile ?? (savedProfile.flatMap { sp in profiles.contains(where: { $0.name == sp }) ? sp : nil })
            for pr in profiles where asked == nil || pr.name == asked {
                guard let s = services.first(where: { $0.uuid == pr.service }) else { continue }
                let cw = chars(s).first { $0.uuid == pr.write && writable($0) }
                let cn = chars(s).first { $0.uuid == pr.notify && notifies($0) }
                if cw != nil && cn != nil { w = cw; n = cn; prof = pr; profileName = pr.name; break }
            }
            if w == nil, let a = wantProfile { fail("bleconsole: the device doesn't have the \"\(a)\" service", 1) }
            if w == nil {
                // An adapter we don't know: a service of its own with one characteristic to write to and one that notifies.
                for s in services where s.uuid.data.count == 16 || !["1800", "1801"].contains(s.uuid.uuidString) {
                    let ws = chars(s).filter(writable), ns = chars(s).filter(notifies)
                    if ws.count == 1 && ns.count == 1 {
                        err("[bleconsole] an adapter it doesn't know: trying its service \(s.uuid.uuidString)\r\n")
                        w = ws[0]; n = ns[0]; profileName = "guessed"; break
                    }
                }
            }
            guard w != nil, n != nil else {
                fail("bleconsole: no serial service found on the device (it has: " + services.map { $0.uuid.uuidString }.joined(separator: ", ") +
                     "). If one of those is it, name it with --service, --write and --notify", 1)
            }
        }
        writeChar = w; notifyChar = n
        let forceResponse = prof?.writeWithResponse ?? false
        withResponse = !w!.properties.contains(.writeWithoutResponse) || (forceResponse && w!.properties.contains(.write))
        chunk = p.maximumWriteValueLength(for: withResponse ? .withResponse : .withoutResponse)
        if prof?.chunk20 ?? false { chunk = min(chunk, 20) }
        if (prof?.telnet ?? false) && !raw { telnet = Telnet() }
        dbg("profile \(profileName), write \(w!.uuid) (\(withResponse ? "with" : "without") response, \(chunk) bytes), notify \(n!.uuid)")
        // A bleconsole server names the PSM of an L2CAP channel in its service: a stream with flow
        // control, and a session of its own. Reading it is what makes macOS pair, as subscribing does.
        if useChannel, prof?.name == "nus",
           let pc = (n!.service?.characteristics ?? []).first(where: { $0.uuid == psmUUID && $0.properties.contains(.read) }) {
            psmChar = pc
            p.readValue(for: pc)
            return
        }
        p.setNotifyValue(true, for: n!)   // on a device that wants pairing, macOS asks now
    }

    // No channel after all: the service, as for any other adapter.
    func useService(_ p: CBPeripheral, why: String) {
        dbg("no L2CAP channel (\(why)): using the service")
        psmChar = nil
        if let n = notifyChar { p.setNotifyValue(true, for: n) }
    }

    func peripheral(_ p: CBPeripheral, didOpen ch: CBL2CAPChannel?, error: Error?) {
        guard !ready else { return }
        guard let ch = ch, error == nil, let i = ch.inputStream, let o = ch.outputStream else {
            // the link may not be encrypted yet when the request arrives: once more, then the service
            channelTries += 1
            if channelTries < 3, let v = psmChar?.value, v.count >= 2 {
                let psm = CBL2CAPPSM(UInt16(v[0]) | UInt16(v[1]) << 8)
                DispatchQueue.main.asyncAfter(deadline: .now() + 1) { p.openL2CAPChannel(psm) }
            } else {
                useService(p, why: error?.localizedDescription ?? "it didn't open")
            }
            return
        }
        channel = ch
        for s in [i, o] as [Stream] { s.delegate = self; s.schedule(in: .main, forMode: .default); s.open() }
        ready = true
        connectedAt = Date()
        if foundByScan { saveHost(who!, p.identifier, profileName, comment: targetName ?? "found in a scan") }
        mode == .ping ? startPing() : startSession()
    }

    func stream(_ s: Stream, handle e: Stream.Event) {
        if e.contains(.hasBytesAvailable), let i = s as? InputStream {
            var buf = [UInt8](repeating: 0, count: 4096)
            while i.hasBytesAvailable {
                let n = i.read(&buf, maxLength: buf.count)
                if n <= 0 { break }
                incoming(Array(buf[0..<n]))
            }
        }
        if e.contains(.hasSpaceAvailable) { pump() }
        if e.contains(.endEncountered) || e.contains(.errorOccurred) { ended(nil) }
    }

    func peripheral(_ p: CBPeripheral, didUpdateNotificationStateFor c: CBCharacteristic, error: Error?) {
        if let e = error, (e as? CBATTError)?.code == .invalidHandle {
            // Seen with a box whose service had moved: macOS looks the services up again but still
            // writes to where the subscription descriptor used to be, whatever is asked of it.
            fail("bleconsole: \(targetName!): turning notifications on failed: \(e.localizedDescription)\n  (macOS remembers this device's services wrongly: forget it in System Settings > Bluetooth,\n  or switch Bluetooth off and on, and pair again)", 1)
        }
        if let e = error {
            fail("bleconsole: \(targetName!): turning notifications on failed: \(e.localizedDescription)\n  (a bleconsole server has to be in pairing mode the first time; its log says why)", 1)
        }
        guard !ready else { return }
        ready = true
        connectedAt = Date()
        if foundByScan { saveHost(who!, p.identifier, profileName, comment: targetName ?? "found in a scan") }
        if let t = telnet { rawSend(t.start(baud: baud)) }
        mode == .ping ? startPing() : startSession()
    }

    // ---- sending: one write at a time, the next when CoreBluetooth says it can take it ----

    func send(_ bytes: [UInt8]) { rawSend(telnet?.encode(bytes) ?? bytes) }

    func rawSend(_ bytes: [UInt8]) {
        outQueue += bytes
        pump()
    }

    func pump() {
        if let o = channel?.outputStream {
            while !outQueue.isEmpty && o.hasSpaceAvailable {
                let n = o.write(outQueue, maxLength: outQueue.count)
                if n <= 0 { break }
                outQueue.removeFirst(n)
            }
            return
        }
        guard let p = peripheral, let c = writeChar else { return }
        while !outQueue.isEmpty && !writing {
            if !withResponse && !p.canSendWriteWithoutResponse { return }   // peripheralIsReady calls us back
            let n = min(chunk, outQueue.count)
            let d = Data(outQueue[0..<n])
            outQueue.removeFirst(n)
            if withResponse { writing = true }
            p.writeValue(d, for: c, type: withResponse ? .withResponse : .withoutResponse)
        }
    }

    func peripheral(_ p: CBPeripheral, didWriteValueFor c: CBCharacteristic, error: Error?) {
        if let e = error { dbg("write: \(e.localizedDescription)") }
        writing = false
        pump()
    }

    func peripheralIsReady(toSendWriteWithoutResponse p: CBPeripheral) { pump() }

    // ---- receiving ----

    func peripheral(_ p: CBPeripheral, didUpdateValueFor c: CBCharacteristic, error: Error?) {
        if c === psmChar, !ready, channel == nil {
            guard error == nil, let v = c.value, v.count >= 2 else {
                useService(p, why: error?.localizedDescription ?? "no PSM")
                return
            }
            let psm = UInt16(v[0]) | UInt16(v[1]) << 8
            dbg("L2CAP channel on PSM \(psm)")
            p.openL2CAPChannel(CBL2CAPPSM(psm))
            return
        }
        guard c === notifyChar, let d = c.value, !d.isEmpty else { return }
        incoming([UInt8](d))
    }

    func incoming(_ data: [UInt8]) {
        var bytes = data
        if let t = telnet {
            let r = t.decode(bytes)
            bytes = r.data
            if !r.reply.isEmpty { rawSend(r.reply) }
            if bytes.isEmpty { return }
        }
        gotData = true
        if mode == .ping { received += bytes; checkPong(); return }
        let out = scanner.feed(link.feed(linkScanner, bytes))
        if !out.isEmpty { FileHandle.standardOutput.write(Data(out)) }
        if !scanner.buf.isEmpty || linkScanner.holding {   // unfinished: if nothing follows soon, it wasn't one of ours (e.g. a lone ESC)
            flushGeneration += 1
            let gen = flushGeneration
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.03) {
                guard gen == self.flushGeneration else { return }
                let b = self.scanner.feed(self.linkScanner.flush()) + self.scanner.flush()
                if !b.isEmpty { FileHandle.standardOutput.write(Data(b)) }
            }
        }
    }

    func centralManager(_ c: CBCentralManager, didDisconnectPeripheral p: CBPeripheral, error: Error?) {
        if betweenRounds { return }   // ping -c: the last round's link going, the next one comes
        ended(error)
    }

    // The link dropped, or the server closed its end of the channel (the link may stay up a while).
    func ended(_ error: Error?) {
        if mode == .ping {
            checkPong()
            if roundOver || betweenRounds { return }
            if !ready { pingRound += 1 }
            print(ready ? "  closed without a pong" : "no answer from \(targetName ?? "?"): \(error?.localizedDescription ?? "disconnected")")
            pingDone(ok: false)
            return
        }
        restoreTerminal()
        guard ready else { fail("bleconsole: \(targetName ?? "?"): disconnected: \(error?.localizedDescription ?? "by the device")", 1) }
        err("\r\n[bleconsole] connection closed\r\n")
        exit(0)
    }

    func close(_ code: Int32) -> Never {
        restoreTerminal()
        if let p = peripheral { central.cancelPeripheralConnection(p) }
        exit(code)
    }

    // ---- ping (see ping_check in src/session.c) ----

    func startPing() {
        pingRound += 1
        roundOver = false
        let round = pingRound, ms = Int(connectedAt.timeIntervalSince(connectStart) * 1000)
        connects.append(ms)
        print("connected to \(targetName!) (\(channel != nil ? "L2CAP channel" : profileName)) in \(ms) ms")
        send(Array("\u{1b}]btconsole;ping\u{07}".utf8))
        DispatchQueue.main.asyncAfter(deadline: .now() + 3) {
            guard round == self.pingRound, !self.roundOver else { return }
            print("  no pong within 3 s: not a bleconsole server (a serial adapter doesn't answer a ping)")
            self.pingDone(ok: false)
        }
    }

    // One round over: the next after a second, on a new connection (as the Linux client does),
    // or the sums and the exit.
    func pingDone(ok: Bool) {
        guard !roundOver else { return }
        roundOver = true
        if ok { pongs += 1 } else if !connects.isEmpty && connects.count == pingRound { connects.removeLast() }
        guard pingRound < pingCount, let p = peripheral else {
            if pingCount > 1 {
                var s = "\(pingCount) pings, \(pongs) pongs"
                if !connects.isEmpty { s += ", connect min/avg/max \(connects.min()!)/\(connects.reduce(0, +) / connects.count)/\(connects.max()!) ms" }
                print(s)
            }
            close(pongs > 0 ? 0 : 1)
        }
        betweenRounds = true
        if let ch = channel { ch.inputStream.close(); ch.outputStream.close() }
        channel = nil; channelTries = 0
        ready = false; received = []; outQueue = []; writing = false
        writeChar = nil; notifyChar = nil
        central.cancelPeripheralConnection(p)
        DispatchQueue.main.asyncAfter(deadline: .now() + 1) {
            self.betweenRounds = false
            self.connect(p, name: self.targetName ?? "")
        }
    }

    func checkPong() {
        // bytes, not String: Swift counts "\r\n" as one Character, so a search for "\n" misses it
        let tag = Array("btconsole-pong".utf8)
        guard !roundOver, received.count >= tag.count,
              let s = (0...(received.count - tag.count)).first(where: { Array(received[$0..<($0 + tag.count)]) == tag }),
              let nl = received[s...].firstIndex(of: 10) else { return }
        let line = String(decoding: received[s..<nl], as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
        var kv: [String: String] = [:]
        for f in line.split(separator: " ") { let p = f.split(separator: "=", maxSplits: 1); if p.count == 2 { kv[String(p[0])] = String(p[1]) } }
        var desc = "host \(kv["host"] ?? "?")"
        if kv["enrolled"] == "no" {
            desc += " (this Mac isn't enrolled: it gets a passkey prompt first)"
        } else {
            var up = "?"
            if let u = Int(kv["uptime"] ?? ""), u >= 0 {
                up = u >= 86400 ? "\(u / 86400)d \(u % 86400 / 3600)h" : u >= 3600 ? "\(u / 3600)h \(u % 3600 / 60)m" : "\(u / 60)m"
            }
            let n = Int(kv["sessions"] ?? "") ?? -1
            desc += ", btconsole \(kv["version"] ?? "?"), up \(up), \(n) session\(n == 1 ? "" : "s") open"
        }
        print("  pong in \(Int(Date().timeIntervalSince(connectedAt) * 1000)) ms: \(desc)" + linkPingLines(line, LinkInfo()))
        received = []
        pingDone(ok: true)
    }

    // ---- the session ----

    func startSession() {
        err(channel != nil ? "[bleconsole] connected to \(targetName!) (its L2CAP channel); ~. to quit\r\n"
                           : "[bleconsole] connected to \(targetName!) (\(profileName), \(chunk) bytes a packet); ~. to quit\r\n")
        if isatty(STDIN_FILENO) != 0 {
            tcgetattr(STDIN_FILENO, &savedTermios); termiosSaved = true
            var rawMode = savedTermios
            cfmakeraw(&rawMode)
            tcsetattr(STDIN_FILENO, TCSANOW, &rawMode)
            restoreTerminalOnSignals()
        }
        if dmesg { send(Array("\u{1b}]btconsole;kmsg-replay\u{07}".utf8)) }
        if sendCR { send([13]) }
        signal(SIGWINCH, SIG_IGN)
        winchSource = DispatchSource.makeSignalSource(signal: SIGWINCH, queue: .main)
        winchSource?.setEventHandler { if self.mode2048, let r = sizeReport(48) { self.send(r) } }
        winchSource?.resume()
        Thread {
            // "~." at the start of a line quits. Escape sequences don't count as typing (as esc_track in
            // src/term.c): arrow keys, the terminal's own answers; and the "~" ending one isn't a tilde.
            var atLineStart = true, sawTilde = false
            var esc = 0   // 0: none, 1: after ESC, 2: in CSI, 3: after ESC O
            func inEscape(_ c: UInt8) -> Bool {
                switch esc {
                case 0: if c != 0x1b { return false }; esc = 1; return true
                case 1: esc = c == UInt8(ascii: "[") ? 2 : c == UInt8(ascii: "O") ? 3 : c == 0x1b ? 1 : 0; return true
                case 2:
                    if c < 0x20 || c > 0x7e { esc = c == 0x1b ? 1 : 0; return c == 0x1b }
                    if c >= 0x40 { esc = 0 }
                    return true
                default: esc = 0; return true
                }
            }
            var buf = [UInt8](repeating: 0, count: 1024)
            while true {
                let n = read(STDIN_FILENO, &buf, buf.count)
                if n <= 0 { break }
                var out: [UInt8] = []
                var quit = false
                for b in buf[0..<n] {
                    if sawTilde {
                        sawTilde = false
                        atLineStart = false
                        if b == UInt8(ascii: ".") { quit = true; break }
                        if b != UInt8(ascii: "~") { out.append(UInt8(ascii: "~")) }
                    } else if atLineStart && b == UInt8(ascii: "~") && esc == 0 {
                        sawTilde = true
                        continue
                    }
                    if !inEscape(b) { atLineStart = (b == 13 || b == 10) }
                    out.append(b)
                }
                if !out.isEmpty { let o = out; DispatchQueue.main.async { self.send(o) } }
                if quit { DispatchQueue.main.async { restoreTerminal(); err("\r\n[bleconsole] closed\r\n"); self.close(0) }; return }
            }
            // the end of input: give what was sent a moment to go out
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { self.close(0) }
        }.start()
    }
}

let console = Console()
console.start()
RunLoop.main.run()
