// SPDX-License-Identifier: GPL-2.0-or-later
// btconsole for macOS: connect to a btconsole server over Bluetooth, RFCOMM or LE, or to a serial adapter (an
// RFCOMM serial port, or a BLE one), and use it as a terminal.
//
//   btconsole [options] NAME|ADDRESS|ID [channel]    interactive; "~." at the start of a line quits
//   btconsole ping [--all] [-c N] NAME|ADDRESS|ID    is the console there? (no login; see src/session.c)
//   btconsole scan [-a] [-t SECONDS]                 what an LE scan finds, and the paired devices
//   btconsole -L LOCAL:REMOTE[/udp] [-N] NAME|ADDRESS   the console, and ports forwarded to the box's
//                                                       localhost (forward.swift); -N: forwards only
//   btconsole --probe NAME|ADDRESS [channel]         send one CR, print what comes back for 8 s, exit
//   btconsole --list | --profiles | --version
//
// Connecting is a race (docs/PLAN.md, "One client"): RFCOMM (rfcomm.swift) against the box's L2CAP channel
// over LE (le.swift), the expected winner first and the other after a head start. The first open stream wins,
// and the other is closed completely before anything is sent. The GATT service never races: it is used once
// RFCOMM has failed too, or when RFCOMM isn't a candidate. With a classic link to the box up already it is
// RFCOMM alone: LE would reach the service over that link, where the channel can't be. What it knows of each
// box, and which transport won the last time, is in ~/.btconsole/hosts (hosts.swift). Everything runs on the
// main run loop: IOBluetooth's callbacks and CoreBluetooth's.
//
// Bluetooth access (TCC) needs NSBluetoothAlwaysUsageDescription, so Info.plist is linked into the binary;
// macOS asks once per terminal app that runs it. Build: make (see ../../Makefile). -v says what happens; -vv or
// BTCONSOLE_DEBUG=1 traces.
//
// Terminal size (as in src/term.h): the server asks with CSI 18 t and turns on CSI ? 2048 h. We answer the
// first and send the resize reports ourselves, so the size reaches the server whatever the terminal supports.
// That, "~." and the link report are in ../Common.swift.
import CoreBluetooth
import Foundation
import IOBluetooth

setvbuf(stdout, nil, _IONBF, 0)

enum Transport: String { case rfcomm, l2cap, gatt }

// An open byte stream to the box, whichever transport carries it.
protocol Link: AnyObject {
    var transport: Transport { get }
    var what: String { get }        // what carries it, for "connected to NAME over ..."
    var local: LinkInfo { get }     // how it's protected, as far as this side can tell
    var onData: ([UInt8]) -> Void { get set }
    var onClosed: () -> Void { get set }
    func send(_ bytes: [UInt8])
    func close()                    // all of it: the channel, a pending connection, the link where this opened it
    var unsent: Int { get }         // bytes queued here, not yet taken by the system
}
extension Link { var unsent: Int { 0 } }

// ---- what is known of the box ----

struct Target {
    var name: String                // as given
    var entry: String?              // its name in the hosts file; nil for an address or an ID
    var classic: String?            // AA:BB:CC:DD:EE:FF
    var channel = 22
    var le: UUID?
    var scanNames: [String] = []    // to look for it by in an LE scan, while le is nil
    var profile: String?
    var last: Transport?
    var ms: [Transport: Int] = [:]
    var user: String?               // user=: who logs in
    var identities: [String] = []   // identity=FILE or USER:FILE: a key to offer first

    // The key file to offer first for USER (nil: the local user), ~/ expanded: ca_identity() picks it.
    func identity(for user: String?) -> String? {
        let ptrs: [UnsafePointer<CChar>?] = identities.map { UnsafePointer(strdup($0)) }
        defer { ptrs.forEach { free(UnsafeMutablePointer(mutating: $0)) } }
        guard let id = ca_identity(ptrs, Int32(ptrs.count), user).map({ String(cString: $0) }) else { return nil }
        return id.hasPrefix("~/") ? NSHomeDirectory() + "/" + id.dropFirst(2) : id
    }
    var box = false                 // box=btconsole: it sent a link report, so it takes a key login
}

// IOBluetooth can list a device twice (e.g. after re-pairing); one entry per address.
func pairedDevices() -> [IOBluetoothDevice] {
    var seen = Set<String>()
    return ((IOBluetoothDevice.pairedDevices() as? [IOBluetoothDevice]) ?? [])
        .filter { seen.insert(($0.addressString ?? "").uppercased()).inserted }
        .sorted { ($0.name ?? "").lowercased() < ($1.name ?? "").lowercased() }
}

func device(_ address: String) -> IOBluetoothDevice {
    guard let d = IOBluetoothDevice(addressString: address.replacingOccurrences(of: ":", with: "-")) else {
        fail("btconsole: bad address \(address)")
    }
    return d
}

// WHO: an address, an ID, or a name: from the hosts file, a paired device's (exact, or a unique part of 3+
// characters; then saved), and while no le= is known, a name to look for in an LE scan.
func resolve(_ who: String, leOnly: Bool) -> Target {
    var t = Target(name: who)
    if isAddress(who) { t.classic = linuxAddress(who); return t }
    if let id = UUID(uuidString: who) { t.le = id; return t }
    t.entry = String(who.map { $0.isWhitespace ? "-" : $0 })
    let h = findHost(who)
    if let h = h {
        t.entry = h.name
        if let c = h["classic"], isAddress(c) { t.classic = linuxAddress(c) }
        if let c = h["channel"].flatMap({ Int($0) }), (1...30).contains(c) { t.channel = c }
        t.le = h["le"].flatMap { UUID(uuidString: $0) }
        t.profile = h["profile"]
        t.last = h["last"].flatMap { Transport(rawValue: $0) }
        t.user = h["user"].flatMap { $0.isEmpty ? nil : $0 }
        t.identities = h.fields.filter { $0.key == "identity" }.map { $0.value }
        t.box = h["box"] == "btconsole"
        for tr in [Transport.rfcomm, .l2cap] { if let v = h["\(tr.rawValue)_ms"].flatMap({ Int($0) }), v > 0 { t.ms[tr] = v } }
    }
    var known = (t.classic.map { device($0).name } ?? nil).map(plainName)
    if t.classic == nil && t.profile == nil && !leOnly {
        let paired = pairedDevices()
        var matches = paired.filter { ($0.name ?? "").lowercased() == who.lowercased() }
        if matches.isEmpty && who.count >= 3 {
            matches = paired.filter { ($0.name ?? "").lowercased().contains(who.lowercased()) }
        }
        if matches.count > 1 && h == nil {
            fail("btconsole: \"\(who)\" matches several paired devices: " + matches.map { plainName($0.name ?? "?") }.joined(separator: ", "))
        }
        if matches.count == 1, let d = matches.first, let a = d.addressString {
            t.classic = linuxAddress(a)
            known = d.name.map(plainName)
            info("[btconsole] \(who): \(known ?? "?") (\(t.classic!))\n")
            saveHost(t.entry!, comment: known ?? "") { $0["classic"] = t.classic }
        }
    }
    if t.le == nil { t.scanNames = [who] + (known.map { [$0] } ?? []) }
    return t
}

