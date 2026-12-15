# btconsole

A login console over Bluetooth, for when the network is gone: a wrong IP setting, a Wi-Fi
password that changed, a switch that died. From a laptop or a phone next to the box, you get a
shell with the `ha` command, as in the Terminal & SSH add-on, over Bluetooth.

It runs through the host's Bluetooth service, beside Home Assistant's own Bluetooth: your BLE
sensors and proxies keep working.

## Set it up

1. **Who may log in:** put your public ssh key in **Authorized keys** (`ssh-ed25519 ...` or
   `ecdsa-sha2-nistp256 ...`; RSA keys don't work), or set a **Password**. You log in as root.
2. **Start the add-on.** With **Pairing mode when it starts** on, and no device paired yet, the
   box can be paired for two minutes.
3. **Pair your computer** with it in the computer's Bluetooth settings, and install btconsole
   there ([releases](https://github.com/remcovanmook/bt-console/releases)).
4. **Connect:** `btconsole` finds the box and logs you in with your key.
5. **Another device later:** turn **Pairing mode every time it starts** on, restart the add-on,
   pair, and turn it off again. Left on, every restart, update and reboot makes the box pairable
   for two minutes.

## In the console

- `ha network info`, `ha network update ...`, `ha core restart`, `ha host reboot`: the
  Supervisor's commands, as in Terminal & SSH.
- `/homeassistant` (also `~/config`): Home Assistant's configuration.
- `btconsole devices`: the paired devices, and the [access list](https://github.com/remcovanmook/bt-console#access-list)
  that says which device may log in.
- `btconsole pairing --now`: pairing mode for two minutes, to add another device.

## Port forwarding

`btconsole -L 8123:8123 BOX` on your computer brings Home Assistant's web interface to
`http://localhost:8123` over Bluetooth. A device needs `forward=8123/tcp` on its access-list
line first: `btconsole devices allow DEVICE --users root --forward 8123/tcp` in the console.

## What it keeps

The pairings are the host's (its Bluetooth service keeps them). btconsole's own settings, access
list and enrolled devices are in the add-on's data, which survives restarts and updates.

## Limits

- **The kernel log** isn't shown on the console: the add-on can't read it.
- **It needs the add-on system.** It runs while the Supervisor and Docker do; for a box that
  doesn't boot that far, the host's debug serial console is the way.
