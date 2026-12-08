#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A stand-in for bluetoothd and a radio, to test bleconsole without either (tests/ble.sh).

It owns org.bluez on the bus DBUS_SYSTEM_BUS_ADDRESS names, with one adapter and one device, and
it is an ATT server on a Unix socket, which bleconsole connects to instead of an L2CAP channel
when BLECONSOLE_ATT_SOCKET is set. Two modes:

  mock-bluez.py SOCKET                 the box: what "bleconsole serve" registers is served to
                                       the ATT client, as bluetoothd would (AcquireNotify, WriteValue)
  mock-bluez.py SOCKET --dongle KIND   a serial adapter that echoes what it is sent, in upper case:
                                       hm10 (one characteristic), airconsole (Telnet, writes with a
                                       response), odd (a service bleconsole doesn't know)

This checks bleconsole against what its author understood of bluetoothd, not against bluetoothd.
Needs dbus-next (pip install dbus-next).
"""
import asyncio, os, socket, struct, sys

from dbus_next import BusType, Message, MessageType, Variant
from dbus_next.aio import MessageBus
from dbus_next.service import ServiceInterface, method, dbus_property, PropertyAccess

ADAPTER = '/org/bluez/hci0'
ADAPTER_ADDR = '00:11:22:33:44:55'
DEV_ADDR = 'AA:BB:CC:00:00:01'
DEV = ADAPTER + '/dev_' + DEV_ADDR.replace(':', '_')
BASE = bytes.fromhex('0000000000001000800000805f9b34fb')

def uuid_bytes(u):
    """ATT form: 2 bytes for a SIG UUID, else 16, least significant first."""
    b = bytes.fromhex(u.replace('-', ''))
    if len(b) == 2:
        return b[::-1]
    if b[4:] == BASE[4:] and b[:2] == b'\0\0':
        return b[2:4][::-1]
    return b[::-1]

class Gatt:
    """The attribute table: one service; chars = [(uuid, props, key)]; a CCCD after each notifier."""
    def __init__(self, service, chars):
        self.attrs = {}          # handle -> (type16, value, key)
        self.service = service
        h = 2
        self.chars = []
        for uuid, props, key in chars:
            decl, val = h, h + 1
            self.chars.append((decl, props, val, uuid, key))
            h += 2
            if props & 0x30:
                self.attrs[h] = (0x2902, key)
                h += 1
        self.end = h - 1
        self.cccd = {}           # key -> value

class Att:
    """One ATT client on the Unix socket."""
    def __init__(self, conn, gatt, on_write, on_subscribe, on_read=None):
        self.conn, self.gatt, self.on_write, self.on_subscribe = conn, gatt, on_write, on_subscribe
        self.on_read = on_read
        self.mtu = 23

    def err(self, op, handle, code):
        self.conn.send(struct.pack('<BBHB', 1, op, handle, code))

    def notify(self, key, data):
        for decl, props, val, uuid, k in self.gatt.chars:
            if k == key and self.gatt.cccd.get(key):
                try:
                    self.conn.send(bytes([0x1b]) + struct.pack('<H', val) + data[:self.mtu - 3])
                except OSError:
                    pass

    async def pdu(self, p):
        g, op = self.gatt, p[0]
        if op == 0x02:
            self.mtu = min(struct.unpack('<H', p[1:3])[0], 185)
            self.conn.send(struct.pack('<BH', 3, 185))
        elif op == 0x10:
            start, end = struct.unpack('<HH', p[1:5])
            if start <= 1:
                u = uuid_bytes(g.service)
                self.conn.send(bytes([0x11, 4 + len(u)]) + struct.pack('<HH', 1, g.end) + u)
            else:
                self.err(op, start, 0x0a)
        elif op == 0x08:
            start, end = struct.unpack('<HH', p[1:5])
            out, size = b'', None
            for decl, props, val, uuid, key in g.chars:
                u = uuid_bytes(uuid)
                if start <= decl <= end and size in (None, len(u)):
                    size = len(u)
                    out += struct.pack('<HBH', decl, props, val) + u
            if out:
                self.conn.send(bytes([0x09, 5 + size]) + out)
            else:
                self.err(op, start, 0x0a)
        elif op == 0x04:
            start, end = struct.unpack('<HH', p[1:5])
            out = b''.join(struct.pack('<HH', h, 0x2902) for h in sorted(g.attrs) if start <= h <= end)
            if out:
                self.conn.send(bytes([0x05, 1]) + out)
            else:
                self.err(op, start, 0x0a)
        elif op == 0x0a:
            handle = struct.unpack('<H', p[1:3])[0]
            for decl, props, val, uuid, key in g.chars:
                if val == handle and props & 0x02 and self.on_read:
                    v = await self.on_read(key)
                    if v is not None:
                        self.conn.send(b'\x0b' + v)
                        return
            self.err(op, handle, 0x02)
        elif op in (0x12, 0x52):
            handle, value = struct.unpack('<H', p[1:3])[0], p[3:]
            if handle in g.attrs:
                key = g.attrs[handle][1]
                e = await self.on_subscribe(key, value[0] != 0)
                if e:
                    self.err(op, handle, e)
                    return
                g.cccd[key] = value[0]
                self.conn.send(b'\x13')
                return
            for decl, props, val, uuid, key in g.chars:
                if val == handle:
                    await self.on_write(key, value)
                    if op == 0x12:
                        self.conn.send(b'\x13')
                    return
            if op == 0x12:
                self.err(op, handle, 0x01)
        elif not op & 0x40:
            self.err(op, 0, 0x06)

class Adapter(ServiceInterface):
    def __init__(self, mock):
        super().__init__('org.bluez.Adapter1')
        self.mock = mock
    @dbus_property(access=PropertyAccess.READ)
    def Address(self) -> 's':
        return ADAPTER_ADDR
    @method()
    def SetDiscoveryFilter(self, f: 'a{sv}'):
        pass
    @method()
    def StartDiscovery(self):
        self.mock.log('StartDiscovery')
    @method()
    def StopDiscovery(self):
        pass

class GattManager(ServiceInterface):
    """Listed for the object manager; Mock.on_message answers the call, as it needs the caller's name."""
    def __init__(self):
        super().__init__('org.bluez.GattManager1')
    @method()
    def RegisterApplication(self, path: 'o', options: 'a{sv}'):
        pass
    @method()
    def UnregisterApplication(self, path: 'o'):
        pass

class AdvManager(ServiceInterface):
    def __init__(self, mock):
        super().__init__('org.bluez.LEAdvertisingManager1')
        self.mock = mock
    @method()
    def RegisterAdvertisement(self, path: 'o', options: 'a{sv}'):
        pass
    @method()
    def UnregisterAdvertisement(self, path: 'o'):
        self.mock.log('advertising off')

class Device(ServiceInterface):
    def __init__(self, mock, name, uuids):
        super().__init__('org.bluez.Device1')
        self.mock, self.dev_name, self.uuids, self.connected = mock, name, uuids, False
    @dbus_property(access=PropertyAccess.READ)
    def Address(self) -> 's':
        return DEV_ADDR
    @dbus_property(access=PropertyAccess.READ)
    def AddressType(self) -> 's':
        return 'public'
    @dbus_property(access=PropertyAccess.READ)
    def Name(self) -> 's':
        return self.dev_name
    @dbus_property(access=PropertyAccess.READ)
    def Adapter(self) -> 'o':
        return ADAPTER
    @dbus_property(access=PropertyAccess.READ)
    def RSSI(self) -> 'n':
        return -52
    @dbus_property(access=PropertyAccess.READ)
    def UUIDs(self) -> 'as':
        return self.uuids
    @dbus_property(access=PropertyAccess.READ)
    def Connected(self) -> 'b':
        return self.connected
    @method()
    def Disconnect(self):
        self.mock.log('Disconnect')
        self.mock.drop()

class Mock:
    def __init__(self, path, dongle):
        self.path, self.dongle = path, dongle
        self.app = None          # (sender, rx path, tx path)
        self.att = None
        self.notify_fd = None
        self.telnet = b''

    def log(self, s):
        print('mock: ' + s, flush=True)

    def on_message(self, msg):
        if msg.message_type == MessageType.METHOD_CALL and msg.member in ('RegisterApplication', 'RegisterAdvertisement'):
            asyncio.ensure_future(self.registering(msg))
            return True
        if msg.message_type == MessageType.METHOD_CALL and msg.member == 'UnregisterApplication':
            self.subscribed = False     # the service is gone, and the subscriptions to it
            self.log('app unregistered')
            self.bus.send(Message.new_method_return(msg))
            return True

    async def registering(self, msg):
        try:
            if msg.member == 'RegisterApplication':
                await self.register(msg.sender, msg.body[0])
            else:
                r = await self.bus.call(Message(destination=msg.sender, path=msg.body[0], member='GetAll', signature='s',
                                                interface='org.freedesktop.DBus.Properties', body=['org.bluez.LEAdvertisement1']))
                p = r.body[0]
                self.log('advertising %s %s %s' % (p['Type'].value, p['ServiceUUIDs'].value, p['Includes'].value))
            self.bus.send(Message.new_method_return(msg))
        except Exception as e:
            self.log('ERROR: %s: %r' % (msg.member, e))
            self.bus.send(Message.new_error(msg, 'org.bluez.Error.Failed', str(e)))

    async def register(self, sender, path):
        r = await self.bus.call(Message(destination=sender, path=path, interface='org.freedesktop.DBus.ObjectManager',
                                        member='GetManagedObjects'))
        if r.message_type != MessageType.METHOD_RETURN:
            raise Exception('GetManagedObjects failed: %s' % r.body)
        chars, service = {}, None
        for p, ifaces in r.body[0].items():
            if 'org.bluez.GattService1' in ifaces:
                service = ifaces['org.bluez.GattService1']['UUID'].value
            c = ifaces.get('org.bluez.GattCharacteristic1')
            if c:
                chars[p] = (c['UUID'].value, c['Flags'].value, 'NotifyAcquired' in c)
        rx = [p for p, c in chars.items() if 'write' in c[1]][0]
        tx = [p for p, c in chars.items() if 'notify' in c[1]][0]
        self.log('app registered: service %s, rx %s, tx %s acquired=%s' % (service, chars[rx][1], chars[tx][1], chars[tx][2]))
        self.app = (sender, rx, tx)
        table = [(chars[rx][0], 0x0c, 'rx'), (chars[tx][0], 0x10, 'tx')]
        rd = [p for p, c in chars.items() if 'read' in c[1]]
        self.psm_path = rd[0] if rd else None
        if rd:
            table.append((chars[rd[0]][0], 0x02, 'psm'))
            self.log('app has a readable characteristic %s %s' % (chars[rd[0]][0], chars[rd[0]][1]))
        self.gatt = Gatt(service, table)

    # --- the ATT side ---
    async def on_read(self, key):
        if self.dongle or key != 'psm' or not getattr(self, 'psm_path', None):
            return None
        r = await self.bus.call(Message(destination=self.app[0], path=self.psm_path, interface='org.bluez.GattCharacteristic1',
                                        member='ReadValue', signature='a{sv}', body=[{'device': Variant('o', DEV)}]))
        if r.message_type != MessageType.METHOD_RETURN:
            self.log('ReadValue refused: %s' % r.error_name)
            return None
        self.log('ReadValue: %s' % bytes(r.body[0]).hex())
        return bytes(r.body[0])

    async def on_subscribe(self, key, on):
        if self.dongle:
            return 0
        if not on:
            self.subscribed = False
            return 0
        if getattr(self, 'subscribed', False):
            # as bluetoothd: a bonded device's subscription outlives its connection, and writing
            # the value it already has changes nothing
            self.log('subscribed already: no AcquireNotify')
            return 0
        sender, rx, tx = self.app
        r = await self.bus.call(Message(destination=sender, path=tx, interface='org.bluez.GattCharacteristic1',
                                        member='AcquireNotify', signature='a{sv}',
                                        body=[{'device': Variant('o', DEV), 'mtu': Variant('q', self.att.mtu)}]))
        if r.message_type != MessageType.METHOD_RETURN:
            self.log('AcquireNotify refused: %s' % r.error_name)
            return 0x05 if 'NotAuthorized' in r.error_name else 0x08
        self.notify_fd = socket.socket(fileno=r.unix_fds[r.body[0]])
        self.notify_fd.setblocking(False)
        self.loop.add_reader(self.notify_fd, self.on_notify)
        self.log('AcquireNotify: mtu %d' % r.body[1])
        self.subscribed = True
        return 0

    def on_notify(self):
        try:
            d = self.notify_fd.recv(512)
        except BlockingIOError:
            return
        except OSError:
            d = b''
        if not d:
            self.loop.remove_reader(self.notify_fd)
            self.notify_fd.close()
            self.notify_fd = None
            return
        if len(d) > self.att.mtu - 3:
            self.log('ERROR: a %d byte packet for an MTU of %d' % (len(d), self.att.mtu))
        self.att.notify('tx', d)

    async def on_write(self, key, value):
        if self.dongle == 'airconsole':
            # Telnet: log the commands, echo the data in upper case with 0xff doubled
            data = b''
            for c in value:
                t = self.telnet
                if not t:
                    if c == 0xff:
                        self.telnet = bytes([c])
                    else:
                        data += bytes([c])
                    continue
                t += bytes([c])
                self.telnet = t
                if t == b'\xff\xff':
                    data += b'\xff'
                elif len(t) == 2 and c in (0xfa, 0xfb, 0xfc, 0xfd, 0xfe):
                    continue
                elif t[1] == 0xfa and t[-2:] != b'\xff\xf0':
                    continue
                else:
                    self.log('telnet: ' + t.hex())
                    if t == b'\xff\xfb\x00':
                        self.att.notify('data', b'\xff\xfd\x00\xff\xfb\x00')   # DO BINARY, WILL BINARY
                self.telnet = b''
            if data:
                self.att.notify('data', data.upper().replace(b'\xff', b'\xff\xff'))
        elif self.dongle:
            self.att.notify('tx' if self.dongle == 'odd' else 'data', value.upper())
        else:
            sender, rx, tx = self.app
            r = await self.bus.call(Message(destination=sender, path=rx, interface='org.bluez.GattCharacteristic1',
                                            member='WriteValue', signature='aya{sv}',
                                            body=[bytes(value), {'device': Variant('o', os.environ.get('MOCK_WRITER', DEV))}]))
            if r.message_type != MessageType.METHOD_RETURN:
                self.log('WriteValue refused: %s' % r.error_name)

    def drop(self):
        if self.notify_fd:
            self.loop.remove_reader(self.notify_fd)
            self.notify_fd.close()
            self.notify_fd = None
        if self.att:
            self.loop.remove_reader(self.att.conn)
            self.att.conn.close()
            self.att = None
        self.device.connected = False

    def on_accept(self):
        conn, _ = self.listener.accept()
        if self.att or not (self.dongle or self.app):
            conn.close()
            return
        self.gatt.cccd = {}
        self.att = Att(conn, self.gatt, self.on_write, self.on_subscribe, self.on_read)
        self.device.connected = True
        self.log('central connected')
        self.loop.add_reader(conn, self.on_pdu, conn)

    def on_pdu(self, conn):
        try:
            p = conn.recv(600)
        except OSError:
            p = b''
        if not p:
            self.log('central gone')
            self.drop()
            return
        asyncio.ensure_future(self.att.pdu(p))

    async def run(self):
        self.loop = asyncio.get_running_loop()
        kinds = {
            'hm10': ('ffe0', [('ffe1', 0x16, 'data')], 'DSD TECH'),
            'airconsole': ('0f1e4b13-16d2-4396-bf25-000000000000',
                           [('0f1e4b13-16d2-4396-bf25-000000000001', 0x1c, 'data'),
                            ('0f1e4b13-16d2-4396-bf25-00000000000a', 0x10, 'overflow')], 'Airconsole-5A'),
            'odd': ('12345678-1234-5678-1234-56789abcdef0',
                    [('12345678-1234-5678-1234-56789abcdef1', 0x08, 'rx'),
                     ('12345678-1234-5678-1234-56789abcdef2', 0x20, 'tx')], 'Odd Serial'),
        }
        name, uuids = 'nanopi', ['6e400001-b5a3-f393-e0a9-e50e24dcca9e']
        if self.dongle:
            service, chars, name = kinds[self.dongle]
            self.gatt = Gatt(service, chars)
            uuids = [service if len(service) > 4 else '0000%s-0000-1000-8000-00805f9b34fb' % service]
        self.bus = await MessageBus(bus_type=BusType.SYSTEM, negotiate_unix_fd=True).connect()
        self.bus.add_message_handler(self.on_message)
        self.device = Device(self, name, uuids)
        self.bus.export('/', ServiceInterface('org.bluez.Root'))
        self.bus.export(ADAPTER, Adapter(self))
        self.bus.export(ADAPTER, GattManager())
        self.bus.export(ADAPTER, AdvManager(self))
        self.bus.export(DEV, self.device)
        await self.bus.request_name('org.bluez')
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        if os.path.exists(self.path):
            os.unlink(self.path)
        self.listener.bind(self.path)
        self.listener.listen(1)
        self.loop.add_reader(self.listener, self.on_accept)
        self.log('ready')
        await self.bus.wait_for_disconnect()

dongle = sys.argv[3] if len(sys.argv) > 3 and sys.argv[2] == '--dongle' else None
asyncio.run(Mock(sys.argv[1], dongle).run())
