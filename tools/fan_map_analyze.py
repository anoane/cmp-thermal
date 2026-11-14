#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Per-pulse fan-to-card attribution for fan_remap.py runs. usage: analyze.py RUN_DIR [DAEMON_LOG ...]"""
import json, statistics, sys

RUN = sys.argv[1]
LOGS = sys.argv[2:] or ["/var/log/cmp-thermal/thermal.jsonl"]
CMPS = sorted(json.loads(open(RUN + "/events.jsonl").readline())["cards"])
WINDOW_S, MARGIN_C = 60, 1.0
samples = [json.loads(l) for l in open(RUN + "/samples.jsonl")]
events = [json.loads(l) for l in open(RUN + "/events.jsonl")]
daemon = []
for path in LOGS:
    try:
        daemon += [json.loads(l) for l in open(path)]
    except OSError:
        pass


def window(t0, t1):
    rows = [s for s in samples if t0 <= s["t"] < t1 and s.get("cards")]
    out = {}
    for bus in CMPS:
        core = [s["cards"][bus]["core"] for s in rows]
        hbm = [s["cards"][bus]["hbm"] for s in rows]
        power = [s["cards"][bus]["power"] for s in rows]
        out[bus] = {"core": statistics.mean(core), "hbm": statistics.mean(hbm), "power": statistics.mean(power),
                    "core_range": max(core) - min(core), "hbm_range": max(hbm) - min(hbm), "n": len(rows)}
    fans = {}
    rows = [d for d in daemon if t0 <= d["unix_s"] < t1]
    for f in range(3, 7):
        rpm = [x["rpm"] for d in rows for x in d["fans"] if x["fan"] == f and x["rpm"] is not None]
        duty = [x["duty"] for d in rows for x in d["fans"] if x["fan"] == f]
        fans[f] = {"rpm": statistics.mean(rpm) if rpm else None, "duty": statistics.mean(duty) if duty else None}
    return out, fans


starts = {e["sequence"]: e for e in events if e["event"] == "pulse_start"}
ends = {e["sequence"]: e for e in events if e["event"] == "pulse_end"}
results = []
for seq in sorted(starts):
    if seq not in ends:
        continue
    fan, t0, t1 = starts[seq]["fan"], starts[seq]["t"], ends[seq]["t"]
    base, base_fans = window(t0 - WINDOW_S, t0)
    tail, tail_fans = window(t1 - WINDOW_S, t1)
    delta = {b: {"core": tail[b]["core"] - base[b]["core"], "hbm": tail[b]["hbm"] - base[b]["hbm"],
                 "power": tail[b]["power"] - base[b]["power"]} for b in CMPS}
    core_rank = sorted(CMPS, key=lambda b: delta[b]["core"])
    hbm_rank = sorted(CMPS, key=lambda b: delta[b]["hbm"])
    margin = delta[core_rank[1]]["core"] - delta[core_rank[0]]["core"]
    hbm_margin = delta[hbm_rank[1]]["hbm"] - delta[hbm_rank[0]]["hbm"]
    results.append({"sequence": seq, "fan": fan, "core_winner": core_rank[0], "core_margin_c": round(margin, 2),
                    "hbm_winner": hbm_rank[0], "hbm_margin_c": round(hbm_margin, 2),
                    "delta": {b: {k: round(v, 2) for k, v in d.items()} for b, d in delta.items()},
                    "base_noise": {b: (base[b]["core_range"], base[b]["hbm_range"]) for b in CMPS},
                    "fans_base": base_fans, "fans_tail": tail_fans})
    print("seq %d FAN%d  core winner %s (margin %.2f)  hbm winner %s (margin %.2f)" %
          (seq, fan, core_rank[0], margin, hbm_rank[0], hbm_margin))
    print("   dCore " + "  ".join("%s %+.2f" % (b, delta[b]["core"]) for b in CMPS) +
          "   dHBM " + "  ".join("%s %+.2f" % (b, delta[b]["hbm"]) for b in CMPS))
    print("   rpm base " + " ".join("F%d %s/%s" % (f, v["duty"] and round(v["duty"]), v["rpm"] and round(v["rpm"]))
                                    for f, v in base_fans.items()) +
          "  tail " + " ".join("F%d %s/%s" % (f, v["duty"] and round(v["duty"]), v["rpm"] and round(v["rpm"]))
                               for f, v in tail_fans.items()))
by_fan = {}
for r in results:
    by_fan.setdefault(r["fan"], []).append(r)
mapping, verdicts = {}, {}
for fan, rs in sorted(by_fan.items()):
    winners = {r["core_winner"] for r in rs} | {r["hbm_winner"] for r in rs}
    ok = len(winners) == 1 and all(r["core_margin_c"] >= MARGIN_C and r["delta"][r["core_winner"]]["core"] <= -MARGIN_C
                                   and r["delta"][r["core_winner"]]["hbm"] <= -MARGIN_C for r in rs)
    verdicts[fan] = {"pulses": len(rs), "winners": sorted(winners), "unambiguous": ok}
    if ok:
        mapping[fan] = winners.pop()
bijective = len(set(mapping.values())) == len(mapping) == 4
print("mapping", {"FAN%d" % f: b for f, b in sorted(mapping.items())}, "bijective+complete", bijective)
json.dump({"results": results, "verdicts": verdicts, "mapping": mapping, "bijective_complete": bijective,
           "rule": "winner = most negative mean(last 60 s of pulse) - mean(last 60 s before pulse); core and HBM "
                   "winners must be the same card in every pulse of the fan, core margin over the runner-up >= 1 C, "
                   "winner core and HBM drops >= 1 C; HBM margins are recorded, not gated"},
          open(RUN + "/ANALYSIS.json", "w"), indent=1)
