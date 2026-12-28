#!/usr/bin/env python3
# Copyright 2026 Hinkage
# SPDX-License-Identifier: GPL-2.0-or-later
"""A real update on the build machine, with the Linux updater program and a made-up update site.

The updater only believes lists signed with the key built into it, and the real key is not here.
So the build makes a second updater that trusts the TEST key below, after the release files are
packed (that one is never shipped), and this script lets it update a copy of the packed folder
from a local web server.

    subspace-linux-updater-test.py patch-source <repo>
        writes the TEST key into the checked-out source (UpdaterCommon). Only for the test build.
    subspace-linux-updater-test.py check-clean <program>
        fails if the program holds the TEST key (run on what is shipped).
    subspace-linux-updater-test.py run <packed folder> <test updater> <work folder>
"""
import base64
import functools
import gzip
import hashlib
import http.server
import os
import re
import shutil
import stat
import subprocess
import sys
import threading
from pathlib import Path

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

TEST_KEY = Ed25519PrivateKey.from_private_bytes(
    hashlib.sha256(b"Subspace Linux updater TEST key: never trusted by a release").digest())
TEST_PUBLIC = TEST_KEY.public_key().public_bytes(serialization.Encoding.Raw,
                                                 serialization.PublicFormat.Raw)
SKIP_TOP = {"user", "games", "replays", "textures", "tests"}


def patch_source(repo):
    cpp = Path(repo) / "Source/Core/UpdaterCommon/UpdaterCommon.cpp"
    text = cpp.read_text(encoding="utf-8")
    array = ", ".join(f"0x{b:02x}" for b in TEST_PUBLIC)
    text, count = re.subn(r"(const std::array<u8, 32> UPDATE_PUB_KEY = \{)[^}]*(\};)",
                          lambda m: m.group(1) + array + m.group(2), text)
    if count != 1:
        sys.exit("UPDATE_PUB_KEY not found in UpdaterCommon.cpp")
    cpp.write_text(text, encoding="utf-8")
    (Path(repo) / "Source/Core/UpdaterCommon/UpdatePqKey.h").write_text(
        "#pragma once\n#include <string_view>\n"
        "constexpr std::string_view UPDATE_PQ_PUB_KEY_HEX = \"\";\n"
        "constexpr bool UPDATE_REQUIRE_PQ_SIGNATURE = false;\n", encoding="utf-8")
    print("patched: the updater built from this source trusts the TEST key only")


def check_clean(program):
    if TEST_PUBLIC in Path(program).read_bytes():
        sys.exit(f"{program} holds the updater TEST key")
    print(f"{program}: no TEST key")


def file_hash(data):
    return hashlib.sha256(data).digest()[:16].hex()


def read_tree(root):
    files = {}
    for path in sorted(root.rglob("*")):
        rel = path.relative_to(root)
        if path.is_symlink() or not path.is_file() or rel.parts[0].lower() in SKIP_TOP:
            continue
        files[rel.as_posix()] = path.read_bytes()
    return files


def publish(site, name, files):
    body = "".join(f"{n}\t{file_hash(d)}\n" for n, d in sorted(files.items())).encode()
    signed = body + b"\n" + base64.b64encode(TEST_KEY.sign(body))
    (site / "manifests").mkdir(parents=True, exist_ok=True)
    (site / "manifests" / f"{name}.manifest").write_bytes(gzip.compress(signed))
    for data in files.values():
        h = file_hash(data)
        store = site / "content" / h[0:2] / h[2:4] / h[4:]
        if not store.exists():
            store.parent.mkdir(parents=True, exist_ok=True)
            store.write_bytes(gzip.compress(data, compresslevel=1))


