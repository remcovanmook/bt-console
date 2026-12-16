// SPDX-License-Identifier: GPL-2.0-or-later
// btconsole for macOS over Bluetooth LE (CoreBluetooth): a "btconsole serve" box's L2CAP channel or its GATT
// service, or a BLE serial adapter (an Airconsole, an HM-10, anything with a Nordic UART Service, ...).
//
// macOS doesn't show a BLE device's address: CoreBluetooth gives each a UUID of its own, valid on this Mac
// only, so the hosts file has le=UUID here where Linux has addresses. A device with no le= yet is looked for
// in a scan, by the name it advertises.
//
// The profiles (which service, which characteristic to write to, which notifies) are those of
// src/ble-profiles.inc; keep the two in step. Pairing, where a device wants it, is macOS's own dialog.
import CoreBluetooth
import Foundation

struct Profile {
    let name: String, service: CBUUID, write: CBUUID, notify: CBUUID
    var telnet = false, writeWithResponse = false, chunk20 = false
    let what: String
}

let profiles: [Profile] = [
    Profile(name: "nus", service: CBUUID(string: "6E400001-B5A3-F393-E0A9-E50E24DCCA9E"),
            write: CBUUID(string: "6E400002-B5A3-F393-E0A9-E50E24DCCA9E"),
            notify: CBUUID(string: "6E400003-B5A3-F393-E0A9-E50E24DCCA9E"),
            what: "Nordic UART Service: btconsole serve, nRF5x, Adafruit Bluefruit, many others"),
    Profile(name: "airconsole", service: CBUUID(string: "0F1E4B13-16D2-4396-BF25-000000000000"),
            write: CBUUID(string: "0F1E4B13-16D2-4396-BF25-000000000001"),
            notify: CBUUID(string: "0F1E4B13-16D2-4396-BF25-000000000001"),
            telnet: true, writeWithResponse: true, chunk20: true, what: "Get Console Airconsole (LE, 2.0, Mini, TS)"),
    Profile(name: "microchip", service: CBUUID(string: "49535343-FE7D-4AE5-8FA9-9FAFD205E455"),
            write: CBUUID(string: "49535343-8841-43F4-A8D4-ECBE34729BB3"),
            notify: CBUUID(string: "49535343-1E4D-4BD9-BA61-23C647249616"),
            what: "Microchip/ISSC Transparent UART: RN4870/71, BM70/71"),
    Profile(name: "hm10", service: CBUUID(string: "FFE0"), write: CBUUID(string: "FFE1"), notify: CBUUID(string: "FFE1"),
            what: "HM-10, CC254x, JDY-08 and their clones (DSD TECH)"),
    Profile(name: "jdy33", service: CBUUID(string: "FFE0"), write: CBUUID(string: "FFE2"), notify: CBUUID(string: "FFE1"),
            what: "JDY-33"),
    Profile(name: "feasycom", service: CBUUID(string: "FFF0"), write: CBUUID(string: "FFF2"), notify: CBUUID(string: "FFF1"),
            what: "Feasycom modules"),
    Profile(name: "ublox", service: CBUUID(string: "2456E1B9-26E2-8F83-E744-F34F01E9D701"),
            write: CBUUID(string: "2456E1B9-26E2-8F83-E744-F34F01E9D703"),
            notify: CBUUID(string: "2456E1B9-26E2-8F83-E744-F34F01E9D703"),
            what: "u-blox Serial Port Service, without credits"),
    Profile(name: "laird", service: CBUUID(string: "569A1101-B87F-490C-92CB-11BA5EA5167C"),
            write: CBUUID(string: "569A2001-B87F-490C-92CB-11BA5EA5167C"),
            notify: CBUUID(string: "569A2000-B87F-490C-92CB-11BA5EA5167C"),
            what: "Laird/Ezurio Virtual Serial Port"),
    Profile(name: "ti", service: CBUUID(string: "F000C0E0-0451-4000-B000-000000000000"),
            write: CBUUID(string: "F000C0E1-0451-4000-B000-000000000000"),
            notify: CBUUID(string: "F000C0E1-0451-4000-B000-000000000000"),
            what: "TI Serial Port Service (UART-BLE bridge)"),
    Profile(name: "esp", service: CBUUID(string: "ABF0"), write: CBUUID(string: "ABF1"), notify: CBUUID(string: "ABF2"),
            what: "Espressif ble_spp_server example"),
]

