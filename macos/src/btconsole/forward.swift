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
//
// IOBluetooth hands over a channel's data as it comes, with no way to hold it back, so what the local
// program doesn't take yet is queued (up to inLimit, then the connection is given up). Toward the box,
// reading the local socket stops while outLimit bytes wait; a few writes are in flight at a time.
// Everything runs on the main run loop: IOBluetooth's callbacks, and dispatch sources for the sockets.
import Foundation
import IOBluetooth

struct ForwardSpec {
    var local: Int                     // 0: a free port, set by listen()
    let remote: Int, udp: Bool
    var proto: String { udp ? "udp" : "tcp" }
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
private func say(_ m: String) { FileHandle.standardError.write("[btconsole] \(m)\(eol)".data(using: .utf8)!) }

private let outLimit = 256 * 1024     // toward the box: stop reading the local socket
private let inLimit = 4 << 20         // from the box: give up past this
private let inFlight = 4              // channel writes at once
private let udpIdle: TimeInterval = 300
private let answerTime: TimeInterval = 10

private final class Listener {
    let spec: ForwardSpec, fd: Int32
    var source: DispatchSourceRead?
    init(_ spec: ForwardSpec, _ fd: Int32) { self.spec = spec; self.fd = fd }
}

// A data channel, and the connection it carries, if any
private final class Chan {
    enum State { case asked, connecting, relay, idle, closed }
    var state = State.asked
    var num: BluetoothRFCOMMChannelID = 0   // 0 until the box names one
    var channel: IOBluetoothRFCOMMChannel?
    var writes: [UnsafeMutableRawPointer] = []
    // the connection
    var spec: ForwardSpec?, listener: Listener?, id = 0
    var fd: Int32 = -1                 // TCP: the local connection; UDP: -1 (the listener's socket)
    var src = sockaddr_in()            // UDP: the local program's address
    var toBT = [UInt8](), toNet = [UInt8]()
    var readSource: DispatchSourceRead?, writeSource: DispatchSourceWrite?
    var reading = false, writing = false
    var sent = 0, rcvd = 0, peerTotal = 0
    var netEOF = false, endSent = false, peerEnd = false, shut = false, discard = false
    var last = Date()
    var dropped = 0
    var label: String { spec.map { "\($0.remote)/\($0.proto)" } ?? "channel \(num)" }
}

final class Forwarder: NSObject, IOBluetoothRFCOMMChannelDelegate {
    let device: IOBluetoothDevice, name: String, ctlNum: BluetoothRFCOMMChannelID
    private var listeners: [Listener] = []
    private var chans: [Chan] = []
    private var ready = false          // the SDP query done (macOS wants one before it opens a channel)
    private var buf = [UInt8](repeating: 0, count: 65536)
    private var ctl: IOBluetoothRFCOMMChannel?, ctlUp = false, ctlOpening = false
    private var ctlLine = [UInt8](), ctlWrites: [UnsafeMutableRawPointer] = []
    private var nextID = 0
    // The data channel being opened. IOBluetooth opens one RFCOMM channel to a device at a time: a second
    // openRFCOMMChannelAsync while the first is pending gets both completions reported for the second
    // channel, and the first is lost. So the others wait (state .connecting) until it completes.
    private var opening: Chan?
    private var heard = Date()         // the last line from the box
    private let withConsole: Bool      // not -N: losing the box ends the forwards, not btconsole
    private var stopped = false

    init(device: IOBluetoothDevice, name: String, channel: Int, withConsole: Bool) {
        self.device = device; self.name = name; self.ctlNum = BluetoothRFCOMMChannelID(channel)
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

    // What each listener forwards, on stderr; with -N each local port on stdout too.
    func announce() {
        for l in listeners { say("127.0.0.1:\(l.spec.local) -> \(name) port \(l.spec.remote)/\(l.spec.proto)") }
        if !withConsole {
            for l in listeners { print(l.spec.local) }
            fflush(stdout)
            if verbose >= 1 { say("forwarding until interrupted (^C); the box's access list says which ports it allows") }
        }
    }

    // The SDP query is done (or gave up): the control channel, now.
    func start() {
        ready = true
        openControl()
        DispatchQueue.main.asyncAfter(deadline: .now() + 20) { [self] in
            if !ctlUp { controlDown("no answer within 20 s (out of range, or it doesn't forward)") }
        }
    }

    // ---- the control channel ----

    private func openControl() {
        guard ready, ctl == nil, !ctlOpening else { return }
        var ch: IOBluetoothRFCOMMChannel?
        ctlOpening = true
        let st = device.openRFCOMMChannelAsync(&ch, withChannelID: ctlNum, delegate: self)
        trace(String(format: "control channel: open RFCOMM channel %d: 0x%08x", Int(ctlNum), st))
        if ctl == nil { ctl = ch }   // the callback may have come already, and set it
        if st != kIOReturnSuccess { controlDown(String(format: "can't open it: 0x%08x", st)) }
    }

    // The control channel went, or never came: btconsole -N ends (the box closes our data channels). Next to a
    // console the forwards stop: the listeners and local connections close, the Bluetooth channels are left be
    // (closing one can take the console's down too).
    private func controlDown(_ why: String) {
        guard !stopped else { return }
        say("control channel to \(name): \(why)\(withConsole ? "; forwarding stopped" : "")")
        guard withConsole else { exit(1) }
        stopped = true
        for l in listeners { l.source?.cancel(); Darwin.close(l.fd) }
        listeners = []
        for c in chans { closeLocal(c); c.state = .closed }
        chans = []
    }

    // A line to the box (before the control channel is up, requests wait: controlUp asks them)
    private func send(_ text: String) {
        guard let ch = ctl, ctlUp else { return }
        let line = Array((text + "\n").utf8)
        if text != "pong" { trace("to the box: \(text)") }
        let p = malloc(line.count)!
        line.withUnsafeBytes { p.copyMemory(from: $0.baseAddress!, byteCount: line.count) }
        ctlWrites.append(p)
        if ch.writeAsync(p, length: UInt16(line.count), refcon: nil) != kIOReturnSuccess { free(ctlWrites.removeLast()) }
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
            if let ch = ctl, !ch.isOpen() { controlDown("closed") }
            if Date().timeIntervalSince(heard) > 40 { controlDown("nothing from \(name) for 40 s") }
        }
        if verbose >= 1 { say("connected to \(name)") }
        if !withConsole { announce() }   // -N: up now; a console says so when it starts
        for c in chans where c.state == .asked { ask(c) }
    }

