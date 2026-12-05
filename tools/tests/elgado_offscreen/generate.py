"""Generate only private build-tree files, including transformed user shaders."""
import argparse
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE / "stage"))
import inject
import shaders

def generate(mode, nvn, out, tools, shader):
    out.mkdir(parents=True, exist_ok=True)
    def tool(name):
        return tools / (name + (".exe" if os.name == "nt" else ""))
    src = (nvn / "executor.cpp").read_text(encoding="utf8")
    vk = (nvn / "vk.cpp").read_text(encoding="utf8")
    if mode == "survey":
        src = inject.survey2(src)
    else:
        if mode in ("raw", "packed", "packed-live"):
            if shader is None or hashlib.sha256(shader.read_bytes()).hexdigest() != "b49341ba478c743a32f061b161d5781b5c30c372c5c414e2d201e64e1530be17":
                raise ValueError("Unrecognized translated shader; capture the certified port pass with survey.")
            if mode == "raw":
                shaders.gen([shader], out, tool)
            else:
                shaders.generate_shader(shader, out, tool)
        src, vk = inject.stage(src, vk, variant=mode == "raw", packed=mode.startswith("packed"), live=mode == "packed-live")
    compact = out / "compact.spv"
    subprocess.run([tool("glslc"), "--target-env=vulkan1.1", "-O", HERE / "compact/compact.comp", "-o", compact], check=True)
    subprocess.run([tool("spirv-val"), "--target-env", "vulkan1.1", compact], check=True)
    words = [str(w) + "u" for w, in struct.iter_unpack("<I", compact.read_bytes())]
    (out / "compact_spv.inc").write_text("static constexpr uint32_t compact_spv[]={\n" +
        "\n".join(",".join(words[i:i+16]) + "," for i in range(0, len(words), 16)) + "\n};\n", encoding="ascii")
    for name, data in [("executor.cpp", src), ("vk.cpp", vk)]:
        (out / name).write_text(data, encoding="utf8")

if __name__ == "__main__":
    p = argparse.ArgumentParser(__doc__)
    p.add_argument("--mode", choices=("survey","strict","raw","packed","packed-live"), required=True)
    for name in ("nvn","out","tools"):
        p.add_argument("--" + name, type=Path, required=True)
    p.add_argument("--shader")
    a = p.parse_args()
    generate(a.mode, a.nvn, a.out, a.tools, Path(a.shader) if a.shader else None)
