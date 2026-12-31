# Pairing

A btconsole box is two radios in one: Classic Bluetooth (RFCOMM) and Bluetooth Low Energy (the L2CAP channel and the GATT service). One pairing can give a computer keys for both, but only if it is made the right way. **Made the wrong way, it works at first, and then the box forgets the device**, without saying so, the first time the device connects over LE: you pair again. This page is about getting it right, and about what to do when it went wrong.

**The short version:**

1. **Paired with this box before?** [Start over](#starting-over): remove the pairing on both sides first.
2. **On the box:** `sudo btconsole pairing --now`, or hold the button.
3. **On the computer,** within 2 minutes:
   - **macOS:** `btconsole NAME`, and accept the pairing dialog.
   - **Windows:** Settings → Bluetooth & devices → Add device → Bluetooth → **Show all devices** → the box.
   - **Linux:** `bluetoothctl`, `scan on`, `pair ADDRESS`.
   - **A device without LE:** `--classic` on the box (step 2), then pair as usual; see [Devices without LE](#devices-without-le).
4. **Check:** `btconsole NAME` and `btconsole --no-rfcomm NAME` both reach the login prompt. If only the first does, the pairing went over Classic: start over.

## One pairing, both radios

Bluetooth keeps separate keys for its two sides: a **link key** for Classic, a **long-term key** (LTK) for LE. A pairing made over one side can produce the key for the other as well, by **cross-transport key derivation** (CTKD), when both devices do Secure Connections and both ask for it during the pairing.

What a device ends up with depends on which side the pairing went over:

| Paired over | The box stores | RFCOMM | LE (channel, service) |
|---|---|---|---|
| **LE, Secure Connections,** both sides asking for the link key | `LongTermKey`s, `LinkKey`, `IdentityResolvingKey` | works | works |
| **Classic,** the computer asking for the LE key | `LinkKey`, `LongTermKey`s | works | works |
| **Classic,** the computer asking for the identity key only | `LinkKey`, `IdentityResolvingKey` | works | refused, and the box may forget the device ([below](#when-a-device-was-paired-over-classic-only)) |

Windows and macOS do the third row when they pair over Classic: no LE key, in either direction. Over LE they do the first. So pairing mode makes sure the pairing happens over LE.

## What pairing mode does

`btconsole pairing --now`, a `pair` request on the control socket, or a long press of the button opens it for 2 minutes (`pairing-window`):

- **The box is discoverable over LE only.** Its advertisement carries the LE General Discoverable flag. Classic stays **connectable**, so paired devices go on connecting over RFCOMM, but isn't **discoverable**: a computer looking for new devices over Classic doesn't find the box, and can't start a Classic pairing from its settings.
- **Pairable,** "just works" only: the box has no display or keyboard to confirm a code on. A device that has keys on the box already is refused; remove it first (`btconsole devices remove`).
- **The first device that pairs closes it,** as do the timeout and `btconsole pairing --stop`.
- **Paired devices are not marked trusted:** they get the console, not other profiles such as audio or input.

`--classic` (`btconsole pairing --now --classic`; `pairing-classic` in the server's configuration, for the button) makes the box discoverable over Classic too, for a device without LE. Pairing mode does the same by itself, and logs why, when the box can't be found over LE: the console isn't offered over LE (`no-ble`), or the box isn't advertising, as on a controller without LE.

## Each platform

### macOS

- **System Settings doesn't list a box that is discoverable over LE only.** Pair from the client: `btconsole NAME` during pairing mode. macOS shows its pairing dialog; accept it.
- **The client goes through the GATT service for that,** because how macOS pairs depends on how the connection reaches the box:

  | The client connects over | macOS |
  |---|---|
  | RFCOMM | pairs over Classic: no LE key (the third row above) |
  | the L2CAP channel | doesn't pair: the channel is refused, and macOS doesn't ask |
  | the GATT service | pairs over LE when the box answers "insufficient encryption": both keys |

  So when macOS says it isn't paired with the box (`IOBluetoothDevice.isPaired()`; for a box known only by name, no paired device with that name), the client uses the service alone, with no RFCOMM or channel attempt, and says so: `NAME isn't paired with this Mac: pairing over Bluetooth LE, through its service`. Once paired, it races RFCOMM and the channel as usual. Through the service, connecting takes a few seconds, that once.
- **Forget the box on the Mac first** when the Mac still has a pairing the box no longer has: the client goes by what macOS says.

### Windows

- **Add device → Bluetooth → Show all devices.** Without "Show all devices", Windows' list leaves out LE devices it can't tell the kind of, and the box is one.
- **Windows then pairs over LE,** asking for the link key too: both keys. RFCOMM and `--no-rfcomm` both work.
- **If Windows lists the box but can't connect to it,** and the box's log shows nothing from the PC, turn Bluetooth off and on in Windows' settings and add the box again. Why that helps isn't known: the box saw no connection attempt at all, so whatever was stuck was on the Windows side, after a series of removals and re-pairings.
- **The client can't pair.** The Win32 GATT functions have no pairing, and Windows doesn't pair when the box answers "insufficient encryption". The pairing has to come from Settings.
- **The client uses RFCOMM;** the GATT service only with `--no-rfcomm`, or for a box without a Classic address. `scan` and `--list` read services from Windows' cache only. A PC paired over Classic only would otherwise reach LE without being asked, and lose its pairing on the box ([below](#when-a-device-was-paired-over-classic-only)).

### Linux

`bluetoothctl`, then `scan on`, and `pair` with the box's address during pairing mode. A box that is discoverable over LE only is found over LE, and BlueZ pairs over LE with Secure Connections and derives the link key. `btconsole --encrypt NAME` during pairing mode pairs over LE too.

**A Linux computer without bluetoothd** (another btconsole box, say) has no `bluetoothctl`, and nothing there would keep the key that `btconsole --encrypt` makes. Pair with [btclient](../btclient/README.md) instead, during pairing mode: `sudo btclient -P NAME`, with `-i hciN` for an adapter other than the first. It works next to a running `btconsole serve`. After that `btconsole NAME` connects from the adapter that was paired.

### Phones and tablets

Android and iOS pair when an app connects to the service and the box asks for encryption; iOS only uses LE anyway. A Classic-only serial terminal app on Android needs `--classic`.

### Devices without LE

`btconsole pairing --now --classic`. Such a device pairs over Classic and has no LE key, which is fine as long as it never connects over LE. A computer that does have LE but was paired this way should stay off it: `btconsole --no-ble NAME`.

## When a device was paired over Classic only

A device with a Classic link key and no LE key that connects over LE:

1. **The box refuses it** on the channel and the service: they need an encrypted link, and there's no LE key to encrypt it with. The client sees the link close; the box's log says `not paired with this adapter (no stored key)`.
2. **When that LE link drops, bluetoothd on the box forgets the device, Classic key and all.** This is bluetoothd's doing: a box on the own backend (`--backend own`) refuses the LE link the same way, but keeps the device, and RFCOMM goes on working. On every disconnect, bluetoothd (5.85) ends a "bonding attempt" with status 0x0e. For a device that isn't paired *on that bearer* (LE), isn't trusted, and has no other link up, it marks the device temporary and removes it, keys included. In bluetoothd's debug log (`systemctl kill -s USR2 bluetooth` turns it on and off): `device_bonding_complete() bonding (nil) status 0x0e`, then `btd_device_set_temporary() temporary 1`, then `device_remove()`.
3. **After that, RFCOMM fails too:** the computer still has its key, the box doesn't. `btconsole devices` on the box no longer lists the device, while the computer still shows the box as paired.

**Nothing on the box prevents it.** The LE link is refused, but bluetoothd forgets the device when the link drops, whatever the box does with it. Marking devices trusted would stop it, and would also let them use other profiles, such as input; patching BlueZ is out. Pairing over LE avoids all of this.

**What opens an LE link:** `btconsole --no-rfcomm`, `ping --all`, the macOS client's race once the Mac is paired, `scan` and `--list` reading services (the Windows client reads only Windows' cache), and anything else on the computer that connects to the box over LE. In testing, every such link came from the btconsole client; scanning alone, which the operating systems do in the background, doesn't connect.

## Checking what a device has

On the box:

```bash
btconsole devices
sudo grep -o '^\[[A-Za-z]*\]' /var/lib/bluetooth/ADAPTER/DEVICE/info
```

`ADAPTER` is the box's adapter address and `DEVICE` the device's (`btconsole devices` shows it). A device paired over LE has `[LinkKey]` and `[PeripheralLongTermKey]` (or `[LongTermKey]`). One with `[LinkKey]` and no long-term key was paired over Classic only. From the computer, the check in [the short version](#pairing) says the same: RFCOMM and `--no-rfcomm` both work, or only RFCOMM does.

## Starting over

For a device in the wrong state, or one the box forgot:

1. On the box: `sudo btconsole devices remove NAME`, if it's still listed.
2. On the computer, forget the box: on macOS, System Settings → Bluetooth → ⓘ → Forget This Device; on Windows, Settings → Bluetooth & devices → the box → Remove device.
3. `sudo btconsole pairing --now`, and pair as above.

## Troubleshooting

| What you see | Why | What to do |
|---|---|---|
| The box isn't in macOS's System Settings | it's discoverable over LE only, which Settings doesn't list | pair with `btconsole NAME` |
| The box isn't in Windows' Add device list | Windows hides LE devices it can't tell the kind of | Show all devices |
| Windows lists the box but can't connect; nothing in the box's log | Windows' Bluetooth | turn Bluetooth off and on in Windows, add it again |
| macOS: no pairing dialog, and the connection fails | macOS says it's paired, so the client went over RFCOMM or the channel | forget the box on the Mac, then `btconsole NAME` during pairing mode |
| RFCOMM works, LE is refused | paired over Classic only | start over |
| It worked, then nothing does, and the box no longer lists the device | an LE link from a device paired over Classic only dropped, and bluetoothd forgot it | start over |
| macOS: `The handle is invalid`, after the box was upgraded or bluetoothd was removed from it | macOS remembers the console's service where the box had it before | start over |
| `Encryption is insufficient` while pairing | the box still has keys for the device | `btconsole devices remove NAME`, then pair |
| `Peer removed pairing information` | the computer has keys the box doesn't | forget the box on the computer, then pair |

## More

How pairing mode does it, with bluetoothd and without, and the agent, the control socket and the button: [DESIGN.md](DESIGN.md#pairing-mode).
