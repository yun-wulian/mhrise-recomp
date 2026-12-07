"""Build a Rise/TDB71 TOML + C++ provider as an importable Android mod ZIP."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import tomllib
import zipfile


HERE = Path(__file__).resolve().parent
IDENT = r"[A-Za-z_][A-Za-z_0-9]*"


def keys(table, allowed, where):
    extra = table.keys() - set(allowed)
    if extra:
        raise ValueError(f"{where}: unsupported declarations {sorted(extra)}")


def identifier(value, qualified=False):
    pattern = IDENT + (rf"(?:\.{IDENT})+" if qualified else "")
    if not isinstance(value, str) or not re.fullmatch(pattern, value):
        raise ValueError(f"Invalid managed identifier {value!r}")
    return value


def generate(spec):
    keys(spec, ("schema_version", "plugin", "types"), "manifest")
    if spec.get("schema_version") != 1 or not spec.get("types"):
        raise ValueError("Expected schema_version = 1 and at least one [[types]] declaration")
    keys(spec.get("plugin", {}), ("dll",), "plugin")
    lines = ['#include "class_provider.h"', '#include "CITypePlugin.h"', '#include <cstring>',
             'using namespace rise::provider;']
    classes, bindings, seen = [], [], set()
    quote = json.dumps
    for i, t in enumerate(spec["types"]):
        keys(t, ("name", "base", "methods"), "type")
        name = identifier(t["name"], True)
        if name in seen or t.get("base", "System.Object") != "System.Object":
            raise ValueError(f"{name}: expected a new System.Object-derived class")
        seen.add(name)
        methods, signatures = [], set()
        for j, m in enumerate(t.get("methods", [])):
            keys(m, ("name", "kind", "return_type", "parameters", "binding"), name)
            method = identifier(m["name"])
            if m.get("kind", "instance") != "instance":
                raise ValueError(f"{name}.{method}: expected an ordinary instance method")
            result = identifier(m["return_type"], True)
            params = []
            for p in m.get("parameters", []):
                keys(p, ("name", "type"), method)
                params.append((identifier(p["name"]), identifier(p["type"], True)))
            key = (method, tuple(typ for _, typ in params))
            if key in signatures:
                raise ValueError(f"{name}.{method}: duplicate signature")
            signatures.add(key)
            parameter_array = "nullptr"
            if params:
                parameter_array = f"params_{i}_{j}"
                lines.append(f"static const Parameter {parameter_array}[] = {{" +
                             ", ".join(f"{{{quote(n)}, {quote(t)}}}" for n, t in params) + "};")
            methods.append(f"{{{quote(method)}, {quote(result)}, {parameter_array}, {len(params)}, nullptr}}")
            b = m["binding"]
            keys(b, ("function", "version"), method)
            symbol, version = b["function"], b.get("version", 1)
            if not isinstance(symbol, str) or not symbol or "\0" in symbol or type(version) is not int or not 0 < version <= 0xffffffff:
                raise ValueError(f"{method}: invalid versioned binding")
            bindings.append(f"{{{quote(symbol)}, {version}u, &methods_{i}[{j}]}}")
        array = "nullptr"
        if methods:
            array = f"methods_{i}"
            lines.append(f"static Method {array}[] = {{" + ", ".join(methods) + "};")
        classes.append(f"{{{quote(name)}, {array}, {len(methods)}}}")
    lines.append("static const Class classes[] = {" + ", ".join(classes) + "};")
    lines.append(f"static const Package package{{classes, {len(classes)}}};")
    if bindings:
        lines += ["void rise_register_functions(ci::Registration &);",
                  "struct Binding { const char *name; uint32_t version; Method *method; };",
                  "static const Binding bindings[] = {" + ", ".join(bindings) + "};",
                  "static bool duplicate;",
                  "static void bind(const char *name, void (*fn)(), uint32_t version) {",
                  "  for (auto &b : bindings) if (b.version == version && !std::strcmp(name, b.name)) {",
                  "    if (b.method->entry) duplicate = true;",
                  "    b.method->entry = fn;", "  }", "}"]
    lines.append('extern "C" __attribute__((visibility("default"))) const Package *rise_class_provider_v1() {')
    if bindings:
        lines += ["  ci::Registration api{bind};", "  rise_register_functions(api);",
                  "  for (auto &b : bindings) if (!b.method->entry || duplicate) return nullptr;"]
    lines += ["  return &package;", "}"]
    return "\n".join(lines)


def build(args):
    with args.manifest.open("rb") as f:
        source = generate(tomllib.load(f))
    if not args.ndk:
        raise ValueError("Pass --ndk or set ANDROID_NDK_HOME")
    binary = "clang++.exe" if os.name == "nt" else "clang++"
    compilers = list((args.ndk / "toolchains/llvm/prebuilt").glob(f"*/bin/{binary}"))
    if len(compilers) != 1:
        raise ValueError(f"Expected one host NDK compiler under {args.ndk}")
    if len({p.name for p in args.lua}) != len(args.lua):
        raise ValueError("Duplicate autorun filenames")
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        wrapper = work / "provider.cpp"
        wrapper.write_text(source, encoding="utf-8")
        library = work / (args.manifest.stem + ".so")
        subprocess.run([compilers[0], "--target=aarch64-linux-android30", "-std=c++20", "-O2",
                        "-shared", "-fPIC", "-fvisibility=hidden", "-static-libstdc++", "-Wl,-z,defs",
                        "-Wl,-z,max-page-size=16384", "-I", HERE, "-I", HERE.parents[1] / "runtime/src/loader",
                        wrapper, *args.source, "-o", library], check=True)
        # Finish staging before replacing an existing archive.
        with tempfile.NamedTemporaryFile(dir=args.output.parent, delete=False) as temp:
            staged = Path(temp.name)
        try:
            with zipfile.ZipFile(staged, "w", compression=zipfile.ZIP_DEFLATED) as z:
                z.write(library, "reframework/classinjector/" + library.name)
                for script in args.lua:
                    z.write(script, "reframework/autorun/" + script.name)
            staged.replace(args.output)
        finally:
            staged.unlink(missing_ok=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("source", type=Path, nargs="*")
    parser.add_argument("--ndk", type=Path, default=os.getenv("ANDROID_NDK_HOME"))
    parser.add_argument("--lua", type=Path, action="append", default=[])
    parser.add_argument("--output", type=Path, required=True)
    try:
        build(parser.parse_args())
    except (ValueError, KeyError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")
