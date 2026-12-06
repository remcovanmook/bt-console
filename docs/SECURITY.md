# Security

A serial port gives a login prompt to anyone who can plug into it. btconsole gives one only to devices that paired while you had pairing mode open, over an encrypted link. Outside pairing mode the box doesn't show up in scans and accepts no new pairings (bluetoothd's defaults; btconsole doesn't change them). What protects it:

1. **Bonding:** only devices with a stored link key get a session. `btconsole devices` lists them; `btconsole devices remove` revokes one.
2. **The enrolment passkey,** if you set one: a newly paired device must know it before it gets a login prompt.
3. **Link encryption,** with keys from that pairing.
4. **The login password.**

Here is what that does and doesn't protect against.

- **Pairing is unauthenticated ("just works").** The box can't show or confirm a passkey, so the pairing has no protection against an attacker in the middle.
  - **During pairing mode, anyone in range can pair:** first come, first served.
  - **An attacker present during the pairing** can intercept it and learn the link key. With the key, they can impersonate your laptop or decrypt the session later.
  - **So:** pair in a quiet place, keep the window short, and check the log or `btconsole devices` afterwards for who actually paired.
  - **Set an enrolment passkey:** a stranger who pairs during the window then gets a passkey prompt, not a login prompt. Use a passphrase rather than a short code: attempts are slow, but nothing stops a stranger from reconnecting and trying again. The passkey adds nothing against an attacker who got into the middle of the pairing itself, but at that point they have the link anyway.
- **Encryption strength depends on both controllers.** If both support Secure Connections (Bluetooth 4.1+ and enabled on both sides), the link uses P-256 and AES-CCM. Otherwise it falls back to P-192 and E0, which is weaker.
- **Known BR/EDR attacks:** KNOB (CVE-2019-9506, encryption key size forced down), BIAS (CVE-2020-10135, impersonating a paired device), BLURtooth (CVE-2020-15802) and BLUFFS (CVE-2023-24023, session-key reuse up to Bluetooth 5.4). Firmware fixes exist for some of them but not all; cheap USB dongles often never get firmware updates. **Keep the kernel and the controller firmware current.**
- **Range is further than you think.** A class 2 radio reaches about 10 m to a phone, but an attacker with a directional antenna can be much further away.
- **The password is the last line of defence.** A paired device, legitimate or not, gets a `login:` prompt. Login attempts are slow: PAM's default delay is about 3 s after a failure, across up to `--max-sessions` sessions. They aren't rate-limited beyond that.
  - **Use strong passwords.**
  - **Consider keeping `root` out:** for example `pam_access` in `/etc/pam.d/login`. That also covers a real serial console; ssh uses its own PAM service.
- **Don't mark devices trusted.** `btconsole` doesn't need it, and `btconsole pairing` doesn't do it. A trusted device may use the box's other Bluetooth profiles without asking: audio, or input devices that act as a keyboard on the box. `btconsole devices` shows which devices are trusted; `btconsole devices untrust` takes trust away. Turn off what you don't use with `bluetoothd --noplugin=input,hog,a2dp,avrcp,network` in the `bluetooth.service` drop-in.
- **`--insecure` admits any device, paired or not, and doesn't require encryption.** Don't use it outside a lab.
- **A session left logged in stays open** until the link drops or the user logs out. `btconsole serve --idle-timeout 15m` logs a session out after 15 minutes without a key press, with a warning a minute before; a shell's `TMOUT` does the same only at the prompt.
- **Sessions are visible in the journal** with the peer's address: `journalctl -u btconsole`. Consider stopping the service when you don't need it.

## Who has access

On the box:

```
# btconsole devices
 #  name                 address            console  trusted  connected
 1  workstation          AA:BB:CC:00:00:01  yes      no       no
 2  Laptop               AA:BB:CC:00:00:02  yes      yes      yes
```

**The columns:**
- **console:** the device has a stored key, so `btconsole serve` lets it in. It shows `passkey` when an enrolment passkey is set and the device hasn't entered it yet.
- **trusted:** the device may use the box's other Bluetooth profiles without asking (see above). `btconsole` doesn't need trust.

**Commands:**
- **`btconsole devices untrust 2`:** takes trust away. `untrust --all` does it for every device.
- **`btconsole devices remove work`:** deletes the bond, so that device no longer gets a console until it pairs again. It asks first; `--yes` skips the question.

- **`btconsole devices enrol 2`:** enrols a device without it entering the passkey.

**Choosing a device:** use a number from the list, the name, a unique part of the name (at least 3 characters), or the address.

## The enrolment passkey

Pairing mode accepts anyone who pairs while it's open. An **enrolment passkey** adds a second gate: a newly paired device gets no `login:` prompt until it has entered the passkey once, on its first connection. After that it's enrolled and goes straight to login.

```
# btconsole passkey set           # asks twice; offers to enrol the devices already paired
# btconsole passkey status
# btconsole passkey clear         # turn it off: every paired device gets in again
```

The first connection of a newly paired device then looks like this:

```
This device isn't enrolled on this console yet.
btconsole passkey: ****************
Enrolled.

nanopi login:
```

**The prompt:** 3 tries per connection, with a 3 s delay after each wrong one. Each attempt is logged.

**Files:**
- **The passkey:** only a hash is stored, in `/etc/btconsole/passkey` (mode 0600): SHA-512-crypt (`$6$`, as in `/etc/shadow`) with 200,000 rounds. btconsole has its own implementation, so it needs no libcrypt.
- **Enrolled devices:** listed in `/var/lib/btconsole/enrolled`. `btconsole devices remove` drops a device's enrolment along with its bond.

**Why not a Bluetooth PIN?** Modern pairing (Secure Simple Pairing) generates the passkey randomly on the side that displays it, so a box can't have a fixed one. A fixed PIN needs legacy pairing, which means turning Secure Simple Pairing off: weaker crypto, a PIN that can be cracked offline from a recorded pairing, and existing bonds at risk.
