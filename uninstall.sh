#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Stops and removes cmp-thermal. Usage: sudo ./uninstall.sh [--purge]
# Stopping runs the unit's ExecStopPost (cmp-thermal --rescue 3): FAN3-FAN6 return to BMC automatic, or a verified
# 100% if automatic cannot be verified. --purge also removes /etc/cmp-thermal and the poll logs.
set -euo pipefail
[[ $EUID -eq 0 ]] || { echo "run with sudo" >&2; exit 1; }
systemctl disable --now cmp-thermal.service 2>/dev/null || true
systemctl stop cmp-thermal-rescue.service 2>/dev/null || true
if [[ -e /run/cmp-thermal/armed ]]; then
  echo "takeover latch still present: running the rescue until the fans are verified" >&2
  /usr/local/sbin/cmp-thermal --rescue 10
fi
rm -f /etc/systemd/system/cmp-thermal.service /etc/systemd/system/cmp-thermal-rescue.service /usr/local/sbin/cmp-thermal
systemctl daemon-reload
[[ ${1:-} == --purge ]] && rm -rf /etc/cmp-thermal /var/log/cmp-thermal /var/lib/cmp-thermal
echo "cmp-thermal removed"
