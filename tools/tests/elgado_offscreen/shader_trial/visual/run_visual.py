"""A single offscreen launch using an existing successful baseline and certificate."""
import argparse,json,re,sys
from pathlib import Path
HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
import run_cold as harness
from readonly_keys import extract

def complete(path):
    meta=json.loads((path/"session.json").read_text(encoding="utf8"))
    if meta["status"]!="complete" or not meta["original_cache_unchanged"]:raise ValueError(f"incomplete previous session: {path}")
    return meta

def existing(prefix):
    for p in sorted((HERE.parent/"runs").glob(prefix+"-*"),reverse=True):
        if (p/"session.json").exists():
            try:complete(p)
            except (ValueError,KeyError):continue
            return p
    raise ValueError("no complete prior "+prefix)

def summarize_skips(file,marks):
    from collections import Counter
    lines=file.read_text(encoding="utf8",errors="replace").splitlines();out={}
    previous=0
    for name,m in marks.items():
        rec=[dict(w.split("=",1) for w in l.split()[1:] if "=" in w) for l in lines[previous:m["lines"]] if l.startswith("COLD_VISIBLE_SKIP ")]
        out[name]={"skipped":len(rec),"by_reason":dict(Counter(r["reason"] for r in rec)),"frames":sorted({int(r["frame"]) for r in rec}),
                   "program_generations":len({(r["vs_gen"],r["fs_gen"]) for r in rec})}
        previous=m["lines"]
    return out

def main():
    p=argparse.ArgumentParser(__doc__);p.add_argument("--adb",default="adb");p.add_argument("--serial")
    p.add_argument("--cert-dir",type=Path);p.add_argument("--baseline-dir",type=Path);p.add_argument("--classification-cache",type=Path)
    p.add_argument("--prewarm",action="store_true");p.add_argument("--output",type=Path,default=HERE/"runs")
    p.add_argument("--clone",default="/data/local/tmp/elgado-batch-stage-20261205")
    p.add_argument("--device-root",default="/data/local/tmp/elgado-cold-tests")
    p.add_argument("--runner",type=Path,default=HERE.parent/"offscreen");p.add_argument("--library",type=Path,default=HERE/"cold-visual.so")
    p.add_argument("--title-reference",type=Path);p.add_argument("--scene-reference",type=Path)
    p.add_argument("--title-frames",type=int,default=180);p.add_argument("--port-frames",type=int,default=300)
    p.add_argument("--timeout",type=float,default=240);p.add_argument("--snapshot-draws",type=float,default=2300)
    p.add_argument("--scene-error",type=float,default=.055)
    a=p.parse_args();a.enter_timeout=a.timeout;a.mode="visual";a.no_auto_enter=False;a.confirm_title=False;a.budget=False
    harness.labpath(a.clone);harness.labpath(a.device_root)
    harness.check(a.device_root!=a.clone and not a.device_root.startswith(a.clone+"/"),"run root must be outside clone")
    cert=a.cert_dir or existing("certification");base=a.baseline_dir or existing("prewarm" if a.prewarm else "original")
    c,b=complete(cert),complete(base);harness.check(c["group"]=="certification" and b["group"]==("prewarm" if a.prewarm else "original"),"wrong pair")
    ident=(base/"initial-input.sha256").read_text(encoding="utf8")
    harness.check(ident==(cert/"initial-input.sha256").read_text(encoding="utf8"),"different prior configurations")
    a.scene_reference=a.scene_reference or base/"scene.png";a.title_reference=a.title_reference or base/"title.png"
    for f in (a.library,a.runner,cert/"observed-graphics.keys",a.title_reference,a.scene_reference):harness.check(f.is_file(),f"missing {f}")
    a.extra_env={"ELGADO_VISUAL_BUDGET":"1","ELGADO_FIRST_BUDGET":"1","ELGADO_CREATE_GRAPHICS":str(int(a.prewarm))}
    session=Visual(a,ident);old_remote=harness.labpath(b["remote"])
    harness.check(not session.dev.shell("pidof offscreen io.github.iamwilmar.mhriseport.lab || true"),"device busy")
    if a.classification_cache:blob=a.classification_cache.read_bytes()
    else:
        harness.check(session.dev.shell("realpath "+harness.q(old_remote+"/data/spirv.bin"))==old_remote+"/data/spirv.bin","expected baseline cache owned by its sandbox")
        blob=session.dev.call("exec-out","cat "+harness.q(old_remote+"/data/spirv.bin"))
    keyfile=session.output/"visual-readonly.keys";count=extract(blob,cert/"observed-graphics.keys",keyfile);del blob
    print("read-only key count",count,"single run",session.output,flush=True)
    vals=session.execute("visual",cert/"observed-graphics.keys",a.title_reference)
    skips=summarize_skips(session.output/"game.log",session.marks)
    old=json.loads((base/"counts.json").read_text(encoding="utf8"))
    harness.off.write_json(session.output/"visual-comparison.json",{"baseline":str(base),"certificate":str(cert),"readonly_keys":count,
        "prewarm":a.prewarm,"skips":skips,"actual":vals,"previous":old})
    print("visible skips",skips,flush=True)

class Visual(harness.Launch):
    def __init__(self,a,ident):super().__init__(a);self.ident=ident
    def prepare(self,group,certificate):
        exefs=super().prepare(group,certificate)
        harness.check([l for l in self.fingerprint.splitlines() if l]==[l for l in self.ident.splitlines() if l],"cold run inputs differ from baseline")
        self.dev.push(self.output/"visual-readonly.keys",self.remote+"/visual-readonly.keys")
        return exefs

if __name__=="__main__":main()
