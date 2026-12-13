# -*- coding: utf-8 -*-
"""v8.63 LIVE hit model for auto attack.

Source: the bot's auto attack picks in real matches and their outcomes (HIT / WHIFF). NOT_ACCEPTED (the press did
not start an attack) is not used for training. Difference from the bench model (train_assist_model.py): the
opponent's real reaction (dodge, jump, direction change) is part of the label.

Input:
  --logs  nbot*.log ...        : "[assist] ... #N" pick line + the "[bot] result:" line that follows it
  --csv   assist_live.csv ...  : rows the bot writes itself (v8.63+, same raw fields)
Output: config/bot_assist_live.csv (name;weight). Features use the same definition / scale as
Bot.cpp Brain::assistLiveProb.

Picks made while the opponent's dodge is READY (free window) are not used for the model: in that state the bot
computes p(model without free) x (1 - this opponent's dodge rate) (Brain::assistDodgeRate).

Usage (from the repository root):
  python tools/train_assist_live.py --csv build/assist_live.csv --out config/bot_assist_live.csv
  (optionally add --logs build/nbot*.log)
"""
import argparse, csv, glob, math, os, re, sys
import numpy as np

KINDS = ["NLight", "SLight", "DLight", "NAir", "SAir", "DAir", "Recovery", "GroundPound", "Sig"]
WINS = ["cooldown", "endlag", "dodgeend", "offstage", "counter", "follow", "stunned", "free"]

T = re.compile(r"^\[\s*([\d.]+) ms\]")


def win_of(line):
    lab = re.search(r"\[assist\] (?:\[buffer\] )?\[([^\]]+)\]", line)
    lab = lab.group(1) if lab else "?"
    if "assist: opponent free" in line:
        return "free"
    if "assist: opponent dodge ending" in line:
        return "dodgeend"
    return {"opp dodge cooldown": "cooldown", "end lag": "endlag", "opp dodge end": "dodgeend",
            "offstage": "offstage", "counter": "counter", "follow": "follow", "stunned": "stunned"}.get(lab, "?")


def parse_logs(files):
    rows = []
    for f in files:
        pend = None
        for ln in open(f, encoding="utf-8", errors="replace"):
            m = T.match(ln)
            if not m:
                continue
            if "[assist]" in ln and re.search(r"#\d+", ln) and "hit +" in ln:
                if " | live " in ln:  # v8.63+: this pick is in assist_live.csv (do not count twice)
                    pend = None
                    continue
                k = re.search(r"(\w+)(?: \w+)? \(power \d+, \d+ frames", ln)
                kind = k.group(1) if k else "?"
                if "Sig" in kind:
                    kind = "Sig"
                fx = re.search(r"target fx=(-?\d+) ry=(-?\d+)", ln)
                sim = re.search(r"\| sim( \(next active frame\))? (physics path|constant velocity|air path)", ln)
                p = re.search(r"prob ([\d.]+)", ln)
                pend = dict(win=win_of(ln), kind=kind, t=float(re.search(r"hit \+(\d+)", ln).group(1)),
                            fx=float(fx.group(1)) if fx else 0.0, ry=float(fx.group(2)) if fx else 0.0,
                            buffer=int("[buffer]" in ln), turn=int(" | TURN" in ln),
                            late=int(bool(sim and sim.group(1))), sim=sim.group(2) if sim else "?",
                            simp=float(p.group(1)) if p else -1.0, src=os.path.basename(f))
                continue
            if pend and "[bot] result:" in ln:
                r = re.search(r"result: (\w+)", ln).group(1)
                if r in ("HIT", "WHIFF"):
                    pend["y"] = int(r == "HIT")
                    rows.append(pend)
                pend = None
    return rows


def parse_csv(files):
    rows = []
    for f in files:
        if not os.path.exists(f):
            continue
        with open(f, newline="", encoding="utf-8") as fh:
            for r in csv.DictReader(fh):
                if r.get("result") not in ("1", "0"):
                    continue
                rows.append(dict(win=r["window"], kind=r["kind"], t=float(r["t"]), fx=float(r["fx"]), ry=float(r["ry"]),
                                 buffer=int(r["buffer"]), turn=int(r["turn"]), late=int(r["late"]), sim=r["sim"],
                                 simp=float(r["simp"]), y=int(r["result"]),
                                 src="session-" + r.get("session", os.path.basename(f))))
    return rows


