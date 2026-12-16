// SPDX-License-Identifier: GPL-2.0-or-later
// btconsole -L for macOS: port forwarding to a box's localhost (src/forward.c, docs/FORWARDING.md), over
// RFCOMM. Each -L LOCAL:REMOTE listens on 127.0.0.1:LOCAL. A control channel, on the box's forward
// channel (23), asks for each connection: "open ID tcp 22 [CH]", on a new data channel or the idle one CH;
// the box answers "ok ID CH" or "no ID why". Each end says "end CH BYTES" on the control channel when it
// has sent its last byte, and "reset CH" when its local side failed. Data channels are reused and never
// closed: on macOS (26), closing one channel to a device, at either end, takes another one down too.
// The control channel lasts as long as this does: when it closes, btconsole -N ends (next to a console, only
// the forwards do; the console's own channel is left alone). The box sends "ping"
// every 15 s and we answer "pong"; macOS doesn't always say a channel has closed, so 40 s without a
// word from the box ends btconsole too. (A ^C leaves the channels open: macOS keeps them after the
// process has gone. The box closes them once its pings go unanswered.)
// On a data channel TCP's bytes go as they are, and UDP's datagrams each behind a 2-byte length.
// -R BOX:LOCAL asks "listen ID tcp BOX"; the box answers "ok ID 0" or "no ID why" (and btconsole ends),
// then says "incoming CH BOX" for each connection there: we connect to 127.0.0.1:LOCAL and open CH, or say
// "accepted CH" for an idle one of ours, or "refuse CH why". We open every channel, as for -L.
//
// IOBluetooth hands over a channel's data as it comes, with no way to hold it back, so what the local
// program doesn't take yet is queued (up to inLimit, then the connection is given up). Toward the box,
// reading the local socket stops while outLimit bytes wait; a few writes are in flight at a time.
// Everything runs on the main run loop: IOBluetooth's callbacks, and dispatch sources for the sockets.
import Foundation
import CoreBluetooth
import IOBluetooth

struct ForwardSpec {
    var local: Int                     // 0: a free port, set by listen()
    let remote: Int, udp: Bool
    var proto: String { udp ? "udp" : "tcp" }
}

// -R BOX:LOCAL (or /tcp), or PORT for both; BOX 1024 and up. remote is the box's port.
func parseReverse(_ s: String) -> ForwardSpec? {
    var body = Substring(s)
    if body.hasSuffix("/tcp") { body = body.dropLast(4) }
    let p = body.split(separator: ":", omittingEmptySubsequences: false)
    guard p.count == 1 || p.count == 2, p.allSatisfy({ !$0.isEmpty && $0.allSatisfy(\.isNumber) }),
          let a = Int(p[0]), let b = Int(p[p.count - 1]), (1024...65535).contains(a), (1...65535).contains(b) else { return nil }
    return ForwardSpec(local: b, remote: a, udp: false)
}

// LOCAL:REMOTE, LOCAL:REMOTE/udp (or /tcp), or PORT for both; LOCAL 0 for a free port
func parseForward(_ s: String) -> ForwardSpec? {
    var body = Substring(s), udp = false
    if body.hasSuffix("/udp") { udp = true; body = body.dropLast(4) } else if body.hasSuffix("/tcp") { body = body.dropLast(4) }
    let p = body.split(separator: ":", omittingEmptySubsequences: false)
    guard p.count == 1 || p.count == 2, let a = Int(p[0]), let b = Int(p[p.count - 1]),
          (0...65535).contains(a), (1...65535).contains(b), p.allSatisfy({ $0.allSatisfy(\.isNumber) }) else { return nil }
    return ForwardSpec(local: a, remote: b, udp: udp)
}

private let fwdDebug = ProcessInfo.processInfo.environment["BTCONSOLE_DEBUG"] != nil
private var eol = "\n"                 // "\r\n" next to a console, whose terminal is raw
private func trace(_ m: @autoclosure () -> String) { if fwdDebug { FileHandle.standardError.write("[btconsole] debug: \(m())\(eol)".data(using: .utf8)!) } }
private func say(_ m: String) { FileHandle.standardError.write("[btconsole] \(plainName(m))\(eol)".data(using: .utf8)!) }   // the box's words are in some of these

private let outLimit = 256 * 1024     // toward the box: stop reading the local socket
private let inLimit = 4 << 20         // from the box: give up past this
private let inFlight = 4              // channel writes at once
private let udpIdle: TimeInterval = 300
private let answerTime: TimeInterval = 10

// ---- the channels to the box: RFCOMM (IOBluetooth), or LE L2CAP channels (CoreBluetooth) ----

// One channel to the box. Bytes from the box go to onData; write() takes what it can of a queue, and
// onWritable says when it can take more; pending is what has been taken but hasn't gone out.
class Pipe: NSObject {
    var onData: ([UInt8]) -> Void = { _ in }
    var onClosed: () -> Void = {}
    var onWritable: () -> Void = {}
    var isOpen: Bool { false }
    var pending: Int { 0 }
    func write(_ q: inout [UInt8]) -> Int { 0 }
}

// Opens the channels: one at a time (see Forwarder.opening). DONE: the channel, or why not.
protocol PipeOpener: AnyObject {
    var what: String { get }
    func open(_ num: Int, _ done: @escaping (Pipe?, String?) -> Void)
}

