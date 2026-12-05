"""Run three independent, application-cache-cold launches from a read-only offscreen clone."""
import argparse
import copy
import hashlib
import json
import re
import sys
import time
from pathlib import Path, PurePosixPath
from types import SimpleNamespace

HERE=Path(__file__).resolve().parent
ROOT=HERE.parents[3]
sys.path.insert(0,str(ROOT/"tools/tests/elgado_offscreen"))
import run as off
q=off.q
PREFIX="/data/local/tmp/"
CACHE_NAMES=("spirv.bin","pipelines.bin","pipelines_estado.bin","pipelines_recent.bin")
def check(test, msg):
    if not test:raise RuntimeError(msg)

def labpath(s):
    p=PurePosixPath(s)
    check(s.startswith(PREFIX) and str(p)==s and ".." not in p.parts and len(p.parts)>4,"Expected a named /data/local/tmp lab directory")
    return s

def field(line):
    return dict((k,int(v)) for k,v in re.findall(r'\b(\w+)=(\d+)(?:\s|$)',line))

def summarize(log,marks):
    lines=log.splitlines()
    records={}
    for name,m in marks.items():
        sub=lines[:m["lines"]]
        progress=[field(s) for s in sub if s.startswith("COLD_PROGRESS ")]
        graphics={}
        for line in sub:
            if not line.startswith("COLD_GRAPHICS "):continue
            for k,v in field(line).items():
                if k!="frame":graphics[k]=graphics.get(k,0)+v
        before=graphics.get("demand_cache_hit_after_worker",0)
        observed=before+graphics.get("demand_cache_hit",0)+graphics.get("demand_translated",0)
        records[name]={"progress":progress[-1] if progress else {},"graphics":graphics,
                       "completed_before_demand_fraction":before/observed if observed else None,
                       "observed_demands_for_enqueued_keys":observed,
                       "wall_from_launch_s":m["t"]}
    for attr,start,end in [("title_to_port","title","port_entry"),("port_window","port_entry","port_end")]:
        if start in records and end in records:
            a,b=records[start],records[end]
            records[attr]={"progress_delta":{k:v-a["progress"].get(k,0) for k,v in b["progress"].items()},
                "graphics_delta":{k:v-a["graphics"].get(k,0) for k,v in b["graphics"].items()},
                "wall_s":b["wall_from_launch_s"]-a["wall_from_launch_s"]}
    return records

