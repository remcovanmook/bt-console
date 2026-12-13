// SPDX-License-Identifier: GPL-2.0-or-later
// btconsole for macOS over RFCOMM (IOBluetooth): a btconsole server's channel (22 by default), or any RFCOMM
// serial port.
//
// Why not /dev/cu.<name>: on macOS 26 the serial port node of a paired device never opens a channel.
// This opens it directly through IOBluetooth. What macOS 26 needs for that, found by trial:
//  1. an SDP query of the device from this process first (the server's Serial Port record helps); on a
//     first connection its callback may never come, see querySDP;
//  2. openRFCOMMChannelAsync issued from the running run loop, not inside the SDP callback
//     (openRFCOMMChannelSync fails at once with 0xe00002bc);
//  3. a strong reference to the channel until it opens.
import Foundation
import IOBluetooth

final class RFCOMMLink: NSObject, IOBluetoothRFCOMMChannelDelegate, Link {
    let transport = Transport.rfcomm
    var onData: ([UInt8]) -> Void = { _ in }
    var onClosed: () -> Void = {}
    var what: String { "RFCOMM channel \(channelID)" }
    var local: LinkInfo {
        var li = LinkInfo()
        li.le = 0
        li.encrypted = device.getEncryptionMode() == 0 ? 0 : 1   // kEncryptionDisabled; without a report only (withReport)
        return li
    }

    let device: IOBluetoothDevice, channelID: BluetoothRFCOMMChannelID
    var announce: Bool        // say so on stderr when retrying
    let strictSDP: Bool       // no answer to the SDP query: give up (ping), rather than try the open anyway
    var channel: IOBluetoothRFCOMMChannel?   // once open
    var sdpMs = 0
    private var done: ((String?) -> Void)?   // the open: nil, or why it failed
    private var onSDP: ((IOReturn) -> Void)?
    private var linkWasUp = false, over = false
    private let maxAttempts = 4
    private var attempts = 0
    private var tries: [IOBluetoothRFCOMMChannel] = []   // strong references while the async opens run (else ARC frees them)
    private var notes: [IOBluetoothUserNotification] = []

    init(_ device: IOBluetoothDevice, channel: Int, announce: Bool = false, strictSDP: Bool = false) {
        self.device = device; channelID = BluetoothRFCOMMChannelID(UInt8(channel))
        self.announce = announce; self.strictSDP = strictSDP
    }

