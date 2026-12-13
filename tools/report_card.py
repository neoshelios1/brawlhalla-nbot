#!/usr/bin/env python3
"""Match report card and edge-guard analysis (v8.33).

Input: frame recordings (build\\recordings\\rec-*.csv, nbot.cfg record.*) and/or nbot logs.

    python tools/report_card.py build/recordings                  # every recording in the folder
    python tools/report_card.py build/recordings/rec-2026...csv build/nbot.log
    python tools/report_card.py --compare A_folder B_folder       # two versions / two runs side by side
    python tools/report_card.py --envelope build/recordings       # opponent offstage envelope (for edge thresholds)

Computed from recordings (measured fields only, no estimates):
  - damage dealt / taken (damage increases; reset on KO), KO counts (transition to state 3)
  - opponent offstage episodes: duration, furthest out / down, how it ended (returned to stage / KO), whether the
    bot went offstage meanwhile, hits on the opponent (rising edge of stun), time the bot waited at the edge
  - envelope: over all offstage frames, the opponent's horizontal distance from the edge and height relative to
    the stage level (percentiles), where recovery was used and the lowest point before returning
Offstage definition [INFERENCE, the recording has no ground segments]: airborne and (x < stageL or x > stageR or
y > mainY + 5). Platforms below the stage can count as "offstage" under this definition.
From logs: [report] {...} JSON lines (v8.33+); counters are cumulative since the bot was turned on, the last line wins.
"""

import csv
import glob
import json
import os
import re
import sys
from collections import Counter, defaultdict


def pct(a, p):
    if not a:
        return float("nan")
    a = sorted(a)
    k = (len(a) - 1) * p
    i = int(k)
    j = min(i + 1, len(a) - 1)
    return a[i] + (a[j] - a[i]) * (k - i)


def fnum(v, d=0.0):
    try:
        return float(v)
    except (TypeError, ValueError):
        return d


def load_csv(path):
    rows = []
    with open(path, newline="", encoding="utf-8", errors="replace") as f:
        for r in csv.DictReader(f):
            for k in list(r.keys()):
                if k in ("bot_state", "open", "me_wep", "op_wep", "level"):
                    continue
                r[k] = fnum(r[k])
            rows.append(r)
    return rows


def offstage(r, who):
    if r[who + "_gr"] >= 1:
        return False
    L, R, Y = r["stageL"], r["stageR"], r["mainY"]
    if L == 0 and R == 0:
        return False
    x, y = r[who + "_x"], r[who + "_y"]
    return x < L or x > R or y > Y + 5.0


def out_dist(r, who):
    x = r[who + "_x"]
    if x < r["stageL"]:
        return r["stageL"] - x
    if x > r["stageR"]:
        return x - r["stageR"]
    return 0.0


def analyze(rows):
    """One recording -> metrics + opponent offstage episodes."""
    m = Counter()
    eps = []
    states = Counter()
    envelope = {"out": [], "dy": [], "rec_out": [], "rec_dy": [], "low_out": [], "low_dy": []}
    if not rows:
        return m, eps, states, envelope
    prev = None
    ep = None
    for r in rows:
        dt = 0.0 if prev is None else max(0.0, min(100.0, r["t"] - prev["t"]))
        states[r["bot_state"]] += dt
        m["sure_ms"] += dt
        if prev is not None:
            # damage: increase = dealt / taken; reset on KO (a drop is not counted)
            for who, key in (("op", "damage_dealt"), ("me", "damage_taken")):
                a, b = prev[who + "_dmg"], r[who + "_dmg"]
                if a >= 0 and b > a:
                    m[key] += b - a
            for who, key in (("op", "opp_ko"), ("me", "my_ko")):
                if prev[who + "_st"] != 3 and r[who + "_st"] == 3:
                    m[key] += 1
            if prev["op_hs"] == 0 and r["op_hs"] == 1:
                m["opp_stun_start"] += 1
            if prev["me_hs"] == 0 and r["me_hs"] == 1:
                m["my_stun_start"] += 1
        # opponent offstage episode
        off = r["op_st"] in (0, 6) and offstage(r, "op")
        if off:
            if ep is None:
                ep = {"t0": r["t"], "max_out": 0.0, "max_dy": -1e9, "min_dy": 1e9, "bot_off_ms": 0.0,
                      "bot_wait_ms": 0.0, "hits": 0, "rec_at": None, "low": None, "dmg0": r["op_dmg"],
                      "side": -1 if r["op_x"] < (r["stageL"] + r["stageR"]) / 2 else 1, "fo": [], "fd": []}
            o, dy = out_dist(r, "op"), r["op_y"] - r["mainY"]
            ep["max_out"] = max(ep["max_out"], o)
            ep["max_dy"] = max(ep["max_dy"], dy)
            ep["min_dy"] = min(ep["min_dy"], dy)
            if ep["low"] is None or dy > ep["low"][1]:
                ep["low"] = (o, dy)
            ep["fo"].append(o)
            ep["fd"].append(dy)
            if prev is not None and prev["op_rec"] == 0 and r["op_rec"] == 1 and ep["rec_at"] is None:
                ep["rec_at"] = (o, dy)
            if offstage(r, "me"):
                ep["bot_off_ms"] += dt
            if r["bot_state"] == "edge guard":
                ep["bot_wait_ms"] += dt
            if prev is not None and prev["op_hs"] == 0 and r["op_hs"] == 1:
                ep["hits"] += 1
        elif ep is not None:
            ep["t1"] = r["t"]
            # End: KO (state 3) or coming back inside the stage bounds (even if airborne).
            ep["result"] = "KO" if r["op_st"] == 3 else ("returned" if r["op_st"] in (0, 6) else "?")
            ep["dmg1"] = r["op_dmg"]
            # Envelope only from episodes that returned to stage (KO knockback is not a return path).
            if ep["result"] == "returned":
                envelope["out"] += ep["fo"]
                envelope["dy"] += ep["fd"]
                if ep["low"] is not None:
                    envelope["low_out"].append(ep["low"][0])
                    envelope["low_dy"].append(ep["low"][1])
                if ep["rec_at"] is not None:
                    envelope["rec_out"].append(ep["rec_at"][0])
                    envelope["rec_dy"].append(ep["rec_at"][1])
            if ep["t1"] - ep["t0"] >= 100.0:  # short hops do not count as episodes
                eps.append(ep)
            ep = None
        prev = r
    return m, eps, states, envelope


