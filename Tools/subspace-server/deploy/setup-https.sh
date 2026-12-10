#!/bin/bash
# Copyright 2026 Subspace
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
DOMAIN="${1:-thebattleshiphalberd.com}"

python3 /root/subspace-server.py --self-test > /root/subspace-self-test.txt 2>&1
tail -n 1 /root/subspace-self-test.txt
install -m 644 /root/subspace-server.py /opt/subspace-server/subspace-server.py
systemctl restart subspace-server

DEBIAN_FRONTEND=noninteractive apt-get update -q
DEBIAN_FRONTEND=noninteractive apt-get install -y -q caddy
cat > /etc/caddy/Caddyfile <<CADDY
$DOMAIN {
	reverse_proxy 127.0.0.1:8765
}
CADDY
ufw allow 80/tcp
ufw allow 443/tcp
ufw delete allow 8765/tcp || true
ufw status
systemctl enable caddy
systemctl restart caddy

for i in $(seq 1 30); do
  if curl -fsS "https://$DOMAIN/v1/ladder"; then
    echo
    echo "HTTPS OK"
    exit 0
  fi
  sleep 2
done
echo "HTTPS not answering yet; check: journalctl -u caddy -n 50"
exit 1