// After a connection: the winner, and its time to connect, smoothed: new = (3 * old + this) / 4.
func remember(_ link: Link, _ ms: Int, raced: Bool) {
    guard let entry = target.entry else { return }
    saveHost(entry) { h in
        if raced { h["last"] = link.transport.rawValue }
        guard link.transport != .gatt else { return }
        let key = "\(link.transport.rawValue)_ms"
        h[key] = String(h[key].flatMap { Int($0) }.map { (3 * $0 + ms) / 4 } ?? ms)
    }
}

// ---- the race ----

// RFCOMM and the L2CAP channel race: the L2CAP channel first, the quicker one, where it has won before or,
// with no history, where the box's LE ID is known (else RFCOMM first), the other after a head start (half as long again as the first's usual
// time to connect, 0.25 to 0.75 s; 0.5 s without one) or at once when the first fails. The first open stream wins; the other is closed completely
// before the winner is handed on. The GATT service (SERVICEOK) only once RFCOMM has failed or with none.
final class Race {
    enum State { case waiting, running, noChannel, failed }
    let rf: RFCOMMLink?, le: LELink?, serviceOK: Bool
    var both: Bool { rf != nil && le != nil }
    private var rfState = State.waiting, leState = State.waiting
    private var over = false, rfStart = Date()
    private let t0 = Date()
    private var reasons: [String] = []
    private var done: (Link?, Int, String) -> Void = { _, _, _ in }   // the winner and its time to connect, or why none

    init(rf: RFCOMMLink?, le: LELink?, serviceOK: Bool) { self.rf = rf; self.le = le; self.serviceOK = serviceOK }

    private func trace(_ m: String) { dbg("race +\(Int(Date().timeIntervalSince(t0) * 1000)) ms: \(m)") }

    func run(last: Transport?, ms: [Transport: Int], _ done: @escaping (Link?, Int, String) -> Void) {
        self.done = done
        guard let le = le, rf != nil, le.useChannel else {   // nothing races
            if rf != nil { startRF() } else { startLE() }
            return
        }
        // not the last winner: the one started first nearly always wins, so that would keep whichever happened to
        let leFirst = ms[.l2cap] != nil || (last == nil && le.id != nil)
        // half as long again as the first's smoothed time to connect, 250 to 750 ms: it only keeps the second
        // off the radio while a quick first finishes; a slow first is no reason to wait longer for the other
        let head = ms[leFirst ? .l2cap : .rfcomm].map { min(max($0 * 3 / 2, 250), 750) } ?? 500
        trace("\(leFirst ? "l2cap" : "rfcomm") first, the other after \(head) ms" + (last != nil ? " (last time: \(last!.rawValue))" : ""))
        leFirst ? startLE() : startRF()
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(head)) { [self] in
            guard !over, (leFirst ? rfState : leState) == .waiting else { return }
            trace("head start over")
            leFirst ? startRF() : startLE()
        }
    }

    private func startRF() {
        guard let rf = rf, rfState == .waiting, !over else { return }
        rfState = .running
        rfStart = Date()
        trace("rfcomm: started (\(rf.device.addressString ?? "?") channel \(rf.channelID))")
        rf.open { [self] why in
            guard !over else { return }
            guard let why = why else { win(rf, since: rfStart); return }
            rfState = .failed
            reasons.append("rfcomm: \(why)")
            trace("rfcomm: failed: \(why)")
            guard let le = le else { lost(); return }
            le.useService = serviceOK
            switch leState {
            case .waiting: startLE()
            case .noChannel: if serviceOK { trace("gatt: using the service"); le.serviceNow() } else { lost() }
            case .failed: lost()
            case .running: break   // the service is allowed now, if the channel fails
            }
        }
    }

    private func startLE() {
        guard let le = le, leState == .waiting, !over else { return }
        leState = .running
        le.useService = serviceOK && (rf == nil || rfState == .failed)
        trace("ble: started (\(le.id?.uuidString ?? "a scan for \"\(le.names.first ?? "")\""); "
              + "\(le.useChannel ? "the L2CAP channel" : "")\(le.useChannel && le.useService ? ", then " : "")\(le.useService ? "the service" : ""))")
        le.open { [self] outcome in
            guard !over else { return }
            switch outcome {
            case .open: win(le, since: le.connectStart)
            case .noChannel(let why):
                leState = .noChannel
                reasons.append("ble: no L2CAP channel (\(why))")
                trace("ble: no L2CAP channel (\(why)); the service only if rfcomm fails")
                if rfState == .waiting { startRF() } else if rf == nil || rfState == .failed { lost() }
            case .failed(let why):
                leState = .failed
                reasons.append("ble: \(why)")
                trace("ble: failed: \(why)")
                if rfState == .waiting { startRF() } else if rf == nil || rfState == .failed { lost() }
            }
        }
    }

    private func win(_ link: Link, since: Date) {
        over = true
        let ms = Int(Date().timeIntervalSince(since) * 1000)
        trace("\(link.transport.rawValue) won, open in \(ms) ms")
        if link === rf, let le = le, leState != .failed {
            trace("ble: closed (\(leState == .waiting ? "not started" : leState == .noChannel ? "connected, no channel" : "still connecting"))")
            le.close()
        } else if link === le, let rf = rf, rfState != .failed {
            trace("rfcomm: closed (\(rfState == .waiting ? "not started" : "still opening"))")
            rf.close(keepLink: true)
        }
        done(link, ms, "")
    }

    private func lost() {
        over = true
        rf?.close(); le?.close()
        done(nil, 0, reasons.joined(separator: "; "))
    }
}

// Whether this Mac has paired with the box: by its classic address, or, where that isn't known, by name.
func pairedHere() -> Bool {
    if let c = target.classic { return device(c).isPaired() }
    let names = Set(target.scanNames.map { $0.lowercased() })
    return pairedDevices().contains { names.contains(($0.name ?? "").lowercased()) }
}

