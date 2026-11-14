#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Stops and removes cmp-thermal. Usage: sudo ./uninstall.sh [--purge]
# Stopping runs the unit's ExecStopPost (cmp-thermal --rescue 3): FAN3-FAN6 return to BMC automatic, or a verified
# 100% if automatic cannot be verified. --purge also removes /etc/cmp-thermal and the poll logs.
set -euo pipefail
[[ $EUID -eq 0 ]] || { echo "run with sudo" >&2; exit 1; }
systemctl disable --now cmp-thermal.service 2>/dev/null || true
systemctl stop cmp-thermal-rescue.service 2>/dev/null || true
# A latch of a version before 14 Nov 2026 moves to the persistent path. Run against such an OLD installed binary, the
# move leaves its --rescue (which looks in /run) nothing to find, so the script stops below with "nothing removed":
# safe and loud. Upgrade with install.sh first.
if [[ -e /run/cmp-thermal/armed ]]; then
  [[ -e /var/lib/cmp-thermal/armed ]] || install -m 0600 -o root -g root /dev/null /var/lib/cmp-thermal/armed
  rm -f /run/cmp-thermal/armed
fi
if [[ -e /var/lib/cmp-thermal/armed ]]; then
  echo "takeover latch still present: running the rescue until the fans are verified" >&2
  /usr/local/sbin/cmp-thermal --rescue 10
fi
[[ -e /var/lib/cmp-thermal/armed ]] && { echo "takeover latch still present: the fans are not verified; nothing removed" >&2; exit 1; }
rm -f /etc/systemd/system/cmp-thermal.service /etc/systemd/system/cmp-thermal-rescue.service /usr/local/sbin/cmp-thermal
systemctl daemon-reload
[[ ${1:-} == --purge ]] && rm -rf /etc/cmp-thermal /var/log/cmp-thermal /var/lib/cmp-thermal
echo "cmp-thermal removed"