func parseUUID(_ s: String) -> CBUUID {
    let hex = s.replacingOccurrences(of: "-", with: "")
    guard [4, 8, 32].contains(hex.count), hex.allSatisfy({ $0.isHexDigit }) else {
        fail("btconsole: a UUID is 4 hex digits (ffe0) or the long form (6e400001-b5a3-f393-e0a9-e50e24dcca9e)")
    }
    return CBUUID(string: s)
}

// What the options say about a serial adapter.
struct LEOptions {
    var profile: String?, service: CBUUID?, write: CBUUID?, notify: CBUUID?
    var baud = 0, raw = false, paceMs = 0
}

// ---- Telnet with RFC 2217, for the Airconsole (as src/telnet.c) ----

final class Telnet {
    let IAC: UInt8 = 255, DONT: UInt8 = 254, DO: UInt8 = 253, WONT: UInt8 = 252, WILL: UInt8 = 251, SB: UInt8 = 250, SE: UInt8 = 240
    var state = 0, cmd: UInt8 = 0
    var us = [UInt8](repeating: 0, count: 256), them = [UInt8](repeating: 0, count: 256)   // 1 asked, 2 agreed

    func wanted(_ o: UInt8) -> Bool { o == 0 || o == 3 || o == 44 }   // binary, suppress go-ahead, com port

    func comport(_ what: UInt8, _ v: [UInt8]) -> [UInt8] {
        var o: [UInt8] = [IAC, SB, 44, what]
        for b in v { if b == IAC { o.append(IAC) }; o.append(b) }
        return o + [IAC, SE]
    }

    func start(baud: Int) -> [UInt8] {
        var o: [UInt8] = [IAC, WILL, 0, IAC, DO, 0, IAC, WILL, 3, IAC, DO, 3, IAC, WILL, 44]
        us[0] = 1; them[0] = 1; us[3] = 1; them[3] = 1; us[44] = 1
        if baud > 0 {
            o += comport(1, [UInt8((baud >> 24) & 0xff), UInt8((baud >> 16) & 0xff), UInt8((baud >> 8) & 0xff), UInt8(baud & 0xff)])
            o += comport(2, [8]) + comport(3, [1]) + comport(4, [1])   // 8 data bits, no parity, 1 stop bit
        }
        return o
    }

    func encode(_ input: [UInt8]) -> [UInt8] {
        var o: [UInt8] = []
        for b in input {
            o.append(b)
            if b == IAC { o.append(IAC) } else if b == 13 && us[0] != 2 { o.append(0) }
        }
        return o
    }

    // The data in INPUT, and what to answer to the far end's negotiation.
    func decode(_ input: [UInt8]) -> (data: [UInt8], reply: [UInt8]) {
        var o: [UInt8] = [], r: [UInt8] = []
        for c in input {
            switch state {
            case 0: if c == IAC { state = 1 } else { o.append(c) }
            case 1:
                if c == IAC { o.append(c); state = 0 } else if c >= WILL { cmd = c; state = 2 } else { state = c == SB ? 3 : 0 }
            case 2:
                let i = Int(c)
                if cmd == DO || cmd == DONT {
                    if us[i] == 1 { us[i] = cmd == DO ? 2 : 0 }
                    else if cmd == DO && us[i] != 2 { r += [IAC, wanted(c) ? WILL : WONT, c]; us[i] = wanted(c) ? 2 : 0 }
                    else if cmd == DONT && us[i] != 0 { r += [IAC, WONT, c]; us[i] = 0 }
                } else {
                    if them[i] == 1 { them[i] = cmd == WILL ? 2 : 0 }
                    else if cmd == WILL && them[i] != 2 { r += [IAC, wanted(c) ? DO : DONT, c]; them[i] = wanted(c) ? 2 : 0 }
                    else if cmd == WONT && them[i] != 0 { r += [IAC, DONT, c]; them[i] = 0 }
                }
                state = 0
            case 3: if c == IAC { state = 4 }
            default: state = c == SE ? 0 : 3
            }
        }
        return (o, r)
    }
}

