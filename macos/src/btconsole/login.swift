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

    func wipe() { ca_wipe(ca) }
}

// The console's messages: OSC in, OSC out.
let authOSC = "\u{1b}]btconsole;auth "

// The password, from the terminal without echo, as ssh asks it: on a thread of its own, so the run loop goes on
// answering the box (its pings, the console's login); DONE gets it on the main queue, nil when there's no
// terminal or no answer.
func askPassword(_ prompt: String, _ done: @escaping (String?) -> Void) {
    guard isatty(STDIN_FILENO) != 0 else { done(nil); return }
    Thread.detachNewThread {
        var b = [CChar](repeating: 0, count: 256)
        let got = readpassphrase(prompt, &b, b.count, RPP_REQUIRE_TTY) != nil
        let pw = got ? String(cString: b) : nil
        memset_s(&b, b.count, 0, b.count)
        DispatchQueue.main.async { done(pw) }
    }
}
