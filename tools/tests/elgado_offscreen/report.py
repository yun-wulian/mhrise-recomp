"""Validate a port pass capture and summarize balanced timing differences (milliseconds)."""
import argparse
import csv
import hashlib
import json
import math
from pathlib import Path
import random
from statistics import mean, median

HERE = Path(__file__).resolve().parent
PIXELS = 1280 * 720
PAIR = "frame pass order draws groups pixels live_changed_ds original_A_ds original_B_ds A_B_ds equal first_bad A_gpu_us B_gpu_us A_cpu_us B_cpu_us A_seed_cpu_us B_seed_cpu_us gate_cpu_us classify_cpu_us B_cpu_plus_tape_gate_us".split()
TRACE = "sample ordinal recorded counted applied merged_calls offset_only".split()
LIVE = "seq block step frame arm warmup valid draws counted tape_draws groups applied potential_merged thread_us gpu_us cb_prefix_upper_us fallback".split()

def require(condition, message):
    if not condition:
        raise ValueError(message)

def records(path, mode):
    rows, traces = [], {}
    for line in path.read_text(encoding="utf8", errors="replace").splitlines():
        if not line.startswith(("DEPTH_AB ", "DEPTH_AB_TAPE ", "LIVE_AB ", "LIVE_AB_FATAL ")):
            continue
        tag, _, rest = line.partition(" ")
        fields = dict(word.split("=",1) for word in rest.split() if "=" in word)
        if tag == "LIVE_AB_FATAL":
            raise ValueError(line)
        if mode == "packed-live":
            if tag == "LIVE_AB":
                rows.append({k:fields[k] for k in LIVE})
        elif tag == "DEPTH_AB_TAPE" and fields["recorded"] == "1":
            frame = int(fields["frame"])
            require(frame not in traces, f"duplicate tape frame {frame}")
            traces[frame] = fields
        elif tag == "DEPTH_AB" and "frame" in fields and "pixels" in fields:
            rows.append({k:fields[k] for k in PAIR})
    if mode != "packed-live":
        for row in rows:
            frame = int(row["frame"])
            require(frame in traces, f"missing tape for frame {frame}")
            t = traces.pop(frame)
            require(t["draws"]==row["draws"] and t["groups"]==row["groups"], f"mismatched tape/frame {frame}")
            row.update({k:t[k] for k in TRACE})
        require(not traces,"tape capture missing its pixel comparison")
    return rows

def timing(row, key):
    value = float(row[key])
    require(math.isfinite(value) and value >= 0, f"invalid {key}")
    return value/1000

def interval(blocks):
    rng = random.Random(19072)
    boot = sorted(median(rng.choices(blocks,k=len(blocks))) for _ in range(5000))
    return f"{median(blocks):+.4f} [{boot[125]:+.4f}, {boot[4875]:+.4f}]"