// RFCOMM: a few writes in flight at a time, each at most the channel's MTU, from buffers of our own
// (IOBluetooth writes asynchronously from what it's given).
final class RFCOMMPipe: Pipe, IOBluetoothRFCOMMChannelDelegate {
    var channel: IOBluetoothRFCOMMChannel?
    private var writes: [UnsafeMutableRawPointer] = []
    fileprivate var opened: ((Pipe?, String?) -> Void)?
    override var isOpen: Bool { channel?.isOpen() ?? false }
    override var pending: Int { writes.count }

    override func write(_ q: inout [UInt8]) -> Int {
        guard let ch = channel else { return 0 }
        let mtu = max(48, Int(ch.getMTU()))
        var taken = 0
        while writes.count < inFlight && !q.isEmpty {
            let n = min(mtu, q.count)
            let p = malloc(n)!
            q.withUnsafeBytes { p.copyMemory(from: $0.baseAddress!, byteCount: n) }
            writes.append(p)
            if ch.writeAsync(p, length: UInt16(n), refcon: nil) != kIOReturnSuccess {
                free(writes.removeLast()); say("RFCOMM channel \(ch.getID()): a write didn't go"); break
            }
            q.removeFirst(n)
            taken += n
        }
        return taken
    }

    func rfcommChannelOpenComplete(_ ch: IOBluetoothRFCOMMChannel!, status error: IOReturn) {
        trace(String(format: "open complete: channel %d, status 0x%08x", Int(ch?.getID() ?? 0), error))
        guard let done = opened else { return }
        opened = nil
        if error == kIOReturnSuccess { channel = ch; done(self, nil) } else { done(nil, String(format: "0x%08x", error)) }
    }

    func rfcommChannelData(_ ch: IOBluetoothRFCOMMChannel!, data p: UnsafeMutableRawPointer!, length n: Int) {
        onData(Array(UnsafeRawBufferPointer(start: p, count: n)))
    }

    func rfcommChannelClosed(_ ch: IOBluetoothRFCOMMChannel!) {
        trace(String(format: "closed: channel %d", Int(ch?.getID() ?? 0)))
        if let done = opened { opened = nil; done(nil, "closed while opening") }
        onClosed()
    }

    func rfcommChannelWriteComplete(_ ch: IOBluetoothRFCOMMChannel!, refcon: UnsafeMutableRawPointer!, status error: IOReturn) {
        if !writes.isEmpty { free(writes.removeFirst()) }
        if error != kIOReturnSuccess { say(String(format: "RFCOMM channel %d: a write failed: 0x%08x", Int(ch.getID()), error)) }
        onWritable()
    }
}

final class RFCOMMOpener: PipeOpener {
    let device: IOBluetoothDevice
    let what = "RFCOMM"
    private var pipes: [RFCOMMPipe] = []   // strong references: IOBluetooth keeps none of its delegates
    init(_ device: IOBluetoothDevice) { self.device = device }

    func open(_ num: Int, _ done: @escaping (Pipe?, String?) -> Void) {
        // the box names the channel: one that isn't an RFCOMM channel would trap in the conversion below
        guard (1...30).contains(num) else { done(nil, "\(num) isn't an RFCOMM channel"); return }
        let p = RFCOMMPipe()
        pipes.append(p)
        p.opened = done
        var ch: IOBluetoothRFCOMMChannel?
        let st = device.openRFCOMMChannelAsync(&ch, withChannelID: BluetoothRFCOMMChannelID(num), delegate: p)
        trace(String(format: "open RFCOMM channel %d: 0x%08x", num, st))
        if p.channel == nil { p.channel = ch }   // a strong reference while it opens
        if st != kIOReturnSuccess, let d = p.opened { p.opened = nil; d(nil, String(format: "0x%08x", st)) }
    }
}

// An LE L2CAP channel (credit-based), on the peripheral the console's LE link has connected.
final class LEPipe: Pipe, StreamDelegate {
    let channel: CBL2CAPChannel
    private var open = true
    override var isOpen: Bool { open }

    init(_ ch: CBL2CAPChannel) {
        channel = ch
        super.init()
        for s in [ch.inputStream!, ch.outputStream!] as [Stream] { s.delegate = self; s.schedule(in: .main, forMode: .default); s.open() }
    }

    override func write(_ q: inout [UInt8]) -> Int {
        guard open, let o = channel.outputStream else { return 0 }
        var taken = 0
        while !q.isEmpty && o.hasSpaceAvailable {
            let n = o.write(q, maxLength: q.count)
            if n <= 0 { break }
            q.removeFirst(n)
            taken += n
        }
        return taken
    }

    func stream(_ s: Stream, handle e: Stream.Event) {
        guard open else { return }
        if e.contains(.hasBytesAvailable), let i = s as? InputStream {
            var b = [UInt8](repeating: 0, count: 4096)
            while i.hasBytesAvailable {
                let n = i.read(&b, maxLength: b.count)
                if n <= 0 { break }
                onData(Array(b[0..<n]))
            }
        }
        if e.contains(.hasSpaceAvailable) { onWritable() }
        if e.contains(.endEncountered) || e.contains(.errorOccurred) {
            trace("closed: LE PSM \(channel.psm)")
            open = false
            onClosed()
        }
    }
}