class Launch(off.Run):
    def remote_manifest(self,clone):
        root=clone+"/data"
        return self.dev.shell(f'cd {q(root)} && for f in spirv.bin pipelines*.bin hunt-cache-*/*.bin; do '
             'if test -f "$f"; then sha256sum "$f" || exit 1; fi; done')
    def prepare(self, group, certificate):
        a=self.args;dev=self.dev
        clone=labpath(a.clone);check(dev.shell("realpath "+q(clone))==clone,"Clone must be a real sandbox directory")
        for n in ("data","drivers"):
            check(dev.shell('realpath '+q(clone+'/'+n))==clone+'/'+n,"Clone may not redirect data or drivers")
        self.initial=self.remote_manifest(clone)
        dev.mkdir(str(PurePosixPath(self.remote).parent))
        check(dev.shell('realpath '+q(str(PurePosixPath(self.remote).parent)))==str(PurePosixPath(self.remote).parent),"Sandbox parent redirected")
        dev.shell('mkdir '+q(self.remote))
        self.shell('mkdir data driver-cache xdg home tmp')
        # Only the isolated clone's inputs are copied. Unobserved saves, flags and data cache locations are never shared writable.
        self.shell(f'''set -e
src={q(clone)}
test -f "$src/drivers/elegido"
test -z "$(find "$src/drivers" -type l -print -quit)"
cp -R "$src/drivers" .
if test -f drivers/probando; then mv drivers/probando drivers/probando.prior; fi
for f in "$src"/*.so; do
  test -f "$f" || continue
  test "$(basename "$f")" != libnnsdk.so || continue
  test ! -L "$f"
  cp "$f" .
done
for d in save mods; do
  if test -d "$src/data/$d"; then
    test -z "$(find "$src/data/$d" -type l -print -quit)"
    cp -R "$src/data/$d" data/
  fi
done
for f in "$src"/data/*; do
  test -f "$f" || continue
  case "$(basename "$f")" in spirv.bin*|pipelines*.bin*|*.log|*.tmp|*.d24s8|*.ppm) continue;; esac
  test ! -L "$f"
  cp "$f" data/
done
test -s data/rutas.txt && test -d data/save && test -f libnier.so
test -z "$(find data -name spirv.bin -o -name 'pipelines*.bin' -o -name 'hunt-cache-*')"
test -z "$(ls -A driver-cache)"''')
        dev.push(a.library,self.remote+"/libnnsdk.so");dev.push(a.runner,self.remote+"/offscreen")
        self.shell("chmod 700 offscreen")
        if certificate:dev.push(certificate,self.remote+"/create-graphics.keys")
        routes=dict(s.split("=",1) for s in self.shell("cat data/rutas.txt").splitlines() if "=" in s and not s.startswith("#"))
        for k in ["exefs","romfs"]+[n for n in routes if re.fullmatch(r"aoc [0-9]+",n)]:
            v=routes.get(k,"");check(v.startswith("/") and ".." not in PurePosixPath(v).parts,"Use public game paths in rutas.txt")
            actual=dev.shell("realpath "+q(v))
            check(actual.startswith(("/storage/","/mnt/media_rw/","/data/local/tmp/")),"Game paths must resolve to public media or a test clone")
        filtered={k:v for k,v in routes.items() if k in ("exefs","romfs") or re.fullmatch(r"aoc [0-9]+",k)}
        source=self.output/"routes.public.txt";source.write_text("".join(f"{k}={v}\n" for k,v in filtered.items()),encoding="utf8")
        dev.push(source,self.remote+"/data/rutas.txt")
        self.fingerprint=self.shell("find data drivers -type f | sort | while IFS= read -r f; do sha256sum \"$f\" || exit 1; done")
        (self.output/"initial-input.sha256").write_text(self.fingerprint,encoding="utf8")
        return routes["exefs"]
    def mark(self,name):
        self.marks[name]={"t":time.monotonic()-self.started,"lines":int(self.shell("wc -l < game.log"))}
        off.write_json(self.output/"marks.json",self.marks)
    def wait_frame(self,target,deadline):
        while time.monotonic()<deadline:
            self.process()
            fr=field(self.shell("grep '^COLD_PROGRESS ' game.log | tail -n 1")).get("frame",0)
            if fr>=target:return fr
            time.sleep(.35)
        raise TimeoutError(f"game did not reach frame {target}")
    def execute(self,group,cert=None,title_ref=None):
        a=self.args;self.marks={};started=False;meta={"group":group,"remote":self.remote,"status":"preparing"}
        try:
            exefs=self.prepare(group,cert)
            meta["original_cache_sha256"]=self.initial
            env={"NIER_DATA":self.remote+"/data","NIER_INTERNO":self.remote,"LD_LIBRARY_PATH":self.remote,
                 "LD_PRELOAD":"libandroid.so:libmediandk.so:libaaudio.so:libvulkan.so","HOME":self.remote+"/home",
                 "XDG_CACHE_HOME":self.remote+"/xdg","TMPDIR":self.remote+"/tmp",
                 "MESA_SHADER_CACHE_DIR":self.remote+"/driver-cache","MESA_SHADER_CACHE_DISABLE":"true",
                 "ELGADO_FIRST_OBSERVE":"1","ELGADO_FIRST_BUDGET":str(int(a.budget and group=="prewarm")),
                 "ELGADO_CREATE_GRAPHICS":str(int(group=="prewarm")),"ELGADO_CERTIFY_GRAPHICS":str(int(group=="certification"))}
            env.update(getattr(a,"extra_env",{}))
            meta["env"]=env;off.write_json(self.output/"session.json",meta)
            self.started=time.monotonic()
            self.shell('(env '+' '.join(k+'='+q(v) for k,v in env.items())+' ./offscreen '+q(exefs)+' >game.log 2>&1 </dev/null & echo $! > runner.pid)')
            started=True;deadline=self.started+a.timeout
            self.wait_frame(a.title_frames,deadline)
            title=self.snapshot("title")
            if title_ref:
                sig=off.image_signature(title_ref)
                while off.screen_error(title,sig)>a.scene_error:
                    if time.monotonic()>=deadline:raise TimeoutError("title reference not reached")
                    time.sleep(.6);title=self.snapshot("title")
            elif a.confirm_title:
                check(sys.stdin.isatty() and input(f"Inspect {title}; type TITLE to certify: ").strip()=="TITLE","Title not certified")
            self.mark("title")
            meta["title_check"]="reference" if title_ref else "operator" if a.confirm_title else "fixed pre-input frame window (inspect title.png)"
            self.enter_scene();self.mark("port_entry")
            check("turnip" in self.shell("grep -F '[nvn] GPU:' game.log | head -1").lower(),"Turnip did not load")
            start=field(self.shell("grep '^COLD_PROGRESS ' game.log | tail -n 1"))["frame"]
            self.wait_frame(start+a.port_frames,time.monotonic()+a.timeout)
            self.snapshot("port-end");self.mark("port_end")
            self.dev.call("pull",self.remote+"/game.log",self.output/"game.log")
            if group=="certification":
                check(self.shell("test -s observed-graphics.keys && echo yes")=="yes","no successful graphics translations certified")
                self.dev.call("pull",self.remote+"/observed-graphics.keys",self.output/"observed-graphics.keys")
            meta["status"]="complete"
        finally:
            try:
                if started:
                    self.process(stop=True)
                    self.dev.call("pull",self.remote+"/game.log",self.output/"game.log")
                    meta["cache_at_exit"]=self.shell("find data home driver-cache xdg -type f | grep -Ei 'spirv\\.bin|pipelines.*\\.bin|mesa_shader_cache|disk_cache' | head -100 || true")
            finally:
                if hasattr(self,"initial"):
                    meta["original_cache_unchanged"]=(self.remote_manifest(a.clone)==self.initial)
                off.write_json(self.output/"session.json",meta)
        log=(self.output/"game.log").read_text(encoding="utf8",errors="replace")
        check(meta.get("original_cache_unchanged"),"Original clone cache changed; another process may be using it")
        check(not re.search(r'(?im)^(?:.*Fatal signal|.*BATCH_FATAL|.*COLD_FIRST_FATAL|\[CRASH\])',log),"Fatal error in raw game log")
        totals=summarize(log,self.marks);off.write_json(self.output/"counts.json",totals)
        return totals

