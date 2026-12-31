// SPDX-License-Identifier: GPL-2.0-or-later
// The terminal side of btconsole, whichever transport carries it: the server's CSI sequences and the terminal
// size, how the link is protected, the terminal's raw mode, and the keyboard with "~." to quit.
import Foundation

func err(_ s: String) { FileHandle.standardError.write(s.data(using: .utf8)!) }
func fail(_ msg: String, _ code: Int32 = 2) -> Never { restoreTerminal(); err(msg + "\n"); exit(code) }

// -v: what happens (info); -vv, or BTCONSOLE_DEBUG in the environment: how (dbg); on stderr. Without either,
// only what went wrong.
var verbose = ProcessInfo.processInfo.environment["BTCONSOLE_DEBUG"] != nil
    || ProcessInfo.processInfo.environment["BLECONSOLE_DEBUG"] != nil ? 2 : 0
func info(_ s: String) { if verbose >= 1 { err(s) } }

// A device's name, as it may be printed and saved: what it calls itself is its own choice, and a
// control character in it would write to the terminal (an escape sequence) or add a line to the hosts file.
func plainName(_ s: String) -> String {
    String(String.UnicodeScalarView(s.unicodeScalars.map { u in
        u.value < 0x20 || (0x7f...0x9f).contains(u.value) || u.value == 0x2028 || u.value == 0x2029 ? "?" : u
    }))
}
func dbg(_ m: @autoclosure () -> String) { if verbose >= 2 { err("[btconsole] \(m())\r\n") } }

// ---- CSI sequences in the server's output (as src/term.c) ----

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

// ---- how the link is protected: as src/link.c (keep the two in step) ----
// The server reports it, first thing in a session and in the pong: ESC ] btconsole;link k=v ... BEL. This client
// takes it out of the output, and warns, loudly, when the link isn't encrypted or only weakly.
struct LinkInfo { var le = -1, encrypted = -1, sc = -1, mitm = -1, keysize = 0, cipher = -1 }	// cipher: a classic link's, 0: E0, 1: AES-CCM
enum LinkVerdict: Int { case good = 0, weak, none, unsure }

func parseLink(_ s: String) -> LinkInfo {
    var kv: [String: String] = [:]
    for f in s.split(separator: " ") { let p = f.split(separator: "=", maxSplits: 1); if p.count == 2 { kv[String(p[0])] = String(p[1]) } }
    var li = LinkInfo()
    if let v = kv["link"] { li.le = v == "le" ? 1 : v == "classic" ? 0 : -1 }
    if let v = kv["encryption"] { li.encrypted = v == "none" ? 0 : v == "?" ? -1 : 1; li.sc = v == "sc" ? 1 : v == "legacy" ? 0 : -1 }
    if let v = kv["keysize"] { li.keysize = Int(v) ?? 0 }
    if let v = kv["mitm"] { li.mitm = v == "yes" ? 1 : v == "no" ? 0 : -1 }
    if let v = kv["cipher"] { li.cipher = v == "e0" ? 0 : v == "aes-ccm" ? 1 : -1 }
    return li
}