final class LEOpener: PipeOpener {
    let link: LELink
    let what = "LE"
    private var waiting: ((Pipe?, String?) -> Void)?
    private var pipes: [LEPipe] = []      // CoreBluetooth closes a channel nothing holds
    init(_ link: LELink) {
        self.link = link
        link.otherChannel = { [unowned self] ch, error in
            guard let done = waiting else { return }
            waiting = nil
            guard let ch = ch, error == nil else { done(nil, error?.localizedDescription ?? "?"); return }
            let p = LEPipe(ch)
            pipes.append(p)
            done(p, nil)
        }
    }

    func open(_ num: Int, _ done: @escaping (Pipe?, String?) -> Void) {
        guard let p = link.peripheral else { done(nil, "no LE link"); return }
        guard (1...0xffff).contains(num) else { done(nil, "\(num) isn't a PSM"); return }
        waiting = done
        trace("open LE PSM 0x\(String(num, radix: 16))")
        p.openL2CAPChannel(CBL2CAPPSM(num))
    }
}

private final class Listener {
    let spec: ForwardSpec, fd: Int32
    var source: DispatchSourceRead?
    init(_ spec: ForwardSpec, _ fd: Int32) { self.spec = spec; self.fd = fd }
}

// A data channel, and the connection it carries, if any
private final class Chan {
    enum State { case asked, connecting, relay, idle, closed }
    var state = State.asked
    var num = 0                        // 0 until the box names one: an RFCOMM channel, or an LE PSM
    var channel: Pipe?
    // the connection
    var spec: ForwardSpec?, listener: Listener?, id = 0
    var fd: Int32 = -1                 // TCP: the local connection; UDP: -1 (the listener's socket)
    var src = sockaddr_in()            // UDP: the local program's address
    var toBT = [UInt8](), toNet = [UInt8]()
    var readSource: DispatchSourceRead?, writeSource: DispatchSourceWrite?
    var reading = false, writing = false
    var sent = 0, rcvd = 0, peerTotal = 0
    var netEOF = false, endSent = false, peerEnd = false, shut = false, discard = false
    var peerReset = false              // the box said "reset": it needn't hear one back
    var last = Date()
    var dropped = 0
    var rev = false                    // -R: the connection came in at the box
    var label: String { spec.map { "\($0.remote)/\($0.proto)" } ?? "channel \(num)" }

    // The channel's events stop coming here. Its Pipe outlives the Chan (the opener holds every one, and
    // IOBluetooth or CoreBluetooth can still say it closed, or that a write completed): they go nowhere.
    func detach() {
        channel?.onData = { _ in }
        channel?.onClosed = {}
        channel?.onWritable = {}
    }
}

private final class Reverse {           // -R: what the box listens on for us
    let spec: ForwardSpec
    var id = 0, up = false
    init(_ spec: ForwardSpec) { self.spec = spec }
}

final class Forwarder: NSObject {
    let name: String
    private var opener: PipeOpener?, ctlNum = 0
    private var listeners: [Listener] = []
    private var reverses: [Reverse] = []
    private var chans: [Chan] = []
    private var buf = [UInt8](repeating: 0, count: 65536)
    private var ctl: Pipe?, ctlUp = false, ctlOpening = false
    private var ctlLine = [UInt8](), ctlOut = [UInt8]()
    private var nextID = 0
    // The data channel being opened. IOBluetooth opens one RFCOMM channel to a device at a time: a second
    // openRFCOMMChannelAsync while the first is pending gets both completions reported for the second
    // channel, and the first is lost. CoreBluetooth's L2CAP opens say only which PSM opened. So the others
    // wait (state .connecting) until it completes.
    private var opening: Chan?
    private var heard = Date()         // the last line from the box
    private let withConsole: Bool      // not -N: losing the box ends the forwards, not btconsole
    private var stopped = false
    private var attempt = 0
    // -N: what to try when the control channel never came up over this link (the other transport); once
    var fallback: (() -> Void)?
    // The login on the control channel (login.swift): the ports are asked for once it is done. A box before
    // 0.7 closes the channel at the login's first line: then once more, without (legacy).
    var login: KeyLogin?
    // Logged in, or no login, or none to be had: beside a console, it may have the terminal now. Once.
    var onLogin: (() -> Void)?
    private(set) var token: String?     // what the box gave this login, for the console beside it (a box from 0.7.2)
    private var linkTold = false
    private enum LoginState { case none, sent, done, failed }
    private var loginState = LoginState.none, loginHeard = false, legacy = false

    init(name: String, withConsole: Bool) {
        self.name = name
        self.withConsole = withConsole
        if withConsole { eol = "\r\n" }
    }