// ---- the central ----

// The Mac's CBCentralManager, made when it's first needed (that is when macOS asks for Bluetooth access, if it
// hasn't yet). Its events go to the LE link being opened, or to a scan.
final class Central: NSObject, CBCentralManagerDelegate {
    var manager: CBCentralManager!
    var link: LELink?
    var discovered: ((CBPeripheral, String, [CBUUID], Int) -> Void)?   // a scan: device, name, services, rssi
    private var waiting: [() -> Void] = []

    // F, once Bluetooth is on.
    func whenOn(_ f: @escaping () -> Void) {
        if manager?.state == .poweredOn { f(); return }
        waiting.append(f)
        if manager == nil { manager = CBCentralManager(delegate: self, queue: .main) }
    }

    func centralManagerDidUpdateState(_ c: CBCentralManager) {
        dbg("ble: Bluetooth state \(c.state.rawValue)")
        switch c.state {
        case .poweredOn: let w = waiting; waiting = []; w.forEach { $0() }
        case .poweredOff: fail("btconsole: Bluetooth is off", 1)
        case .unauthorized: fail("btconsole: this terminal app isn't allowed to use Bluetooth (System Settings > Privacy & Security > Bluetooth)", 1)
        case .unsupported: fail("btconsole: this Mac has no Bluetooth Low Energy", 1)
        default: break
        }
    }

    func centralManager(_ c: CBCentralManager, didDiscover p: CBPeripheral, advertisementData ad: [String: Any], rssi: NSNumber) {
        let name = plainName((ad[CBAdvertisementDataLocalNameKey] as? String) ?? p.name ?? "")
        discovered?(p, name, (ad[CBAdvertisementDataServiceUUIDsKey] as? [CBUUID]) ?? [], rssi.intValue)
    }

    func centralManager(_ c: CBCentralManager, didConnect p: CBPeripheral) {
        if let l = link, l.peripheral === p { l.connected(p) }
    }

    func centralManager(_ c: CBCentralManager, didFailToConnect p: CBPeripheral, error: Error?) {
        if let l = link, l.peripheral === p { l.gone(error, connecting: true) }
    }

    func centralManager(_ c: CBCentralManager, didDisconnectPeripheral p: CBPeripheral, error: Error?) {
        if let l = link, l.peripheral === p { l.gone(error, connecting: false) }
    }
}

let central = Central()

// The characteristic in which a peripheral names the PSM of an L2CAP channel (Apple's UUID for it).
let psmUUID = CBUUID(string: "ABDD3056-28FA-441D-A470-55A75A52553A")

// ---- a link over LE ----

// Find the device (by its ID, else by name in a scan), connect, and open its L2CAP channel (USECHANNEL) or
// subscribe to its service (USESERVICE). A btconsole server names the channel's PSM in its service.
// Without a channel and without leave to use the service it reports .noChannel and waits, connected, for
// useService() or close().
final class LELink: NSObject, CBPeripheralDelegate, StreamDelegate, Link {
    enum Outcome { case open, noChannel(String), failed(String) }

    var transport = Transport.l2cap
    var onData: ([UInt8]) -> Void = { _ in }
    var onClosed: () -> Void = {}
    var local: LinkInfo { LinkInfo() }   // CoreBluetooth says nothing of encryption: the report does
    var what: String { transport == .l2cap ? "its L2CAP channel" : "its GATT service (\(profileName), \(chunk) bytes a packet)" }