// What we saw ourselves, completed by the server's report, as link_merge in src/linkreport.c: what we know
// stands, and "not encrypted" from either side is the answer.
func linkMerge(_ ours: LinkInfo, _ theirs: LinkInfo) -> LinkInfo {
    var li = ours
    if li.le < 0 { li.le = theirs.le }
    if li.encrypted < 0 || theirs.encrypted == 0 { li.encrypted = li.encrypted == 0 ? 0 : theirs.encrypted }
    if li.sc < 0 { li.sc = theirs.sc }
    if li.cipher < 0 { li.cipher = theirs.cipher }
    if li.le == 0 && li.cipher == 0 { li.sc = 0 }	// whatever the far end makes of the key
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
                + "doesn't say (a btconsole server does). Assume it isn't: don't type a password you use anywhere else.")
    }
    if li.le == 0 && li.cipher == 0 {
        return (.weak, "encrypted, but only with E0\(key)", "This link is encrypted with E0, the old cipher of classic Bluetooth, "
                + "which is weak. Either the devices paired without Secure Connections (remove the pairing on both sides and pair "
                + "again), or one of the two adapters can't do better over classic Bluetooth: then use Bluetooth LE (--no-rfcomm).")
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

// The report in the output, and the box's key-login messages (the same length of prefix): kept back while
// they may be one, taken out when they are. The login messages wait in auths, in order.
final class LinkScanner {
    static let prefix = Array("\u{1b}]btconsole;link ".utf8)
    static let authPrefix = Array("\u{1b}]btconsole;auth ".utf8)
    var held: [UInt8] = [], report: [UInt8] = [], inReport = false, isAuth = false
    var auths: [String] = []
    var holding: Bool { !held.isEmpty && !inReport }

    private func ours(_ h: [UInt8]) -> Bool { LinkScanner.prefix.starts(with: h) || LinkScanner.authPrefix.starts(with: h) }

    func feed(_ input: [UInt8]) -> (out: [UInt8], report: String?) {
        var out: [UInt8] = [], found: String?
        for c in input {
            if inReport {
                if c == 7 {
                    let text = String(decoding: report, as: UTF8.self)
                    if isAuth { if auths.count < 8 { auths.append(text) } } else { found = text }
                    report = []; inReport = false
                } else if report.count < 299 { report.append(c) }
                continue
            }
            if ours(held + [c]) {
                held.append(c)
                if held.count == LinkScanner.prefix.count { isAuth = held == LinkScanner.authPrefix; inReport = true; held = [] }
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
    var local = LinkInfo(), shown = -1, done = false, sawReport = false
    var onReport: ((String) -> Void)?   // the box's report, as it came, before it is judged
    func news(_ report: String?) {
        if let r = report { sawReport = true; onReport?(r) }
        let (v, what, why) = linkVerdict(report.map { linkMerge(withReport(local), parseLink($0)) } ?? local)
        if v == .good {
            if report != nil { info("[btconsole] link \(what)\r\n") }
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

// The box's own address in its report (addr=, a box from 0.7.2), as Linux writes one; nil: none
func reportAddress(_ report: String) -> String? {
    for f in report.split(separator: " ") where f.hasPrefix("addr=") {
        let a = String(f.dropFirst(5))
        return isAddress(a) ? linuxAddress(a) : nil
    }
    return nil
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

// ---- the terminal ----

var winchSource: DispatchSourceSignal?   // window size changes, for mode 2048
var savedTermios = termios()
var termiosSaved = false
func restoreTerminal() {
    pendingCursor.restore()
    if termiosSaved { tcsetattr(STDIN_FILENO, TCSANOW, &savedTermios); termiosSaved = false }
}

// Keys the far end hasn't answered yet (as src/term.h): typing after a pause can take a second or more to get
// through while the Bluetooth link wakes up. Nothing at all back 0.3 s after a key: the cursor becomes a blinking
// block (an underline where the far end set a block), and the far end's own shape comes back with the first byte
// that arrives. Ours goes in only between the far end's characters and sequences. All on the main queue.
final class PendingCursor {
    var enabled = false
    private var pending = false, shown = false, farShape = 0, generation = 0
    private var state = 0, utf8 = 0   // where the output is, as out_track in src/term.c

    private func write(_ shape: Int) { FileHandle.standardOutput.write(Data("\u{1b}[\(shape) q".utf8)) }

    // a sequence from the far end, before it goes to the terminal
    func sequence(_ c: CSI) {
        if c.priv == 0 && c.inter && c.final == UInt8(ascii: "q") { let p = c.params.first ?? 0; farShape = p <= 6 ? p : 0 }
    }

    // what went to the terminal
    func track(_ bytes: [UInt8]) {
        for c in bytes {
            switch state {
            case 0:
                if c == 0x1b { state = 1; utf8 = 0 }
                else if utf8 > 0 && c & 0xc0 == 0x80 { utf8 -= 1 }
                else { utf8 = c >= 0xf0 && c <= 0xf4 ? 3 : c >= 0xe0 && c <= 0xef ? 2 : c >= 0xc2 && c <= 0xdf ? 1 : 0 }
            case 1:
                state = c == UInt8(ascii: "[") ? 2 : [0x5d, 0x50, 0x5f, 0x5e, 0x58].contains(c) ? 3 : c >= 0x20 && c <= 0x2f ? 1 : 0
            case 2: if c == 0x1b { state = 1 } else if c >= 0x40 && c <= 0x7e { state = 0 }
            case 3: if c == 7 { state = 0 } else if c == 0x1b { state = 4 }
            default: state = c == 0x5c ? 0 : 3
            }
        }
    }

    // keys went out
    func keys() {
        guard enabled, !pending else { return }
        pending = true
        generation += 1
        let gen = generation
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) { [self] in
            guard gen == generation, pending, !shown, state == 0, utf8 == 0 else { return }
            shown = true
            write(farShape == 1 || farShape == 2 ? 3 : 1)
        }
    }

    // something arrived: the keys got through
    func answered() {
        pending = false
        if shown { shown = false; write(farShape) }
    }

    func restore() { answered() }
}
let pendingCursor = PendingCursor()
// Killed (kill, the terminal closing): the terminal back as it was first, then the signal's own end.
// Raw mode makes ^C a key for the far end, so these come from outside. tcsetattr is safe in a handler.
func restoreTerminalOnSignals() {
    for sig in [SIGTERM, SIGHUP, SIGINT, SIGQUIT, SIGPIPE] {   // SIGPIPE: btconsole box | head
        signal(sig) { s in
            if termiosSaved { tcsetattr(STDIN_FILENO, TCSANOW, &savedTermios) }
            signal(s, SIG_DFL)
            raise(s)
        }
    }
}

// ---- the keyboard ----

// "~." at the start of a line quits. Escape sequences don't count as typing (as esc_track in src/term.c): the
// terminal's answer to the server's size query arrives as input, and so do arrow and function keys; and the
// "~" ending one (Delete: ESC [ 3 ~) isn't a tilde.
final class TildeEscape {
    var atLineStart = true, sawTilde = false
    var esc = 0   // 0: none, 1: after ESC, 2: in CSI, 3: after ESC O

    private func inEscape(_ c: UInt8) -> Bool {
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

    // What to send of these keys, and whether "~." came (what came before it is still sent).
    func filter(_ keys: ArraySlice<UInt8>) -> (out: [UInt8], quit: Bool) {
        var out: [UInt8] = []
        for b in keys {
            if sawTilde {
                sawTilde = false
                atLineStart = false
                if b == UInt8(ascii: ".") { return (out, true) }
                if b != UInt8(ascii: "~") { out.append(UInt8(ascii: "~")) }
            } else if atLineStart && b == UInt8(ascii: "~") && esc == 0 {
                sawTilde = true
                continue
            }
            if !inEscape(b) { atLineStart = (b == 13 || b == 10) }
            out.append(b)
        }
        return (out, false)
    }
}

// Read the keyboard on a thread of its own. What one read gives (a paste: many bytes) is sent together; SEND,
// QUIT ("~.") and END (the end of input) run on the main queue.
func startKeyboard(send: @escaping ([UInt8]) -> Void, quit: @escaping () -> Void, end: @escaping () -> Void) {
    Thread {
        let tilde = TildeEscape()
        var buf = [UInt8](repeating: 0, count: 1024)
        while true {
            let n = read(STDIN_FILENO, &buf, buf.count)
            if n < 0 && errno == EINTR { continue }
            if n <= 0 {
                let e = errno
                dbg(n == 0 ? "stdin: end of input" : "stdin: read: \(String(cString: strerror(e)))")
                break
            }
            let (out, done) = tilde.filter(buf[0..<n])
            if !out.isEmpty { DispatchQueue.main.async { send(out) } }
            if done { DispatchQueue.main.async { quit() }; return }
        }
        DispatchQueue.main.async { end() }
    }.start()
}