// The race for the box: RFCOMM where a classic address is known, LE where an ID is or a name to scan for.
// ONLY: that transport alone (ping --all).
// A box this Mac hasn't paired with: its GATT service alone. That is where macOS pairs over LE, during the
// box's pairing mode, and gets the classic key with it; over RFCOMM it would pair over classic only, with
// no key for LE, and over the L2CAP channel it doesn't pair at all.
func newRace(only: Transport? = nil, announce: Bool) -> Race {
    var rf: RFCOMMLink?, lel: LELink?
    let pairing = only == nil && !noRFCOMM && !leOnly && !noBLE && !pairedHere()
    if pairing {
        err("btconsole: \(target.name) isn't paired with this Mac: pairing over Bluetooth LE, through its service "
            + "(the box needs pairing mode open; macOS asks)\r\n")
    }
    if !pairing, (only.map { $0 == .rfcomm } ?? (!noRFCOMM && !leOnly)), let c = target.classic {
        rf = RFCOMMLink(device(c), channel: target.channel, strictSDP: mode == .ping)
    }
    if (only.map { $0 != .rfcomm } ?? !noBLE) && (target.le != nil || !target.scanNames.isEmpty) {
        if let r = rf, r.device.isConnected() {
            dbg("race: a classic link to \(target.classic!) is up already: RFCOMM only")
        } else {
            let l = LELink(id: target.le, names: target.scanNames, opts: leOpts,
                           useChannel: only.map { $0 == .l2cap } ?? (!noChannel && !pairing), useService: false)
            l.announce = announce && rf == nil
            l.found = { id, name in
                target.le = id
                if let e = target.entry { saveHost(e, comment: name) { $0["le"] = id.uuidString } }
            }
            lel = l
        }
    }
    rf?.announce = announce && lel == nil
    return Race(rf: rf, le: lel, serviceOK: only.map { $0 == .gatt } ?? true)
}

// Over Bluetooth LE, macOS tells a program no address: which device answered is known by its name or by
// an ID that means something on this Mac only. The box says its own address in its report (addr=, from
// 0.7.2), and that is compared with what this Mac has paired: the address the hosts file or the paired
// devices give for this box, if there is one. Another address is another device: a second box of the same
// name, or one that pretends, and btconsole stops before anything is signed or a password typed. Returns
// the address to hold a key login to (the box's challenge names it), or nil where there is none to go by.
// A device that lies about its address isn't caught here: only the pairing's key, which macOS checks for a
// device it has paired, tells that.
func boxAddress(_ report: String, overLE: Bool) -> String? {
    guard overLE, let said = reportAddress(report) else { return target.classic }
    if let known = target.classic {
        if known != said {
            fail("btconsole: \(target.name) answered over Bluetooth LE and says its address is \(said), but the box this Mac "
                 + "paired by that name is \(known): another device. Closed, before any login.", 1)
        }
        return known
    }
    if pairedDevices().contains(where: { linuxAddress($0.addressString ?? "") == said }) {
        target.classic = said    // the same box over both: RFCOMM can reach it too, from now on
        if let e = target.entry { saveHost(e) { $0["classic"] = said } }
        return said
    }
    err("[btconsole] \(target.name) says its address is \(said), which no device paired with this Mac has: "
        + "if it has no classic Bluetooth, that is as it should be; if it has, this isn't the box you paired\r\n")
    return nil
}

// ---- the session ----

final class Session {
    let link: Link
    var gotData = false, mode2048 = false, flushGeneration = 0
    var login: KeyLogin?                // the console's key login, if it was started (consoleLogin())
    // The forwards' login counts here too: the token the box gave them, presented once the box has had our
    // own keys (all refused, or there were none) and hasn't logged us in by one (via(), authMessages())
    private var viaToken: String?, viaSent = false, loggedIn = false
    private var holding = false         // the forwards are logging in: the terminal is theirs, output waits
    private var heldOut: [UInt8] = []
    let linkScanner = LinkScanner(), watch = LinkWatch()
    lazy var scanner = CSIScanner { [unowned self] c in
        pendingCursor.sequence(c)
        if c.priv == 0 && !c.inter && c.final == UInt8(ascii: "t") && c.params == [18] {
            if let r = sizeReport(8) { DispatchQueue.main.async { self.link.send(r) } }
            return true
        }
        if c.priv == UInt8(ascii: "?") && (c.final == UInt8(ascii: "h") || c.final == UInt8(ascii: "l")) && c.params.contains(2048) {
            self.mode2048 = c.final == UInt8(ascii: "h")
            if self.mode2048, let r = sizeReport(48) { DispatchQueue.main.async { self.link.send(r) } }
            return c.params.count == 1   // combined with other modes: let the terminal have those
        }
        return false
    }

    init(_ link: Link) { self.link = link }

    // HOLD: the forwards log in first (a password may be asked on the terminal); takeTerminal() then
    func start(hold: Bool = false) {
        info("[btconsole] connected to \(target.name) over \(link.what); ~. to quit\r\n")
        watch.local = link.local
        watch.onReport = { [unowned self] r in
            if let a = boxAddress(r, overLE: link.transport != .rfcomm) { login?.box(a) }
        }
        link.onData = { [unowned self] in incoming($0) }
        link.onClosed = { [unowned self] in closed() }
        // first the login, then the kernel log's marker, then the wake-up CR: the box takes them in that order
        if let l = login { link.send(Array((authOSC + l.first() + (forwarder != nil ? " forward=1" : "") + "\u{07}").utf8)) }
        if dmesg { link.send(Array("\u{1b}]btconsole;kmsg-replay\u{07}".utf8)) }
        // ^U: a box before 0.7 hands the login to its getty as a typed user name; this kills that line, and the
        // CR gets a fresh prompt. A box from 0.7 on drops it with the rest up to the CR (src/sshkey.h AUTH_KILL)
        if login != nil { link.send([0x15]) }
        if sendCR { link.send([13]) }
        holding = hold
        if !hold { takeTerminal() }
    }

