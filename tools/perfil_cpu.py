#!/usr/bin/env python3
"""Report of an in-process CPU profile (<datos>/perfil-cpu-<t>.bin; runtime/src/nnsdk/nvn/cpu_profile.cpp).

Usage: python tools/perfil_cpu.py <profile.bin> [--thread NvnSubmit] [--top 40] [--lines]
                                  [--compare other.bin] [--collapsed stacks.txt]
                                  [--sym build/gmem/libnnsdk.sym.so ...] [--symdir DIR ...] [--pull] [--ndk DIR]

Each module of the profile is matched by build-id with the --sym files and the .so files under --symdir (by default
build/gmem/libnnsdk.sym.so, which a Release build keeps next to libnnsdk.so). --pull copies the other modules that have
samples (system libraries, the Vulkan driver) from the device with adb, for their exported names. Unmatched modules are
counted by module only. llvm-symbolizer comes from --ndk, $ANDROID_NDK_HOME, or Unity's NDK.

The samples come from a timer on each thread's own CPU clock, checked on the kernel tick: their split is the split of
the thread's CPU time. "self" is the function the thread was in (the innermost inlined one); "total" counts a function
once per sample if it is anywhere on the stack (frame-pointer chain).
"""
import argparse
import bisect
import collections
import glob
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


# ---- reading ----

class Profile:
    def __init__(self, path):
        data = Path(path).read_bytes()
        if data[:8] != b"MHRCPU01":
            sys.exit(f"{path}: not a CPU profile")
        self.timer_ns = struct.unpack_from("<Q", data, 8)[0]
        self.segments = {}  # (lo, hi) -> (base, build_id, path)
        self.threads = {}  # tid -> name
        self.samples = []  # (tid, frames)
        self.dropped = self.duration_ns = None
        pos = 16
        try:
            while pos < len(data):
                kind = data[pos:pos + 1]
                pos += 1
                if kind == b"M":
                    base, lo, hi = struct.unpack_from("<QQQ", data, pos)
                    pos += 24
                    size = data[pos]
                    build_id = data[pos + 1:pos + 1 + size].hex()
                    pos += 1 + size
                    size = struct.unpack_from("<H", data, pos)[0]
                    name = data[pos + 2:pos + 2 + size].decode(errors="replace")
                    pos += 2 + size
                    self.segments[(lo, hi)] = (base, build_id, name)
                elif kind == b"T":
                    tid, size = struct.unpack_from("<iB", data, pos)
                    self.threads[tid] = data[pos + 5:pos + 5 + size].decode(errors="replace")
                    pos += 5 + size
                elif kind == b"S":
                    tid, count = struct.unpack_from("<iB", data, pos)
                    pos += 5
                    self.samples.append((tid, struct.unpack_from(f"<{count}Q", data, pos)))
                    pos += 8 * count
                elif kind == b"E":
                    self.dropped, self.duration_ns, _ = struct.unpack_from("<QQQ", data, pos)
                    pos += 24
                else:
                    print(f"{path}: unknown record at byte {pos - 1}, stopping there", file=sys.stderr)
                    break
        except struct.error:
            print(f"{path}: cut short (the game closed while recording?); using what is there", file=sys.stderr)
        self.ranges = sorted((lo, hi, *info) for (lo, hi), info in self.segments.items())
        self.starts = [r[0] for r in self.ranges]

    def module_of(self, address):
        i = bisect.bisect_right(self.starts, address) - 1
        if i >= 0 and address < self.ranges[i][1]:
            _, _, base, build_id, name = self.ranges[i]
            return (name, build_id), address - base
        return None, address


# ---- symbols ----

def elf_build_id(path):
    try:
        with open(path, "rb") as f:
            head = f.read(64)
            if head[:4] != b"\x7fELF" or head[4] != 2:
                return None
            phoff = struct.unpack_from("<Q", head, 0x20)[0]
            phentsize, phnum = struct.unpack_from("<HH", head, 0x36)
            f.seek(phoff)
            table = f.read(phentsize * phnum)
            for i in range(phnum):
                p_type, _, p_offset, _, _, p_filesz = struct.unpack_from("<IIQQQQ", table, i * phentsize)
                if p_type != 4:  # PT_NOTE
                    continue
                f.seek(p_offset)
                notes = f.read(p_filesz)
                pos = 0
                while pos + 12 <= len(notes):
                    namesz, descsz, kind = struct.unpack_from("<III", notes, pos)
                    desc = pos + 12 + ((namesz + 3) & ~3)
                    if kind == 3 and notes[pos + 12:pos + 15] == b"GNU":
                        return notes[desc:desc + descsz].hex()
                    pos = desc + ((descsz + 3) & ~3)
    except OSError:
        pass
    return None