    private func line(_ text: String) {
        heard = Date()
        if text == "ping" { send("pong"); return }
        trace("from the box: \(text)")
        let f = text.split(separator: " ", maxSplits: 2).map(String.init)
        guard f.count >= 2 else { return }
        if f[0] == "end", f.count == 3, let n = Int(f[1]), let total = Int(f[2]), let c = chan(n) { peerEnded(c, total); return }
        if f[0] == "reset", let n = Int(f[1]), let c = chan(n) { peerReset(c); return }
        guard let id = Int(f[1]), let c = chans.first(where: { $0.id == id && $0.state == .asked }) else { return }
        if f[0] == "no" {
            say("\(c.label): \(name) refused it: \(f.count > 2 ? f[2] : "?")")
            if c.channel != nil { idle(c) } else { forget(c) }
            return
        }
        guard f[0] == "ok", f.count == 3, let n = Int(f[2]), (1...30).contains(n) else { return }
        if c.channel != nil { relay(c); return }
        c.num = BluetoothRFCOMMChannelID(n)
        c.state = .connecting
        openNext()
    }

    // Open the next data channel that waits for it, if none is being opened: from the run loop, not inside a
    // callback, where an RFCOMM open may never be sent.
    private func openNext() {
        DispatchQueue.main.async { [self] in
            guard opening == nil, let c = chans.first(where: { $0.state == .connecting && $0.channel == nil }) else { return }
            opening = c
            var ch: IOBluetoothRFCOMMChannel?
            let st = device.openRFCOMMChannelAsync(&ch, withChannelID: c.num, delegate: self)
            trace(String(format: "%@: data channel: open RFCOMM channel %d: 0x%08x", c.label, Int(c.num), st))
            c.channel = ch   // a strong reference while it opens
            if st != kIOReturnSuccess {
                say(String(format: "%@: the data channel didn't open: 0x%08x", c.label, st))
                forget(c)
            }
        }
    }

    private func chan(_ n: Int) -> Chan? { chans.first { Int($0.num) == n && $0.channel != nil && $0.state != .closed } }

    // ---- local side ----

    // A new connection: on an idle channel if there is one, else on a new one.
    private func newConn(_ l: Listener) -> Chan {
        let c = chans.first(where: { $0.state == .idle }) ?? { let n = Chan(); chans.append(n); return n }()
        nextID += 1
        c.id = nextID; c.spec = l.spec; c.listener = l
        c.state = .asked
        c.last = Date()
        if ctlUp { ask(c) }
        return c
    }

    private func accept(_ l: Listener) {
        let fd = Darwin.accept(l.fd, nil, nil)
        guard fd >= 0 else { return }
        _ = fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK)
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        let c = newConn(l)
        c.fd = fd
        let rs = DispatchSource.makeReadSource(fileDescriptor: fd, queue: .main)
        rs.setEventHandler { [unowned self, unowned c] in self.netRead(c) }
        c.readSource = rs                // started once the connection is relaying
        let ws = DispatchSource.makeWriteSource(fileDescriptor: fd, queue: .main)
        ws.setEventHandler { [unowned self, unowned c] in self.netWrite(c) }
        c.writeSource = ws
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
        if n < 0 { reset(c); return }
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
        if c.discard, c.num != 0 { send("reset \(c.num)") }   // the local side went while we waited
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

    private func peerReset(_ c: Chan) {
        guard c.state == .relay else { return }
        closeLocal(c)
        c.toNet = []; c.toBT = []
        c.discard = true
        c.netEOF = true
        progress(c)
    }

