#!/usr/bin/env python3
"""Turn one of Orca's legacy profiles into a mod bundle (service docs/ORCA_MODS.md, Phase 1).

  make-bundle.py RSBE01 <out> [--tree]
  make-bundle.py --tree <folder>        (tree.json for an existing bundle folder)
  make-bundle.py RSBE01 <out> --flat --serial <n> [--listing <slug>] [--key <private key>]

--flat writes a flat bundle (Source/Core/Core/Orca/Bundle.h): mod.json format 2 and the files it
names side by side, at most eight with mod.sig, which --key signs (sign-bundle.py). It is for one
listing (--listing; open-brawl for RSBE01) and carries --serial, which must go up with every
bundle signed for that listing. On macOS big files are APFS clones.

Reads Data/Sys/Subspace/<profile>.ini, .patches, .jitwarm and Textures/RSBE01/ from this checkout (or
--sys). Writes the bundle to <out>/ (which must not exist yet): mod.json,
orca/patches/<profile>.patches, orca/textures/..., orca/jitwarm. A bundle never holds tree.json (the app writes it into the run
folder it lays out); --tree also writes one, making <out> a run folder for local mod-mode runs
(ORCA_MOD_DIR, or the desktop app's SUBSPACE_DEV_MOD).
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))

MAX_PATH_BYTES = 100
DEVICES = {"con", "prn", "aux", "nul"}
# What each legacy profile becomes.
BUILTIN = {"RSBE01": "brawl-rev2"}
RULESETS = {"RSBE01": ["brawl"]}
OFFERS = ["results", "locks", "queue2"]
# The listing each profile's flat bundle is for.
LISTING = {"RSBE01": "open-brawl"}


def path_problem(path):
    """Mod::PathProblem (Source/Core/Core/Orca/Mod.cpp)."""
    if not path:
        return "an empty path"
    if len(path.encode()) > MAX_PATH_BYTES:
        return f"longer than {MAX_PATH_BYTES} bytes"
    if any(ord(c) < 0x20 or ord(c) > 0x7E or c in '<>:"\\|?*' for c in path):
        return 'a character outside printable ASCII, or one of <>:"\\|?*'
    for part in path.split("/"):
        if not part:
            return "an empty component"
        if part[0] == ".":
            return "a component that starts with a dot"
        if part[-1] in ". ":
            return "a component that ends in a dot or a space"
        base = part.split(".")[0].lower().rstrip(" ")
        if base in DEVICES or (len(base) == 4 and base[:3] in ("com", "lpt") and base[3].isdigit()):
            return "a Windows device name"
    return None


def host_only(path):
    return path == "orca/jitwarm" or path.startswith("orca/test/")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(8 << 20), b""):
            h.update(block)
    return h.hexdigest()


def tree_hash(files):
    text = "".join(f"{f['path']}\t{f['sha256']}\t{f['bytes']}\n" for f in files if not host_only(f["path"]))
    return hashlib.sha256(text.encode()).hexdigest()


def write_tree(folder):
    """tree.json for a bundle folder: every file but tree.json (and .DS_Store), sorted by path."""
    files = []
    for root, dirs, names in os.walk(folder):
        for name in names:
            full = os.path.join(root, name)
            rel = os.path.relpath(full, folder).replace(os.sep, "/")
            if rel == "tree.json" or name == ".DS_Store":
                continue
            problem = path_problem(rel)
            if problem:
                sys.exit(f"{rel}: {problem}")
            files.append({"path": rel, "sha256": sha256_file(full), "bytes": os.path.getsize(full)})
    files.sort(key=lambda f: f["path"].encode())
    lower = [f["path"].lower() for f in files]
    if len(set(lower)) != len(lower):
        sys.exit("two paths differ only in case")
    tree = {"tree": tree_hash(files), "files": files}
    with open(os.path.join(folder, "tree.json"), "w") as f:
        json.dump(tree, f, indent=1)
        f.write("\n")
    return tree


def read_profile(path):
    """Data/Sys/Subspace/<profile>.ini: {"Profile": [(key, value)], "Forced": [(key, value)]}."""
    sections = {"Profile": [], "Forced": []}
    section = None
    with open(path, encoding="utf-8") as profile_file:
        lines = profile_file.readlines()
    for raw in lines:
        line = raw.rstrip("\r\n")
        at = line.find("#")
        if at == 0 or (at > 0 and line[at - 1] in " \t"):
            line = line[:at]
        line = line.strip()
        if not line:
            continue
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1]
            if section not in sections:
                sys.exit(f"{path}: unknown section [{section}]")
            continue
        key, eq, value = line.partition("=")
        if not eq or section is None:
            sys.exit(f"{path}: bad line {raw!r}")
        sections[section].append((key.strip(), value.strip()))
    return sections


def hex_word(value):
    return f"0x{int(value, 0):08X}"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("profile", nargs="?", choices=sorted(BUILTIN))
    ap.add_argument("out")
    ap.add_argument("--tree", action="store_true", help="also write tree.json (a local run folder)")
    ap.add_argument("--sys", default=os.path.join(REPO, "Data", "Sys"), help="the Sys folder (default: this checkout's)")
    ap.add_argument("--min-orca", default=None, help="engine.minOrca (default 0.3.35; Subspace refuses a pack above its own version)")
    ap.add_argument("--flat", action="store_true", help="a flat bundle (mod.json format 2)")
    ap.add_argument("--key", help="--flat: sign with this private key (sign-bundle.py keygen)")
    ap.add_argument("--listing", help="--flat: the listing's slug (default: the profile's)")
    ap.add_argument("--serial", type=int, help="--flat: the bundle's serial, above every one signed before")
    args = ap.parse_args()
    if args.min_orca is None:
        args.min_orca = "0.3.35"
    if args.flat:
        if args.tree or not args.profile:
            sys.exit("--flat takes a profile and no --tree")
        return make_flat(args)

    out = os.path.abspath(args.out)
    if args.profile is None:
        if not args.tree or not os.path.isdir(out):
            sys.exit("give a profile, or --tree <existing bundle folder>")
        tree = write_tree(out)
        print(f"{out}/tree.json: {len(tree['files'])} files, tree {tree['tree']}")
        return
    if os.path.exists(out):
        sys.exit(f"{out} exists; give a new folder")
    orca = os.path.join(args.sys, "Subspace")
    ini = read_profile(os.path.join(orca, args.profile + ".ini"))
    p = dict()
    kept = []
    for key, value in ini["Profile"]:
        if key == "KeepGameCode":
            kept.append([hex_word(w) for w in value.split()])
        else:
            p[key] = value

    mod = {
        "format": 1,
        "engine": {"api": 1, "minOrca": args.min_orca},
    }
    if "Title" in p:
        mod["title"] = p["Title"]
    mod["disc"] = {"id": p.get("Disc", args.profile), "revision": int(p["Revision"], 0)}
    mod["frameHook"] = {"address": hex_word(p["FrameHook"]), "word": hex_word(p["FrameHookWord"])}
    if "BootNandFrame" in p:
        mod["bootNandFrame"] = int(p["BootNandFrame"], 0)
    mod["firstKeyframeFrame"] = 300
    if "JitClearFrame" in p:
        mod["jitClearFrame"] = int(p["JitClearFrame"], 0)
    if kept:
        mod["keepGameCode"] = kept
    if "SaveTitle" in p:
        mod["saveTitle"] = f"0x{int(p['SaveTitle'], 16):016X}"
    forced = {}
    for key, value in ini["Forced"]:
        if key != "Dolphin.Core.CustomRTCValue":
            sys.exit(f"{args.profile}: {key} is not on the engine's allowlist")
        forced[key] = int(value, 0)
    if forced:
        mod["forced"] = forced
    mod["builtin"] = BUILTIN[args.profile]
    mod["rulesets"] = RULESETS[args.profile]
    mod["offers"] = OFFERS
    unknown = set(p) - {"Title", "Disc", "Revision", "SaveTitle", "FrameHook", "FrameHookWord",
                        "BootNandFrame", "JitClearFrame"}
    if unknown:
        sys.exit(f"{args.profile}: keys this tool doesn't map: {sorted(unknown)}")

    tmp = tempfile.mkdtemp(prefix="orca-bundle-", dir=os.path.dirname(out))
    try:
        def put(rel, src=None, data=None, move=False):
            dst = os.path.join(tmp, *rel.split("/"))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            if data is not None:
                with open(dst, "wb") as f:
                    f.write(data)
            elif move:
                os.rename(src, dst)
            else:
                shutil.copyfile(src, dst)

        put(f"orca/patches/{args.profile.lower()}.patches", os.path.join(orca, args.profile + ".patches"))
        jitwarm = os.path.join(orca, args.profile + ".jitwarm")
        if os.path.exists(jitwarm):
            put("orca/jitwarm", jitwarm)
        # Orca's texture pack is for the disc's game (RSBE01).
        textures = os.path.join(orca, "Textures", mod["disc"]["id"])
        if os.path.isdir(textures):
            for name in sorted(os.listdir(textures)):
                if name.lower().endswith(".png"):
                    put(f"orca/textures/{name}", os.path.join(textures, name))

        put("mod.json", data=(json.dumps(mod, indent=2) + "\n").encode())

        tree = write_tree(tmp)
        files = tree["files"]
        if not args.tree:
            os.remove(os.path.join(tmp, "tree.json"))
        os.rename(tmp, out)
    except BaseException:
        shutil.rmtree(tmp, ignore_errors=True)
        raise
    print(f"{out}: {len(files)} files, tree {tree['tree']}")


def clone(src, dst):
    """A copy of src at dst: an APFS clone on macOS (copy on write, never a hard link), else a copy."""
    if sys.platform == "darwin" and subprocess.run(["cp", "-c", src, dst], capture_output=True).returncode == 0:
        return
    shutil.copyfile(src, dst)


def make_flat(args):
    out = os.path.abspath(args.out)
    if os.path.exists(out):
        sys.exit(f"{out} exists; give a new folder")
    orca = os.path.join(args.sys, "Subspace")
    ini = read_profile(os.path.join(orca, args.profile + ".ini"))
    p, kept = {}, []
    for key, value in ini["Profile"]:
        if key == "KeepGameCode":
            kept.append([hex_word(w) for w in value.split()])
        else:
            p[key] = value
    unknown = set(p) - {"Title", "Disc", "Revision", "SaveTitle", "FrameHook", "FrameHookWord",
                        "BootNandFrame", "JitClearFrame"}
    if unknown:
        sys.exit(f"{args.profile}: keys this tool doesn't map: {sorted(unknown)}")

    sources = {}  # bundle file name -> source path
    if args.serial is None or args.serial < 1:
        sys.exit("--flat needs --serial <n> (1 and up, above every bundle signed for the listing)")
    listing = args.listing or LISTING[args.profile]
    if not re.fullmatch(r"[a-z0-9-]{1,80}", listing):
        sys.exit(f"--listing {listing!r} is not a listing slug")
    mod = {"format": 2, "engine": {"api": 1, "minOrca": args.min_orca}, "listing": listing,
           "serial": args.serial}
    if "Title" in p:
        mod["title"] = p["Title"]
    mod["disc"] = {"id": p.get("Disc", args.profile), "revision": int(p["Revision"], 0)}
    patches = f"{args.profile}.patches"
    mod["patches"] = [patches]
    sources[patches] = os.path.join(orca, patches)
    jitwarm = os.path.join(orca, args.profile + ".jitwarm")
    if os.path.exists(jitwarm):
        mod["jitwarm"] = f"{args.profile}.jitwarm"
        sources[mod["jitwarm"]] = jitwarm
    mod["textures"] = "engine"
    mod["frameHook"] = {"address": hex_word(p["FrameHook"]), "word": hex_word(p["FrameHookWord"])}
    if "BootNandFrame" in p:
        mod["bootNandFrame"] = int(p["BootNandFrame"], 0)
    mod["firstKeyframeFrame"] = 300
    if "JitClearFrame" in p:
        mod["jitClearFrame"] = int(p["JitClearFrame"], 0)
    if kept:
        mod["keepGameCode"] = kept
    if "SaveTitle" in p:
        mod["saveTitle"] = f"0x{int(p['SaveTitle'], 16):016X}"
    forced = {}
    for key, value in ini["Forced"]:
        if key != "Dolphin.Core.CustomRTCValue":
            sys.exit(f"{args.profile}: {key} is not on the engine's allowlist")
        forced[key] = int(value, 0)
    if forced:
        mod["forced"] = forced
    mod["builtin"] = BUILTIN[args.profile]
    mod["rulesets"] = RULESETS[args.profile]
    mod["offers"] = OFFERS

    tmp = tempfile.mkdtemp(prefix="orca-flat-", dir=os.path.dirname(out))
    try:
        for name, src in sources.items():
            if path_problem(name) or "/" in name:
                sys.exit(f"{name}: not a flat name")
            clone(src, os.path.join(tmp, name))
        with open(os.path.join(tmp, "mod.json"), "w", newline="\n") as f:
            f.write(json.dumps(mod, indent=2) + "\n")
        os.rename(tmp, out)
    except BaseException:
        shutil.rmtree(tmp, ignore_errors=True)
        raise
    print(f"{out}: {len(sources) + 1} files (mod.json, {', '.join(sources)})")
    if args.key:
        sign = os.path.join(HERE, "sign-bundle.py")
        subprocess.run([sys.executable, "-I", sign, "sign", out, "--key", args.key], check=True)


if __name__ == "__main__":
    main()