    // Open the channel: the SDP query first, then the open (from the run loop, not inside the IOBluetooth
    // callback: an open issued there is accepted but never sent). DONE: nil, or why it failed.
    func open(_ done: @escaping (String?) -> Void) {
        self.done = done
        linkWasUp = device.isConnected()
        dbg("rfcomm: device \(device.addressString ?? "?") name=\(device.name ?? "?") paired=\(device.isPaired()) connected=\(linkWasUp)")
        let t0 = Date()
        querySDP { [self] status in
            sdpMs = Int(Date().timeIntervalSince(t0) * 1000)
            dbg(String(format: "rfcomm: SDP query complete: 0x%08x", status))
            if status != kIOReturnSuccess && strictSDP {
                finish(String(format: "no answer to an SDP query (0x%08x): out of range, switched off, or not connectable", status))
                return
            }
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { [self] in
                guard !over else { return }
                if let n = device.register(forDisconnectNotification: self, selector: #selector(linkDropped(_:device:))) { notes.append(n) }
                attempt()
            }
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 30) { [self] in
            if self.done != nil { finish("no connection within 30 s") }
        }
    }

    // ---- the SDP query ----

    // The SDP query, with a watchdog. On a first connection macOS can run the query on the wire (btmon on the
    // server shows it complete in under a second) and never call sdpQueryComplete: it seems to merge ours with its
    // own lookup of a newly connected device. So while waiting, check the device: if its service records were
    // updated after we asked, the query is done; if the link has been up for 1.5 s with no answer, ask again
    // (a query on a link that is already up answers at once). Gives up after 15 s.
    func querySDP(_ f: @escaping (IOReturn) -> Void) {
        let asked = Date()
        var queries = 0, connectedSince: Date?, lastQuery = asked
        onSDP = { [unowned self] status in onSDP = nil; f(status) }
        func query() {
            queries += 1; lastQuery = Date()
            let q = device.performSDPQuery(self)
            dbg(String(format: "rfcomm: performSDPQuery (query %d): 0x%08x", queries, q))
            if q != kIOReturnSuccess { onSDP?(q) }
        }
        query()
        Timer.scheduledTimer(withTimeInterval: 0.25, repeats: true) { [self] t in
            guard !over, onSDP != nil else { t.invalidate(); return }
            let now = Date()
            if let u = device.getLastServicesUpdate(), u >= asked {
                dbg("rfcomm: SDP: no callback, but the device's services were updated: carrying on")
                t.invalidate(); onSDP?(kIOReturnSuccess); return
            }
            if device.isConnected() {
                if connectedSince == nil { connectedSince = now; dbg("rfcomm: SDP: link up, no answer yet") }
            } else { connectedSince = nil }
            if let c = connectedSince, now.timeIntervalSince(c) >= 1.5, now.timeIntervalSince(lastQuery) >= 1.5, queries < 3 {
                dbg("rfcomm: SDP: no answer 1.5 s after the link came up: asking again")
                query()
            } else if now.timeIntervalSince(asked) >= 15 {
                t.invalidate(); onSDP?(kIOReturnTimeout)
            }
        }
    }

    @objc func sdpQueryComplete(_ device: IOBluetoothDevice!, status: IOReturn) { if !over { onSDP?(status) } }

    // ---- the open ----

    // Retried only when that is safe: after the open fails outright, or after the link drops. Never on a
    // timer: a retry while the first open is still being set up (about 1.2 s on a first connection) left macOS
    // reporting the open on a channel object that carried nothing, and the first write blocked the run loop
    // for good. A stall before the open was the SDP callback (see querySDP), not the open.
    private func attempt() {
        attempts += 1
        var ch: IOBluetoothRFCOMMChannel?
        let st = device.openRFCOMMChannelAsync(&ch, withChannelID: channelID, delegate: self)
        dbg(String(format: "rfcomm: openRFCOMMChannelAsync(channel %d), attempt %d: 0x%08x", Int(channelID), attempts, st))
        if let ch = ch { tries.append(ch) }
        if st != kIOReturnSuccess { completed(st, ch) }
    }

    private func retry(_ why: String) {
        guard done != nil, !over else { return }
        guard attempts < maxAttempts else { finish("\(why), \(attempts) times"); return }
        dbg("rfcomm: retrying: \(why)")
        if announce { info("[btconsole] \(why); trying again\r\n") }
        attempt()
    }

    @objc func linkDropped(_ note: IOBluetoothUserNotification, device: IOBluetoothDevice) {
        guard done != nil, !over else { return }
        dbg("rfcomm: link dropped")
        retry("the link dropped")
    }

    func rfcommChannelOpenComplete(_ ch: IOBluetoothRFCOMMChannel!, status: IOReturn) {
        if over || done == nil {   // given up on, or a superseded attempt reporting late
            if status == kIOReturnSuccess && ch !== channel { ch?.close() }
            return
        }
        completed(status, ch)
    }

    private func completed(_ status: IOReturn, _ ch: IOBluetoothRFCOMMChannel?) {
        dbg(String(format: "rfcomm: open complete: 0x%08x", status))
        if status == kIOReturnSuccess, let ch = ch { channel = ch; finish(nil); return }
        if let ch = ch, ch !== tries.last { return }   // an attempt we already gave up on
        let why = String(format: "the open failed (0x%08x)", status)
        guard attempts < maxAttempts else { finish(why); return }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { [self] in retry(why) }
    }

    private func finish(_ why: String?) {
        guard let d = done else { return }
        done = nil
        notes.forEach { $0.unregister() }; notes = []
        tries = []
        if why != nil { close() }
        d(why)
        if why == nil { watch() }
    }

    // macOS doesn't say the channel closed while other channels to the device stay open (the forwards'):
    // ask it, every second.
    private func watch() {
        DispatchQueue.main.asyncAfter(deadline: .now() + 1) { [weak self] in
            guard let self = self, !self.over, let ch = self.channel else { return }
            if !ch.isOpen() { dbg("rfcomm: the channel is no longer open"); self.onClosed(); return }
            self.watch()
        }
    }

    // ---- the open channel ----

    func rfcommChannelData(_ ch: IOBluetoothRFCOMMChannel!, data dataPointer: UnsafeMutableRawPointer!, length dataLength: Int) {
        guard !over, ch === channel else { return }
        onData([UInt8](UnsafeRawBufferPointer(start: dataPointer, count: dataLength)))
    }

    func rfcommChannelClosed(_ ch: IOBluetoothRFCOMMChannel!) {
        guard !over, ch === channel else { return }
        onClosed()
    }

    func send(_ bytes: [UInt8]) {
        guard let ch = channel, !over else { return }
        var buf = bytes
        let mtu = Int(ch.getMTU())
        var off = 0
        while off < buf.count {
            let n = min(mtu, buf.count - off)
            _ = buf.withUnsafeMutableBytes { p in ch.writeSync(p.baseAddress! + off, length: UInt16(n)) }
            off += n
        }
    }

    // All of it: the open in progress, the channel, and the link if this opened it. KEEPLINK leaves the link
    // alone: macOS treats a box's classic and LE sides as one device, so closing the classic link when the
    // L2CAP channel won takes the LE link, and that channel, down with it.
    func close() { close(keepLink: false) }
    func close(keepLink: Bool) {
        guard !over else { return }
        over = true
        onSDP = nil
        notes.forEach { $0.unregister() }; notes = []
        for ch in tries + [channel].compactMap({ $0 }) { ch.close() }
        tries = []; channel = nil
        if !keepLink && !linkWasUp && device.isConnected() { dbg("rfcomm: closing the link"); device.closeConnection() }
    }
}