    // Raw mode, the keyboard, and what came meanwhile
    func takeTerminal() {
        guard !terminalTaken else { return }
        terminalTaken = true
        holding = false
        if isatty(STDIN_FILENO) != 0 {
            tcgetattr(STDIN_FILENO, &savedTermios); termiosSaved = true
            var raw = savedTermios
            cfmakeraw(&raw)
            tcsetattr(STDIN_FILENO, TCSANOW, &raw)
            restoreTerminalOnSignals()
            pendingCursor.enabled = isatty(STDOUT_FILENO) != 0
        }
        if !heldOut.isEmpty { FileHandle.standardOutput.write(Data(heldOut)); heldOut = [] }
        signal(SIGWINCH, SIG_IGN)
        winchSource = DispatchSource.makeSignalSource(signal: SIGWINCH, queue: .main)
        winchSource?.setEventHandler { [unowned self] in if mode2048, let r = sizeReport(48) { link.send(r) } }
        winchSource?.resume()
        startKeyboard(send: { [unowned self] in pendingCursor.keys(); link.send($0) },
                      quit: { [unowned self] in restoreTerminal(); err(verbose >= 1 ? "\r\n[btconsole] closed\r\n" : "\r\n"); end() },
                      // the end of input: what is still queued goes first (--pace can take a while), then a
                      // moment for the rest to go out
                      end: { [unowned self] in drained(until: Date() + 60) })
    }

    private func drained(until: Date) {
        if link.unsent > 0 && Date() < until {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) { [unowned self] in drained(until: until) }
            return
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { [unowned self] in end() }
    }

    func end() -> Never {
        restoreTerminal()
        link.close()
        exit(0)
    }

    private var terminalTaken = false

    private func output(_ b: [UInt8]) {
        if holding { if heldOut.count < 1 << 20 { heldOut += b }; return }
        FileHandle.standardOutput.write(Data(b)); pendingCursor.track(b)
    }

    // The box's key-login messages: the answers go back as they came, in its OSC
    private func authMessages() {
        while !linkScanner.auths.isEmpty {
            let msg = linkScanner.auths.removeFirst()
            guard let l = login else { continue }
            let (r, out) = l.answer(msg)
            if r == CA_REPLY {
                if out == "none" && !l.hint.isEmpty { err("\r\n[btconsole] \(l.hint)\r\n") }
                link.send(Array((authOSC + out + "\u{07}").utf8))
                if out == "none" { via(viaToken) }
            } else if r == CA_OFF {
                via(viaToken)   // a box that takes no keys still takes the forwards' token
            } else if r == CA_OK {
                loggedIn = true
                info("\r\n[btconsole] logged in as \(l.user) with \(out)\r\n")
                l.wipe()
            }
        }
    }

    // The token of the forwards' login (nil: none, a box before 0.7.2): theirs is this console's login too
    func via(_ token: String?) {
        viaToken = token
        guard let t = token, let l = login, l.done, !loggedIn, !viaSent else { return }
        viaSent = true
        link.send(Array((authOSC + "via=" + t + "\u{07}").utf8))
    }

    // The box's END_MARKER (src/session.h): the session is over, whatever macOS says of the channel
    static let endMarker = Array("\u{1b}]btconsole;end\u{07}".utf8)
    var endTail: [UInt8] = []

    func incoming(_ data: [UInt8]) {
        gotData = true
        pendingCursor.answered()
        var bytes = data, ended = false
        let seen = endTail + bytes
        if let r = find(Session.endMarker, in: seen) {
            ended = true
            let cut = max(0, r - endTail.count)     // where it starts in this chunk (its start may have come before)
            bytes = Array(bytes[..<cut])
        }
        endTail = Array(seen.suffix(Session.endMarker.count - 1))
        let out = scanner.feed(watch.feed(linkScanner, bytes))
        authMessages()
        if watch.done && watch.sawReport && !target.box, let e = target.entry {
            target.box = true   // btconsole serve: the next connection logs in with a key
            saveHost(e) { $0["box"] = "btconsole" }
        }
        if !out.isEmpty { output(out) }
        if ended { closed(); return }
        if !scanner.buf.isEmpty || linkScanner.holding {   // unfinished: if nothing follows soon, it wasn't one of ours (e.g. a lone ESC)
            flushGeneration += 1
            let gen = flushGeneration
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.03) { [unowned self] in
                guard gen == flushGeneration else { return }
                let b = scanner.feed(linkScanner.flush()) + scanner.flush()
                if !b.isEmpty { output(b) }
            }
        }
    }

    private func find(_ needle: [UInt8], in hay: [UInt8]) -> Int? {
        guard hay.count >= needle.count else { return nil }
        for i in 0...(hay.count - needle.count) where hay[i] == needle[0] && Array(hay[i..<i + needle.count]) == needle { return i }
        return nil
    }

    // The far end closed the channel, or the link dropped.
    func closed() {
        if !heldOut.isEmpty { FileHandle.standardOutput.write(Data(heldOut)); heldOut = [] }
        restoreTerminal()
        err(verbose >= 1 ? "\r\n[btconsole] connection closed\r\n" : "\r\n")
        if !gotData {
            err("  (before any output: is this Mac paired with the box? Its log says why)\n")
            exit(1)
        }
        exit(0)
    }
}

// The console's key login, for a box that is btconsole serve: over its L2CAP channel, one that sent a link
// report before (the hosts file's box=), or when a user was named. Not for a serial adapter, which would put
// it on its serial line.
func consoleLogin(_ link: Link) -> KeyLogin? {
    let user = loginUser ?? target.user
    guard link.transport == .l2cap || target.box || user != nil, target.profile == nil, !leOnly else { return nil }
    return KeyLogin(purpose: "console", user: user, explicit: user != nil, classic: target.classic,
                    identity: loginIdentity ?? target.identity(for: user))
}

// --probe: one CR, and what comes back within 8 s.
func probe(_ link: Link) {
    var received: [UInt8] = []
    func done() -> Never {
        print("received: \(String(decoding: received, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines))")
        link.close()
        exit(received.isEmpty ? 1 : 0)
    }
    link.onData = { received += $0 }
    link.onClosed = { done() }
    link.send([13])
    DispatchQueue.main.asyncAfter(deadline: .now() + 8) { done() }
}

// ---- ping: the marker, and the pong line; the server answers it without starting a login (ping_check in
// src/session.c). Each round on a connection of its own; --all: the rounds over each transport in turn. ----

var pingWays: [Transport?] = []
var pingRound = 0, pongs = 0, pingConnects: [Int] = [], pingFailed = 0