    let id: UUID?, names: [String], opts: LEOptions
    var useChannel: Bool, useService: Bool
    var announce = false                         // say so on stderr when it scans
    var found: ((UUID, String) -> Void)?         // found in a scan: its ID and name
    var peripheral: CBPeripheral?                // a strong reference: CoreBluetooth keeps none
    var otherChannel: ((CBL2CAPChannel?, Error?) -> Void)?   // once open: another L2CAP channel opened (forwards)
    var linkOnly = false                         // open once the PSM is read (macOS has paired), no console channel: -N
    var name = ""
    var connectStart = Date()                    // the connect, after a scan
    private var linked = false                   // connected: the 20 s connect timeout is over
    private var outcome: ((Outcome) -> Void)?
    private var over = false, ready = false, waitingForService = false, scanning = false
    private var candidates: [UUID: (CBPeripheral, String)] = [:]
    private var pendingServices = 0, channelTries = 0
    private var psmChar: CBCharacteristic?, channel: CBL2CAPChannel?
    private var writeChar: CBCharacteristic?, notifyChar: CBCharacteristic?
    private var profileName = "", withResponse = false, chunk = 20
    private var telnet: Telnet?
    private var outQueue: [UInt8] = [], writing = false, pacing = false, writeFailed = false
    var unsent: Int { outQueue.count }

    init(id: UUID?, names: [String], opts: LEOptions, useChannel: Bool, useService: Bool) {
        self.id = id; self.names = names; self.opts = opts; self.useChannel = useChannel; self.useService = useService
    }

    func open(_ outcome: @escaping (Outcome) -> Void) {
        self.outcome = outcome
        central.link = self
        central.whenOn { [self] in
            guard !over else { return }
            if let id = id, let p = central.manager.retrievePeripherals(withIdentifiers: [id]).first {
                connect(p, name: plainName(p.name ?? names.first ?? id.uuidString))
            } else {
                scan()   // not a device this Mac has seen before (or its ID no longer means anything)
            }
        }
    }

    private func report(_ o: Outcome) {
        guard !over, let f = outcome else { return }
        if case .noChannel = o {} else { outcome = nil }
        f(o)
    }

    private func failed(_ why: String) {
        guard !over else { return }
        report(.failed(why))
        close()
    }

    // ---- finding it ----

    private func scan() {
        let what = id?.uuidString ?? names.first ?? ""
        dbg("ble: scanning for \(what)")
        if announce { info("[btconsole] looking for \"\(what)\"...\r\n") }
        scanning = true
        let want = names.map { $0.lowercased() }
        central.discovered = { [unowned self] p, name, _, _ in
            guard scanning else { return }
            if let id = id {
                if p.identifier == id { stopScan(); connect(p, name: name) }
                return
            }
            let n = name.lowercased()
            guard !n.isEmpty, let part = want.first else { return }
            if want.contains(n) {
                stopScan(); found?(p.identifier, name); connect(p, name: name)
            } else if part.count >= 3 && n.contains(part) && candidates[p.identifier] == nil {
                candidates[p.identifier] = (p, name)
                // a part of a name: wait a little for others it matches too
                if candidates.count == 1 { DispatchQueue.main.asyncAfter(deadline: .now() + 3) { self.pick(final: false) } }
            }
        }
        central.manager.scanForPeripherals(withServices: nil, options: nil)
        DispatchQueue.main.asyncAfter(deadline: .now() + 8) { self.pick(final: true) }
    }

    private func stopScan() {
        guard scanning else { return }
        scanning = false
        central.discovered = nil
        central.manager.stopScan()
    }

    private func pick(final: Bool) {
        guard scanning else { return }
        if candidates.count == 1, let (p, name) = candidates.values.first {
            stopScan()
            dbg("ble: \(names.first ?? ""): \(name)")
            found?(p.identifier, name)
            connect(p, name: name)
        } else if candidates.count > 1 {
            stopScan()
            failed("\"\(names.first ?? "")\" matches several devices: " + candidates.values.map { "\"\($0.1)\"" }.joined(separator: " "))
        } else if final {
            stopScan()
            failed("not seen in a scan")
        }
    }

    // ---- connecting ----

