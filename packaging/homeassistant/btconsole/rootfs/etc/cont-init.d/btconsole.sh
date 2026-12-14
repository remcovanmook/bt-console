#!/usr/bin/with-contenv bash
# shellcheck shell=bash
# The add-on's options (/data/options.json, from the Supervisor) into the container, before
# btconsole starts: who may log in, and btconsole's own state kept in /data.
set -e
options=/data/options.json

# btconsole's settings, access list and enrolment passkey (/etc/btconsole), and its enrolled
# devices (/var/lib/btconsole), in /data, which outlives restarts and updates. The pairings
# themselves are the host's bluetoothd's.
mkdir -p /data/etc /data/lib
for pair in /etc/btconsole:/data/etc /var/lib/btconsole:/data/lib; do
	link=${pair%%:*} target=${pair#*:}
	[ -L "$link" ] || { rm -rf "$link"; ln -s "$target" "$link"; }
done
[ -f /data/etc/btconsole.conf ] || cat > /data/etc/btconsole.conf <<'CONF'
# btconsole serve's options, one a line (btconsole serve --help), read when the add-on starts or
# on "btconsole reload". The add-on gives it --backend bluetoothd, and the name from its options.
CONF

# root's keys: ~/.ssh/authorized_keys, strict modes as sshd's
mkdir -p /root/.ssh
chmod 700 /root /root/.ssh
jq -r '.authorized_keys[]? // empty' "$options" > /root/.ssh/authorized_keys
chmod 600 /root/.ssh/authorized_keys

# root's password: the option's, or none ("*": no password logs in, a key still does)
password=$(jq -r '.password // ""' "$options")
if [ -n "$password" ]; then
	printf 'root:%s\n' "$password" | chpasswd > /dev/null
else
	sed -i 's/^root:[^:]*:/root:*:/' /etc/shadow
fi
if [ -z "$password" ] && [ ! -s /root/.ssh/authorized_keys ]; then
	echo "btconsole: no authorized keys and no password: nobody can log in on the console" >&2
fi

# The Supervisor's API for the ha command in a login shell, which starts with a clean environment
{
	[ -z "${SUPERVISOR_SOCKET:-}" ] || printf 'export SUPERVISOR_SOCKET=%q\n' "$SUPERVISOR_SOCKET"
	[ -z "${SUPERVISOR_TOKEN:-}" ] || printf 'export SUPERVISOR_TOKEN=%q\n' "$SUPERVISOR_TOKEN"
	echo 'ln -sfn /homeassistant "$HOME/config" 2>/dev/null'
	echo '[ -t 1 ] && timeout 5 ha banner 2>/dev/null'
} > /etc/profile.d/homeassistant.sh
chmod 600 /etc/profile.d/homeassistant.sh