func describePong(_ line: String) -> String {
    var kv: [String: String] = [:]
    for f in line.split(separator: " ") { let p = f.split(separator: "=", maxSplits: 1); if p.count == 2 { kv[String(p[0])] = String(p[1]) } }
    let host = plainName(kv["host"] ?? "?")   // the box's words, on this terminal
    if kv["enrolled"] == "no" { return "host \(host) (this Mac isn't enrolled: it gets a passkey prompt first)" }
    if kv["access"] == "no" { return "host \(host) (its access list gives this Mac no console)" }
    var up = "?"
    if let u = Int(kv["uptime"] ?? ""), u >= 0 {
        up = u >= 86400 ? "\(u / 86400)d \(u % 86400 / 3600)h" : u >= 3600 ? "\(u / 3600)h \(u % 3600 / 60)m" : "\(u / 60)m"
    }
    let n = Int(kv["sessions"] ?? "") ?? -1
    return "host \(host), btconsole \(plainName(kv["version"] ?? "?")), up \(up), \(n) session\(n == 1 ? "" : "s") open"
}

func pingNextWay() {
    guard let way = pingWays.first else { exit(pingFailed == 0 ? 0 : 1) }
    if pingAll { print("\(way?.rawValue ?? ""):") }
    pingRound = 0; pongs = 0; pingConnects = []
    pingOnce(way)
}