def parse_logs(paths):
    reports = []
    for p in paths:
        with open(p, encoding="utf-8", errors="replace") as f:
            for line in f:
                i = line.find("[report] ")
                if i >= 0:
                    try:
                        reports.append((p, json.loads(line[i + len("[report] "):])))
                    except json.JSONDecodeError:
                        pass
    return reports


def collect(args):
    csvs, logs = [], []
    for a in args:
        if os.path.isdir(a):
            csvs += sorted(glob.glob(os.path.join(a, "rec-*.csv")))
            logs += sorted(glob.glob(os.path.join(a, "*.log")))
        elif a.lower().endswith(".csv"):
            csvs.append(a)
        else:
            logs.append(a)
    return csvs, logs


def summarize(args):
    csvs, logs = collect(args)
    tot = Counter()
    eps = []
    states = Counter()
    envelope = defaultdict(list)
    for p in csvs:
        m, e, s, z = analyze(load_csv(p))
        tot.update(m)
        eps += e
        states.update(s)
        for k, v in z.items():
            envelope[k] += v
    return csvs, logs, tot, eps, states, envelope


def report(args):
    csvs, logs, tot, eps, states, envelope = summarize(args)
    print(f"recordings {len(csvs)}, logs {len(logs)}")
    if csvs:
        dk = tot["sure_ms"] / 60000.0
        print(f"\n== REPORT CARD (from recordings, {dk:.1f} min of play) ==")
        print(f"damage dealt {tot['damage_dealt']:.0f} | taken {tot['damage_taken']:.0f} | "
              f"ratio {tot['damage_dealt'] / max(1.0, tot['damage_taken']):.2f}")
        print(f"opponent KOs {tot['opp_ko']:.0f} | my KOs {tot['my_ko']:.0f}")
        if dk > 0:
            print(f"damage per minute dealt {tot['damage_dealt'] / dk:.0f}, taken {tot['damage_taken'] / dk:.0f}")
        print("bot states (share of time):")
        T = max(1.0, sum(states.values()))
        for k, v in states.most_common(10):
            print(f"  {k or '-':<14} {100 * v / T:5.1f}%  ({v / 1000:.1f} s)")
        print(f"\n== OPPONENT OFFSTAGE ({len(eps)} episodes) ==")
        if eps:
            res = Counter(e.get("result", "?") for e in eps)
            chased = sum(1 for e in eps if e["bot_off_ms"] > 0)
            hit = sum(1 for e in eps if e["hits"] > 0)
            print("result: " + ", ".join(f"{k} {v}" for k, v in res.most_common()))
            print(f"bot went offstage {chased}/{len(eps)} | hit the opponent {hit}/{len(eps)} | "
                  f"bot waited at the edge {sum(e['bot_wait_ms'] for e in eps) / 1000:.1f} s / "
                  f"{sum(e['t1'] - e['t0'] for e in eps) / 1000:.1f} s")
            back = [e for e in eps if e.get("result") == "returned"]
            if back:
                print(f"in {len(back)} returning episodes, furthest out: p50 {pct([e['max_out'] for e in back], .5):.0f}, "
                      f"p90 {pct([e['max_out'] for e in back], .9):.0f} | lowest (below mainY +): "
                      f"p50 {pct([e['max_dy'] for e in back], .5):.0f}, p90 {pct([e['max_dy'] for e in back], .9):.0f}")
    reports = parse_logs(logs)
    if reports:
        p, k = reports[-1]
        print(f"\n== LAST [report] ({os.path.basename(p)}, {k.get('reason', '')}; cumulative) ==")
        sa, si = k.get("attacks", 0), k.get("hits", 0)
        print(f"attacks {sa}, hits {si} ({100 * si / max(1, sa):.0f}%) | combo {k.get('combo_hits', 0)}/"
              f"{k.get('combo_tries', 0)} | KO hits {k.get('ko_hits', 0)}/{k.get('ko_tries', 0)}")
        print(f"edge: exits {k.get('edge_exit', 0)} (from air {k.get('edge_air_exit', 0)}), offstage "
              f"{k.get('edge_offstage', 0)} times / {k.get('edge_offstage_ms', 0) / 1000:.1f} s, attacks "
              f"{k.get('edge_attack', 0)}, budget returns {k.get('edge_budget_return', 0)}, follow jumps "
              f"{k.get('edge_follow_jump', 0)}, attack budget blocks {k.get('edge_attack_budget_block', 0)}")
        kb = k.get("edge_wait_ms", {})
        if kb:
            T = max(1.0, sum(kb.values()))
            print("edge wait reasons:")
            for n, v in sorted(kb.items(), key=lambda x: -x[1]):
                print(f"  {n:<28} {v / 1000:6.1f} s  {100 * v / T:5.1f}%")
        ac = k.get("opening", {})
        if ac:
            print("by opening (tries / hits):")
            for n, (a, h) in sorted(ac.items(), key=lambda x: -x[1][0]):
                print(f"  {n:<24} {h:>3}/{a:<3} {100 * h / max(1, a):5.0f}%")
    elif logs:
        print("\nno [report] line in the logs (log older than v8.33)")


