#!/bin/sh
# Copyright 2026 Subspace
# SPDX-License-Identifier: GPL-2.0-or-later

set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SCRIPT="$HERE/../subspace-server.py"
[ -f "$SCRIPT" ] || SCRIPT="$HERE/subspace-server.py"
[ "$(id -u)" -eq 0 ] || { echo "run as root"; exit 1; }
python3 "$SCRIPT" --self-test
install -o root -g root -m 644 "$SCRIPT" /opt/subspace-server/subspace-server.py
systemctl restart subspace-server
systemctl --no-pager status subspace-server | head -n 5