def main():
    import argparse
    p=argparse.ArgumentParser(__doc__);p.add_argument("--adb",default="adb");p.add_argument("--serial")
    p.add_argument("--clone",default="/data/local/tmp/elgado-batch-stage-20261205")
    p.add_argument("--device-root",default="/data/local/tmp/elgado-cold-tests")
    p.add_argument("--output",type=Path,default=HERE/"runs");p.add_argument("--library",type=Path,default=HERE/"libnnsdk-cold.so")
    p.add_argument("--runner",type=Path,default=HERE/"offscreen")
    p.add_argument("--scene-reference",type=Path,default=ROOT/"build/elgado-batch-stage-20261205/packed-2-port.png")
    p.add_argument("--title-reference",type=Path);p.add_argument("--confirm-title",action="store_true")
    p.add_argument("--title-frames",type=int,default=180);p.add_argument("--port-frames",type=int,default=300)
    p.add_argument("--timeout",type=float,default=240);p.add_argument("--budget",action="store_true")
    p.add_argument("--no-auto-enter",action="store_true");p.add_argument("--snapshot-draws",type=float,default=2300)
    p.add_argument("--scene-error",type=float,default=.055);p.add_argument("--order",choices=["AB","BA"],default="AB")
    a=p.parse_args();a.enter_timeout=a.timeout
    for v in (a.runner,a.library,a.scene_reference):check(v.is_file(),"missing "+str(v))
    check(b"presented" in a.runner.read_bytes(),"offscreen executable lacks presentation marker")
    labpath(a.clone);labpath(a.device_root)
    check(a.clone!=a.device_root and not a.device_root.startswith(a.clone+"/"),"use a sibling sandbox")
    check(a.title_frames>=30 and a.port_frames>=30 and a.port_frames%30==0,"frame windows must include a progress interval")
    result={};identical=None;certificate=title=None;all_remote={}
    device=off.Device(a.adb,a.serial)
    check(not device.shell("pidof offscreen io.github.iamwilmar.mhriseport.lab || true"),"device already running an offscreen or lab game")
    for group in ["certification"]+(["original","prewarm"] if a.order=="AB" else ["prewarm","original"]):
        cfg=copy.copy(a);cfg.mode=group;session=Launch(cfg);print(group,session.output,flush=True)
        result[group]=session.execute(group,certificate if group=="prewarm" else None,title or a.title_reference)
        all_remote[group]=session.remote
        if identical is None:identical=session.fingerprint
        else:check(session.fingerprint==identical,"initial game/driver files differ")
        if group=="certification":
            certificate=session.output/"observed-graphics.keys";title=a.title_reference or session.output/"title.png"
        summary={key:val["port_window"] for key,val in result.items()}
        off.write_json(session.output/"comparison.json",{"all":result,"last_port_window":summary,"harness_directories":all_remote,
                      "cache_scope":"cold NIER_DATA (SPIRV, driver pipeline and state); Mesa disk cache disabled; shared OS page cache untouched"})
    print(summary,flush=True)
if __name__=="__main__":main()