def feats(r):
    """Same as Bot.cpp Brain::assistLiveProb."""
    tP = r["t"] / 100.0
    f = {"bias": 1.0, "tP": tP, "tP2": tP * tP, "afx": abs(r["fx"]) / 100.0, "afx2": (abs(r["fx"]) / 100.0) ** 2,
         "ary": abs(r["ry"]) / 100.0, "buffer": float(r["buffer"]), "turn": float(r["turn"]), "late": float(r["late"]),
         "sim_const": float(r["sim"] == "constant velocity"), "sim_phys": float(r["sim"] == "physics path")}
    for w in WINS[1:-1]:
        f["w_" + w] = float(r["win"] == w)
    for k in KINDS:
        f["k_" + k] = float(r["kind"] == k)
    return f


def fit(X, y, lam):
    n, d = X.shape
    w = np.zeros(d)
    reg = np.full(d, lam)
    reg[0] = 0.0
    for _ in range(60):
        z = X @ w
        p = 1.0 / (1.0 + np.exp(-z))
        g = X.T @ (p - y) + reg * w
        H = (X * (p * (1 - p))[:, None]).T @ X + np.diag(reg + 1e-9)
        step = np.linalg.solve(H, g)
        w -= step
        if np.abs(step).max() < 1e-8:
            break
    return w


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--logs", nargs="*", default=[])
    ap.add_argument("--csv", nargs="*", default=[])
    ap.add_argument("--out", default="config/bot_assist_live.csv")
    ap.add_argument("--lam", type=float, default=3.0)
    a = ap.parse_args()
    files = []
    for g in a.logs:
        files += sorted(glob.glob(g)) or [g]
    rows = parse_logs(files) + parse_csv(a.csv)
    rows = [r for r in rows if r["win"] != "?" and r["kind"] != "?"]
    allr = len(rows)
    free = [r for r in rows if r["win"] == "free"]
    rows = [r for r in rows if r["win"] != "free"]
    print(f"samples: {allr} (free {len(free)}: hit {100 * np.mean([r['y'] for r in free]) if free else 0:.1f}%"
          f" -> not used) | training {len(rows)}, hit {100 * np.mean([r['y'] for r in rows]):.1f}%")
    names = list(feats(rows[0]).keys())
    X = np.array([[feats(r)[n] for n in names] for r in rows])
    y = np.array([r["y"] for r in rows], dtype=float)
    # Cross-validation grouped by file / session (the same match is never in both train and test).
    srcs = sorted(set(r["src"] for r in rows))
    pp = np.zeros(len(rows))
    for s in srcs:
        te = np.array([r["src"] == s for r in rows])
        if te.all():
            continue
        w = fit(X[~te], y[~te], a.lam)
        pp[te] = 1.0 / (1.0 + np.exp(-(X[te] @ w)))
    print("held-out match validation (threshold -> share of picks kept, hit rate):")
    for th in (0.0, 0.35, 0.40, 0.45, 0.50, 0.55, 0.60):
        s = pp >= th
        print(f"  {th:.2f}: {100 * s.mean():5.1f}% of picks, hit {100 * (y[s].mean() if s.any() else 0):5.1f}% (n={s.sum()})")
    # Ranking power (AUC)
    order = np.argsort(pp)
    ranks = np.empty(len(pp))
    ranks[order] = np.arange(1, len(pp) + 1)
    npos, nneg = y.sum(), len(y) - y.sum()
    auc = (ranks[y == 1].sum() - npos * (npos + 1) / 2) / max(npos * nneg, 1)
    print(f"  AUC {auc:.3f}")
    w = fit(X, y, a.lam)
    os.makedirs(os.path.dirname(a.out) or ".", exist_ok=True)
    with open(a.out, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(f"# v8.63 live auto attack model (tools/train_assist_live.py), {len(rows)} samples, AUC (held-out matches) {auc:.3f}\n")
        for n, v in zip(names, w):
            fh.write(f"{n};{v:.6f}\n")
    for n, v in sorted(zip(names, w), key=lambda t: -abs(t[1]))[:12]:
        print(f"  {n:14s} {v:+.3f}")
    print("written:", a.out)


if __name__ == "__main__":
    main()
