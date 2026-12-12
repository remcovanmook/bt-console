// SPDX-License-Identifier: GPL-2.0-or-later
// btconsole for macOS: connect to a btconsole server (or any RFCOMM serial port) and use it as a terminal.
//
//   btconsole NAME|ADDRESS [channel]          interactive; "~." at the start of a line quits
//   btconsole --probe NAME|ADDRESS [channel]  send one CR, print what comes back for 8 s, exit
//   btconsole ping [-c N] NAME|ADDRESS [channel]  is the console there? (no login; see src/btconsole.c)
//   btconsole --list                          ~/.btconsole/hosts and the Mac's paired devices
//   btconsole --version
//
// The default channel is 22, as for "btconsole serve". The address is the server's Bluetooth address
// (Linux: bluetoothctl show), with : or - separators. Pair the two first (System Settings > Bluetooth).
//
// Why not /dev/cu.<name>: on macOS 26 the serial port node of a paired device never opens a channel.
// This opens it directly through IOBluetooth. What macOS 26 needs for that, found by trial:
//  1. an SDP query of the device from this process first (the server's Serial Port record helps); on a
//     first connection its callback may never come, see startSDP;
//  2. openRFCOMMChannelAsync issued from the running run loop, not inside the SDP callback
//     (openRFCOMMChannelSync fails at once with 0xe00002bc);
//  3. a strong reference to the channel until it opens.
// Bluetooth access (TCC) needs NSBluetoothAlwaysUsageDescription, so Info.plist is linked into the binary.
// macOS asks once per terminal app that runs it. Build: make (see Makefile). BTCONSOLE_DEBUG=1 traces.
//
// Terminal size (as in src/term.h): the server asks with CSI 18 t and turns on CSI ? 2048 h. We answer the
// first and send the resize reports ourselves, so the size reaches the server whatever the terminal supports.
import Foundation
import IOBluetooth

setvbuf(stdout, nil, _IONBF, 0)

// CSI sequences (ESC [ params final) in the server's output, kept back until complete so ours can be removed.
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

let progName = "btconsole"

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
        let (v, what, why) = linkVerdict(report.map { linkMerge(withReport(local), parseLink($0)) } ?? local)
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

// What we saw ourselves, as far as it holds up next to a report. IOBluetooth's getEncryptionMode() can say
// kEncryptionDisabled on a link that is encrypted (seen on macOS 26, the server's side showing AUTH ENCRYPT),
// so it is only for a server that sends no report; the server's own view of the link wins.
func withReport(_ local: LinkInfo) -> LinkInfo {
    var li = local
    li.encrypted = -1
    return li
}

// ping: a line on how the link is protected, and a warning if it's weak
func linkPingLines(_ pong: String, _ local: LinkInfo) -> String {
    let report = pong.contains("encryption=") ? parseLink(pong) : nil
    if report == nil && local.encrypted != 0 { return "" }
    let (v, what, why) = linkVerdict(report.map { linkMerge(withReport(local), $0) } ?? local)
    return "\n  link: \(what)" + (v == .good ? "" : "\n  WARNING: \(why)")
}

// Our terminal's size as a CSI 8 (reply to CSI 18 t) or CSI 48 (mode 2048) report.
func sizeReport(_ kind: Int) -> [UInt8]? {
    var ws = winsize()
    guard ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0, ws.ws_row > 0, ws.ws_col > 0 else { return nil }
    let s = kind == 48 ? "\u{1b}[48;\(ws.ws_row);\(ws.ws_col);\(ws.ws_ypixel);\(ws.ws_xpixel)t"
                       : "\u{1b}[8;\(ws.ws_row);\(ws.ws_col)t"
    return Array(s.utf8)
}