def run(packed, test_updater, work):
    packed, test_updater, work = Path(packed), Path(test_updater), Path(work)
    if work.exists():
        shutil.rmtree(work)
    install, site = work / "install with a space $HOME", work / "site"
    install.parent.mkdir(parents=True)
    shutil.copytree(packed, install)
    released_updater = (install / "Subspace-Updater").read_bytes()
    shutil.copy2(test_updater, install / "Subspace-Updater")
    subprocess.run(["patchelf", "--set-rpath", "$ORIGIN/lib", str(install / "Subspace-Updater")],
                   check=True)

    old = read_tree(install)
    new = dict(old)
    # The running updater itself, and a library it has loaded.
    new["Subspace-Updater"] = released_updater
    new["lib/libQt6Core.so.6"] = old["lib/libQt6Core.so.6"] + b"\0updated"
    # A program that was there (keeps its mode), a plain file, a new program, a new plain file,
    # a new file in a new folder, and one that goes away.
    new["dolphin-emu-nogui"] = old["dolphin-emu-nogui"] + b"\0updated"
    new["COPYING"] = old["COPYING"] + b"\nupdated\n"
    new["new-program"] = old["dolphin-emu-nogui"][:4096]
    new["new-notes.txt"] = b"new\n"
    new["new-folder/deeper/file.bin"] = b"\x00\x01\x02"
    gone = next(n for n in sorted(old) if n.startswith("Sys/") and n.endswith(".ini"))
    del new[gone]
    # A file the player changed: the update must keep the player's copy as .bak.
    changed_by_player = "qt.conf"
    new[changed_by_player] = old[changed_by_player] + b"; updated\n"
    (install / changed_by_player).write_bytes(old[changed_by_player] + b"; mine\n")

    publish(site, "old", old)
    publish(site, "new", new)

    handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=str(site))
    handler.log_message = lambda *a: None
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{server.server_address[1]}/"

    marker = work / "restarted"
    probe = install / "restart-probe.sh"
    probe.write_text(f"#!/bin/sh\ntouch '{marker}'\n")
    probe.chmod(0o755)
    waited_for = subprocess.Popen(["sleep", "3"])
    threading.Thread(target=waited_for.wait, daemon=True).start()
    log = work / "Updater.log"
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen")
    args = [str(install / "Subspace-Updater"),
            f"--this-manifest-url={base}manifests/old.manifest",
            f"--next-manifest-url={base}manifests/new.manifest",
            f"--content-store-url={base}content/",
            f"--install-base-path={install}",
            f"--binary-to-restart={probe}",
            f"--parent-pid={waited_for.pid}",
            f"--log-file={log}"]
    problems = []
    updater = subprocess.Popen(args, env=env, cwd="/")
    try:
        if updater.wait(timeout=120) != 0:
            problems.append(f"the updater ended with {updater.returncode}")
    except subprocess.TimeoutExpired:
        problems.append("the updater did not end in 2 minutes (an error box waits for a click?)")
        # Where every thread stands, for whoever reads the build log.
        subprocess.run(["sudo", "gdb", "-p", str(updater.pid), "-batch", "-ex",
                        "thread apply all bt 12"], timeout=120, check=False)
        updater.kill()
        updater.wait()
    print("---- Updater.log")
    print(log.read_text(errors="replace")[-6000:] if log.exists() else "(no log)")
    print("----")

    for name, data in new.items():
        path = install / name
        if not path.is_file():
            problems.append(f"missing after the update: {name}")
        elif path.read_bytes() != data:
            problems.append(f"not the new content: {name}")
    if (install / gone).exists():
        problems.append(f"not removed: {gone}")
    mode = lambda name: stat.S_IMODE((install / name).stat().st_mode)
    for name in ("Subspace-Updater", "dolphin-emu-nogui", "new-program"):
        if (install / name).exists() and mode(name) & 0o111 != 0o111:
            problems.append(f"cannot be started (mode {mode(name):o}): {name}")
    if (install / "new-notes.txt").exists() and mode("new-notes.txt") & 0o111:
        problems.append("new-notes.txt was made a program")
    backup = install / (changed_by_player + ".bak")
    if not backup.is_file() or not backup.read_bytes().endswith(b"; mine\n"):
        problems.append(f"the player's {changed_by_player} was not kept as .bak")
    left = [p.name for p in install.rglob("*.subspace-new")]
    if left:
        problems.append(f"left behind: {left}")
    for _ in range(50):
        if marker.exists():
            break
        threading.Event().wait(0.1)
    else:
        problems.append("the program to start again was not started")

    if problems:
        print("UPDATE TEST FAILED")
        for line in problems:
            print("  " + line)
        sys.exit(1)
    print(f"update test passed: {len(new)} files as published, 1 removed, the updater and a "
          "loaded Qt library replaced while running, modes right, restart seen")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "patch-source":
        patch_source(sys.argv[2])
    elif len(sys.argv) == 3 and sys.argv[1] == "check-clean":
        check_clean(sys.argv[2])
    elif len(sys.argv) == 5 and sys.argv[1] == "run":
        run(*sys.argv[2:])
    else:
        sys.exit(__doc__)
