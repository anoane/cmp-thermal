#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""CMP fan remap under full load.

Holds the GPU job lock (GPU_LOCK_PATH, default /run/lock/gpu.lock), burns the four CMPs at their 150 W cap, and lets the installed cmp-thermal
daemon keep owning the fans. Phases: warmup under the normal configuration; a flat experiment curve at duty D, where D
is at least the normal curve's steady demand and the curve stays >= the normal curve at every temperature; then one fan
at a time "unassigned" in mapping.conf (the daemon drives an unassigned fan at 100%). Any abort or exit stops the burns
and restores the original configuration bytes. Run as a user with passwordless sudo for /etc/cmp-thermal writes.
usage: fan_remap.py RUN_DIR [ORDER e.g. 3,4,5,6,6,5,4,3]   (RUN_DIR must contain the cmp_burn binary)
"""
import fcntl, hashlib, json, math, os, signal, subprocess, sys, threading, time

PACKET = sys.argv[1]
ORDER = [int(x) for x in (sys.argv[2] if len(sys.argv) > 2 else "3,4,5,6,6,5,4,3").split(",")]
ETC = "/etc/cmp-thermal"
LOCK = os.environ.get("GPU_LOCK_PATH", "/run/lock/gpu.lock")
STATE = "/run/cmp-thermal/state.json"
BURN = os.path.join(PACKET, "cmp_burn")
STOP_BURN = os.path.join(PACKET, "STOP")
STOP_EXPERIMENT = os.path.join(PACKET, "STOP_EXPERIMENT")
CMP_NAME = "NVIDIA CMP 170HX"


def discover_cmps():
    """Bus suffix (e.g. "41") -> GPU UUID for every CMP 170HX; any other GPU is never loaded."""
    out = subprocess.run(["nvidia-smi", "--query-gpu=pci.bus_id,uuid,name", "--format=csv,noheader"],
                         capture_output=True, text=True, check=True, timeout=10).stdout
    rows = [[f.strip() for f in line.split(",")] for line in out.strip().splitlines()]
    return {row[0].lower()[-7:-5]: row[1] for row in rows if row[2] == CMP_NAME}


CMPS = discover_cmps()
CORE_ABORT_C, HBM_ABORT_C = 80, 90
BURN_ROUNDS = 4
WARMUP_S, FLAT_BASELINE_S, PULSE_S, RECOVERY_S, TAIL_S = 480, 240, 180, 150, 60
SAMPLE_PERIOD_S = 2
DUTY_MIN, DUTY_MAX, DUTY_STEP = 60, 90, 5
NORMAL_CURVE = [(0, 40), (55, 40), (65, 55), (75, 80), (80, 100)]
MODE_GRACE_S = 12
TELEMETRY_FAILURES_MAX = 3
TOTAL_S = WARMUP_S + FLAT_BASELINE_S + len(ORDER) * (PULSE_S + RECOVERY_S)
BURN_MARGIN_S = 300

samples, events, burns = [], [], {}
abort_reason = None
guard_off = False
stop = threading.Event()
lock_fd = None


def log_event(kind, **fields):
    record = {"t": time.time(), "event": kind, **fields}
    events.append(record)
    with open(os.path.join(PACKET, "events.jsonl"), "a") as stream:
        stream.write(json.dumps(record) + "\n")
    print(json.dumps(record), flush=True)


def sha256(path):
    with open(path, "rb") as stream:
        return hashlib.sha256(stream.read()).hexdigest()


def install(source, name):
    temporary = os.path.join(ETC, ".ops1_" + name + ".tmp")
    subprocess.run(["sudo", "-n", "install", "-m", "0644", "-o", "root", "-g", "root", source, temporary], check=True)
    subprocess.run(["sudo", "-n", "mv", "-f", temporary, os.path.join(ETC, name)], check=True)


def daemon_state():
    try:
        with open(STATE) as stream:
            return json.load(stream)
    except (OSError, ValueError):
        return None


def query_gpus():
    out = subprocess.run(["nvidia-smi", "--query-gpu=pci.bus_id,temperature.gpu,temperature.memory,utilization.gpu,"
                          "power.draw,clocks.sm,memory.used,power.limit", "--format=csv,noheader,nounits"],
                         capture_output=True, text=True, timeout=8)
    cards = {}
    for line in out.stdout.strip().splitlines():
        f = [x.strip() for x in line.split(",")]
        bus = f[0].lower()[-7:-5]
        if bus in CMPS:
            cards[bus] = {"core": float(f[1]), "hbm": float(f[2]), "util": float(f[3]), "power": float(f[4]),
                          "mhz": float(f[5]), "mib": float(f[6]), "cap": float(f[7])}
    if out.returncode or any(bus not in cards for bus in CMPS):
        raise RuntimeError("gpu query incomplete")
    return cards


def request_abort(reason):
    global abort_reason
    if guard_off:
        return
    if abort_reason is None:
        abort_reason = reason
        log_event("abort", reason=reason)
        open(STOP_BURN, "w").close()
    stop.set()


def sampler(phase_ref):
    failures, bad_mode_since = 0, None
    with open(os.path.join(PACKET, "samples.jsonl"), "a") as stream:
        while not stop.is_set():
            started = time.time()
            record = {"t": started, "phase": phase_ref[0]}
            try:
                record["cards"] = query_gpus()
                failures = 0
            except Exception as error:
                failures += 1
                record["error"] = str(error)
                if failures >= TELEMETRY_FAILURES_MAX:
                    request_abort("gpu-telemetry-lost")
            state = daemon_state()
            if state:
                record["daemon"] = {k: state.get(k) for k in ("mode", "duties", "fan_verified", "telemetry_valid",
                                                              "updated_unix_s", "last_error", "gpu_job_active")}
            ok = bool(state) and state.get("mode") == "manual" and state.get("fan_verified") and \
                time.time() - state.get("updated_unix_s", 0) < MODE_GRACE_S
            bad_mode_since = None if ok else (bad_mode_since or started)
            if bad_mode_since and started - bad_mode_since > MODE_GRACE_S:
                request_abort("daemon-not-verified-manual: %s" % json.dumps(record.get("daemon")))
            for bus, card in record.get("cards", {}).items():
                if bus in CMPS and (card["core"] >= CORE_ABORT_C or card["hbm"] >= HBM_ABORT_C):
                    request_abort("thermal-limit %s core %s hbm %s" % (bus, card["core"], card["hbm"]))
            for bus, process in burns.items():
                if process.poll() is not None and not os.path.exists(STOP_BURN):
                    request_abort("burn-exited %s rc %s" % (bus, process.returncode))
            if os.path.exists(STOP_EXPERIMENT):
                request_abort("stop-experiment-file")
            samples.append(record)
            stream.write(json.dumps(record) + "\n")
            stream.flush()
            stop.wait(max(0.0, SAMPLE_PERIOD_S - (time.time() - started)))


def hold(seconds):
    end = time.time() + seconds
    while time.time() < end and not stop.is_set():
        stop.wait(min(1.0, end - time.time()))
    return not stop.is_set()


def normal_inverse(duty):
    for (t0, d0), (t1, d1) in zip(NORMAL_CURVE, NORMAL_CURVE[1:]):
        if d0 <= duty <= d1 and d1 > d0:
            return t0 + (duty - d0) * (t1 - t0) / (d1 - d0)
    return NORMAL_CURVE[-1][0]


def experiment_curve(duty):
    flat_end = math.floor(normal_inverse(duty))
    curve = [(0, duty), (flat_end, duty)] + [(t, d) for t, d in NORMAL_CURVE if t > flat_end and d >= duty]
    return curve, flat_end


def write_config(original_text, curve, path):
    lines = [l for l in original_text.splitlines() if not l.startswith("curve ")]
    lines += ["curve %d %d" % point for point in curve]
    with open(path, "w") as stream:
        stream.write("\n".join(lines) + "\n")


def mapping_without(original_text, fan, path):
    out = []
    for line in original_text.splitlines():
        if line.startswith("FAN%d " % fan):
            line = "FAN%d unassigned 0 0 0 moderate" % fan
        out.append(line)
    with open(path, "w") as stream:
        stream.write("\n".join(out) + "\n")


def dry_validate(config_path, mapping_path):
    text = open(config_path).read().replace("log /var/log/cmp-thermal/thermal.jsonl",
                                             "log " + os.path.join(PACKET, "dry_run.jsonl"))
    probe = config_path + ".dry"
    with open(probe, "w") as stream:
        stream.write(text)
    result = subprocess.run(["/usr/local/sbin/cmp-thermal", probe, mapping_path, "--dry-run", "1"],
                            capture_output=True, text=True, timeout=30)
    return "configuration=validated" in result.stderr


def cleanup(original_hashes):
    open(STOP_BURN, "w").close()
    stop.set()
    deadline = time.time() + 30
    for bus, process in burns.items():
        try:
            process.wait(max(1, deadline - time.time()))
        except subprocess.TimeoutExpired:
            process.terminate()
            process.wait(10)
    for name in ("thermal.conf", "mapping.conf"):
        if sha256(os.path.join(ETC, name)) != original_hashes[name]:
            install(os.path.join(PACKET, "backup", name), name)
    restored = {name: sha256(os.path.join(ETC, name)) == original_hashes[name] for name in original_hashes}
    log_event("restored", burns={b: p.returncode for b, p in burns.items()}, config_restored=restored)


def main():
    global lock_fd, guard_off
    os.makedirs(os.path.join(PACKET, "backup"), exist_ok=True)
    lock_fd = open(LOCK, "w")
    fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    if os.path.exists(STOP_BURN):
        os.unlink(STOP_BURN)
    if len(CMPS) != 4:
        raise SystemExit("expected four CMP 170HX cards, found %d" % len(CMPS))
    state = daemon_state()
    cards = query_gpus()
    if not state or state.get("mode") != "manual" or not state.get("fan_verified"):
        raise SystemExit("daemon not in verified manual mode: %s" % state)
    if any(cards[bus]["mib"] >= 500 for bus in CMPS) or any(cards[bus]["util"] > 5 for bus in CMPS):
        raise SystemExit("CMPs not idle: %s" % cards)
    original = {}
    for name in ("thermal.conf", "mapping.conf"):
        with open(os.path.join(ETC, name)) as stream:
            original[name] = stream.read()
        with open(os.path.join(PACKET, "backup", name), "w") as stream:
            stream.write(original[name])
    hashes = {name: sha256(os.path.join(PACKET, "backup", name)) for name in original}
    log_event("start", order=ORDER, total_s=TOTAL_S, hashes=hashes, daemon=state, cards=cards,
              limits={"core_abort": CORE_ABORT_C, "hbm_abort": HBM_ABORT_C})
    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(sig, lambda *_: request_abort("signal"))
    phase = ["warmup"]
    try:
        for bus, uuid in CMPS.items():
            env = dict(os.environ, CUDA_DEVICE_ORDER="PCI_BUS_ID", CUDA_VISIBLE_DEVICES=uuid)
            burns[bus] = subprocess.Popen([BURN, "0000:%s:00.0" % bus, str(TOTAL_S + BURN_MARGIN_S), STOP_BURN,
                                           str(CORE_ABORT_C), str(HBM_ABORT_C), str(BURN_ROUNDS)], env=env,
                                          stdout=open(os.path.join(PACKET, "burn_%s.log" % bus), "w"),
                                          stderr=subprocess.STDOUT, start_new_session=True)
        log_event("burns_started", pids={b: p.pid for b, p in burns.items()})
        threading.Thread(target=sampler, args=(phase,), daemon=True).start()
        if not hold(WARMUP_S):
            return
        tail = [s for s in samples if s["t"] >= time.time() - TAIL_S and s.get("daemon") and s.get("cards")]
        demand = max(max(s["daemon"]["duties"]) for s in tail)
        duty = min(DUTY_MAX, max(DUTY_MIN, int(math.ceil(demand / DUTY_STEP) * DUTY_STEP + DUTY_STEP)))
        curve, flat_end = experiment_curve(duty)
        hottest = max(max(c["core"], c["hbm"]) for s in tail for b, c in s["cards"].items() if b in CMPS)
        log_event("duty_chosen", warmup_demand_max=demand, duty=duty, curve=curve, flat_end_c=flat_end,
                  hottest_tail_c=hottest)
        if hottest > flat_end:
            request_abort("too-hot-for-flat-curve hottest %s flat_end %s" % (hottest, flat_end))
            return
        config_path = os.path.join(PACKET, "experiment_thermal.conf")
        write_config(original["thermal.conf"], curve, config_path)
        pulse_maps = {}
        for fan in sorted(set(ORDER)):
            pulse_maps[fan] = os.path.join(PACKET, "mapping_fan%d_full.conf" % fan)
            mapping_without(original["mapping.conf"], fan, pulse_maps[fan])
        valid = dry_validate(config_path, os.path.join(PACKET, "backup", "mapping.conf")) and all(
            dry_validate(config_path, path) for path in pulse_maps.values())
        log_event("dry_validation", passed=valid)
        if not valid:
            request_abort("experiment-config-invalid")
            return
        phase[0] = "flat_baseline"
        install(config_path, "thermal.conf")
        log_event("flat_config_installed", sha=sha256(os.path.join(ETC, "thermal.conf")))
        if not hold(FLAT_BASELINE_S):
            return
        for sequence, fan in enumerate(ORDER, 1):
            phase[0] = "pulse_%d_fan%d" % (sequence, fan)
            install(pulse_maps[fan], "mapping.conf")
            log_event("pulse_start", sequence=sequence, fan=fan)
            if not hold(PULSE_S):
                return
            phase[0] = "recovery_%d" % sequence
            install(os.path.join(PACKET, "backup", "mapping.conf"), "mapping.conf")
            log_event("pulse_end", sequence=sequence, fan=fan)
            if not hold(RECOVERY_S):
                return
        log_event("schedule_complete")
    finally:
        cleanup(hashes)
        guard_off = True
        phase[0] = "after"
        stop.clear()
        threading.Thread(target=sampler, args=(phase,), daemon=True).start()
        time.sleep(30)
        stop.set()
        lock_fd.close()
        log_event("end", abort=abort_reason)


if __name__ == "__main__":
    main()