final class Console: NSObject, IOBluetoothRFCOMMChannelDelegate {
    var channel: IOBluetoothRFCOMMChannel?
    let probe: Bool
    var received = Data()
    var gotData = false
    var mode2048 = false
    var flushGeneration = 0
    let linkScanner = LinkScanner(), link = LinkWatch()
    lazy var scanner = CSIScanner { [unowned self] c in
        if c.priv == 0 && !c.inter && c.final == UInt8(ascii: "t") && c.params == [18] {
            if let r = sizeReport(8) { DispatchQueue.main.async { self.send(r) } }
            return true
        }
        if c.priv == UInt8(ascii: "?") && (c.final == UInt8(ascii: "h") || c.final == UInt8(ascii: "l")) && c.params.contains(2048) {
            self.mode2048 = c.final == UInt8(ascii: "h")
            if self.mode2048, let r = sizeReport(48) { DispatchQueue.main.async { self.send(r) } }
            return c.params.count == 1   // combined with other modes: let the terminal have those
        }
        return false
    }

    init(probe: Bool) { self.probe = probe }
    var ping = false
    var onData: (() -> Void)?
    var onClosed: (() -> Void)?
    var onOpen: ((IOReturn, IOBluetoothRFCOMMChannel?) -> Void)?
    var pending: IOBluetoothRFCOMMChannel?   // strong reference while the async open runs (else ARC frees it)

    var onSDP: ((IOReturn) -> Void)?
    @objc func sdpQueryComplete(_ device: IOBluetoothDevice!, status: IOReturn) { onSDP?(status) }

    func rfcommChannelOpenComplete(_ rfcommChannel: IOBluetoothRFCOMMChannel!, status error: IOReturn) {
        onOpen?(error, rfcommChannel)   // the channel on failure too: Opener needs to know which attempt failed
    }