    private func connect(_ p: CBPeripheral, name: String) {
        dbg("ble: connecting to \(p.identifier) \(name)")
        peripheral = p
        self.name = name
        p.delegate = self
        connectStart = Date()
        central.manager.connect(p, options: nil)
        linked = false
        DispatchQueue.main.asyncAfter(deadline: .now() + 20) { [self] in   // a connect never times out by itself
            guard !ready, !linked, peripheral === p else { return }   // connected: pairing may take its time
            failed("no connection within 20 s (out of range, switched off, or connected to someone else)")
        }
    }

    func connected(_ p: CBPeripheral) {
        dbg("ble: connected")
        linked = true
        p.discoverServices(nil)
    }

    // The link dropped, or the connect failed.
    func gone(_ error: Error?, connecting: Bool) {
        guard !over else { return }
        if ready { onClosed(); return }
        failed((connecting ? "connect: " : "disconnected: ") + (error?.localizedDescription ?? (connecting ? "failed" : "by the device")))
    }

    func peripheral(_ p: CBPeripheral, didDiscoverServices error: Error?) {
        guard !over else { return }
        guard error == nil, let services = p.services, !services.isEmpty else {
            failed("listing its services failed: \(error?.localizedDescription ?? "it has none")"); return
        }
        pendingServices = services.count
        for s in services { p.discoverCharacteristics(nil, for: s) }
    }

    // Counted only for a service of the current list: one from before didModifyServices is stale.
    func peripheral(_ p: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        guard !over, pendingServices > 0, p.services?.contains(where: { $0 === service }) == true else { return }
        pendingServices -= 1
        if pendingServices == 0 { choose(p) }
    }

    // macOS remembers a paired device's services and their handles. When the device says they have
    // changed (a box whose bluetoothd or btconsole restarted), what we hold is stale: look again.
    func peripheral(_ p: CBPeripheral, didModifyServices invalidated: [CBService]) {
        guard !over, !ready else { return }
        dbg("ble: its services changed: looking again")
        pendingServices = 0
        p.discoverServices(nil)
    }

    // Which service is the serial port: --service; else a profile; else one that looks like one.
    private func choose(_ p: CBPeripheral) {
        let services = p.services ?? []
        func chars(_ s: CBService) -> [CBCharacteristic] { s.characteristics ?? [] }
        func writable(_ c: CBCharacteristic) -> Bool { !c.properties.intersection([.write, .writeWithoutResponse]).isEmpty }
        func notifies(_ c: CBCharacteristic) -> Bool { !c.properties.intersection([.notify, .indicate]).isEmpty }
        var w: CBCharacteristic?, n: CBCharacteristic?, prof: Profile?

        if let ws = opts.service {
            guard let s = services.first(where: { $0.uuid == ws }) else { failed("the device has no service \(ws.uuidString)"); return }
            w = chars(s).first { $0.uuid == opts.write! && writable($0) }
            n = chars(s).first { $0.uuid == opts.notify! && notifies($0) }
            guard w != nil, n != nil else { failed("service \(ws.uuidString) has no such \(w == nil ? "writable" : "notifying") characteristic"); return }
            profileName = "custom"
        } else {
            for pr in profiles where opts.profile == nil || pr.name == opts.profile {
                guard let s = services.first(where: { $0.uuid == pr.service }) else { continue }
                let cw = chars(s).first { $0.uuid == pr.write && writable($0) }
                let cn = chars(s).first { $0.uuid == pr.notify && notifies($0) }
                if cw != nil && cn != nil { w = cw; n = cn; prof = pr; profileName = pr.name; break }
            }
            if w == nil, let a = opts.profile { failed("the device doesn't have the \"\(a)\" service"); return }
            if w == nil {
                // An adapter we don't know: a service of its own with one characteristic to write to and one that notifies.
                for s in services where s.uuid.data.count == 16 || !["1800", "1801"].contains(s.uuid.uuidString) {
                    let ws = chars(s).filter(writable), ns = chars(s).filter(notifies)
                    if ws.count == 1 && ns.count == 1 {
                        info("[btconsole] an adapter it doesn't know: trying its service \(s.uuid.uuidString)\r\n")
                        w = ws[0]; n = ns[0]; profileName = "guessed"; break
                    }
                }
            }
            guard w != nil, n != nil else {
                failed("no serial service found on the device (it has: " + services.map { $0.uuid.uuidString }.joined(separator: ", ") +
                       "). If one of those is it, name it with --service, --write and --notify")
                return
            }
        }
        writeChar = w; notifyChar = n
        let forceResponse = prof?.writeWithResponse ?? false
        withResponse = !w!.properties.contains(.writeWithoutResponse) || (forceResponse && w!.properties.contains(.write))
        chunk = p.maximumWriteValueLength(for: withResponse ? .withResponse : .withoutResponse)
        if prof?.chunk20 ?? false { chunk = min(chunk, 20) }
        if (prof?.telnet ?? false) && !opts.raw { telnet = Telnet() }
        dbg("ble: profile \(profileName), write \(w!.uuid) (\(withResponse ? "with" : "without") response, \(chunk) bytes), notify \(n!.uuid)")
        // A btconsole server names the PSM of an L2CAP channel in its service: a stream with flow
        // control, and a session of its own. Reading it is what makes macOS pair, as subscribing does.
        if useChannel, prof?.name == "nus",
           let pc = (n!.service?.characteristics ?? []).first(where: { $0.uuid == psmUUID && $0.properties.contains(.read) }) {
            psmChar = pc
            p.readValue(for: pc)
            return
        }
        noChannel(p, why: useChannel ? "no PSM characteristic" : "not asked for")
    }