func pingOnce(_ way: Transport?) {
    pingRound += 1
    var done = false, received: [UInt8] = [], link: Link?, connect = 0, t2 = Date()
    func finish(_ ok: Bool, _ line: String) {
        guard !done else { return }
        done = true
        print(line)
        if ok { pongs += 1; pingConnects.append(connect) }
        link?.close()
        if pingRound < pingCount {
            DispatchQueue.main.asyncAfter(deadline: .now() + 1) { pingOnce(way) }
            return
        }
        if pingCount > 1 {
            var s = "\(pingCount) pings, \(pongs) pongs"
            if !pingConnects.isEmpty {
                s += ", connect min/avg/max \(pingConnects.min()!)/\(pingConnects.reduce(0, +) / pingConnects.count)/\(pingConnects.max()!) ms"
            }
            print(s)
        }
        if pongs == 0 { pingFailed += 1 }
        pingWays.removeFirst()
        DispatchQueue.main.asyncAfter(deadline: .now() + (pingWays.isEmpty ? 0 : 1)) { pingNextWay() }
    }
    func check() {
        // bytes, not String: Swift counts "\r\n" as one Character, so a search for "\n" misses it
        let tag = Array("btconsole-pong".utf8)
        guard let l = link, received.count >= tag.count,
              let s = (0...(received.count - tag.count)).first(where: { Array(received[$0..<($0 + tag.count)]) == tag }),
              let nl = received[s...].firstIndex(of: 10) else { return }
        let line = String(decoding: received[s..<nl], as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
        _ = boxAddress(line, overLE: l.transport != .rfcomm)   // the pong's report says which box answered
        finish(true, "  pong in \(Int(Date().timeIntervalSince(t2) * 1000)) ms: \(describePong(line))" + linkPingLines(line, l.local))
    }
    race = newRace(only: way, announce: false)
    let r = race!
    r.run(last: target.last, ms: target.ms) { l, ms, why in
        guard let l = l else { finish(false, "no answer from \(target.name): \(why)"); return }
        link = l; connect = ms; t2 = Date()
        remember(l, ms, raced: way == nil && r.both)
        print("connected to \(target.name) over \(l.what) in \(ms) ms")
        l.onData = { received += $0; check() }
        l.onClosed = { check(); finish(false, "  closed without a pong") }
        l.send(Array("\u{1b}]btconsole;ping\u{07}".utf8))
        DispatchQueue.main.asyncAfter(deadline: .now() + 3) {
            finish(false, String(decoding: received, as: UTF8.self).contains("too many sessions")
                ? "  btconsole answers, but all its sessions are in use"
                : "  no pong within 3 s: not a btconsole server (a serial adapter doesn't answer a ping), or an older one")
        }
    }
}

// ---- scan, --list ----

// What an LE scan finds and the paired devices, one line per box: by the hosts file's name for it, else by
// its own. Without -a, only what looks like a serial port: an LE service it knows, a paired device with a
// Serial Port record (or none known yet), or one in the hosts file.
func scan() {
    var seen: [UUID: (name: String, rssi: Int, services: [CBUUID])] = [:]
    central.discovered = { p, name, services, rssi in
        let old = seen[p.identifier]
        seen[p.identifier] = (name.isEmpty ? (old?.name ?? "") : name, rssi, services.isEmpty ? (old?.services ?? []) : services)
    }
    central.whenOn {
        err("scanning for \(Int(scanSeconds)) s...\n")
        central.manager.scanForPeripherals(withServices: nil, options: nil)
        DispatchQueue.main.asyncAfter(deadline: .now() + scanSeconds) {
            central.manager.stopScan()
            printScan(seen)
        }
    }
}

func printScan(_ seen: [UUID: (name: String, rssi: Int, services: [CBUUID])]) -> Never {
    struct Row { var name = "", address: String?, id: UUID?, rssi: Int?, profile: String?, known = false }
    let hosts = readHosts()
    var rows: [String: Row] = [:]
    func key(_ h: Host?, _ name: String, _ other: String) -> String {
        h.map { $0.name.lowercased() } ?? (name.isEmpty ? other : name.lowercased())
    }
    for d in pairedDevices() {
        guard let a = d.addressString.map(linuxAddress) else { continue }
        let h = hosts.first { $0["classic"].map(linuxAddress) == a }
        let serial = d.services == nil || (d.services ?? []).isEmpty || d.getServiceRecord(for: IOBluetoothSDPUUID(uuid16: 0x1101)) != nil
        guard scanAll || serial || h != nil else { continue }
        let dn = d.name.map(plainName)
        let k = key(h, dn ?? "", a)
        rows[k, default: Row()].name = dn ?? h?.name ?? "?"
        rows[k]!.address = a
        rows[k]!.known = rows[k]!.known || h != nil
    }
    for (id, s) in seen {
        let h = hosts.first { $0["le"].flatMap { UUID(uuidString: $0) } == id }
        let profile = profiles.first { s.services.contains($0.service) }?.name
        let k = key(h, s.name, id.uuidString)
        guard scanAll || profile != nil || h != nil || rows[k] != nil else { continue }
        if rows[k] == nil || rows[k]!.name == "?" { rows[k, default: Row()].name = s.name.isEmpty ? (h?.name ?? "-") : s.name }
        rows[k]!.id = id; rows[k]!.rssi = s.rssi; rows[k]!.profile = profile
    }
    if rows.isEmpty {
        print("nothing found" + (scanAll ? "" : " that looks like a serial port (btconsole scan -a shows every device)"))
        exit(1)
    }
    func pad(_ s: String, _ n: Int) -> String { s.padding(toLength: max(n, s.count), withPad: " ", startingAt: 0) }
    print(pad("name", 24) + " " + pad("transports", 11) + " " + pad("address", 17) + " " + pad("LE ID", 36) + "  rssi  profile")
    let sorted = rows.values.sorted { ($0.rssi ?? -999, $1.name.lowercased()) > ($1.rssi ?? -999, $0.name.lowercased()) }
    for r in sorted {
        let tr = [r.address != nil ? "rfcomm" : nil, r.id != nil ? "le" : nil].compactMap { $0 }.joined(separator: ",")
        print(pad(r.name, 24) + " " + pad(tr, 11) + " " + pad(r.address ?? "-", 17) + " " + pad(r.id?.uuidString ?? "-", 36) + "  "
              + (r.rssi.map { String(format: "%4d", $0) } ?? "   -") + "  \(r.profile ?? "-")")
    }
    exit(0)
}

func list() -> Never {
    print("\(hostsFile.path):")
    let hosts = readHosts()
    if hosts.isEmpty { print("  (none)") }
    for h in hosts { print("  " + h.line) }
    print("paired with this Mac (connect by name, or a unique part of it):")
    let paired = pairedDevices()
    if paired.isEmpty { print("  (none)") }
    for d in paired {
        let name = d.name.map(plainName) ?? "?"
        print("  \(name.padding(toLength: max(24, name.count), withPad: " ", startingAt: 0)) \(linuxAddress(d.addressString ?? "?"))")
    }
    exit(0)
}

// ---- options ----

// CFBundleShortVersionString of the Info.plist linked into the binary; the Makefile fills it in.
let btconsoleVersion = (Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String) ?? "unknown"

let usage = """
    btconsole \(btconsoleVersion) (macOS client): a login console over Bluetooth, RFCOMM or LE

    usage: btconsole [options] NAME|ADDRESS|ID [channel]  connect ("~." at the start of a line quits)
           btconsole ping [--all] [-c N] NAME|ADDRESS|ID  is the console there? (--all: over each transport
                                                         in turn; -c, --count: N rounds)
           btconsole scan [-a] [-t SECONDS]           what an LE scan finds, and the paired devices (-a: all)
           btconsole [options] -L LOCAL:REMOTE[/udp] [-R BOX:LOCAL] [...] [-N] NAME|ADDRESS
                                                      the console, and ports forwarded to the box's localhost
                                                      (-L), or from it to this Mac's (-R)
           btconsole --probe NAME|ADDRESS [channel]   send one CR, print what comes back for 8 s
           btconsole --list                           ~/.btconsole/hosts and the Mac's paired devices
           btconsole --profiles                       the BLE serial adapters it knows
           btconsole -V, --version
    NAME is a name from ~/.btconsole/hosts, of a device paired with this Mac, or one a device advertises over
    LE; what is found is added to the hosts file. ADDRESS is a Bluetooth address (RFCOMM, channel 22 unless
    given), ID the UUID macOS gives an LE device (btconsole scan).
    It tries RFCOMM and the box's L2CAP channel over LE, the one that won the last time first, and uses the
    first that opens; the box's GATT service only if RFCOMM doesn't. A box not paired with this Mac: the GATT
    service alone, so that macOS pairs over LE during the box's pairing mode, which covers RFCOMM too.
    logging in (as ssh: the box checks the user's ~/.ssh/authorized_keys):
      USER@NAME, -l, --login USER
                           log in as USER (default: the hosts file's user=, else your own name, and the
                           box's login prompt if no key works)
      -I, --identity FILE  offer this key first (default: the hosts file's identity=), then ssh-agent's
                           keys, then ~/.ssh/id_ed25519 and id_ecdsa. Ed25519 and ECDSA P-256; an
                           encrypted key file through the agent
    options:
      --no-rfcomm, --no-ble  only the other
      --no-channel         over LE, the GATT service, not the L2CAP channel
      -k, --dmesg          a btconsole server run with --kmsg: start with the kernel log it has buffered,
                           not only new messages
      --no-cr              don't send a CR on connecting
      -v, --verbose        say what it connected to and how (-vv: which attempt started when, which won,
                           and why; also BTCONSOLE_DEBUG=1)
    a BLE serial adapter (these imply --no-rfcomm):
      -p, --profile NAME   the adapter's kind (default: found by its services)
      --service UUID --write UUID --notify UUID
                           an adapter it doesn't know: its service and characteristics
      -b, --baud N         Airconsole: set the serial line to N baud, 8N1
      --raw                Airconsole: plain bytes, no Telnet
      --pace MS            wait MS after each packet sent, for an adapter that drops pasted text
    port forwarding:
      -L LOCAL:REMOTE      listen on 127.0.0.1 port LOCAL and carry each connection (or each UDP sender)
                           to port REMOTE on the box's localhost, as ssh -L does, for as long as the console
                           session lasts; /udp for UDP; PORT alone for the same port at both ends; LOCAL 0
                           for a free port, which it says once the session starts. The box's access list
                           must give the port to this Mac (btconsole devices allow --forward).
      -R BOX:LOCAL         have the box listen on its localhost port BOX (1024 and up) and carry each
                           connection there to port LOCAL on this Mac's localhost, as ssh -R does, e.g. a
                           proxy for the box's package manager; TCP only; PORT alone for the same port at
                           both ends. If BOX is in use on the box, btconsole stops and says so
      -N, --no-console     forwards only, until interrupted (^C); each -L's local port on stdout once
                           they're up
      --forward-channel N  the box's RFCOMM channel for it, if it isn't 23
    """

enum Mode { case connect, probe, ping, scan, forward }
var mode = Mode.connect
var noRFCOMM = false, noBLE = false, noChannel = false, leOnly = false
var leOpts = LEOptions()
var sendCR = true, dmesg = false, scanAll = false, scanSeconds = 8.0, pingCount = 1, pingAll = false
var forwardSpecs: [ForwardSpec] = [], reverseSpecs: [ForwardSpec] = [], forwardChannel = 23, noConsole = false
var positional: [String] = []

var args = Array(CommandLine.arguments.dropFirst())
if args.isEmpty { fail(usage) }
// scan and ping after options too (btconsole -v ping box): the first word that isn't an option or its value
do {
    let takesValue: Set<String> = ["-p", "--profile", "--service", "--write", "--notify", "-b", "--baud", "--pace",
                                   "-L", "-R", "--forward-channel", "-t", "--time", "-c", "--count",
                                   "-l", "--login", "-I", "--identity"]
    var j = 0
    while j < args.count, args[j].hasPrefix("-") { j += takesValue.contains(args[j]) ? 2 : 1 }
    if j > 0, j < args.count, args[j] == "scan" || args[j] == "ping" { args.insert(args.remove(at: j), at: 0) }
}
switch args[0] {
case "-h", "--help": print(usage); exit(0)
case "-V", "--version": print("btconsole \(btconsoleVersion) (macOS client)"); exit(0)
case "--list": list()
case "-l" where args.count == 1: list()   // "-l" alone, as before; "-l USER" is the login
case "--profiles":
    for p in profiles { print("\(p.name.padding(toLength: 11, withPad: " ", startingAt: 0)) \(p.what)\n            service \(p.service.uuidString.lowercased())") }
    exit(0)
case "scan": mode = .scan; args.removeFirst()
case "ping": mode = .ping; args.removeFirst()
default: break
}
var i = 0
func value() -> String {
    i += 1
    guard i < args.count else { fail("btconsole: \(args[i - 1]) needs a value\n" + usage) }
    return args[i]
}
while i < args.count {
    let a = args[i]
    switch a {
    case "-h", "--help": print(usage); exit(0)
    case "-v", "--verbose": verbose += 1
    case "-vv": verbose += 2
    case "-k", "--dmesg": dmesg = true
    case "--no-cr": sendCR = false
    case "--no-rfcomm": noRFCOMM = true
    case "--no-ble": noBLE = true
    case "--no-channel": noChannel = true
    case "--probe" where mode == .connect: mode = .probe
    case "-p", "--profile":
        let n = value()
        guard profiles.contains(where: { $0.name == n.lowercased() }) else { fail("btconsole: no profile \"\(n)\" (btconsole --profiles lists them)") }
        leOpts.profile = n.lowercased(); leOnly = true
    case "--service": leOpts.service = parseUUID(value()); leOnly = true
    case "--write": leOpts.write = parseUUID(value()); leOnly = true
    case "--notify": leOpts.notify = parseUUID(value()); leOnly = true
    case "-b", "--baud":
        guard let b = Int(value()), b > 0 else { fail("btconsole: --baud takes a number") }
        leOpts.baud = b; leOnly = true
    case "--raw": leOpts.raw = true; leOnly = true
    case "--pace":
        guard let p = Int(value()), (0...1000).contains(p) else { fail("btconsole: --pace takes 0 to 1000 (ms)") }
        leOpts.paceMs = p; leOnly = true
    case "-L", "--forward":
        let v = value()
        guard let f = parseForward(v), forwardSpecs.count < 16 else {
            fail("btconsole: -L \(v): LOCAL:REMOTE, LOCAL:REMOTE/udp or PORT (16 at most)")
        }
        forwardSpecs.append(f)
    case "-R", "--reverse":
        let v = value()
        guard let f = parseReverse(v), reverseSpecs.count < 16 else {
            fail("btconsole: -R \(v): BOX:LOCAL or PORT, TCP, BOX 1024 and up (16 at most)")
        }
        reverseSpecs.append(f)
    case "-N", "--no-console": noConsole = true
    case "-l", "--login":
        let u = value()
        guard !u.isEmpty, u.count <= 32, !u.contains(" ") else { fail("btconsole: -l \(u): a user name") }
        loginUser = u
    case "-I", "--identity": loginIdentity = value()
    case "--forward-channel":
        let v = value()
        guard let c = Int(v), (1...30).contains(c) else { fail("btconsole: --forward-channel \(v): 1-30") }
        forwardChannel = c
    case "-a" where mode == .scan, "--all" where mode == .scan: scanAll = true
    case "-t" where mode == .scan, "--time" where mode == .scan:
        guard let t = Double(value()), t > 0 else { fail("btconsole: --time takes a number of seconds") }
        scanSeconds = t
    case "--all" where mode == .ping: pingAll = true
    case "-c" where mode == .ping, "--count" where mode == .ping:
        guard let n = Int(value()), n > 0 else { fail("btconsole: --count takes a number, 1 or more") }
        pingCount = n
    default:
        if a.hasPrefix("-") { fail(usage) }
        positional.append(a)
    }
    i += 1
}
if verbose >= 2 { setenv("BTCONSOLE_DEBUG", "1", 1) }   // for forward.swift
if noConsole {
    guard !forwardSpecs.isEmpty || !reverseSpecs.isEmpty else { fail("btconsole: -N is for forwards only: it needs -L or -R\n" + usage) }
    guard mode == .connect, !dmesg else { fail(usage) }
    mode = .forward
} else if (!forwardSpecs.isEmpty || !reverseSpecs.isEmpty) && mode != .connect {
    fail(usage)
}
if leOpts.service != nil || leOpts.write != nil || leOpts.notify != nil {
    guard leOpts.service != nil, leOpts.write != nil || leOpts.notify != nil else {
        fail("btconsole: --service goes with --write and --notify (one of them, if it's the same characteristic)")
    }
    leOpts.write = leOpts.write ?? leOpts.notify
    leOpts.notify = leOpts.notify ?? leOpts.write
}
if noBLE && (noRFCOMM || leOnly) { fail("btconsole: --no-ble with --no-rfcomm, or with an option for a BLE adapter, leaves nothing") }
if (mode == .probe || !forwardSpecs.isEmpty || !reverseSpecs.isEmpty) && leOnly { fail("btconsole: --probe, -L and -R need a btconsole server, not a BLE serial adapter") }
if mode == .probe && noRFCOMM { fail("btconsole: --probe goes over RFCOMM") }

if mode == .scan {
    guard positional.isEmpty else { fail(usage) }
    scan()
    RunLoop.main.run()
}

guard var who = positional.first, positional.count <= (mode == .forward ? 1 : 2) else { fail(usage) }
if let at = who.lastIndex(of: "@"), !isAddress(who) {
    let u = String(who[..<at])
    guard !u.isEmpty, u.count <= 32, at < who.index(before: who.endIndex) else { fail("btconsole: \(who): USER@NAME") }
    loginUser = u
    who = String(who[who.index(after: at)...])
}
var target = resolve(who, leOnly: leOnly || noRFCOMM)
if positional.count > 1 {
    guard let c = Int(positional[1]), (1...30).contains(c) else { fail("btconsole: channel must be 1-30") }
    target.channel = c
}
if target.profile != nil { leOnly = true }   // a serial adapter: LE only, through its service
if noBLE && leOnly { fail("btconsole: \(who) is a BLE serial adapter (profile= in ~/.btconsole/hosts), and --no-ble leaves nothing") }
if mode == .probe { noBLE = true }
if leOpts.profile == nil, let p = target.profile, profiles.contains(where: { $0.name == p }) { leOpts.profile = p }
var race: Race?

// -L: listen now; open channels once the SDP query is done (macOS wants one first, as for RFCOMM). Next to a
// console, once that is connected: IOBluetooth loses an RFCOMM open made while another to the device is pending.
var forwarder: Forwarder?
var forwardSDP: RFCOMMLink?
let forwardLEPSM = 0xc5
// -N: over LE where the box's L2CAP channel has worked before (or --no-rfcomm), as the console's race would go.
// Not while a classic link to the box is up (a console, or one macOS kept): CoreBluetooth then runs GATT over
// that link instead of making an LE one, and the L2CAP channel can't open ("No such L2CAP connection").
let classicUp = mode == .forward && !noRFCOMM && target.classic.map { device($0).isConnected() } == true
if classicUp { dbg("forward: a classic link to \(target.classic!) is up already: RFCOMM") }
let forwardOverLE = mode == .forward && !noBLE && !leOnly && (target.le != nil || !target.scanNames.isEmpty) &&
    !classicUp && (noRFCOMM || target.last == .l2cap || target.classic == nil)
if !forwardSpecs.isEmpty || !reverseSpecs.isEmpty {
    if mode == .forward && !forwardOverLE && target.classic == nil { fail("btconsole: -N: no Bluetooth address known for \"\(who)\" (btconsole --list)") }
    forwarder = Forwarder(name: who, withConsole: mode != .forward)
    let u = loginUser ?? target.user
    forwarder!.login = KeyLogin(purpose: "forward", user: u, explicit: u != nil, classic: target.classic,
                                identity: loginIdentity ?? target.identity(for: u))
    signal(SIGPIPE, SIG_IGN)
    forwarder!.listen(forwardSpecs)
    forwarder!.reverse(reverseSpecs)
}
// The forwards' channels over the console's link: LE if it won the race, else RFCOMM
func startForwards(over link: Link?) {
    guard let f = forwarder else { return }
    if let le = link as? LELink {
        f.start(over: LEOpener(le), control: forwardLEPSM)
        return
    }
    guard let c = target.classic else { info("[btconsole] no Bluetooth address known for \(who): no forwards\r\n"); return }
    let dev = device(c)
    forwardSDP = RFCOMMLink(dev, channel: forwardChannel)
    forwardSDP!.querySDP { status in
        dbg(String(format: "SDP query complete: 0x%08x", status))
        if status != kIOReturnSuccess {
            info(String(format: "[btconsole] no SDP answer from %@ (0x%08x): trying anyway\r\n", who, status))
        }
        // not inside the callback
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { f.start(over: RFCOMMOpener(dev), control: forwardChannel) }
    }
}
// -N over LE: the link alone, then the control channel on it
var forwardLE: LELink?
func forwardsOverLE(else other: (() -> Void)?) {
    let l = LELink(id: target.le, names: target.scanNames, opts: leOpts, useChannel: true, useService: false)
    forwardLE = l
    l.linkOnly = true
    l.found = { id, name in
        target.le = id
        if let e = target.entry { saveHost(e, comment: name) { $0["le"] = id.uuidString } }
    }
    l.onClosed = { fail("btconsole: the LE link to \(who) dropped", 1) }
    // LE didn't work: let it go, and try RFCOMM
    let giveUp: (() -> Void)? = other.map { o in { l.onClosed = {}; l.close(); forwardLE = nil; o() } }
    forwarder?.fallback = giveUp
    l.open { o in
        switch o {
        case .open: startForwards(over: l)
        case .noChannel(let why), .failed(let why):
            if let g = giveUp { forwarder?.fallback = nil; dbg("forward: no LE link to \(who): \(why); RFCOMM"); g() }
            else { fail("btconsole: -N: no LE link to \(who): \(why)", 1) }
        }
    }
}
// -N: one transport, then the other if the control channel never comes up over the first (Bluetooth being
// Bluetooth, whichever works will do)
if mode == .forward {
    let canLE = !noBLE && !leOnly && (target.le != nil || !target.scanNames.isEmpty)
    let canRFCOMM = !noRFCOMM && target.classic != nil
    DispatchQueue.main.async {
        if forwardOverLE {
            forwardsOverLE(else: canRFCOMM ? { startForwards(over: nil) } : nil)
        } else {
            if canLE { forwarder?.fallback = { forwardsOverLE(else: nil) } }
            startForwards(over: nil)
        }
    }
    RunLoop.main.run()
}

if mode == .probe && target.classic == nil { fail("btconsole: --probe: no Bluetooth address known for \"\(who)\" (btconsole --list)") }
let first = newRace(announce: mode != .ping)
if first.rf == nil && first.le == nil {
    fail(target.entry == nil ? "btconsole: \(who): an address is for RFCOMM, an ID for LE"
        : "btconsole: don't know \"\(who)\": not in ~/.btconsole/hosts, not a paired device\n  (btconsole --list shows what is known)")
}

if mode == .ping {
    if pingAll {
        if first.rf != nil { pingWays.append(.rfcomm) }
        if first.le != nil || (target.le != nil || !target.scanNames.isEmpty) && !noBLE {
            if !noChannel && !leOnly { pingWays.append(.l2cap) }
            pingWays.append(.gatt)
        }
    } else {
        pingWays = [nil]
    }
    DispatchQueue.main.async { pingNextWay() }
    RunLoop.main.run()
}

var session: Session?
race = first
DispatchQueue.main.async {
    first.run(last: target.last, ms: target.ms) { link, ms, why in
        guard let link = link else {
            if target.classic == nil && target.le == nil && target.entry != nil {
                fail("btconsole: don't know \"\(who)\": not in ~/.btconsole/hosts, not a paired device, not seen in a scan\n"
                     + "  (btconsole scan shows what is in range)", 1)
            }
            fail("btconsole: no connection to \(who): \(why)", 1)
        }
        remember(link, ms, raced: first.both)
        if mode == .probe { probe(link); return }
        session = Session(link)
        session!.login = consoleLogin(link)
        // the forwards log in before the console takes the terminal: a password is asked there
        session!.start(hold: forwarder != nil)
        if let f = forwarder {
            f.onLogin = { f.announce(); session?.via(f.token); session?.takeTerminal() }
            // whatever became of it: a password still being asked gives the terminal back first
            DispatchQueue.main.asyncAfter(deadline: .now() + 130) { cancelPassword(); session?.takeTerminal() }
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { startForwards(over: link) }
        }
    }
}
RunLoop.main.run()