    func rfcommChannelData(_ rfcommChannel: IOBluetoothRFCOMMChannel!, data dataPointer: UnsafeMutableRawPointer!, length dataLength: Int) {
        let d = Data(bytes: dataPointer, count: dataLength)
        gotData = true
        if probe || ping { received.append(d); onData?(); return }
        let out = scanner.feed(link.feed(linkScanner, [UInt8](d)))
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

    func rfcommChannelClosed(_ rfcommChannel: IOBluetoothRFCOMMChannel!) {
        if ping { onClosed?(); return }
        restoreTerminal()
        if !probe { FileHandle.standardError.write("\r\n[btconsole] channel closed\r\n".data(using: .utf8)!) }
        if !gotData {
            FileHandle.standardError.write("  (before any output: is this Mac paired with the server? Its log says why)\n".data(using: .utf8)!)
            exit(1)
        }
        exit(0)
    }

    func send(_ bytes: [UInt8]) {
        guard let ch = channel else { return }
        var buf = bytes
        let mtu = Int(ch.getMTU())
        var off = 0
        while off < buf.count {
            let n = min(mtu, buf.count - off)
            _ = buf.withUnsafeMutableBytes { p in ch.writeSync(p.baseAddress! + off, length: UInt16(n)) }
            off += n
        }
    }
}

var winchSource: DispatchSourceSignal?   // window size changes, for mode 2048
var savedTermios = termios()
var termiosSaved = false
func restoreTerminal() { if termiosSaved { tcsetattr(STDIN_FILENO, TCSANOW, &savedTermios) } }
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

func fail(_ msg: String, _ code: Int32 = 2) -> Never {
    FileHandle.standardError.write((msg + "\n").data(using: .utf8)!)
    exit(code)
}

// ~/.btconsole/hosts: "name address [channel]" lines, shared with the Linux client.
let btconsoleDir = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent(".btconsole")
let hostsFile = btconsoleDir.appendingPathComponent("hosts")

func isAddress(_ s: String) -> Bool {
    s.range(of: "^([0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}$", options: .regularExpression) != nil
}

func readHosts() -> [(name: String, address: String, channel: Int?)] {
    guard let text = try? String(contentsOf: hostsFile, encoding: .utf8) else { return [] }
    return text.split(separator: "\n").compactMap { line in
        let f = line.split(separator: "#", maxSplits: 1, omittingEmptySubsequences: false)[0]
            .split(whereSeparator: { $0 == " " || $0 == "\t" }).map(String.init)
        guard f.count >= 2, isAddress(f[1]) else { return nil }
        return (f[0], f[1], f.count > 2 ? Int(f[2]) : nil)
    }
}

func saveHost(_ name: String, _ address: String, _ channel: Int, comment: String) {
    let clean = String(name.map { $0.isWhitespace ? "-" : $0 })
    try? FileManager.default.createDirectory(at: btconsoleDir, withIntermediateDirectories: true,
                                             attributes: [.posixPermissions: 0o700])
    var text = (try? String(contentsOf: hostsFile, encoding: .utf8)) ?? """
        # btconsole hosts: name  address  [channel]
        # "btconsole NAME" connects to ADDRESS. A name found among the paired devices is added here.

        """
    text += "\(clean.padding(toLength: max(16, clean.count), withPad: " ", startingAt: 0)) \(address) \(channel)    # \(comment)\n"
    try? text.write(to: hostsFile, atomically: true, encoding: .utf8)
    FileHandle.standardError.write("[btconsole] saved as \"\(clean)\" in \(hostsFile.path)\n".data(using: .utf8)!)
}

// IOBluetooth can list a device twice (e.g. after re-pairing); one entry per address.
func pairedDevices() -> [IOBluetoothDevice] {
    var seen = Set<String>()
    return ((IOBluetoothDevice.pairedDevices() as? [IOBluetoothDevice]) ?? [])
        .filter { seen.insert(($0.addressString ?? "").uppercased()).inserted }
        .sorted { ($0.name ?? "").lowercased() < ($1.name ?? "").lowercased() }
}

// Address as Linux writes it: AA:BB:CC:DD:EE:FF
func linuxAddress(_ s: String) -> String { s.replacingOccurrences(of: "-", with: ":").uppercased() }

// CFBundleShortVersionString of the Info.plist linked into the binary; the Makefile fills it in.
let btconsoleVersion = (Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String) ?? "unknown"

let usage = """
    btconsole \(btconsoleVersion) (macOS client): a login console over Bluetooth RFCOMM

    usage: btconsole [-k] NAME|ADDRESS [channel]      connect ("~." at the start of a line quits)
           btconsole ping [-c N] NAME|ADDRESS [channel]  is the console there? (-c, --count: N rounds)
           btconsole --probe NAME|ADDRESS [channel]   send one CR, print what comes back for 8 s
           btconsole -l, --list                       ~/.btconsole/hosts and the Mac's paired devices
           btconsole -V, --version
    NAME is a name from ~/.btconsole/hosts ("name address [channel]" lines) or of a device paired with
    this Mac; one found that way is added to the hosts file. The default channel is 22.
    -k, --dmesg: start with the kernel log the server has buffered (a server run with --kmsg;
    others show only new messages, or none).
    """
var args = Array(CommandLine.arguments.dropFirst())
if args.isEmpty { fail(usage) }
if args.first == "-h" || args.first == "--help" { print(usage); exit(0) }
if args.first == "--version" || args.first == "-V" {
    print("btconsole \(btconsoleVersion) (macOS client)")
    exit(0)
}
if args.first == "--list" || args.first == "-l" {
    print("\(hostsFile.path):")
    let hosts = readHosts()
    if hosts.isEmpty { print("  (none)") }
    for h in hosts {
        print("  \(h.name.padding(toLength: max(24, h.name.count), withPad: " ", startingAt: 0)) \(h.address)  channel \(h.channel ?? 22)")
    }
    print("paired with this Mac (connect by name, or a unique part of it):")
    let paired = pairedDevices()
    if paired.isEmpty { print("  (none)") }
    for d in paired {
        let name = d.name ?? "?"
        print("  \(name.padding(toLength: max(24, name.count), withPad: " ", startingAt: 0)) \(linuxAddress(d.addressString ?? "?"))")
    }
    exit(0)
}
let probe = args.first == "--probe"
if probe { args.removeFirst() }
// --dmesg: the server's buffered kernel log first (serve --kmsg); a marker before the wake-up CR
let dmesg = !probe && args.first != "ping" && (args.contains("-k") || args.contains("--dmesg"))
if dmesg { args.removeAll { $0 == "-k" || $0 == "--dmesg" } }
let pingMode = args.first == "ping"
var pingCount = 1
if pingMode {
    args.removeFirst()
    if args.first == "-c" || args.first == "--count", args.count > 1, let n = Int(args[1]), n > 0 { pingCount = n; args.removeFirst(2) }
}
guard let who = args.first, !who.hasPrefix("-"), args.count <= 2 else { fail(usage) }
let channelArg = args.count > 1 ? Int(args[1]) : nil
var channel = channelArg ?? 22
var address = who

// Resolve WHO: an address, a name from ~/.btconsole/hosts, or a paired device's name
// (exact, or a unique part of 3+ characters), which is then saved to the hosts file.
if !isAddress(who) {
    if let h = readHosts().first(where: { $0.name.lowercased() == who.lowercased() }) {
        address = h.address
        if let c = h.channel { channel = channelArg ?? c }
    } else {
        let paired = pairedDevices()
        var matches = paired.filter { ($0.name ?? "").lowercased() == who.lowercased() }
        if matches.isEmpty && who.count >= 3 {
            matches = paired.filter { ($0.name ?? "").lowercased().contains(who.lowercased()) }
        }
        if matches.count > 1 {
            fail("btconsole: \"\(who)\" matches several paired devices: " + matches.map { $0.name ?? "?" }.joined(separator: ", "))
        }
        guard let d = matches.first, let a = d.addressString else {
            fail("btconsole: don't know \"\(who)\": not an address, not in ~/.btconsole/hosts, not a paired device\n  (btconsole --list shows what is known)")
        }
        address = linuxAddress(a)
        FileHandle.standardError.write("[btconsole] \(who): \(d.name ?? "?") (\(address))\n".data(using: .utf8)!)
        saveHost(who, address, channel, comment: d.name ?? "")
    }
}
guard (1...30).contains(channel) else { fail("btconsole: channel must be 1-30") }
let channelID = BluetoothRFCOMMChannelID(UInt8(channel))

guard let device = IOBluetoothDevice(addressString: address.replacingOccurrences(of: ":", with: "-")) else {
    fail("btconsole: bad address \(address)")
}
let console = Console(probe: probe)
let verbose = ProcessInfo.processInfo.environment["BTCONSOLE_DEBUG"] != nil
func dbg(_ m: String) { if verbose { FileHandle.standardError.write("[btconsole] \(m)\r\n".data(using: .utf8)!) } }

var opener: Opener?   // the open in progress (the IOBluetooth callbacks don't keep it alive)

// The SDP query, with a watchdog. On a first connection macOS can run the query on the wire (btmon on the
// server shows it complete in under a second) and never call sdpQueryComplete: it seems to merge ours with its
// own lookup of a newly connected device. So while waiting, check the device: if its service records were
// updated after we asked, the query is done; if the link has been up for 1.5 s with no answer, ask again
// (a query on a link that is already up answers at once). Gives up after 15 s.
var sdpGeneration = 0
func startSDP() {
    sdpGeneration += 1
    let gen = sdpGeneration, asked = Date()
    var queries = 0, connectedSince: Date?, lastQuery = asked
    func query() {
        queries += 1; lastQuery = Date()
        let q = device.performSDPQuery(console)
        dbg(String(format: "performSDPQuery (query %d): 0x%08x", queries, q))
        if q != kIOReturnSuccess { console.onSDP?(q) }
    }
    query()
    Timer.scheduledTimer(withTimeInterval: 0.25, repeats: true) { t in
        guard gen == sdpGeneration, console.onSDP != nil else { t.invalidate(); return }
        let now = Date()
        if let u = device.getLastServicesUpdate(), u >= asked {
            dbg("SDP: no callback, but the device's services were updated: carrying on")
            t.invalidate(); console.onSDP?(kIOReturnSuccess); return
        }
        if device.isConnected() {
            if connectedSince == nil { connectedSince = now; dbg("SDP: link up, no answer yet") }
        } else { connectedSince = nil }
        if let c = connectedSince, now.timeIntervalSince(c) >= 1.5, now.timeIntervalSince(lastQuery) >= 1.5, queries < 3 {
            dbg("SDP: no answer 1.5 s after the link came up: asking again")
            query()
        } else if now.timeIntervalSince(asked) >= 15 {
            t.invalidate(); console.onSDP?(kIOReturnTimeout)
        }
    }
}

// Opening the RFCOMM channel, retrying only when that is safe: after the open fails outright, or after the
// link drops. Never on a timer: a retry while the first open is still being set up (about 1.2 s on a first
// connection) left macOS reporting the open on a channel object that carried nothing, and the first write
// blocked the run loop for good. A stall before the open was the SDP callback (see startSDP), not the open.
final class Opener: NSObject {
    let device: IOBluetoothDevice, channelID: BluetoothRFCOMMChannelID
    let announce: Bool   // say so on stderr when retrying (sessions; ping only reports the total time)
    let maxAttempts = 4
    var attempts = 0, finished = false
    var tries: [IOBluetoothRFCOMMChannel] = []
    var notes: [IOBluetoothUserNotification] = []
    var done: (IOReturn, IOBluetoothRFCOMMChannel?) -> Void = { _, _ in }