def find_tool(ndk, name):
    exe = name + (".exe" if os.name == "nt" else "")
    roots = [ndk] if ndk else []
    roots += [os.environ.get(v) for v in ("ANDROID_NDK_HOME", "ANDROID_NDK_ROOT")]
    roots += glob.glob("C:/Program Files/Unity/Hub/Editor/*/Editor/Data/PlaybackEngines/AndroidPlayer/NDK")
    for root in filter(None, roots):
        for hit in glob.glob(os.path.join(root, "toolchains/llvm/prebuilt/*/bin", exe)):
            return hit
    return shutil.which(name)


def find_adb():
    roots = [os.environ.get(v) for v in ("ANDROID_HOME", "ANDROID_SDK_ROOT")]
    roots += glob.glob("C:/Program Files/Unity/Hub/Editor/*/Editor/Data/PlaybackEngines/AndroidPlayer/SDK")
    for root in filter(None, roots):
        for exe in ("adb.exe", "adb"):
            hit = os.path.join(root, "platform-tools", exe)
            if os.path.exists(hit):
                return hit
    return shutil.which("adb")


def short(name):
    for old, new in (("std::__ndk1::", "std::"), ("(anonymous namespace)::", ""), ("nvn::Executor::", "Executor::")):
        name = name.replace(old, new)
    return name


class Symbols:
    """(module, vaddr) -> [(function, file, line)], innermost inlined frame first"""

    def __init__(self, args, modules_with_samples):
        self.symbolizer = find_tool(args.ndk, "llvm-symbolizer")
        if not self.symbolizer:
            print("llvm-symbolizer not found (--ndk): functions stay unnamed", file=sys.stderr)
        files = list(args.sym or [ROOT / "build/gmem/libnnsdk.sym.so"])
        for d in args.symdir or []:
            files += Path(d).rglob("*.so")
        cache = ROOT / "build/perf-check/symcache"
        if cache.exists():
            files += cache.rglob("*.so")
        self.local = {}
        for f in files:
            build_id = elf_build_id(f)
            if build_id:
                self.local.setdefault(build_id, Path(f))
        if args.pull:
            self.pull(modules_with_samples, cache)
        for (name, build_id), _ in modules_with_samples.most_common():
            if build_id not in self.local and os.path.basename(name) == "libnnsdk.so":
                print(f"libnnsdk.so of the profile (build-id {build_id or '?'}) has no symbols here: build the APK and "
                      f"profile with the same tree, or pass its libnnsdk.sym.so with --sym", file=sys.stderr)
        self.table = {}

    def pull(self, modules_with_samples, cache):
        adb = find_adb()
        total = sum(modules_with_samples.values())
        for (name, build_id), count in modules_with_samples.most_common():
            if build_id in self.local or not build_id or not name.startswith("/") or count < total * 0.002:
                continue
            target = cache / build_id / os.path.basename(name)
            target.parent.mkdir(parents=True, exist_ok=True)
            if adb and subprocess.run([adb, "pull", name, str(target)], capture_output=True).returncode == 0:
                if elf_build_id(target) == build_id:
                    self.local[build_id] = target
                    continue
            print(f"could not pull {name} with a matching build-id", file=sys.stderr)

    def resolve(self, wanted):
        """wanted: {(module): set(vaddr)}"""
        for module, addresses in wanted.items():
            path = self.local.get(module[1]) if module else None
            addresses = sorted(addresses)
            if not path or not self.symbolizer:
                continue
            out = subprocess.run([self.symbolizer, f"--obj={path}", "--output-style=JSON"],
                                 input="\n".join(hex(a) for a in addresses), capture_output=True, text=True)
            lines = [l for l in out.stdout.splitlines() if l.strip()]
            for address, line in zip(addresses, lines):
                try:
                    frames = json.loads(line).get("Symbol", [])
                except json.JSONDecodeError:
                    continue
                chain = [(short(f.get("FunctionName", "??")), f.get("FileName", ""), f.get("Line", 0))
                         for f in frames if f.get("FunctionName", "??") != "??"]
                if chain:
                    self.table[(module, address)] = chain

    def chain(self, module, address):
        found = self.table.get((module, address))
        if found:
            return found
        return [(f"{os.path.basename(module[0])} (no symbols)" if module else "[anonymous code]", "", 0)]


# ---- analysis ----

def stacks(profile, symbols, keep_tid):
    """Per sample: (tid, list of frames outermost first, each a (function, file, line)), the pc's inline chain last."""
    for tid, frames in profile.samples:
        if not keep_tid(tid):
            continue
        located = [profile.module_of(a if i == 0 else a - 4) for i, a in enumerate(frames)]
        chains = [symbols.chain(m, v) for m, v in located]
        use = [0]
        if len(frames) > 1:
            lr_dup = len(frames) > 2 and frames[1] == frames[2]
            same_function = chains[1][-1][0] == chains[0][-1][0]  # lr inside the pc's function: not a leaf, stale lr
            if not lr_dup and not same_function:
                use.append(1)
        use += range(2, len(frames))
        out = []
        for i in reversed(use):
            out += list(reversed(chains[i]))
        yield tid, out, located[0][0]


