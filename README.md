<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->
# cmp-thermal

CMP thermal control. Copyright (C) 2026 Fabiano Anemone <fabiano.anemone@gmail.com>.
Licensed AGPL-3.0-or-later with an attribution term: see [LICENSE.md](LICENSE.md).

A small Linux C11 daemon that cools four passively cooled NVIDIA CMP 170HX cards with the four chassis
fans on the board's BMC fan headers FAN3–FAN6. Every poll it reads each card's core and HBM temperature
with `nvidia-smi` and drives each fan from the hotter of the two sensors of the card that fan cools, through
the BMC's raw IPMI fan interface. It also pins the clocks of busy CMPs. Any other GPU in the machine is
never written, and the CPU and unassigned fan slots of the BMC are preserved on every write.

## Hardware

The source targets one machine type and refuses to write fans anywhere else:

- **Board and BMC:** DMI `board_name` `TURIND8X-2T/500W`, BMC firmware 2.03, IPMI manufacturer 49622,
  product 8295 (`qualify_bmc` in `src/daemon.c`).
- **Fan interface:** OEM raw commands `0x3a 0xd0` on a 16-slot bank: `0x12`/`0x0f` read the modes and
  duties, `0x11`/`0x0e` write them. Mode 0 is BMC automatic, mode 2 is manual. Slots 2–5 are FAN3–FAN6.
  The daemon talks to the local BMC through `ipmitool -I open`, so no network credentials exist anywhere.
- **Cards:** four `NVIDIA CMP 170HX`, PCI device id `0x20C210DE`, at the PCI addresses in `cmp_bdfs`
  (`src/control.c`): `0000:01:00.0`, `0000:41:00.0`, `0000:82:00.0`, `0000:c1:00.0`. Any other card
  name at those addresses, or any other CMP elsewhere, counts as invalid telemetry (full cooling).
- **Tach floors:** 1800/1600/1800/1800 RPM for FAN3–FAN6 (`measured_rpm`).

Porting to another board means editing those constants and re-running the CPU tests.

## Safety model

The service state is in `/run/cmp-thermal/state.json`; `cmp-thermal --status` prints the mode.

| Mode | Meaning |
| --- | --- |
| `starting` | First poll. |
| `degraded-automatic` | The BMC's automatic control drives the fans; the daemon only observes. After three healthy probes (valid configuration and mapping, valid GPU telemetry, tach above floor, BMC automatic mode read back, log and state written) it creates the takeover latch `/var/lib/cmp-thermal/armed` and takes the fans. |
| `manual` | **Normal operation**: the daemon owns FAN3–FAN6 and writes each fan's curve duty every poll, with read-back verification. |
| `manual-hot` | Fan writes verify but GPU telemetry has not been healthy for three probes: all fans at 100%. |
| `manual-unverified` | A write or read-back failed: all fans at 100% and retry. Three failed cycles fall back to `rescue`. |
| `rescue` | Return FAN3–FAN6 to BMC automatic with read-back; if that cannot be verified, hold them at 100% manual. Retried until verified. |

Rules that always hold:

- **Full duty** on any CMP at `core_limit` (at most 85 C) or `hbm_limit` (at most 95 C), on missing, stale,
  out-of-range or wrong-identity GPU telemetry, and on an unreadable or below-floor tachometer.
