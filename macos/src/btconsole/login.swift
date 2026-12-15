// SPDX-License-Identifier: GPL-2.0-or-later
// Logging in with a key (src/clientauth.c, shared with the Linux and Windows clients, through bridge.h):
// which keys to offer (-I, ssh-agent's, ~/.ssh/id_ed25519 and id_ecdsa), and the answer to each of the box's
// messages. The console's go in-band, ESC ] btconsole;auth MSG BEL; the forwards' are lines on their control
// channel. The password, when no key works, is the forwards' alone: asked here, on the terminal.
import Foundation

// -l, USER@NAME, the hosts file's user=; nil: the local name
var loginUser: String?
// -I, the hosts file's identity=
var loginIdentity: String?

final class KeyLogin {
    private let ca = UnsafeMutablePointer<client_auth>.allocate(capacity: 1)
    private var buf = [CChar](repeating: 0, count: 1200)

    // PURPOSE: "console" or "forward"; CLASSIC: the box's address where known (a challenge naming another isn't signed)
    init(purpose: String, user: String?, explicit: Bool, classic: String?, identity: String?) {
        ca.initialize(to: client_auth())
        // clientauth.c keeps the pointer: a copy that lives as long as the process
        ca_init(ca, user, explicit ? 1 : 0, classic, nil, strdup(purpose), identity)
    }

    deinit { wipe(); ca.deallocate() }

    var user: String { withUnsafeBytes(of: ca.pointee.user) { String(cString: $0.bindMemory(to: CChar.self).baseAddress!) } }
    var hint: String { withUnsafeBytes(of: ca.pointee.hint) { String(cString: $0.bindMemory(to: CChar.self).baseAddress!) } }

    // The first message, without "auth " in front
    func first() -> String {
        ca_first(ca, &buf, buf.count)
        return String(cString: buf)
    }

    // The box's message MSG (without "auth "): what to do, and the text that goes with it
    func answer(_ msg: String) -> (ca_result, String) {
        buf[0] = 0
        let r = ca_answer(ca, msg, &buf, buf.count)   // signing may wait for the agent (a confirmation, a touch)
        return (r, String(cString: buf))
    }

    // Nothing more to offer: every key was refused ("none" sent), there was none, or it is logged in
    var done: Bool { ca.pointee.done != 0 }

    // The box's address, where it became known after the login was set up (boxAddress(), main.swift)
    func box(_ addr: String) { ca_box(ca, addr) }

    func wipe() { ca_wipe(ca) }
}

// The console's messages: OSC in, OSC out.
let authOSC = "\u{1b}]btconsole;auth "

// The password, from the terminal without echo, as ssh asks it: a source on the main queue (as the Linux
// client's, src/forward.c), so the run loop goes on answering the box (its pings, the console's login), and so
// that the question can be taken back (cancelPassword) when the login ends some other way. A thread waiting in
// readpassphrase() couldn't be: it kept the terminal, without echo, and took keys from the console that came
// next. DONE gets the password, nil when there's no terminal or no answer. All on the main queue.
private var pwFD: Int32 = -1
private var pwSaved = termios()
private var pwSource: DispatchSourceRead?
private var pwBytes = [UInt8]()
private var pwDone: ((String?) -> Void)?
private var pwOldHandlers: [(Int32, sig_t?)] = []

// Stop asking: the terminal as it was. The one who asked hears nothing more.
func cancelPassword() {
    guard pwFD >= 0 else { return }
    pwSource?.cancel()
    pwSource = nil
    tcsetattr(pwFD, TCSAFLUSH, &pwSaved)
    _ = write(pwFD, "\n", 1)
    close(pwFD)
    pwFD = -1
    pwBytes.withUnsafeMutableBytes { _ = memset_s($0.baseAddress, $0.count, 0, $0.count) }
    pwBytes = []
    pwDone = nil
    for (sig, old) in pwOldHandlers { signal(sig, old) }
    pwOldHandlers = []
}

func askPassword(_ prompt: String, _ done: @escaping (String?) -> Void) {
    guard pwFD < 0 else { return }
    guard isatty(STDIN_FILENO) != 0 else { done(nil); return }
    let fd = open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC)
    guard fd >= 0, tcgetattr(fd, &pwSaved) == 0 else {
        if fd >= 0 { close(fd) }
        done(nil); return
    }
    var quiet = pwSaved
    quiet.c_lflag &= ~tcflag_t(ECHO)
    quiet.c_lflag |= tcflag_t(ICANON | ISIG)
    tcsetattr(fd, TCSAFLUSH, &quiet)
    pwFD = fd
    pwDone = done
    // ^C at the question: the terminal's echo back on first
    for sig in [SIGINT, SIGTERM] {
        let old = signal(sig) { s in
            if pwFD >= 0 { tcsetattr(pwFD, TCSAFLUSH, &pwSaved) }
            signal(s, SIG_DFL)
            raise(s)
        }
        pwOldHandlers.append((sig, old))
    }
    _ = prompt.withCString { write(fd, $0, strlen($0)) }
    let src = DispatchSource.makeReadSource(fileDescriptor: fd, queue: .main)
    src.setEventHandler {
        guard pwFD >= 0 else { return }
        var got = [UInt8](repeating: 0, count: 64)
        let n = read(pwFD, &got, got.count)
        if n < 0 && (errno == EINTR || errno == EAGAIN) { return }
        var answer: String?
        if n > 0 {
            pwBytes += got[0..<n]
            memset_s(&got, got.count, 0, got.count)
            guard let end = pwBytes.firstIndex(where: { $0 == 0x0a || $0 == 0x0d }) ?? (pwBytes.count >= 255 ? pwBytes.count : nil)
            else { return }   // the rest of the line
            answer = String(decoding: pwBytes[0..<end], as: UTF8.self)
        }
        let d = pwDone
        cancelPassword()
        d?(answer)
    }
    pwSource = src
    src.resume()
}