def summarize(profile, symbols, keep_tid):
    per_thread = collections.defaultdict(lambda: {
        "n": 0, "self": collections.Counter(), "total": collections.Counter(), "line": collections.Counter(),
        "module": collections.Counter(), "stacks": collections.Counter()})
    for tid, stack, module in stacks(profile, symbols, keep_tid):
        t = per_thread[tid]
        t["n"] += 1
        function, file, line = stack[-1]
        t["self"][function] += 1
        if file:
            t["line"][f"{os.path.basename(file)}:{line}  {function}"] += 1
        for name in {f for f, _, _ in stack}:
            t["total"][name] += 1
        t["module"][os.path.basename(module[0]) if module else "[anonymous code]"] += 1
        t["stacks"][";".join(f for f, _, _ in stack)] += 1
    return per_thread


def pct(count, n):
    return 100.0 * count / n if n else 0.0


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("profile")
    p.add_argument("--thread", help="only threads whose name contains this")
    p.add_argument("--top", type=int, default=35)
    p.add_argument("--lines", action="store_true", help="also the hottest source lines")
    p.add_argument("--compare", help="a second profile: self %% side by side (same thread names)")
    p.add_argument("--collapsed", help="write folded stacks (speedscope, flamegraph.pl)")
    p.add_argument("--sym", action="append", type=Path)
    p.add_argument("--symdir", action="append")
    p.add_argument("--pull", action="store_true")
    p.add_argument("--ndk")
    args = p.parse_args()

    profiles = [Profile(args.profile)] + ([Profile(args.compare)] if args.compare else [])
    def keep(profile):
        return lambda tid: not args.thread or args.thread.lower() in profile.threads.get(tid, "?").lower()

    modules = collections.Counter()
    wanted = collections.defaultdict(set)
    for profile in profiles:
        for tid, frames in profile.samples:
            if not keep(profile)(tid):
                continue
            seen = set()
            for i, a in enumerate(frames):
                module, vaddr = profile.module_of(a if i == 0 else a - 4)
                if module:
                    wanted[module].add(vaddr)
                    seen.add(module)
            modules.update(seen)  # (samples with the module anywhere on the stack: what --pull looks at)
    symbols = Symbols(args, modules)
    symbols.resolve(wanted)

    results = [summarize(profile, symbols, keep(profile)) for profile in profiles]
    first, summary = profiles[0], results[0]
    seconds = (first.duration_ns or 0) / 1e9
    print(f"{args.profile}: {len(first.samples)} samples in {seconds:.0f} s"
          f"{f', {first.dropped} dropped' if first.dropped else ''}; timer {first.timer_ns / 1e6:.1f} ms of thread CPU"
          f" (the kernel tick sets the real step)")
    for tid, t in sorted(summary.items(), key=lambda kv: -kv[1]["n"]):
        name = first.threads.get(tid, "?")
        rate = f", {t['n'] / seconds:.0f} samples/s" if seconds else ""
        print(f"\n== {name} (tid {tid}): {t['n']} samples{rate}")
        print("   by module (self): " + "  ".join(f"{m} {pct(c, t['n']):.1f}%" for m, c in t["module"].most_common(6)))
        other = None
        if args.compare:
            other_profile, other_summary = profiles[1], results[1]
            matches = [o for otid, o in other_summary.items() if other_profile.threads.get(otid) == name]
            other = matches[0] if matches else None
        print(f"\n   {'self %':>7} {'total %':>8}" + (f" {'self % B':>9} {'delta':>7}" if other else "") + "  function")
        for function, count in t["self"].most_common(args.top):
            row = f"   {pct(count, t['n']):7.1f} {pct(t['total'][function], t['n']):8.1f}"
            if other:
                b = pct(other["self"][function], other["n"])
                row += f" {b:9.1f} {b - pct(count, t['n']):+7.1f}"
            print(row + "  " + function[:150])
        print(f"\n   {'total %':>8}  function (anywhere on the stack)")
        for function, count in t["total"].most_common(args.top):
            print(f"   {pct(count, t['n']):8.1f}  {function[:150]}")
        if args.lines:
            print(f"\n   {'self %':>7}  source line")
            for line, count in t["line"].most_common(args.top):
                print(f"   {pct(count, t['n']):7.2f}  {line[:160]}")
    if args.collapsed:
        with open(args.collapsed, "w", encoding="utf-8") as out:
            for tid, t in summary.items():
                name = first.threads.get(tid, "?")
                for stack, count in t["stacks"].items():
                    out.write(f"{name};{stack} {count}\n")
        print(f"\nfolded stacks: {args.collapsed} (https://www.speedscope.app accepts it)")


if __name__ == "__main__":
    main()