- **One timed-out GPU read is held.** In verified `manual` control, a single `nvidia-smi` query killed at its
  1 s limit without an answer (for example behind another process's full `nvidia-smi`) reuses the previous
  cycle's valid sample for one cycle, if it is younger than `stale_s` and at least three good reads have
  followed the last hold or failure. A held cycle neither lowers nor raises the duty and keeps quiet mode as
  it was; its sample's `core_limit`/`hbm_limit` still force 100%. A real rise is therefore seen up to one
  cycle late: the blind window is the held sample's age plus one cycle, under `stale_s`. The poll row carries
  `"held":true` (all other rows `"held":false`) and `state.json` `"telemetry_held":true`; the journal gets a
  rate-limited warning `gpu-telemetry-timed-out-holding-last-sample`. A second consecutive failure, a timeout
  within three good reads of a hold, any completed query with an error exit (for example nvidia-smi 15, a GPU
  fallen off the bus) or a missing tool, an answer with bad data, and every other mode take the full-duty
  path above.
- A fan marked `unassigned` in `mapping.conf` always runs at 100%.
- In normal control each fan follows the piecewise-linear `curve` of `max(core, HBM)` of its mapped card,
  never below `floor_percent`. It slews at `slew_percent_s` per second, with `hysteresis_c` on falling
  temperatures. A changed configuration resets control: every fan starts at 100% and slews down.
- **Quiet mode** (30%) needs `quiet_after_s` (at least 300 s) of all four cards idle and cool, and no
  GPU job. Any load, any temperature rise or a GPU job ends it.
- **Writes are gated.** `--apply` needs root, a systemd notify socket and watchdog, `dry_run 0`, and a
  readable `gate` file. Otherwise the daemon refuses to write. `--dry-run` never writes.
- **Configuration is re-read every poll.** An invalid file moves the daemon to `rescue`.
- **The takeover latch persists.** `/var/lib/cmp-thermal/armed` (root, 0600, created with `O_EXCL` before
  the first bank write, never cleared on an error) marks the fans as the daemon's. Only a verified return to
  BMC automatic removes it. It lives on persistent storage because the BMC keeps FAN3–FAN6 in manual through a
  power cycle: if a stop cannot rescue the fans (for example during poweroff), the next start finds the latch,
  goes to `rescue`, returns the bank to automatic with read-back, clears the latch, and takes over again after
  three healthy probes. Without a latch, a manual bank is a foreign owner, and the daemon only observes
  (`degraded-automatic`).
- **Supervision:** systemd `Type=notify` with a 6 s watchdog (`SIGKILL`) and `Restart=on-failure`. The
  watchdog is notified only by the poll loop, after each cycle and after each sleep. A cycle's IO budget is
  3 s; the GPU query has its own 1 s limit, so tach and the fan write keep at least 1 s even after a killed
  query is reaped (at most 1 s). The 1 s floor fits the six-call fan write at idle BMC speed (about 0.55-0.8 s);
  a BMC slower than about 0.14 s per call after a killed query that also takes the full reap can still miss it,
  which gives `manual-unverified` at 100% as before. The worst cycle, 3 s plus one 1 s reap, leaves a 2 s
  watchdog margin (`make test` measures it; run it on an unloaded host, its wall-clock bounds allow 0.3 s of
  scheduling slack). Every stop runs `--rescue 3`, and a
  failure starts the independent `cmp-thermal-rescue.service`, which retries until the fans are back on
  BMC automatic or at a verified 100%.
- **Clock pin:** a busy CMP gets `nvidia-smi -lgc clock_min,clock_max`. After `idle_s` idle it gets
  `-rgc`, but never while a GPU job holds the job lock.
- **Job lock:** a GPU job runner that holds an exclusive `flock` on `GPU_LOCK_PATH` (build-time; default
  `/run/lock/gpu.lock`) marks every card busy. This disables quiet mode and clock resets for the job.
- Child processes get a fixed argv: no shell, stderr discarded. Each poll appends one JSON line to the
  `log` path, rotated at 4 MiB with five generations.

## Build and test

On the target Linux machine, from the repository root:

```sh
make -j4 all GPU_LOCK_PATH=/run/lock/gpu.lock   # use the lock file your GPU job runner flocks
make test
```

The backend and resilience tests use `sudo -n` for private ownership fixtures. They issue no live IPMI
or GPU setter and do not touch systemd. Build output stays in the ignored `build/`.

## Install as a boot service

```sh
make -j4 all GPU_LOCK_PATH=/run/lock/gpu.lock && make test     # as a normal user
sudo ./install.sh
```

Site note: build with `make -j4 all GPU_LOCK_PATH=/path/to/your/gpu.lock`. The path must be the GPU-sharing lock
file that your site's GPU job runner flocks; with another file the daemon cannot see GPU jobs, and quiet mode and
clock resets would run during them.

`install.sh` does the following:

- checks that `build/cmp-thermal`, `/usr/bin/ipmitool` and `/usr/bin/nvidia-smi` exist;
- installs the binary as `/usr/local/sbin/cmp-thermal`;
- creates `/etc/cmp-thermal`, `/var/lib/cmp-thermal` and `/var/log/cmp-thermal`;
- copies the example `thermal.conf`/`mapping.conf` only where no file exists yet;
- installs both units and runs `systemctl enable --now cmp-thermal.service`.

The rescue unit is not enabled: `OnFailure=` starts it. The unit starts at every boot
(`WantedBy=multi-user.target`) with the supervision described above.

With the example configuration (`dry_run 1`, no gate file) the service runs but leaves the fans on BMC
automatic: mode `degraded-automatic`, last error `write-gate-closed`. Verify the fan map for your chassis
(next sections) and edit `/etc/cmp-thermal/mapping.conf`. Then enable writes:

```sh
sudo sed -i 's/^dry_run 1$/dry_run 0/' /etc/cmp-thermal/thermal.conf
sudo touch /etc/cmp-thermal/WRITES_ENABLED          # the file named by the "gate" line
systemctl show cmp-thermal.service -p NRestarts -p WatchdogUSec
/usr/local/sbin/cmp-thermal --status                # "manual" after three healthy polls
```

The configuration is re-read every poll, so no restart is needed. A one-off dry run against any files,
without the service, is `sudo /usr/local/sbin/cmp-thermal THERMAL.conf MAPPING.conf --dry-run 5`.

`sudo ./uninstall.sh` disables and stops the service. Its `ExecStopPost` returns FAN3–FAN6 to BMC
automatic, and the script runs the rescue again if the takeover latch is still present. If the latch
remains, it stops and removes nothing. It then removes the units and the binary. `--purge` also removes the
configuration, the logs and /var/lib/cmp-thermal. `install.sh` on a running service stops it first (the stop
rescue returns the fans to automatic) and moves a latch left in `/run/cmp-thermal/armed` by a version before
14 November 2026 to the persistent path, so the new start rescues first.

The unit's `After=gpu-power-caps.service gen2.service` and `Before=anemone.service` order it against
site-specific units. They are harmless where those units do not exist; `gpu-power-caps` is published
separately as `anoane/gpu-power-caps`.

## Configuration

`thermal.conf` holds one `key value` per line; `#` starts a comment. Temperatures are in Celsius, duties
in percent.

| Key | Example | Bounds and meaning |
| --- | --- | --- |
| `dry_run` | 1 | 1 refuses all writes; 0 allows them when the gate file exists. |
| `poll_s` / `stale_s` | 2 / 12 | Poll period 1–10 s. Telemetry older than `stale_s` (at most 20) is invalid. The watchdog must be at most `stale_s/2`, more than `2*poll_s` and at least twice the 3 s cycle budget. |
| `hysteresis_c` / `slew_percent_s` | 2 / 2 | Falling-temperature hysteresis 0–10; duty slew 0–10 %/s. |
| `floor_percent` | 40 | Lowest normal duty, 20–100. |
| `core_limit` / `hbm_limit` | 85 / 95 | Full-duty limits, at most 85 / 95. |
| `curve T D` | `curve 55 40` | 2–16 points, temperatures increasing, duties non-decreasing, last duty 100, temperatures at most `core_limit`. |
| `busy_util` / `busy_mib` | 10 / 1024 | A card above either is busy (clock pin, no quiet mode). |
| `idle_s` | 60 | Idle time before a card's clock reset. |
| `clock_min` / `clock_max` | 1695 / 1695 | Clock pin range in MHz (210–1695). |
| `quiet_after_s`, `quiet_core_limit`, `quiet_hbm_limit` | 300, 50, 60 | Quiet mode entry: 300–3600 s, limits at most 50 / 60. |
| `gate` / `log` | absolute paths | Write gate file; JSON-lines poll log. |

`mapping.conf` names the card each fan cools, one line per fan:

```text
FANn  PCI-address|unassigned  nvidia-smi-index  cuda-ordinal  stage  moderate|high
```

All four fans must appear, and each card may be assigned at most once. Only the fan name, the PCI address
and the confidence word are used for control; the three integers are informational. A wrong map
makes a fan follow the wrong card's temperature, so verify it under load before enabling writes.

## Mapping fans to cards

`tools/` contains the method used for the reference map:

- **`cmp_burn.cu`** loads one CMP at its power cap: streaming HBM plus integer/FMA work. It takes the PCI
  address, a deadline, a stop file and its own NVML core/HBM abort limits, and refuses any other card name.
- **`fan_remap.py`** runs it on all four CMPs and lets the installed daemon keep owning the fans
  throughout, so every safety rule above stays active.
  1. Eight minutes of warm-up under the normal configuration.
  2. A flat experiment curve at duty D, at least 5 points above the measured normal demand. The curve stays
     at or above the normal curve at every temperature, so no fan ever runs slower than normal control
     would run it.
  3. One fan at a time is set `unassigned` (100%) for 180 s, then 150 s of recovery. Default order is
     `3,4,5,6,6,5,4,3`, so each fan is measured in both directions.
  4. The run aborts at 80 C core / 90 C HBM, on any burn exit, on lost telemetry, or if the daemon leaves
     verified `manual` mode for more than 12 s. Every exit stops the burns and restores the original
     `thermal.conf`/`mapping.conf` bytes from its backup.
- **`fan_map_analyze.py`** compares, for each pulse, the mean of the last 60 s of the pulse with the mean
  of the last 60 s before it. The card with the largest drop wins. Core and HBM must agree in every
  pulse of a fan, with at least 1 C margin over the runner-up and at least 1 C core drop. The result
  must be a complete one-to-one map.

```sh
nvcc -O3 -arch=sm_80 -o RUN/cmp_burn tools/cmp_burn.cu -lnvidia-ml
GPU_LOCK_PATH=/run/lock/gpu.lock python3 -I tools/fan_remap.py RUN 3,4,5,6,6,5,4,3
sudo cat /var/log/cmp-thermal/thermal.jsonl > RUN/daemon.jsonl
python3 -I tools/fan_map_analyze.py RUN RUN/daemon.jsonl
```

`fan_remap.py` needs passwordless `sudo` for the two atomic writes into `/etc/cmp-thermal`, and the
daemon running in `manual` mode before it starts.

## Reference map

`config/mapping.conf` is the map measured on the reference machine on 14 November 2026, with
`tools/fan_remap.py` (order 3,4,5,6,6,5,4,3), all four CMPs at their 150 W cap and the flat
experiment curve at 65%:

| Fan | Card | Core drop forward / reverse (C) | HBM drop forward / reverse (C) | Core margin, worst (C) |
| --- | --- | --- | --- | --- |
| FAN3 | `0000:c1:00.0` | -4.00 / -3.00 | -2.50 / -1.50 | 3.00 |
| FAN4 | `0000:01:00.0` | -4.00 / -3.93 | -3.00 / -2.63 | 3.93 |
| FAN5 | `0000:41:00.0` | -3.03 / -3.00 | -2.13 / -1.50 | 3.03 |
| FAN6 | `0000:82:00.0` | -4.00 / -3.57 | -2.00 / -2.00 | 3.57 |

Every pulse raised only its own fan from 3600 to 5200 RPM. Non-target cards moved by about 1 C or less.
Peak temperatures during the 56-minute run were 53 C core and 67 C HBM. The daemon stayed in verified
`manual` mode throughout, with no restart. A 20-minute full-load validation that followed, on the normal
curve with this map, peaked at 53 C core / 67 C HBM. Each fan ran at 52–60%, following its own card,
with no full-duty poll and no restart.

The same machine's earlier map (28 October 2026) was FAN3 41, FAN4 c1, FAN5 82, FAN6 01. That map was
measured just as clearly, and the cards kept their PCI addresses and UUIDs, so the fan wiring changed
between the two measurements. **Re-measure the map after any work inside the chassis.**
