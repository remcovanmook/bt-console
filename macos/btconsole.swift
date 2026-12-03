// SPDX-License-Identifier: GPL-2.0-or-later
// btconsole for macOS: connect to a btconsole server (or any RFCOMM serial port) and use it as a terminal.
//
//   btconsole NAME|ADDRESS [channel]          interactive; "~." at the start of a line quits
//   btconsole --probe NAME|ADDRESS [channel]  send one CR, print what comes back for 8 s, exit
//   btconsole --list                          ~/.btconsole/hosts and the Mac's paired devices
//   btconsole --version
//
// The default channel is 22, as for "btconsole serve". The address is the server's Bluetooth address
// (Linux: bluetoothctl show), with : or - separators. Pair the two first (System Settings > Bluetooth).
//
// Why not /dev/cu.<name>: on macOS 26 the serial port node of a paired device never opens a channel.
// This opens it directly through IOBluetooth. What macOS 26 needs for that, found by trial:
//  1. an SDP query of the device from this process first (the server's Serial Port record helps);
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
    var onOpen: ((IOReturn, IOBluetoothRFCOMMChannel?) -> Void)?
    var pending: IOBluetoothRFCOMMChannel?   // strong reference while the async open runs (else ARC frees it)

    var onSDP: ((IOReturn) -> Void)?
    @objc func sdpQueryComplete(_ device: IOBluetoothDevice!, status: IOReturn) { onSDP?(status) }

    func rfcommChannelOpenComplete(_ rfcommChannel: IOBluetoothRFCOMMChannel!, status error: IOReturn) {
        onOpen?(error, error == kIOReturnSuccess ? rfcommChannel : nil)
    }

    func rfcommChannelData(_ rfcommChannel: IOBluetoothRFCOMMChannel!, data dataPointer: UnsafeMutableRawPointer!, length dataLength: Int) {
        let d = Data(bytes: dataPointer, count: dataLength)
        gotData = true
        if probe { received.append(d); return }
        let out = scanner.feed([UInt8](d))
        if !out.isEmpty { FileHandle.standardOutput.write(Data(out)) }
        if !scanner.buf.isEmpty {   // unfinished: if nothing follows soon, it wasn't one of ours (e.g. a lone ESC)
            flushGeneration += 1
            let gen = flushGeneration
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.03) {
                if gen == self.flushGeneration { let b = self.scanner.flush(); if !b.isEmpty { FileHandle.standardOutput.write(Data(b)) } }
            }
        }
    }

    func rfcommChannelClosed(_ rfcommChannel: IOBluetoothRFCOMMChannel!) {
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

var args = Array(CommandLine.arguments.dropFirst())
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
guard let who = args.first else {
    fail("usage: btconsole [--probe] NAME|ADDRESS [channel]\n       btconsole --list")
}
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
dbg("device \(device.addressString ?? "?") name=\(device.name ?? "?") paired=\(device.isPaired()) connected=\(device.isConnected())")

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
    if isatty(STDIN_FILENO) != 0 {
        tcgetattr(STDIN_FILENO, &savedTermios); termiosSaved = true
        var raw = savedTermios
        cfmakeraw(&raw)
        tcsetattr(STDIN_FILENO, TCSANOW, &raw)
    }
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
        var b: UInt8 = 0
        while read(STDIN_FILENO, &b, 1) == 1 {
            if sawTilde {
                sawTilde = false
                atLineStart = false
                if b == UInt8(ascii: ".") { DispatchQueue.main.async { opened.close(); restoreTerminal(); exit(0) }; return }
                if b != UInt8(ascii: "~") { DispatchQueue.main.async { console.send([UInt8(ascii: "~")]) } }
            } else if atLineStart && b == UInt8(ascii: "~") && esc == 0 {
                sawTilde = true
                continue
            }
            let c = b
            if !inEscape(c) { atLineStart = (c == 13 || c == 10) }
            DispatchQueue.main.async { console.send([c]) }
        }
        DispatchQueue.main.async { opened.close(); restoreTerminal(); exit(0) }
    }.start()
}

// Open asynchronously, from the running run loop. On macOS 26 openRFCOMMChannelSync called before the run loop
// runs fails at once with kIOReturnError (0xe00002bc) without ever reaching bluetoothd; the async open works.
console.onOpen = { status, opened in
    dbg(String(format: "open complete: 0x%08x", status))
    guard status == kIOReturnSuccess, let opened = opened else {
        FileHandle.standardError.write(String(format: "btconsole: open RFCOMM channel %d on %@ failed: 0x%08x\n",
                                              Int(channelID), address, status).data(using: .utf8)!)
        exit(1)
    }
    start(opened)
}
// Query the device's services first: on macOS 26 an RFCOMM open only completes after an SDP query in this process.
func openChannel() {
    var ch: IOBluetoothRFCOMMChannel?
    let status = device.openRFCOMMChannelAsync(&ch, withChannelID: channelID, delegate: console)
    console.pending = ch
    dbg(String(format: "openRFCOMMChannelAsync(channel %d): 0x%08x", Int(channelID), status))
    if status != kIOReturnSuccess { console.onOpen?(status, nil) }
}
console.onSDP = { status in
    dbg(String(format: "SDP query complete: 0x%08x", status))
    console.onSDP = nil
    // Not from inside the IOBluetooth callback: an open issued there is accepted but never sent.
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { openChannel() }
}
DispatchQueue.main.async {
    let q = device.performSDPQuery(console)
    dbg(String(format: "performSDPQuery: 0x%08x", q))
    if q != kIOReturnSuccess { console.onSDP?(q) }
}
DispatchQueue.main.asyncAfter(deadline: .now() + 30) {
    if console.channel == nil { FileHandle.standardError.write("btconsole: no RFCOMM connection within 30 s\n".data(using: .utf8)!); exit(1) }
}
RunLoop.main.run()
