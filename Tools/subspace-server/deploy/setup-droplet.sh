#!/bin/sh
# Copyright 2026 Subspace
# SPDX-License-Identifier: GPL-2.0-or-later

set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SCRIPT="$HERE/../subspace-server.py"
[ -f "$SCRIPT" ] || SCRIPT="$HERE/subspace-server.py"
[ -f "$SCRIPT" ] || { echo "subspace-server.py not found next to this script"; exit 1; }
[ "$(id -u)" -eq 0 ] || { echo "run as root"; exit 1; }

apt-get update
apt-get install -y python3 ufw

id subspace >/dev/null 2>&1 || useradd --system --home /var/lib/subspace-server --shell /usr/sbin/nologin subspace
install -d -o root -g root -m 755 /opt/subspace-server
install -o root -g root -m 644 "$SCRIPT" /opt/subspace-server/subspace-server.py
install -d -o subspace -g subspace -m 750 /var/lib/subspace-server
install -o root -g root -m 644 "$HERE/subspace-server.service" /etc/systemd/system/subspace-server.service

python3 /opt/subspace-server/subspace-server.py --self-test

ufw allow OpenSSH
ufw allow 8765/tcp
ufw allow 8765/udp
ufw --force enable

systemctl daemon-reload
systemctl enable --now subspace-server
sleep 1
systemctl --no-pager status subspace-server | head -n 5
echo "Server is up. Players use this as the Server: $(curl -s -4 ifconfig.me 2>/dev/null || hostname -I | cut -d' ' -f1):8765"
