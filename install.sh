#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Installs cmp-thermal as a boot service. Build and test first, as a normal user:
#   make -j4 all GPU_LOCK_PATH=/run/lock/gpu.lock && make test
# then: sudo ./install.sh
# Existing /etc/cmp-thermal files are never overwritten. With the example configuration (dry_run 1, no gate file)
# the service starts, observes and leaves the fans on BMC automatic until writes are enabled (see README).
# An upgrade stops the running service first: its stop rescue (ExecStopPost, the installed binary) returns the fans to
# BMC automatic and clears its takeover latch. A latch the stop could not clear is moved to the persistent path, so the
# new start rescues the bank before it takes over (versions before 14 Nov 2026 kept the latch in /run).
set -euo pipefail
[[ $EUID -eq 0 ]] || { echo "run with sudo" >&2; exit 1; }
cd "$(dirname "$0")"
[[ -x build/cmp-thermal ]] || { echo "build/cmp-thermal missing: run make first" >&2; exit 1; }
for tool in /usr/bin/ipmitool /usr/bin/nvidia-smi; do [[ -x $tool ]] || { echo "$tool missing" >&2; exit 1; }; done
if systemctl is-active --quiet cmp-thermal.service; then
  systemctl stop cmp-thermal.service
fi
install -d -m 0755 -o root -g root /etc/cmp-thermal /var/lib/cmp-thermal /var/log/cmp-thermal
if [[ -e /run/cmp-thermal/armed ]]; then
  echo "takeover latch left in /run by the previous version: moved to /var/lib/cmp-thermal/armed (the start rescues first)" >&2
  [[ -e /var/lib/cmp-thermal/armed ]] || install -m 0600 -o root -g root /dev/null /var/lib/cmp-thermal/armed
  rm -f /run/cmp-thermal/armed
fi
install -m 0755 -o root -g root build/cmp-thermal /usr/local/sbin/cmp-thermal
for file in thermal.conf mapping.conf; do
  [[ -e /etc/cmp-thermal/$file ]] || install -m 0644 -o root -g root "config/$file" "/etc/cmp-thermal/$file"
done
install -m 0644 -o root -g root systemd/cmp-thermal.service systemd/cmp-thermal-rescue.service /etc/systemd/system/
systemctl daemon-reload
# The rescue unit is not enabled: cmp-thermal.service starts it through OnFailure=.
systemctl enable cmp-thermal.service
systemctl start cmp-thermal.service
sleep 8
systemctl show cmp-thermal.service -p ActiveState -p NRestarts -p WatchdogUSec
/usr/local/sbin/cmp-thermal --status || true