    // No channel: the service, if that's allowed now; else say so and wait.
    private func noChannel(_ p: CBPeripheral, why: String) {
        psmChar = nil
        if useService { subscribe(p); return }
        waitingForService = true
        report(.noChannel(why))
    }

    // The service after all (the race lost RFCOMM too).
    func serviceNow() {
        useService = true
        if waitingForService, let p = peripheral { subscribe(p) }
    }

    private func subscribe(_ p: CBPeripheral) {
        waitingForService = false
        dbg("ble: subscribing to the service")
        if let n = notifyChar { p.setNotifyValue(true, for: n) }   // on a device that wants pairing, macOS asks now
    }

    func peripheral(_ p: CBPeripheral, didOpen ch: CBL2CAPChannel?, error: Error?) {
        guard !over else { return }
        if ready { otherChannel?(ch, error); return }
        guard let ch = ch, error == nil, let i = ch.inputStream, let o = ch.outputStream else {
            // the link may not be encrypted yet when the request arrives: once more, then give up on it
            channelTries += 1
            if channelTries < 3, let v = psmChar?.value, v.count >= 2 {
                let psm = CBL2CAPPSM(UInt16(v[0]) | UInt16(v[1]) << 8)
                dbg("ble: the channel didn't open (\(error?.localizedDescription ?? "?")): once more")
                DispatchQueue.main.asyncAfter(deadline: .now() + 1) { [self] in if !over { p.openL2CAPChannel(psm) } }
            } else {
                noChannel(p, why: "the channel didn't open: \(error?.localizedDescription ?? "?")")
            }
            return
        }
        channel = ch
        for s in [i, o] as [Stream] { s.delegate = self; s.schedule(in: .main, forMode: .default); s.open() }
        transport = .l2cap
        ready = true
        report(.open)
    }

    func stream(_ s: Stream, handle e: Stream.Event) {
        guard !over else { return }
        if e.contains(.hasBytesAvailable), let i = s as? InputStream {
            var buf = [UInt8](repeating: 0, count: 4096)
            while i.hasBytesAvailable {
                let n = i.read(&buf, maxLength: buf.count)
                if n <= 0 { break }
                incoming(Array(buf[0..<n]))
            }
        }
        if e.contains(.hasSpaceAvailable) { pump() }
        if e.contains(.endEncountered) || e.contains(.errorOccurred) { onClosed() }
    }