    private func peerEnded(_ c: Chan, _ total: Int) {
        guard c.state == .relay, !c.peerEnd else { return }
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
        if c.netEOF && c.toBT.isEmpty && c.writes.isEmpty && !c.endSent {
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
        c.spec = nil; c.listener = nil; c.id = 0
        c.toBT = []; c.toNet = []
        c.sent = 0; c.rcvd = 0; c.peerTotal = 0
        c.netEOF = false; c.endSent = false; c.peerEnd = false; c.shut = false; c.discard = false
        c.dropped = 0; c.src = sockaddr_in()
        c.state = .idle
    }

    // A channel that never came, or went: gone from the pool (never closed by us: see the top).
    private func forget(_ c: Chan) {
        if opening === c { opening = nil; openNext() }
        idle(c)
        c.state = .closed
        chans.removeAll { $0 === c }
        DispatchQueue.main.asyncAfter(deadline: .now() + 5) { c.writes.forEach { free($0) }; c.writes = [] }
    }

    // ---- the channels' callbacks: the control channel's, or a data channel's, told apart by number ----

    private func isControl(_ ch: IOBluetoothRFCOMMChannel?) -> Bool { ch != nil && ch!.getID() == ctlNum && (ctl != nil || ctlOpening) }
    private func data(_ ch: IOBluetoothRFCOMMChannel?) -> Chan? {
        guard let ch = ch else { return nil }
        return chans.first { $0.num == ch.getID() && $0.num != 0 && $0.state != .closed }
    }

    func rfcommChannelOpenComplete(_ channel: IOBluetoothRFCOMMChannel!, status error: IOReturn) {
        trace(String(format: "open complete: channel %d, status 0x%08x", Int(channel?.getID() ?? 0), error))
        if isControl(channel) {
            ctl = channel; ctlOpening = false
            guard error == kIOReturnSuccess else {
                controlDown(String(format: "can't reach it: 0x%08x (out of range, not paired, or it doesn't forward)", error))
                return
            }
            controlUp()
            return
        }
        guard let c = data(channel), c.state == .connecting else { return }
        if opening === c { opening = nil; openNext() }
        c.channel = channel
        guard error == kIOReturnSuccess else {
            say(String(format: "%@: the data channel didn't open: 0x%08x", c.label, error))
            forget(c); return
        }
        relay(c)
    }

    func rfcommChannelData(_ channel: IOBluetoothRFCOMMChannel!, data dataPointer: UnsafeMutableRawPointer!, length dataLength: Int) {
        let bytes = UnsafeRawBufferPointer(start: dataPointer, count: dataLength)
        if isControl(channel) {
            for b in bytes {
                if b == 10 {
                    line(String(decoding: ctlLine, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines))
                    ctlLine = []
                } else if ctlLine.count < 512 { ctlLine.append(b) }
            }
            return
        }
        guard let c = data(channel) else { return }
        guard c.state == .relay || c.state == .asked || c.state == .connecting else {
            say("\(c.label): \(dataLength) bytes out of turn on channel \(c.num)"); return
        }
        c.rcvd += dataLength
        c.last = Date()
        if c.discard { progress(c); return }
        c.toNet += bytes
        if c.toNet.count > inLimit { say("\(c.label): more came from the box than could be passed on: given up"); reset(c); return }
        if c.state != .relay { return }   // the box's first bytes, before its "ok": kept till then
        if c.spec?.udp == true { udpOut(c); progress(c) } else { netWrite(c) }
    }

    func rfcommChannelClosed(_ channel: IOBluetoothRFCOMMChannel!) {
        trace(String(format: "closed: channel %d", Int(channel?.getID() ?? 0)))
        if isControl(channel) { controlDown("closed"); return }
        guard let c = data(channel) else { return }
        if c.state == .relay || c.state == .asked { say("\(c.label): the data channel closed") }
        forget(c)
    }

    func rfcommChannelWriteComplete(_ channel: IOBluetoothRFCOMMChannel!, refcon: UnsafeMutableRawPointer!, status error: IOReturn) {
        if isControl(channel) {
            if !ctlWrites.isEmpty { free(ctlWrites.removeFirst()) }
            return
        }
        guard let c = data(channel) else { return }
        if !c.writes.isEmpty { free(c.writes.removeFirst()) }
        if error != kIOReturnSuccess { say(String(format: "%@: a write failed: 0x%08x", c.label, error)); return }
        pump(c)
        progress(c)
    }

    // Writes toward the box, a few at a time, each at most the channel's MTU
    private func pump(_ c: Chan) {
        guard let ch = c.channel, c.state == .relay else { return }
        let mtu = max(48, Int(ch.getMTU()))
        while c.writes.count < inFlight && !c.toBT.isEmpty {
            let n = min(mtu, c.toBT.count)
            let p = malloc(n)!
            c.toBT.withUnsafeBytes { p.copyMemory(from: $0.baseAddress!, byteCount: n) }
            c.toBT.removeFirst(n)
            c.writes.append(p)
            if ch.writeAsync(p, length: UInt16(n), refcon: nil) != kIOReturnSuccess {
                free(c.writes.removeLast()); say("\(c.label): a write didn't go"); return
            }
            c.sent += n
        }
        if c.fd >= 0 && !c.netEOF && c.toBT.count < outLimit { setReading(c, true) }
    }
}
