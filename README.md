<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->
# Four-CMP fan controller

CMP thermal control. Copyright (C) 2026 Fabiano Anemone <fabiano.anemone@gmail.com>.
See [LICENSE.md](LICENSE.md) for AGPL-3.0-or-later and the preserved author notice.

Linux C11 source for the four mapped CMP 170HX IPMI fan headers, with owned
clock control, automatic-fan recovery and systemd supervision. The RTX PRO 6000
is excluded from setters. CPU and unassigned IPMI bank entries are preserved.

Quiet mode now requests **30%**, after more than 300 seconds of genuine idle.
The former 20% target let FAN3 settle at 1600 RPM, below its 1800 RPM safety
floor, repeatedly triggering full cooling. The target was raised; the tach
floors remain **1800/1600/1800/1800 RPM**. Normal curve floor remains 40%.
Busy activity or rising temperature exits quiet mode. Any CMP at 85 C core or
95 C HBM still requests full cooling, as do genuine missing/unsafe telemetry
and unverified fan control. Bounded retries and automatic recovery are retained.

The control source matches the verified 7 November 2026 repair. The previously
installed executable SHA256 is
`97fcfefd8f1e95882452138c40a97fdcec85e895a58cb6c3510f434d2a1b37c0`.
This source bundle additionally emits the author notice required by its license
at startup, so its rebuilt executable has a separate identity.
This repository import changes source and documentation only; it does not
replace a running executable, restart a service or change hardware policy.

## Files and checks

`src/` contains the complete controller. `tests/` exercises the same control and
I/O paths with private fixtures and mocked hardware. `systemd/` retains boot
startup, Restart=on-failure, a six-second watchdog and independent rescue.
`config/` contains the hardware-specific mapping and a **dry-run** example.
The example's gate and log locations match the installed configuration boundary.
Existing installed configuration and calibration evidence stay authoritative.

Build and run the CPU checks on Linux, from this directory:

```sh
make -j4 all
make test
```

The backend and resilience checks use `sudo -n` for private ownership fixtures;
they do not issue live IPMI/GPU setters or modify systemd services. The process
checks create and retire only their own bounded child processes. The regression
exercises duty-dependent RPM and proves that real below-floor tach still invokes
full cooling. Other checks cover thermal boundaries, transient/persistent I/O
failure, partial writes, recovery, watchdog notifications and owned cleanup.
Build output stays under ignored `build/`.

The unit files are deployment templates, not an automatic installation step.
Keep the current `/etc/cmp-thermal` configuration and admitted fan map/gate when
rebuilding this controller. The current engine orders itself after the thermal
service; the legacy engine name in the template's ordering directive does not
enable or start that engine. Do not restore an older 20% executable over this
repair. Retain automatic startup, restart, watchdog and rescue when deploying.