def envelope_report(args):
    csvs, logs, tot, eps, states, z = summarize(args)
    print(f"recordings {len(csvs)}, offstage frames {len(z['out'])}, episodes {len(eps)}")
    if not z["out"]:
        print("no data")
        return
    def row(name, a):
        print(f"  {name:<34} n={len(a):<5} p10 {pct(a, .1):7.0f}  p50 {pct(a, .5):7.0f}  p90 {pct(a, .9):7.0f}  "
              f"max {max(a) if a else float('nan'):7.0f}")
    print("opponent in episodes that returned to stage (out = horizontal distance from the edge, dy = relative to mainY, down +):")
    row("all frames: out", z["out"])
    row("all frames: dy", z["dy"])
    row("at recovery: out", z["rec_out"])
    row("at recovery: dy", z["rec_dy"])
    row("lowest point of returns: out", z["low_out"])
    row("lowest point of returns: dy", z["low_dy"])
    print("\nsuggested edge thresholds (from data; write them into the config by hand, with provenance):")
    if z["low_dy"]:
        print(f"  bot.edge_guard_below_max ~ {pct(z['low_dy'], .9):.0f}  (p90 of the lowest point of returning opponents)")
    if z["out"]:
        print(f"  bot.edge_guard_out_max   ~ {pct(z['out'], .9):.0f}  (p90 of offstage frames)")
    print("  Note: the opponent being there does not mean the bot can go there and come back; the return budget "
          "(canReturn) decides that separately.")


def compare(a, b):
    ra = summarize([a])
    rb = summarize([b])
    def metr(r):
        csvs, logs, tot, eps, states, z = r
        dk = max(1e-9, tot["sure_ms"] / 60000.0)
        k = parse_logs(logs)
        last = k[-1][1] if k else {}
        return {
            "play min": tot["sure_ms"] / 60000.0,
            "damage dealt / min": tot["damage_dealt"] / dk,
            "damage taken / min": tot["damage_taken"] / dk,
            "damage ratio": tot["damage_dealt"] / max(1.0, tot["damage_taken"]),
            "opponent KOs": tot["opp_ko"],
            "my KOs": tot["my_ko"],
            "offstage episodes": len(eps),
            "  bot went out %": 100 * sum(1 for e in eps if e["bot_off_ms"] > 0) / max(1, len(eps)),
            "  hit opponent %": 100 * sum(1 for e in eps if e["hits"] > 0) / max(1, len(eps)),
            "  opponent KO'd %": 100 * sum(1 for e in eps if e.get("result") == "KO") / max(1, len(eps)),
            "hit % (report)": 100 * last.get("hits", 0) / max(1, last.get("attacks", 0)) if last else float("nan"),
        }
    ma, mb = metr(ra), metr(rb)
    na = os.path.basename(os.path.normpath(a))
    nb = os.path.basename(os.path.normpath(b))
    print(f"{'':<24}{na:>14}{nb:>14}{'diff':>10}")
    for k in ma:
        x, y = ma[k], mb[k]
        print(f"{k:<24}{x:14.2f}{y:14.2f}{y - x:+10.2f}")


def main(argv):
    if not argv or argv[0] in ("-h", "--help"):
        print(__doc__)
        return 0
    if argv[0] == "--compare" and len(argv) == 3:
        compare(argv[1], argv[2])
    elif argv[0] == "--envelope":
        envelope_report(argv[1:])
    else:
        report(argv)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
