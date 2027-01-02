# Security

A serial port gives a login prompt to anyone who can plug into it. btconsole gives one only to devices that paired while you had pairing mode open, over an encrypted link. Outside pairing mode the box doesn't show up in scans and accepts no new pairings. What protects it:

1. **Bonding:** only devices with a stored link key get a session. `btconsole devices` lists them; `btconsole devices remove` revokes one.
2. **The access list,** if you have one: which device may log in as whom, and over what kind of link.
3. **The enrolment passkey,** if you set one: a newly paired device must know it before it gets a login prompt.
4. **Link encryption,** with keys from that pairing.
5. **A key or the login password:** an ssh key from the user's `authorized_keys`, or the password, and for some users ([access list](../README.md#access-list) `key`) only a key. This uses ssh's keys, not ssh: see [Key logins](#key-logins-ssh-keys-not-ssh).

Here is what that does and doesn't protect against.

- **Pairing is unauthenticated ("just works").** The box can't show or confirm a passkey, so the pairing has no protection against an attacker in the middle.
  - **During pairing mode, anyone in range can pair:** first come, first served.
  - **An attacker present during the pairing** can intercept it and learn the link key. With the key, they can impersonate your laptop or decrypt the session later.
  - **So:** pair in a quiet place, keep the window short, and check the log or `btconsole devices` afterwards for who actually paired.
  - **Pairing mode is discoverable over LE only,** so the pairing gives keys for both radios ([PAIRING.md](PAIRING.md)). It doesn't change who can pair.
  - **Set an enrolment passkey:** a stranger who pairs during the window then gets a passkey prompt, not a login prompt. Use a passphrase rather than a short code: wrong passkeys are counted by device over its connections (three, then a wait of 30 seconds that doubles to ten minutes), which slows a stranger down and doesn't stop one. The passkey adds nothing against an attacker who got into the middle of the pairing itself, but at that point they have the link anyway.
- **A given key replaces the pairing.** Between Linux machines the link's key can be [given to both sides](LINK-KEYS.md) instead. Then there is no pairing to record or to intercept, and the key doesn't rest on P-256. The client asks for an authenticated key and doesn't pair with that box any more, not even when the box has lost the key.
  - **The key's line is a secret.** Someone who has it can connect to the box, pose as the box, and read recorded sessions between its two sides. A key for any client does that for every client that uses it with the box.
  - **A paired device still gets in** beside it. `given` in the access list keeps a line for links with a given key.
  - **A master key opens every box whose key was made from it.** It belongs on the machine that makes the keys, and never on a box. A technician can get the link key for one box and one adapter instead, which doesn't give away the box's secret, but doesn't expire either.
- **`on-demand` narrows the time in which anyone can try.** Outside its window the box doesn't advertise the console and refuses new sessions and forwards. It doesn't say who may connect: that is still up to the key, the access list and the login. Whoever can hold the button can open the window, but not pairing mode.
- **Encryption strength depends on both controllers.** If both support Secure Connections (Bluetooth 4.1+ and enabled on both sides), the link uses P-256 and AES-CCM. Otherwise it falls back to P-192 and E0, which is weaker.
  - **The clients tell you which you have.** The server reports how each link is protected (encrypted or not, Secure Connections or legacy pairing, Just Works or authenticated, and the key size where the kernel knows it), and the client prints it before the login prompt. A link that isn't encrypted, was paired the legacy way or has a key shorter than 16 bytes (as KNOB forces) gets a red warning instead; so does a link the client can't judge itself when the far end sends no report. `btconsole ping` prints the same. [The README](../README.md#encryption) explains the levels and how to re-pair.
  - **A good key doesn't make a good classic link.** A pairing over LE gives a P-256 key for Classic too, but if one of the adapters has no Secure Connections over Classic, the classic link is encrypted with E0 all the same. btconsole therefore listens to what the controller says about each link's cipher, and doesn't go by the key alone. Up to 0.8.2 it did, and called such a link Secure Connections, for the access list's `sc` as well.
  - **A pairing stays as weak as it was made.** Turning Secure Connections on later doesn't upgrade keys already stored: remove the pairing on both sides and pair again.
- **Known BR/EDR attacks:** KNOB (CVE-2019-9506, encryption key size forced down), BIAS (CVE-2020-10135, impersonating a paired device), BLURtooth (CVE-2020-15802) and BLUFFS (CVE-2023-24023, session-key reuse up to Bluetooth 5.4). Firmware fixes exist for some of them but not all; cheap USB dongles often never get firmware updates. **Keep the kernel and the controller firmware current.**
- **Range is further than you think.** A class 2 radio reaches about 10 m to a phone, but an attacker with a directional antenna can be much further away.
- **The password is the last line of defence.** A paired device, legitimate or not, gets a `login:` prompt. Where the access list says who may log in (user names, `*,!root`, or several lines for a device), btconsole asks the password itself, checks it as the forwarding login does (`unix_chkpwd`, or the shadow file), and starts `login` for a user who is logged in already. It has to: `login` asks for a user name again after a wrong password, any name, and the list would never hear of it. PAM's account and session rules still apply there, its authentication modules don't: a second factor, its lockout, and whatever else the system's login asks before the password (`pam_securetty`, for one, so root's password works on a line that allows root); wrong passwords are counted by device instead, over all its sessions: three, then a wait of 30 seconds that doubles to ten minutes, which only the right password of the user they were for ends early. The count is kept in `/var/lib/btconsole/tries`; where that can't be written the log says so, and there is no limit. With no access list, or a plain `*` line alone, the system's own login asks, with PAM's delay of about 3 s after a failure and nothing more.
  - **Use strong passwords.**
  - **Keep `root` out:** with the access list (`*,!root`, or root only for some devices with `sc`), or with `pam_access` in `/etc/pam.d/login`, which also covers a real serial console. `sc` and `mitm` belong to the user's own line, and are asked of the link for that user however the name arrives: typed at the `login:` prompt, named by the client, or with a key. Where a device has several lines, the first one doesn't speak for the users of the others.
  - **Unless the access list takes it away.** A device with `nopasswd` is logged in as its one user without a password (`login -f`): its bond, and the passkey if set, are all that stand in the way. Give it only to devices paired with Secure Connections (`sc`, or `mitm` where the device could confirm a passkey), and never for root. With `--kmsg` too, such a device sees the kernel log and a shell without any secret at all.
  - **`command=` runs as the server, as root,** on the session's terminal, with no login in between: the command itself is the only check. Give it a program that asks for nothing more than you'd give the device (a `picocom` on a serial port, not a shell), and keep that program from starting a shell.
- **Keys are checked as sshd checks them,** from the user's own `~/.ssh/authorized_keys`, and only after the access list has let the user in from that device over that link. `key` on a line takes the password away from those users altogether. [Key logins](#key-logins-ssh-keys-not-ssh) has the rest.
- **Forwarding logs in.** Each control channel logs in as a user, with a key or that user's password, before it may forward anything, and gets only the ports on that user's line. A device that hasn't entered the enrolment passkey yet is refused before any login: the passkey is asked on the console, not here. `sc` and `mitm` on the user's line are checked before a key is challenged or a password asked, so they hold for `-R` too. The password goes over the encrypted link, base64 encoded, to a check that runs as `unix_chkpwd` does for a screen locker (or reads `/etc/shadow`), with 3 tries and 3 seconds after each wrong one. None of this passes through PAM, so its lockout doesn't count them; btconsole counts them itself, by device, over all its control channels: with the third wrong password the device waits 30 seconds before another is looked at, and twice as long after each further one, up to ten minutes. One is checked at a time, and one the client doesn't wait for counts as wrong. The right password of the user the wrong ones were for, or a quarter of an hour without a wrong one, ends that. A key login is never held up by it, and a device has at most four control channels that haven't logged in yet. The console of the same `btconsole` goes by that login, so that a password isn't asked twice: the box gives the control channel a token when it logs in, and the console presents it. The token is good once and only the client that logged in has it, so another user of the same computer, who can open a Bluetooth connection to the box as well, gets the usual login and not the first user's console. (A client from before 0.7.2 has no token: its console logs in by itself.) The console this gives hasn't been through the system's PAM stack (a second factor, say), only through the key or the password check above; and a signature made for forwarding opens the console of the client that made it.
- **Port forwarding gives a user nothing unless their line says so.** `btconsole -L` reaches ports on the box's localhost only, never another host, and only the ports `forward=` lists on the line the user logged in by; no access list means no forwarding ([FORWARDING.md](FORWARDING.md)). A forwarded port is as reachable as if the device were on the box: give a device a port whose service checks who connects (sshd), or one you'd open to that device anyway. Plain-text protocols get only the link's encryption.
- **`btconsole -R` listens on the box's localhost, for any user logged in on a control channel, with no `forward=` needed.** The box connects nowhere for it: every connection to the port goes to the client, to a port the client chose on its own machine. Only ports 1024 and up, TCP only, and a port that is taken stays taken. While it is up, every local user and program on the box can connect to it, as with `ssh -R`, and reach what the client serves there.
- **Every paired device gets the same console unless you say otherwise.** The access list (`/etc/btconsole/access`, [README](../README.md#access-list)) limits a device to some users, keeps root to devices paired with Secure Connections, or refuses a device outright. With a list, a device that paired during pairing mode gets nothing until an administrator allows it, which closes the pairing-mode gap without a passkey. It goes by the device's address, which can't be used without the key from that pairing. **It fails closed:** a line that doesn't parse, anywhere in the file, or a file that can't be read refuses everyone until it is fixed, and the log says which line. A typo doesn't let anyone in.
- **Don't mark devices trusted.** `btconsole` doesn't need it, and `btconsole pairing` doesn't do it. A trusted device may use the box's other Bluetooth profiles without asking: audio, or input devices that act as a keyboard on the box. `btconsole devices` shows which devices are trusted; `btconsole devices untrust` takes trust away. Turn off what you don't use with `bluetoothd --noplugin=input,hog,a2dp,avrcp,network` in the `bluetooth.service` drop-in.
- **The pairing button must be a physical one.** The server's `button` option refuses Bluetooth input devices and virtual ones (`uinput`): a paired keyboard, or a program on the box, can't open pairing mode that way.
- **`--insecure` admits any device, paired or not, and doesn't require encryption.** Don't use it outside a lab.
- **A session left logged in stays open** until the link drops or the user logs out. `btconsole serve --idle-timeout 15m` logs a session out after 15 minutes without a key press, with a warning a minute before; a shell's `TMOUT` does the same only at the prompt.
- **`--kmsg` puts the kernel log on the console before login.** Every device that gets a `login:` prompt (paired, and enrolled when a passkey is set) also sees the kernel log, live and, if its client asks, what is buffered, without logging in. That is what a serial console with `console=ttyS0` gives anyone with a cable. The log can hold device names, addresses, mount points, process names, and messages from services that log to `/dev/kmsg`. It is off by default; don't turn it on where the log would tell a stranger something you'd rather they didn't know. The ping answer never carries it.
- **Sessions are visible in the journal** with the peer's address: `journalctl -u btconsole`. Consider stopping the service when you don't need it.

## Key logins: ssh keys, not ssh

**btconsole is not ssh over Bluetooth.** No ssh protocol runs anywhere: there is no sshd on the box, no ssh key exchange, no host key, no ssh encryption of the session. What protects the session is the Bluetooth link: encrypted with the keys from pairing, as described above. Key logins take only ssh's *public key authentication framework*: the keys you already have, the agent that holds them, the user's `authorized_keys` on the box, and ssh's signature format. They replace typing a password with signing a challenge, over the link Bluetooth has already encrypted. Nothing more.

This is the same in all three clients (Linux, macOS and Windows) and on the box from 0.7.

### How a login goes

1. **The client names the user and offers a public key,** in its first bytes on the link (an escape sequence terminals ignore). The box answers nothing until the bond, the access list and the enrolment passkey have let the device in.
2. **The box challenges only a key that would log in:** an access-list line lets this device log in as that user over this link, the key is in the user's `authorized_keys`, and the account isn't locked. Otherwise it says no, and the client offers its next key, at most 6.
3. **The client signs** with the agent or the key file. The signature is an SSHSIG (as `ssh-keygen -Y sign` makes) in the `btconsole` namespace, over a version string, the purpose (console or forwarding), a fresh 32-byte nonce from the box, the box's Bluetooth address and the user.
4. **The box checks it** and starts `login -f` for that user, as `nopasswd` does. If no key works, the user's password is asked as before, unless the user's line says `key`.

### What the signature protects

- **It can't be replayed.** The nonce is new for each login, and the box keeps it only until the client answers (60 s).
- **It is good for this box only.** The signed data names the box's address, and the client refuses to sign a challenge that names another box than the one it connected to. That check needs the box's address. Linux and Windows connect to an address, and so does macOS over RFCOMM. Over Bluetooth LE, macOS tells a program no address: the client goes by the one the box reports (`addr=`, from 0.7.2), once it is the address the hosts file has for the box or that of a device paired with the Mac; a box that reports another address than the one the Mac has for it is closed before any login. Only where there is no address to go by (a box before 0.7.2 reached over LE alone) does the client sign what it is given. A rogue box that you paired with can't pass another box's challenge on to you.
- **It is good for btconsole only.** The `btconsole` namespace keeps it apart from an ssh login's signature (and from `ssh-keygen -Y sign` with another namespace). A btconsole box can't use your signature to log in to an ssh server, and an ssh server can't use one to log in to a btconsole box.
- **It is good for its purpose only:** a console login's signature doesn't log in a forwarding channel, nor the other way round.
- **The private key never leaves the computer.** The client reads an unencrypted key file, or asks the agent to sign; an encrypted key file works only through the agent (`ssh-add` it). There is no agent forwarding: the box never gets to use your agent.

### What it does not protect

- **The session after the login.** It is protected by the link's encryption alone. There is no ssh MAC, no rekeying, nothing on top. Someone who can read or take over the link (who sat in the middle of an unauthenticated pairing, or broke a legacy one) can read and type into the session once it is logged in, key or no key. **A key login is as strong as the pairing it runs over:** pair with Secure Connections, and check the line the client prints before the login.
- **Which box you reached.** There is no host key and no `known_hosts`. The client knows the box by its bond, the link key from pairing, and by its address. Whoever holds that link key is "the box". The address check stops one box relaying another's challenge; it doesn't tell you that the box you paired with was the right one. On a Mac over Bluetooth LE there is less to go by: macOS connects a program to any LE device without pairing, pairs only when the device asks for an encrypted link, and tells the program neither the device's address nor whether the link is encrypted. btconsole compares the address the box reports with the one the Mac has paired, which catches another box of the same name. A device in range that takes the box's name and reports the box's address as well is not caught: the link report it sends is its own word. Over RFCOMM the Mac connects to the paired address, and that doubt doesn't arise.
- **Your public keys and user name.** The client sends the user name and offers its public keys one by one, as ssh does, to a box that is paired and has let the device in. Such a box learns which keys you have, though not what they open. Over RFCOMM and GATT the client sends this only to a box it knows is `btconsole serve` (it sent a link report before, or you named a user), never to a serial adapter, which would put it on its serial line.
- **A password, when one is asked.** With no key that works, the password goes over the link as you type it, to the box's `login`, or for forwarding base64 encoded to the box's check. A box that isn't the one you think learns it. A key signature tells such a box nothing it can use elsewhere: that is the main thing keys add, besides `key` lines, which leave a paired device with nothing to guess.

### On the box

- **`authorized_keys` as sshd reads it:** the user's `~/.ssh/authorized_keys` and `authorized_keys2`, and for root on OpenWrt `/etc/dropbear/authorized_keys`. The file, `~/.ssh` and the home directory must belong to the user or root and not be writable by group or others, or the file is ignored and the log says why.
- **Options it can't honour skip the line,** rather than taking the key without them: `command=`, `from=`, `principals=`, `cert-authority`, `expiry-time=`, `no-pty`, and any it doesn't know. `restrict` and the other `no-` options are fine. FIDO (`sk-`) keys need the touch flag unless the line says `no-touch-required`, and user verification where it says `verify-required`.
- **Locked and expired accounts are refused** (`!` or `*LK*` in `/etc/shadow`, or an expiry date that has passed), as sshd does without PAM.
- **Key types:** Ed25519 and ECDSA P-256, and their FIDO forms. RSA keys and certificates aren't accepted.
- **The crypto is vendored:** Monocypher (Ed25519, SHA-512) and micro-ecc (P-256), with btconsole's own SHA-256, so the static builds need no OpenSSL.
- **The log names the key:** `logged in as kim with ED25519 key SHA256:... (/home/kim/.ssh/authorized_keys:3; access list line 2)`, and says why a key wouldn't do.
- **`btconsole serve --no-pubkey`** (or `no-pubkey` in `btconsole.conf`) turns keys off: passwords only.

### On the computer

- **Keys:** `-I FILE` or the hosts file's `identity=` (per user with `identity=USER:FILE`) first, then the agent's, then `~/.ssh/id_ed25519` and `~/.ssh/id_ecdsa`.
- **Linux and macOS:** the agent at `SSH_AUTH_SOCK`; on macOS that is the system's agent unless you set another, and keys whose passphrase is in the Keychain (`ssh-add --apple-use-keychain`) work through it.
- **Windows:** OpenSSH's agent (the `ssh-agent` service, `\\.\pipe\openssh-ssh-agent`), and the key files under `%USERPROFILE%\.ssh`.
- **A confirming agent or a FIDO key** asks only for a signature that will be used: the box challenges only a key that would log it in.

## Bluetooth Low Energy

`btconsole serve` gives the same console over BLE, to the same bonded devices, with the same access list, enrolment passkey and login. What differs:

- **The box is always visible.** It advertises its name and the Nordic UART Service whenever no session is open; a BLE peripheral can't be found otherwise. Anyone in range can see that it is there and connect to it. Without a bond they get nothing: both characteristics need an encrypted link, and the server checks the bond itself before it starts a session.
- **Pairing is still unauthenticated,** as above: LE "just works" pairing, open only during pairing mode. With LE Secure Connections on both sides the key exchange is P-256 and the link AES-CCM; LE legacy pairing, which older devices fall back to, gives a passive eavesdropper of the pairing the key.
- **Two ways in: an L2CAP channel and the service.** The service names a PSM (by default 0xc3) for an LE credit-based L2CAP channel. Clients that can use it (`btconsole` on Linux and macOS does) get a channel of their own: a session for each connection, each on its own encrypted connection, checked for a bond like any other. Nothing is shared between them. The Nordic UART Service is for clients that can't, and behaves as below.
- **The service has one session at a time,** and takes input only from the session's device.
- **Under bluetoothd, its notifications go to every subscribed central,** not to one device. So while the service has a session, the advertisement is withdrawn, and any other central connected to the adapter is disconnected, when the session starts and when it connects later. Something else on the box that advertises can still bring a second central in; don't run other connectable LE services on the box.
- **Without bluetoothd** there are no audio, input or network profiles to turn off. On the share backend the adapter also serves whatever other btshare programs on the box offer, and such a program can pair a device: the console lets in only the devices its own pairing mode let in. With `--backend own`, nothing answers on the radio but the console's GATT service, SDP record and channels. On both, notifications go only to the device they're for, and link keys are kept in bluetoothd's layout, files mode 0600 in 0700 directories, written without a moment in which they are readable.
- **Bonded devices reconnect by themselves.** Phones do, to any peripheral they are bonded with. A connection that sends no key within 30 seconds is dropped (`--first-input-timeout`).
- **A device that isn't paired gets half a minute.** Without bluetoothd, the box's own GATT server takes a connection from any device, as it must for pairing to begin. One whose device has no stored key here is closed after 30 seconds, on LE and over classic, unless pairing mode is open; that the link is encrypted doesn't count, since the kernel encrypts for any device that asks. A device has two such connections at most.
- **A pairing that uses a paired device's address is undone.** With pairing mode open the kernel accepts a "just works" pairing on the kind of link a device has no key for without asking anyone, and a pairing over LE can end by naming a paired device's address as its own, with or without a key to keep. Either way the link would go by that device's address, with its access-list line. On its own backend btconsole keeps nothing of such a pairing, drops every link to that address (the device's own too: it comes back with its own key), takes no key for its bond for a few seconds, and gives the kernel the stored keys again. Under bluetoothd, which can't take one key back, btconsole watches each adapter for a key or an identity for a device that was paired with it when pairing mode opened, until half a minute after pairing mode closes: it then closes pairing mode, drops the device's links and removes the device, which has to be paired again (and enter the passkey again). Either is said in the log. Open pairing mode when you mean to pair, and look at the log when a pairing was refused.
- **Under bluetoothd without its key files** (in a container, as the Home Assistant add-on runs), btconsole can ask only whether a device is bonded, not on which kind of link. A device bonded over LE only is then also taken for bonded over classic, where a link is encrypted for any device that asks. Pair such boxes with devices that hold both keys (a computer does), or give btconsole bluetoothd's state directory.
- **The client and serial adapters:** most BLE serial adapters, the Airconsole included, take any connection, unencrypted and without pairing. Whoever is in range of the adapter has the console port it is plugged into, and can read a session in the air. That is the adapter's design, not something the client can change: keep such an adapter unplugged when it isn't in use.

## Who has access

On the box:

```
# btconsole devices
 #  name                 address            console  trusted  connected  access
 1  workstation          AA:BB:CC:00:00:01  yes      no       no         *,!root
 2  Laptop               AA:BB:CC:00:00:02  yes      yes      yes        remco sc
```

**The columns:**
- **console:** the device has a stored key, so `btconsole serve` lets it in. It shows `passkey` when an enrolment passkey is set and the device hasn't entered it yet.
- **trusted:** the device may use the box's other Bluetooth profiles without asking (see above). `btconsole` doesn't need trust.
- **access:** its line in the access list, shown only when there is one: the users it may log in as and its options, or `no (…)` and why when it is refused.

**Commands:**
- **`btconsole devices untrust 2`:** takes trust away. `untrust --all` does it for every device.
- **`btconsole devices remove work`:** deletes the bond, so that device no longer gets a console until it pairs again. It asks first; `--yes` skips the question.
- **`btconsole devices enrol 2`:** enrols a device without it entering the passkey.
- **`btconsole devices allow`, `deny` and `unlist`:** change the access list ([README](../README.md#access-list)).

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

**The prompt:** 3 tries per connection, with a 3 s delay after each wrong one, and counted by device over its connections: with the third wrong passkey the device waits 30 seconds, and twice as long after each further one, up to ten minutes. Each attempt is logged.

**Files:**
- **The passkey:** only a hash is stored, in `/etc/btconsole/passkey` (mode 0600): SHA-512-crypt (`$6$`, as in `/etc/shadow`) with 200,000 rounds. btconsole has its own implementation, so it needs no libcrypt.
- **Enrolled devices:** listed in `/var/lib/btconsole/enrolled`. `btconsole devices remove` drops a device's enrolment along with its bond.

**Why not a Bluetooth PIN?** Modern pairing (Secure Simple Pairing) generates the passkey randomly on the side that displays it, so a box can't have a fixed one. A fixed PIN needs legacy pairing, which means turning Secure Simple Pairing off: weaker crypto, a PIN that can be cracked offline from a recorded pairing, and existing bonds at risk.