    // Bind every -L on 127.0.0.1 (LOCAL 0: a free one); exits if one can't be had.
    func listen(_ specs: [ForwardSpec]) {
        for var s in specs {
            let fd = socket(AF_INET, s.udp ? SOCK_DGRAM : SOCK_STREAM, 0)
            var one: Int32 = 1
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))
            var a = sockaddr_in()
            a.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
            a.sin_family = sa_family_t(AF_INET)
            a.sin_port = in_port_t(UInt16(s.local).bigEndian)
            a.sin_addr.s_addr = in_addr_t(UInt32(0x7f000001).bigEndian)
            let ok = withUnsafePointer(to: &a) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                bind(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) } } == 0
            var len = socklen_t(MemoryLayout<sockaddr_in>.size)
            if fd < 0 || !ok || (!s.udp && Darwin.listen(fd, 16) < 0) || withUnsafeMutablePointer(to: &a, {
                $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { getsockname(fd, $0, &len) } }) < 0 {
                FileHandle.standardError.write("btconsole: -L \(s.local):\(s.remote): 127.0.0.1 port \(s.local): \(String(cString: strerror(errno)))\n".data(using: .utf8)!)
                exit(1)
            }
            s.local = Int(UInt16(bigEndian: a.sin_port))   // the one the system picked, for LOCAL 0
            _ = fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK)
            let l = Listener(s, fd)
            let src = DispatchSource.makeReadSource(fileDescriptor: fd, queue: .main)
            src.setEventHandler { [unowned self] in s.udp ? self.udpIn(l) : self.accept(l) }
            src.resume()
            l.source = src
            listeners.append(l)
        }
        Timer.scheduledTimer(withTimeInterval: 60, repeats: true) { [unowned self] _ in
            for c in self.chans where !self.stopped && c.state == .relay && c.spec?.udp == true && !c.netEOF &&
                Date().timeIntervalSince(c.last) >= udpIdle {
                c.netEOF = true; self.progress(c)   // our end; the box answers with its own
            }
        }
    }

    // -R: asked for once the control channel is up
    func reverse(_ specs: [ForwardSpec]) { reverses = specs.map { Reverse($0) } }

    // What each listener forwards, on stderr; with -N each local port on stdout too.
    func announce() {
        for l in listeners { say("127.0.0.1:\(l.spec.local) -> \(name) port \(l.spec.remote)/\(l.spec.proto)") }
        if !withConsole {
            for l in listeners { print(l.spec.local) }
            fflush(stdout)
            if verbose >= 1 { say("forwarding until interrupted (^C)\(listeners.isEmpty ? "" : "; the box's access list says which ports -L may reach")") }
        }
    }

    // The control channel, now, over the link OPENER opens channels on (for RFCOMM, once the SDP query is done):
    // its channel or PSM CONTROL.
    func start(over opener: PipeOpener, control: Int) {
        self.opener = opener; ctlNum = control
        attempt += 1
        let a = attempt
        openControl()
        DispatchQueue.main.asyncAfter(deadline: .now() + 20) { [self] in
            if !ctlUp && attempt == a { controlDown("no answer within 20 s (out of range, or it doesn't forward)") }
        }
    }

    // ---- the control channel ----

    private func openControl() {
        guard let o = opener, ctl == nil, !ctlOpening else { return }
        ctlOpening = true
        trace("control channel: over \(o.what), \(ctlNum)")
        o.open(ctlNum) { [unowned self] pipe, why in
            ctlOpening = false
            guard let p = pipe else {
                controlDown("can't reach it: \(why ?? "?") (out of range, not paired, or it doesn't forward)"); return
            }
            ctl = p
            p.onData = { [unowned self] in ctlData($0) }
            p.onClosed = { [unowned self] in controlDown("closed") }
            p.onWritable = { [unowned self] in flushControl() }
            controlUp()
        }
    }

    private func ctlData(_ bytes: [UInt8]) {
        for b in bytes {
            if b == 10 {
                line(String(decoding: ctlLine, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines))
                ctlLine = []
            } else if ctlLine.count < 512 { ctlLine.append(b) }
        }
    }

    private func flushControl() { if let p = ctl { _ = p.write(&ctlOut) } }

    // The control channel went, or never came: btconsole -N ends (the box closes our data channels). Next to a
    // console the forwards stop: the listeners and local connections close, the Bluetooth channels are left be
    // (closing one can take the console's down too).
    private func controlDown(_ why: String) {
        guard !stopped else { return }
        if loginState == .sent && !loginHeard && !legacy {
            // closed at the login's first line, unanswered: a box from before 0.7, which takes no login
            legacy = true
            loginState = .none
            if verbose >= 1 { say("\(name) takes no login on the control channel (btconsole serve before 0.7): forwarding as before") }
            if let p = ctl { p.onData = { _ in }; p.onClosed = {}; p.onWritable = {} }
            ctl = nil; ctlUp = false; ctlOpening = false; ctlOut = []; ctlLine = []
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { [self] in openControl() }
            return
        }
        if !ctlUp, let next = fallback {   // never came up: the other way, quietly
            fallback = nil
            trace("control channel over \(opener?.what ?? "?"): \(why); trying the other way")
            if let p = ctl { p.onData = { _ in }; p.onClosed = {}; p.onWritable = {} }
            ctl = nil; ctlOpening = false; opener = nil; ctlOut = []
            attempt += 1
            next()
            return
        }
        cancelPassword()   // the login is over: the terminal back before a console takes it
        say("control channel to \(name): \(why)\(withConsole ? "; forwarding stopped" : "")")
        if reverses.contains(where: { !$0.up }) {   // what -R asked for never came: btconsole fails
            // a refused login has said why; this is for a box that closes on "listen"
            if ctlUp && loginState != .failed { say("-R: the box closed it unanswered: it needs btconsole serve 0.6.5 or later") }
            restoreTerminal(); exit(1)
        }
        guard withConsole else { exit(1) }
        stopped = true
        login?.wipe()
        loggedIn()
        for l in listeners { l.source?.cancel(); Darwin.close(l.fd) }
        listeners = []
        for c in chans { closeLocal(c); c.detach(); c.state = .closed }
        chans = []
    }

    // A line to the box (before the control channel is up, requests wait: controlUp asks them)
    private func send(_ text: String) {
        guard ctl != nil, ctlUp else { return }
        if text != "pong" { trace("to the box: \(text)") }
        ctlOut += Array((text + "\n").utf8)
        flushControl()
    }

    private func ask(_ c: Chan) {
        guard let s = c.spec else { return }
        send(c.num != 0 ? "open \(c.id) \(s.proto) \(s.remote) \(c.num)" : "open \(c.id) \(s.proto) \(s.remote)")
        let id = c.id
        DispatchQueue.main.asyncAfter(deadline: .now() + answerTime) { [weak self] in
            // the box's answer only: a channel it named and that waits to open, or is opening, is IOBluetooth's
            // to complete or fail
            guard let self = self, c.id == id, c.state == .asked else { return }
            say("\(c.label): no answer from \(self.name) within \(Int(answerTime)) s")
            if c.channel != nil { self.idle(c) } else { self.forget(c) }
        }
    }

    private func controlUp() {
        ctlUp = true
        heard = Date()
        Timer.scheduledTimer(withTimeInterval: 2, repeats: true) { [unowned self] t in
            if stopped { t.invalidate(); return }
            if let ch = ctl, !ch.isOpen { controlDown("closed") }
            if Date().timeIntervalSince(heard) > 40 { controlDown("nothing from \(name) for 40 s") }
        }
        if verbose >= 1 { say("connected to \(name)") }
        if let l = login, !legacy {
            // rev=2: the box says how the link is protected first, and gives the login a token for the console
            // of this same btconsole
            send("auth want=\(listeners.isEmpty ? "" : "L")\(reverses.isEmpty ? "" : "R") rev=2 \(l.first())")
            loginState = .sent
            loginHeard = false
            return      // the ports once logged in
        }
        portsNow()
    }

    private func loggedIn() {
        let f = onLogin
        onLogin = nil
        f?()
    }

    // Logged in (or no login): announce the ports, and ask for what came meanwhile
    private func portsNow() {
        if !withConsole { announce() }   // -N: up now; a console says so when it starts
        loggedIn()
        for c in chans where c.state == .asked { ask(c) }
        for r in reverses {
            nextID += 1
            r.id = nextID
            send("listen \(r.id) tcp \(r.spec.remote)")
        }
    }

    // How the control channel's link is protected, before anything is signed or a password typed: the box's
    // report (nil: a box from before 0.7.2 sent none), which over LE also says which box this is (boxAddress()).
    // Beside a console only a warning: the console says the rest for its own link.
    private func linkNews(_ report: String?) {
        guard !linkTold else { return }
        linkTold = true
        if let r = report, let a = boxAddress(r, overLE: opener?.what == "LE") { login?.box(a) }
        guard let r = report else {
            // none: a box from before 0.7.2, or not a box. Nothing of our own to go by on a control channel,
            // so say that much before the password is asked or a challenge signed.
            linkWarn(.unsure, "The box didn't say how the forwarding channel is protected: it runs an older btconsole, or it isn't a btconsole box.")
            return
        }
        let (v, what, why) = linkVerdict(parseLink(r))
        if v != .good { linkWarn(v, why) } else if !withConsole { info("[btconsole] link \(what)\(eol)") }
    }

    // The box's answer during the login
    private func loginAnswer(_ msg: String) {
        guard let l = login, loginState == .sent else { return }
        loginHeard = true
        if msg == "password" || msg.hasPrefix("challenge ") { linkNews(nil) }
        var (r, out) = l.answer(msg)
        if r == CA_WRONG {
            say(out.isEmpty ? "wrong password" : out)
            r = CA_PASSWORD
        }
        if r == CA_REPLY {
            if out == "none" && !l.hint.isEmpty { say(l.hint) }
            send("auth " + out)
        } else if r == CA_OK {
            loginState = .done
            if verbose >= 1 { say("forwarding: logged in as \(l.user) with \(out)") }
            l.wipe()
            portsNow()
        } else if r == CA_PASSWORD {
            askPassword("\(l.user)@\(name)'s password (for forwarding): ") { [self] pw in
                guard loginState == .sent, !stopped else { return }
                guard let pw = pw else {
                    loginFailed("not logged in: no key worked, and there's no terminal to ask the password at"); return
                }
                var b = Array(pw.utf8)
                send("auth password=" + Data(b).base64EncodedString())
                memset_s(&b, b.count, 0, b.count)
            }
        } else if r == CA_REFUSED {
            loginFailed("refused: \(out)")
        }
    }

    private func loginFailed(_ why: String) {
        loginState = .failed
        login?.wipe()
        controlDown(why)
    }

    private func line(_ text: String) {
        heard = Date()
        if text == "ping" { send("pong"); return }
        if text.hasPrefix("auth ") { loginAnswer(String(text.dropFirst(5))); return }
        if loginState == .sent {            // nothing else counts before the login is done
            if text.hasPrefix("link ") { loginHeard = true; linkNews(String(text.dropFirst(5))) }
            if text.hasPrefix("token "), text.count == 6 + 32 { token = String(text.dropFirst(6)) }
            return
        }
        trace("from the box: \(text)")
        let f = text.split(separator: " ", maxSplits: 2).map(String.init)
        guard f.count >= 2 else { return }
        // a connection's end can beat its data channel's open (the box's service closed at once): it counts
        if f[0] == "end", f.count == 3, let n = number(f[1]), let total = Int(f[2]), let c = conn(n) { peerEnded(c, total); return }
        if f[0] == "reset", let n = number(f[1]), let c = conn(n) { peerReset(c); return }
        if f[0] == "incoming", f.count == 3, let n = number(f[1]), let port = Int(f[2]) { incoming(n, port); return }
        if let id = Int(f[1]), let r = reverses.first(where: { $0.id == id && !$0.up }) {
            if f[0] == "no" {           // what -R asked for isn't there: btconsole fails
                say("-R \(r.spec.remote):\(r.spec.local): \(name) refused it: \(f.count > 2 ? f[2] : "?")")
                restoreTerminal(); exit(1)
            }
            r.up = true
            say("\(name) port \(r.spec.remote)/tcp -> 127.0.0.1:\(r.spec.local) here")
            return
        }
        guard let id = Int(f[1]), let c = chans.first(where: { $0.id == id && $0.state == .asked }) else { return }
        if f[0] == "no" {
            say("\(c.label): \(name) refused it: \(f.count > 2 ? f[2] : "?")")
            if c.channel != nil { idle(c) } else { forget(c) }
            return
        }
        guard f[0] == "ok", f.count == 3, let n = number(f[2]), n > 0 else { return }
        if c.channel != nil { relay(c); return }
        c.num = n
        c.state = .connecting
        openNext()
    }

    // Open the next data channel that waits for it, if none is being opened: from the run loop, not inside a
    // callback, where an RFCOMM open may never be sent.
    private func openNext() {
        DispatchQueue.main.async { [self] in
            guard let o = opener, opening == nil, !stopped,
                  let c = chans.first(where: { $0.state == .connecting && $0.channel == nil }) else { return }
            opening = c
            trace("\(c.label): data channel: open \(c.num) over \(o.what)")
            o.open(c.num) { [unowned self] pipe, why in
                if opening === c { opening = nil; openNext() }
                guard c.state == .connecting else { return }
                guard let p = pipe else {
                    say("\(c.label): the data channel didn't open: \(why ?? "?")")
                    if c.rev { send("refuse \(c.num) the data channel didn't open") }
                    forget(c); return
                }
                c.channel = p
                p.onData = { [weak self, weak c] in if let self = self, let c = c { self.chanData(c, $0) } }
                p.onClosed = { [weak self, weak c] in if let self = self, let c = c { self.chanClosed(c) } }
                p.onWritable = { [weak self, weak c] in if let self = self, let c = c { self.pump(c); self.progress(c) } }
                relay(c)
            }
        }
    }

    // A channel or PSM as the box writes it: decimal, or 0x... hex
    private func number(_ s: String) -> Int? { s.hasPrefix("0x") ? Int(s.dropFirst(2), radix: 16) : Int(s) }

    private func chan(_ n: Int) -> Chan? { chans.first { $0.num == n && $0.channel != nil && $0.state != .closed } }

    // The connection on channel n, also while its data channel is still opening
    private func conn(_ n: Int) -> Chan? {
        chans.first { $0.num == n && ($0.state == .connecting || $0.state == .relay || ($0.state == .asked && $0.channel != nil)) }
    }

    // ---- local side ----

    // A new connection: on an idle channel if there is one, else on a new one.
    private func newConn(_ l: Listener) -> Chan {
        let c = chans.first(where: { $0.state == .idle }) ?? { let n = Chan(); chans.append(n); return n }()
        nextID += 1
        c.id = nextID; c.spec = l.spec; c.listener = l
        c.state = .asked
        c.last = Date()
        if ctlUp && loginState != .sent { ask(c) }   // else once logged in (portsNow)
        return c
    }

    private func accept(_ l: Listener) {
        let fd = Darwin.accept(l.fd, nil, nil)
        guard fd >= 0 else { return }
        attach(newConn(l), fd)
    }

    // A local TCP connection, for channel c: read once it relays
    private func attach(_ c: Chan, _ fd: Int32) {
        _ = fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK)
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        c.fd = fd
        let rs = DispatchSource.makeReadSource(fileDescriptor: fd, queue: .main)
        rs.setEventHandler { [weak self, weak c] in if let self = self, let c = c { self.netRead(c) } }
        c.readSource = rs                // started once the connection is relaying
        let ws = DispatchSource.makeWriteSource(fileDescriptor: fd, queue: .main)
        ws.setEventHandler { [weak self, weak c] in if let self = self, let c = c { self.netWrite(c) } }
        c.writeSource = ws
    }

    // A TCP connection to port on this Mac's localhost: 127.0.0.1, else ::1. The fd, or why not.
    private func connectLocal(_ port: Int) -> (Int32, String?) {
        var a4 = sockaddr_in()
        a4.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        a4.sin_family = sa_family_t(AF_INET)
        a4.sin_port = in_port_t(UInt16(port).bigEndian)
        a4.sin_addr.s_addr = in_addr_t(UInt32(0x7f000001).bigEndian)
        var fd = socket(AF_INET, SOCK_STREAM, 0)
        if fd >= 0 && withUnsafePointer(to: &a4, { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
            Darwin.connect(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) } }) == 0 { return (fd, nil) }
        let e = errno
        if fd >= 0 { Darwin.close(fd) }
        if e == ECONNREFUSED {
            var a6 = sockaddr_in6()
            a6.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
            a6.sin6_family = sa_family_t(AF_INET6)
            a6.sin6_port = in_port_t(UInt16(port).bigEndian)
            a6.sin6_addr = in6addr_loopback
            fd = socket(AF_INET6, SOCK_STREAM, 0)
            if fd >= 0 && withUnsafePointer(to: &a6, { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.connect(fd, $0, socklen_t(MemoryLayout<sockaddr_in6>.size)) } }) == 0 { return (fd, nil) }
            if fd >= 0 { Darwin.close(fd) }
        }
        return (-1, "nothing on localhost port \(port) (\(String(cString: strerror(e))))")
    }

    // "incoming CH PORT": a connection to the box's -R port; to our localhost, on channel CH
    private func incoming(_ n: Int, _ port: Int) {
        guard let r = reverses.first(where: { $0.up && $0.spec.remote == port }) else {
            send("refuse \(n) port \(port) wasn't asked for"); return
        }
        let (fd, why) = connectLocal(r.spec.local)
        guard fd >= 0 else {
            say("-R \(port): \(why ?? "?")")
            send("refuse \(n) \(why ?? "?")"); return
        }
        if let c = chans.first(where: { $0.num == n && $0.channel != nil && $0.state != .closed }) {   // one of ours
            guard c.state == .idle else { Darwin.close(fd); send("refuse \(n) channel \(n) is busy"); return }
            c.rev = true; c.spec = r.spec; c.last = Date()
            attach(c, fd)
            send("accepted \(n)")
            relay(c)
            return
        }
        let c = Chan()
        chans.append(c)
        c.rev = true; c.spec = r.spec; c.num = n; c.last = Date()
        attach(c, fd)
        c.state = .connecting
        openNext()
    }

    private func udpIn(_ l: Listener) {
        var from = sockaddr_in()
        var len = socklen_t(MemoryLayout<sockaddr_in>.size)
        let n = withUnsafeMutablePointer(to: &from) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
            recvfrom(l.fd, &buf, buf.count, 0, $0, &len) } }
        guard n >= 0 else { return }
        let c = chans.first { $0.listener === l && !$0.netEOF && $0.src.sin_port == from.sin_port &&
                              $0.src.sin_addr.s_addr == from.sin_addr.s_addr &&
                              ($0.state == .asked || $0.state == .connecting || $0.state == .relay) }
            ?? { let c = newConn(l); c.src = from; return c }()
        c.last = Date()
        if c.toBT.count + 2 + n > outLimit { c.dropped += 1; return }   // the channel is behind: this one goes
        c.toBT += [UInt8(n >> 8), UInt8(n & 0xff)] + buf[0..<n]
        if c.state == .relay { pump(c) }
    }

    private func netRead(_ c: Chan) {
        let n = Darwin.read(c.fd, &buf, buf.count)
        if n < 0 && (errno == EAGAIN || errno == EINTR) { return }
        if n < 0 {
            // The local connection failed (a reset): it ends as at its end, and what came from it before
            // still goes, as ssh does; what comes for it now has nowhere to go. No "reset": that would have
            // the box drop what it hasn't passed on yet.
            trace("\(c.label): the local connection failed: \(String(cString: strerror(errno)))")
            closeLocal(c)
            c.toNet = []
            c.discard = true
            c.netEOF = true
            progress(c)
            return
        }
        if n == 0 {
            c.netEOF = true
            setReading(c, false)
            progress(c)
            return
        }
        c.toBT += buf[0..<n]
        if c.toBT.count >= outLimit { setReading(c, false) }
        pump(c)
    }

    private func netWrite(_ c: Chan) {
        while !c.toNet.isEmpty && c.fd >= 0 {
            let n = c.toNet.withUnsafeBytes { Darwin.write(c.fd, $0.baseAddress, $0.count) }
            if n < 0 {
                if errno == EAGAIN || errno == EINTR { setWriting(c, true); return }
                reset(c); return       // the local program went: the box stops
            }
            c.toNet.removeFirst(n)
        }
        setWriting(c, false)
        progress(c)
    }

    private func setReading(_ c: Chan, _ on: Bool) {
        guard let s = c.readSource, on != c.reading else { return }
        c.reading = on
        if on { s.resume() } else { s.suspend() }
    }

    private func setWriting(_ c: Chan, _ on: Bool) {
        guard let s = c.writeSource, on != c.writing else { return }
        c.writing = on
        if on { s.resume() } else { s.suspend() }
    }

    // UDP from the box: each datagram back to the program that sent to us
    private func udpOut(_ c: Chan) {
        guard let l = c.listener else { return }
        while c.toNet.count >= 2 {
            let len = Int(c.toNet[0]) << 8 | Int(c.toNet[1])
            guard c.toNet.count >= 2 + len else { return }
            var to = c.src
            _ = c.toNet.withUnsafeBytes { p in withUnsafePointer(to: &to) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                sendto(l.fd, p.baseAddress! + 2, len, 0, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) } } }
            c.toNet.removeFirst(2 + len)
        }
    }

    // ---- a connection's course ----

    private func relay(_ c: Chan) {
        c.state = .relay
        c.last = Date()
        if c.discard, !c.peerReset, c.num != 0 { send("reset \(c.num)") }   // the local side went while we waited
        if c.fd >= 0 && !c.netEOF { setReading(c, true) }
        if !c.toNet.isEmpty { if c.spec?.udp == true { udpOut(c) } else { netWrite(c) } }   // what came before the "ok"
        pump(c)
        progress(c)
    }

    // The local side failed or went: the box stops sending, and our end follows.
    private func reset(_ c: Chan) {
        closeLocal(c)
        c.toNet = []; c.toBT = []
        if !c.discard && c.state == .relay { send("reset \(c.num)") }
        c.discard = true
        c.netEOF = true
        progress(c)
    }

    // Before the data channel is up too: relay() then acts on it.
    private func peerReset(_ c: Chan) {
        guard c.state != .idle, c.state != .closed else { return }
        c.peerReset = true
        closeLocal(c)
        c.toNet = []; c.toBT = []
        c.discard = true
        c.netEOF = true
        progress(c)
    }

    private func peerEnded(_ c: Chan, _ total: Int) {
        guard c.state != .idle, c.state != .closed, !c.peerEnd else { return }
        c.peerEnd = true
        c.peerTotal = total
        progress(c)
    }

    // Our end once the local side is done and all of it went out; the local write side shut once the
    // box's bytes are all through; idle when both ends are done.
    private func progress(_ c: Chan) {
        guard c.state == .relay else { return }
        if c.peerEnd && c.rcvd >= c.peerTotal && c.toNet.isEmpty {
            if !c.shut && c.fd >= 0 && c.spec?.udp == false { shutdown(c.fd, SHUT_WR) }
            c.shut = true
            if c.spec?.udp == true { c.netEOF = true }
        }
        if c.netEOF && c.toBT.isEmpty && (c.channel?.pending ?? 0) == 0 && !c.endSent {
            c.endSent = true
            send("end \(c.num) \(c.sent)")
        }
        if c.endSent && c.peerEnd && c.rcvd >= c.peerTotal && c.toNet.isEmpty {
            trace("\(c.label): done on channel \(c.num): \(c.rcvd) bytes in, \(c.sent) out")
            idle(c)
        }
    }

    private func closeLocal(_ c: Chan) {
        // a suspended dispatch source must be resumed before it is cancelled
        if let s = c.readSource { if !c.reading { s.resume() }; s.cancel() }
        if let s = c.writeSource { if !c.writing { s.resume() }; s.cancel() }
        c.readSource = nil; c.writeSource = nil; c.reading = false; c.writing = false
        if c.fd >= 0 { Darwin.close(c.fd); c.fd = -1 }
    }

    // The connection is over: the channel waits for the next.
    private func idle(_ c: Chan) {
        if c.dropped > 0 { say("\(c.label): \(c.dropped) datagram\(c.dropped == 1 ? "" : "s") dropped (the channel was slower than they came)") }
        closeLocal(c)
        c.spec = nil; c.listener = nil; c.id = 0; c.rev = false
        c.toBT = []; c.toNet = []
        c.sent = 0; c.rcvd = 0; c.peerTotal = 0
        c.netEOF = false; c.endSent = false; c.peerEnd = false; c.shut = false; c.discard = false
        c.peerReset = false; c.dropped = 0; c.src = sockaddr_in()
        c.state = .idle
    }

    // A channel that never came, or went: gone from the pool (never closed by us: see the top).
    private func forget(_ c: Chan) {
        if opening === c { opening = nil; openNext() }
        idle(c)
        c.detach()
        c.state = .closed
        chans.removeAll { $0 === c }
    }

    // ---- a data channel's events ----

    private func chanData(_ c: Chan, _ bytes: [UInt8]) {
        guard c.state == .relay || c.state == .asked || c.state == .connecting else {
            say("\(c.label): \(bytes.count) bytes out of turn on channel \(c.num)"); return
        }
        c.rcvd += bytes.count
        c.last = Date()
        if c.discard { progress(c); return }
        c.toNet += bytes
        if c.toNet.count > inLimit { say("\(c.label): more came from the box than could be passed on: given up"); reset(c); return }
        if c.state != .relay { return }   // the box's first bytes, before its "ok": kept till then
        if c.spec?.udp == true { udpOut(c); progress(c) } else { netWrite(c) }
    }

    private func chanClosed(_ c: Chan) {
        guard c.state != .closed else { return }
        if c.state == .relay || c.state == .asked { say("\(c.label): the data channel closed") }
        forget(c)
    }

    // Toward the box: what the channel takes now; the rest when it says it can take more
    private func pump(_ c: Chan) {
        guard let ch = c.channel, c.state == .relay else { return }
        c.sent += ch.write(&c.toBT)
        if c.fd >= 0 && !c.netEOF && c.toBT.count < outLimit { setReading(c, true) }
    }
}