def compare(rows, mode, expected):
    require(len(rows)==expected and expected>0,f"expected {expected} samples, got {len(rows)}")
    frames = [int(r["frame"]) for r in rows]
    require(all(a<b for a,b in zip(frames,frames[1:])),"duplicate or unordered frames")
    for r in rows:
        require(0<int(r["counted"])<=int(r["draws"]),f"empty or inconsistent draw count in frame {r['frame']}")
    if mode == "packed-live":
        for i,r in enumerate(rows):
            require(int(r["seq"])==i+1 and int(r["block"])==i//4 and int(r["step"])==i%4 and r["arm"]=="ABBA"[i%4],"invalid ABBA sequence")
            require(r["valid"]=="1" and r["fallback"]=="none","live fallback or invalid sample")
            require(r["warmup"] in ("0","1"),"invalid warmup field")
            if r["arm"]=="B":
                require(int(r["groups"])>=int(r["applied"])>0 and r["tape_draws"]==r["draws"] and int(r["potential_merged"])>0,"candidate failed to batch recorded draws")
            else:
                require(int(r["applied"])==int(r["tape_draws"])==0,"unexpected tape or batches in direct arm")
        warm = [r for r in rows if r["warmup"]=="0"]
        require(warm and rows[-len(warm):]==warm and len(warm)%4==0 and warm[0]["step"]=="0","incomplete warm ABBA blocks")
        sets = [warm[i:i+4] for i in range(0,len(warm),4)]
        print(f"{mode}: {expected} samples, {len(sets)} warm ABBA blocks")
        for arm in ("A", "B"):
            arm_rows = [r for r in warm if r["arm"]==arm]
            counts = [median(int(r[k]) for r in arm_rows) for k in ("draws","counted","applied","potential_merged")]
            print(f"  {arm} median draws/counted/applied/potential merged: " + "/".join(f"{n:g}" for n in counts))
        for name,fn in (("submit CPU",lambda r:timing(r,"thread_us")),("GPU",lambda r:timing(r,"gpu_us")),
                        ("CPU with command-buffer prefix",lambda r:timing(r,"thread_us")+timing(r,"cb_prefix_upper_us"))):
            diffs = [mean(fn(x) for x in b if x["arm"]=="B")-mean(fn(x) for x in b if x["arm"]=="A") for b in sets]
            print(f"  {name} B-A ms {interval(diffs)}")
        return
    for i,r in enumerate(rows):
        require(int(r["pixels"])==PIXELS and r["pass"]==r["ordinal"]=="0" and int(r["sample"])==i+1 and r["recorded"]=="1","wrong attachment, pass, or tape sample")
        require(r["order"]==("AB","BA")[i%2],"invalid paired order")
        require(r["equal"]=="1" and r["first_bad"]=="-1" and all(r[k]=="0/0" for k in ("original_A_ds","original_B_ds","A_B_ds")),f"depth/stencil mismatch in frame {r['frame']}")
        changed=list(map(int,r["live_changed_ds"].split("/")))
        require(len(changed)==2 and all(0<n<=PIXELS for n in changed),"empty scene or invalid depth/stencil change count")
        groups,applied,merged = (int(r[k]) for k in ("groups","applied","merged_calls"))
        require(0<=applied<=groups and merged>=0 and (mode=="strict" or (applied>0 and merged>0)),"unexpected batching coverage")
    # Historical pairing discards two warming samples and any unpaired final row for timing only.
    pairs = list(zip(rows[2::2],rows[3::2]))
    require(pairs,"need at least four samples to time balanced order")
    print(f"{mode}: {len(rows)} same-input comparisons × {PIXELS} pixels, depth/stencil mismatches 0/0; median applied/merged {median(int(r['applied']) for r in rows):g}/{median(int(r['merged_calls']) for r in rows):g}")
    counts = [median(int(r[k]) for r in rows) for k in ("draws","counted","offset_only")]
    print("  median draws/counted/offset-only pairs: " + "/".join(f"{n:g}" for n in counts))
    for name,a,b in (("GPU",["A_gpu_us"],["B_gpu_us"]),
            ("CPU including seed, runtime decision",["A_cpu_us","A_seed_cpu_us"],["B_cpu_us","B_seed_cpu_us","gate_cpu_us","classify_cpu_us"]),
            ("CPU including capture",["A_cpu_us","A_seed_cpu_us"],["B_cpu_plus_tape_gate_us","B_seed_cpu_us"])):
        delta = lambda r:sum(timing(r,k) for k in b)-sum(timing(r,k) for k in a)
        print(f"  {name} B-A ms {interval([mean(delta(r) for r in pair) for pair in pairs])}")

def oracle(path):
    data = [(path/(name+".d24s8")).read_bytes() for name in ("live","reference","candidate")]
    require(all(len(v)==PIXELS*4 for v in data),"short or oversized D24S8 dump")
    require(data[0]==data[1]==data[2],"native oracle files differ")
    print("Native D24S8 SHA256",hashlib.sha256(data[0]).hexdigest())

def history():
    root=HERE/"history"
    manifest=json.loads((root/"manifest.json").read_text())
    for run in manifest:
        path=root/run["file"]
        require(hashlib.sha256(path.read_bytes().replace(b"\r\n",b"\n")).hexdigest()==run["sha256"],f"fixture integrity failed for {path.name}")
        with path.open(newline="") as f:
            rows=list(csv.DictReader(f))
        print(path.name)
        compare(rows,run["mode"],run["samples"])

if __name__ == "__main__":
    p=argparse.ArgumentParser(__doc__)
    sub=p.add_subparsers(dest="command",required=True)
    sub.add_parser("history")
    log=sub.add_parser("log")
    log.add_argument("path",type=Path)
    log.add_argument("--mode",required=True,choices=("strict","raw","packed","packed-live"))
    log.add_argument("--samples",required=True,type=int)
    log.add_argument("--oracle-dir",type=Path)
    a=p.parse_args()
    try:
        if a.command=="history": history()
        else:
            compare(records(a.path,a.mode),a.mode,a.samples)
            if a.oracle_dir: oracle(a.oracle_dir)
    except (KeyError,ValueError,OSError) as exc:
        p.exit(1,f"ERROR: {exc}\n")