    init(_ device: IOBluetoothDevice, _ channelID: BluetoothRFCOMMChannelID, announce: Bool) {
        self.device = device; self.channelID = channelID; self.announce = announce
    }

    func start(_ done: @escaping (IOReturn, IOBluetoothRFCOMMChannel?) -> Void) {
        self.done = done
        console.onOpen = { [unowned self] status, ch in self.completed(status, ch) }
        if let n = device.register(forDisconnectNotification: self, selector: #selector(linkDropped(_:device:))) { notes.append(n) }
        attempt()
    }

    func attempt() {
        attempts += 1
        var ch: IOBluetoothRFCOMMChannel?
        let st = device.openRFCOMMChannelAsync(&ch, withChannelID: channelID, delegate: console)
        dbg(String(format: "openRFCOMMChannelAsync(channel %d), attempt %d: 0x%08x", Int(channelID), attempts, st))
        if let ch = ch { tries.append(ch); console.pending = ch }
        if st != kIOReturnSuccess { completed(st, ch) }
    }

    func retry(_ why: String) {
        guard !finished else { return }
        guard attempts < maxAttempts else {
            finish(kIOReturnTimeout, nil); return
        }
        dbg("retrying: \(why)")
        if announce { FileHandle.standardError.write("[btconsole] \(why); trying again\r\n".data(using: .utf8)!) }
        attempt()
    }

    @objc func linkDropped(_ note: IOBluetoothUserNotification, device: IOBluetoothDevice) {
        guard !finished else { return }
        dbg("link dropped")
        retry("the link dropped")
    }

    func completed(_ status: IOReturn, _ ch: IOBluetoothRFCOMMChannel?) {
        guard !finished else { return }   // a superseded attempt reporting late: the same channel, leave it
        dbg(String(format: "open complete: 0x%08x", status))
        if status == kIOReturnSuccess, let ch = ch { finish(status, ch); return }
        if let ch = ch, ch !== tries.last { return }   // an attempt we already gave up on
        guard attempts < maxAttempts else { finish(status, nil); return }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { [self] in
            retry(String(format: "the open failed (0x%08x)", status))
        }
    }

    func finish(_ status: IOReturn, _ ch: IOBluetoothRFCOMMChannel?) {
        finished = true
        notes.forEach { $0.unregister() }; notes = []
        tries = []
        console.pending = nil
        done(status, ch)
    }
}
dbg("device \(device.addressString ?? "?") name=\(device.name ?? "?") paired=\(device.isPaired()) connected=\(device.isConnected())")

// "btconsole ping": SDP query (is the box there?), open the channel, send the ping marker, wait for the
// pong line. The server answers it without starting a login (see ping_check in src/btconsole.c).
if pingMode {
    let marker: [UInt8] = Array("\u{1b}]btconsole;ping\u{07}".utf8)
    var round = 0, pongs = 0
    var connects: [Int] = []
    func ms(_ since: Date) -> Int { Int(Date().timeIntervalSince(since) * 1000) }
    func describe(_ line: String) -> String {
        var kv: [String: String] = [:]
        for f in line.split(separator: " ") { let p = f.split(separator: "=", maxSplits: 1); if p.count == 2 { kv[String(p[0])] = String(p[1]) } }
        let host = kv["host"] ?? "?"
        if kv["enrolled"] == "no" { return "host \(host) (this Mac isn't enrolled: it gets a passkey prompt first)" }
        var up = "?"
        if let u = Int(kv["uptime"] ?? ""), u >= 0 {
            up = u >= 86400 ? "\(u / 86400)d \(u % 86400 / 3600)h" : u >= 3600 ? "\(u / 3600)h \(u % 3600 / 60)m" : "\(u / 60)m"
        }
        let n = Int(kv["sessions"] ?? "") ?? -1
        return "host \(host), btconsole \(kv["version"] ?? "?"), up \(up), \(n) session\(n == 1 ? "" : "s") open"
    }
    func pingRound() {
        round += 1
        let mine = round
        var done = false
        func finish(_ ok: Bool, _ line: String) {
            guard !done, mine == round else { return }
            done = true
            print(line)
            if ok { pongs += 1 }
            console.channel?.close(); console.channel = nil
            if round < pingCount {
                DispatchQueue.main.asyncAfter(deadline: .now() + 1) { pingRound() }
            } else {
                if pingCount > 1 {
                    var s = "\(pingCount) pings, \(pongs) pongs"
                    if !connects.isEmpty { s += ", connect min/avg/max \(connects.min()!)/\(connects.reduce(0, +) / connects.count)/\(connects.max()!) ms" }
                    print(s)
                }
                exit(pongs > 0 ? 0 : 1)
            }
        }
        let t0 = Date()
        var sdpMs = 0, t1 = Date(), t2 = Date()
        console.received = Data()
        func opened(_ status: IOReturn, _ opened: IOBluetoothRFCOMMChannel?) {
            t2 = Date()
            guard status == kIOReturnSuccess, let opened = opened else {
                finish(false, String(format: "%@ (%@): the box answers (SDP in %d ms), but channel %d doesn't open: 0x%08x", who, address, sdpMs, Int(channelID), status))
                return
            }
            console.channel = opened
            print("connected to \(who) (\(address)) channel \(channelID) in \(Int(t2.timeIntervalSince(t1) * 1000)) ms (SDP \(sdpMs) ms)")
            console.send(marker)
            DispatchQueue.main.asyncAfter(deadline: .now() + 3) {
                let got = String(decoding: console.received, as: UTF8.self)
                finish(false, got.contains("too many sessions")
                    ? "  btconsole answers, but all its sessions are in use"
                    : "  no pong within 3 s: an older btconsole, or another service on that channel")
            }
        }
        console.onSDP = { status in
            console.onSDP = nil
            sdpMs = ms(t0)
            guard status == kIOReturnSuccess else {
                finish(false, String(format: "no answer from %@ (%@): SDP query failed: 0x%08x (out of range, switched off, or not connectable)", who, address, status))
                return
            }
            // as for a session: not from inside the IOBluetooth callback
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) {
                t1 = Date()
                opener = Opener(device, channelID, announce: false)
                opener!.start(opened)
            }
        }
        console.onData = {
            // bytes, not String: Swift counts "\r\n" as one Character, so a search for "\n" misses it
            let got = [UInt8](console.received), tag = Array("btconsole-pong".utf8)
            guard got.count >= tag.count,
                  let start = (0...(got.count - tag.count)).first(where: { Array(got[$0..<($0 + tag.count)]) == tag }),
                  let nl = got[start...].firstIndex(of: 10) else { return }
            let line = String(decoding: got[start..<nl], as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
            let connect = Int(t2.timeIntervalSince(t1) * 1000)
            connects.append(connect)
            var local = LinkInfo()
            local.le = 0
            local.encrypted = device.getEncryptionMode() == 0 ? 0 : 1   // kEncryptionDisabled
            finish(true, "  pong in \(ms(t2)) ms: \(describe(line))" + linkPingLines(line, local))
        }
        console.onClosed = {
            console.onData?()   // the pong may have come in with the close
            if console.channel != nil && !done {
                finish(false, "  closed without a pong")
            }
        }
        startSDP()
    }
    console.ping = true
    DispatchQueue.main.async { pingRound() }
    RunLoop.main.run()
}

// Once the channel is open: probe, or bridge the terminal.
func start(_ opened: IOBluetoothRFCOMMChannel) {
    console.channel = opened
    if probe {
        console.send([13])
        DispatchQueue.main.asyncAfter(deadline: .now() + 8) {
            print("received: \(String(decoding: console.received, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines))")
            opened.close()
            exit(0)
        }
        return
    }
    FileHandle.standardError.write("[btconsole] connected to \(address) channel \(channelID); ~. to quit\r\n".data(using: .utf8)!)
    console.link.local.le = 0
    console.link.local.encrypted = device.getEncryptionMode() == 0 ? 0 : 1   // kEncryptionDisabled; without a report only (withReport)
    dbg("encryption mode \(device.getEncryptionMode())")
    if isatty(STDIN_FILENO) != 0 {
        tcgetattr(STDIN_FILENO, &savedTermios); termiosSaved = true
        var raw = savedTermios
        cfmakeraw(&raw)
        tcsetattr(STDIN_FILENO, TCSANOW, &raw)
        restoreTerminalOnSignals()
    }
    if dmesg { console.send(Array("\u{1b}]btconsole;kmsg-replay\u{07}".utf8)) }
    console.send([13])
    signal(SIGWINCH, SIG_IGN)
    winchSource = DispatchSource.makeSignalSource(signal: SIGWINCH, queue: .main)
    winchSource?.setEventHandler { if console.mode2048, let r = sizeReport(48) { console.send(r) } }
    winchSource?.resume()
    Thread {
        // "~." at the start of a line quits. Escape sequences don't count as typing (as esc_track in
        // src/term.c): the terminal's answer to the server's size query arrives here as input, and
        // so do arrow and function keys; and the "~" ending one (Delete: ESC [ 3 ~) isn't a tilde.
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
        // What one read gives (a paste: many bytes) goes out together, in writes of up to the MTU.
        var buf = [UInt8](repeating: 0, count: 1024)
        while true {
            let n = read(STDIN_FILENO, &buf, buf.count)
            if n < 0 && errno == EINTR { continue }
            if n <= 0 {
                let e = errno, fl = fcntl(STDIN_FILENO, F_GETFL)
                dbg(n == 0 ? "stdin: end of input" : "stdin: read: \(String(cString: strerror(e))) (flags 0x\(String(fl, radix: 16)))")
                break
            }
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
            let send = out
            if !send.isEmpty { DispatchQueue.main.async { console.send(send) } }
            if quit {
                DispatchQueue.main.async {
                    restoreTerminal()
                    FileHandle.standardError.write("\r\n[btconsole] closed\r\n".data(using: .utf8)!)
                    opened.close()
                    exit(0)
                }
                return
            }
        }
        DispatchQueue.main.async { opened.close(); restoreTerminal(); exit(0) }
    }.start()
}

// Open asynchronously, from the running run loop. On macOS 26 openRFCOMMChannelSync called before the run loop
// runs fails at once with kIOReturnError (0xe00002bc) without ever reaching bluetoothd; the async open works.
// Query the device's services first: on macOS 26 an RFCOMM open only completes after an SDP query in this process.
console.onSDP = { status in
    dbg(String(format: "SDP query complete: 0x%08x", status))
    console.onSDP = nil
    // Not from inside the IOBluetooth callback: an open issued there is accepted but never sent.
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) {
        opener = Opener(device, channelID, announce: !probe)
        opener!.start { status, opened in
            guard status == kIOReturnSuccess, let opened = opened else {
                FileHandle.standardError.write(String(format: "btconsole: open RFCOMM channel %d on %@ failed: 0x%08x\n",
                                                      Int(channelID), address, status).data(using: .utf8)!)
                exit(1)
            }
            start(opened)
        }
    }
}
DispatchQueue.main.async { startSDP() }
DispatchQueue.main.asyncAfter(deadline: .now() + 30) {
    if console.channel == nil { FileHandle.standardError.write("btconsole: no RFCOMM connection within 30 s\n".data(using: .utf8)!); exit(1) }
}
RunLoop.main.run()
