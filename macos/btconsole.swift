// SPDX-License-Identifier: GPL-2.0-or-later
// btconsole for macOS: connect to a btconsole server (or any RFCOMM serial port) and use it as a terminal.
//
//   btconsole <address> [channel]            interactive; "~." at the start of a line quits
//   btconsole --probe <address> [channel]    send one CR, print what comes back for 8 s, exit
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
import Foundation
import IOBluetooth

setvbuf(stdout, nil, _IONBF, 0)

final class Console: NSObject, IOBluetoothRFCOMMChannelDelegate {
    var channel: IOBluetoothRFCOMMChannel?
    let probe: Bool
    var received = Data()
    var gotData = false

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
        if probe { received.append(d) } else { FileHandle.standardOutput.write(d) }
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

var savedTermios = termios()
var termiosSaved = false
func restoreTerminal() { if termiosSaved { tcsetattr(STDIN_FILENO, TCSANOW, &savedTermios) } }

var args = Array(CommandLine.arguments.dropFirst())
let probe = args.first == "--probe"
if probe { args.removeFirst() }
guard let address = args.first else {
    FileHandle.standardError.write("usage: btconsole [--probe] <address> [channel]\n".data(using: .utf8)!)
    exit(2)
}
let channelID = BluetoothRFCOMMChannelID(args.count > 1 ? UInt8(args[1]) ?? 22 : 22)

guard let device = IOBluetoothDevice(addressString: address) else {
    FileHandle.standardError.write("btconsole: bad address \(address)\n".data(using: .utf8)!)
    exit(2)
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
    Thread {
        var atLineStart = true, sawTilde = false
        var b: UInt8 = 0
        while read(STDIN_FILENO, &b, 1) == 1 {
            if sawTilde {
                sawTilde = false
                if b == UInt8(ascii: ".") { DispatchQueue.main.async { opened.close(); restoreTerminal(); exit(0) }; return }
                DispatchQueue.main.async { console.send([UInt8(ascii: "~")]) }
            } else if atLineStart && b == UInt8(ascii: "~") {
                sawTilde = true
                continue
            }
            let c = b
            atLineStart = (c == 13 || c == 10)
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