    func peripheral(_ p: CBPeripheral, didUpdateNotificationStateFor c: CBCharacteristic, error: Error?) {
        guard !over else { return }
        if let e = error, (e as? CBATTError)?.code == .invalidHandle {
            // Seen with a box whose service had moved: macOS looks the services up again but still
            // writes to where the subscription descriptor used to be, whatever is asked of it.
            failed("turning notifications on failed: \(e.localizedDescription)\n  (macOS remembers this device's services wrongly: forget it in System Settings > Bluetooth,\n  or switch Bluetooth off and on, and pair again)")
            return
        }
        if let e = error {
            failed("turning notifications on failed: \(e.localizedDescription)\n  (a btconsole server has to be in pairing mode the first time; its log says why)")
            return
        }
        guard !ready else { return }
        transport = .gatt
        ready = true
        if let t = telnet { rawSend(t.start(baud: opts.baud)) }
        report(.open)
    }

    // ---- sending: one write at a time, the next when CoreBluetooth says it can take it ----

    func send(_ bytes: [UInt8]) { rawSend(telnet?.encode(bytes) ?? bytes) }

    private func rawSend(_ bytes: [UInt8]) {
        outQueue += bytes
        pump()
    }

    private func pump() {
        if let o = channel?.outputStream {
            while !outQueue.isEmpty && o.hasSpaceAvailable {
                let n = o.write(outQueue, maxLength: outQueue.count)
                if n <= 0 { break }
                outQueue.removeFirst(n)
            }
            return
        }
        guard let p = peripheral, let c = writeChar else { return }
        while !outQueue.isEmpty && !writing && !pacing {
            if !withResponse && !p.canSendWriteWithoutResponse { return }   // peripheralIsReady calls us back
            let n = min(chunk, outQueue.count)
            let d = Data(outQueue[0..<n])
            outQueue.removeFirst(n)
            if withResponse { writing = true }
            p.writeValue(d, for: c, type: withResponse ? .withResponse : .withoutResponse)
            if opts.paceMs > 0 {   // --pace: for an adapter that drops pasted text
                pacing = true
                DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(opts.paceMs)) { self.pacing = false; self.pump() }
            }
        }
    }

    func peripheral(_ p: CBPeripheral, didWriteValueFor c: CBCharacteristic, error: Error?) {
        if let e = error {   // once: what was typed is lost, and that shouldn't go unsaid
            if !writeFailed { err("\r\n[btconsole] writing to \(name) failed: \(e.localizedDescription)\r\n") }
            writeFailed = true
        }
        writing = false
        pump()
    }

    func peripheralIsReady(toSendWriteWithoutResponse p: CBPeripheral) { pump() }

    // ---- receiving ----

    func peripheral(_ p: CBPeripheral, didUpdateValueFor c: CBCharacteristic, error: Error?) {
        guard !over else { return }
        if c === psmChar, !ready, channel == nil {
            guard error == nil, let v = c.value, v.count >= 2 else {
                noChannel(p, why: error?.localizedDescription ?? "no PSM")
                return
            }
            let psm = UInt16(v[0]) | UInt16(v[1]) << 8
            if linkOnly {
                dbg("ble: the link, for the forwards")
                transport = .l2cap
                ready = true
                report(.open)
                return
            }
            dbg("ble: L2CAP channel on PSM \(psm)")
            p.openL2CAPChannel(CBL2CAPPSM(psm))
            return
        }
        guard ready, c === notifyChar, let d = c.value, !d.isEmpty else { return }
        incoming([UInt8](d))
    }

    private func incoming(_ data: [UInt8]) {
        var bytes = data
        if let t = telnet {
            let r = t.decode(bytes)
            bytes = r.data
            if !r.reply.isEmpty { rawSend(r.reply) }
            if bytes.isEmpty { return }
        }
        onData(bytes)
    }

    // All of it: the scan, the channel, the connection (pending or not).
    func close() {
        guard !over else { return }
        over = true
        outcome = nil
        stopScan()
        if let ch = channel { ch.inputStream.close(); ch.outputStream.close(); channel = nil }
        if let p = peripheral { central.manager.cancelPeripheralConnection(p) }
        if central.link === self { central.link = nil }
    }
}
