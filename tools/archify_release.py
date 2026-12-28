#!/usr/bin/env python3
"""Build the Archify page for the current tree and, with --publish, put it on gh-pages.

libclang does not use the ARM GCC built-in include path, so the compile
database is given the newlib and GCC headers before analysis. Without that,
the SDR and app sources fail on math.h and the page only sees the vendor HAL.

Archify itself is not in this repo. Set ARCHIFY_BIN to bin/archify.mjs.
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FW = ROOT / "firmware" / "x6200_bb_fw"
DB = FW / "build" / "Release" / "compile_commands.json"


def arm_includes():
    gcc = shutil.which("arm-none-eabi-gcc")
    if not gcc:
        sys.exit("arm-none-eabi-gcc is not installed")
    sysroot = subprocess.check_output([gcc, "-print-sysroot"], text=True).strip()
    gccinc = subprocess.check_output([gcc, "-print-file-name=include"], text=True).strip()
    return [str(Path(sysroot) / "include"), gccinc]


def compile_db():
    if not DB.is_file():
        subprocess.check_call(["cmake", "--preset", "Release"], cwd=FW)
    data = json.loads(DB.read_text())
    extra = []
    for inc in arm_includes():
        extra.append(f" -isystem {inc}")
    suffix = "".join(extra)
    for entry in data:
        entry["command"] = entry["command"] + suffix
    out = Path(tempfile.mkdtemp(prefix="archify-cdb-")) / "compile_commands.json"
    out.write_text(json.dumps(data))
    return out


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--publish", action="store_true", help="push the page to the gh-pages branch")
    args = parser.parse_args()
    archify = os.environ.get("ARCHIFY_BIN", str(Path.home() / ".claude/skills/archify/bin/archify.mjs"))
    if not Path(archify).is_file():
        sys.exit(f"Archify not found at {archify}")
    database = compile_db()
    config = database.parent / "archify.config.json"
    config.write_text(json.dumps({"cpp": {"compileCommands": str(database)}}))
    page = Path(tempfile.mkdtemp(prefix="archify-page-"))
    env = os.environ.copy()
    env.setdefault("ARCHIFY_LIBCLANG", "/usr/lib/libclang.so")
    subprocess.check_call(
        ["node", archify, "code-analysis", "prepare", str(ROOT),
         "--language", "c", "--config", str(config), "--locale", "en", "--out", str(page)],
        env=env,
    )
    html = page / "analysis" / "repo.analysis.html"
    print(html)
    if not args.publish:
        return
    work = Path(tempfile.mkdtemp(prefix="archify-gh-"))
    subprocess.check_call(["git", "clone", "--branch", "gh-pages", "--single-branch",
                           "https://github.com/Guru-RF/X6200-Baseband.git", str(work)])
    shutil.copyfile(html, work / "index.html")
    subprocess.check_call(["git", "add", "index.html"], cwd=work)
    subprocess.check_call(["git", "commit", "-m", "Architecture of the current release"], cwd=work)
    subprocess.check_call(["git", "push"], cwd=work)


if __name__ == "__main__":
    main()
