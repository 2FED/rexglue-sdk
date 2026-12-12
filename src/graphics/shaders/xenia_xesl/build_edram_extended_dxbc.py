#!/usr/bin/env python3
"""MCLA-R l122 extended EDRAM: the shader build for the resolve shaders.

Sources: gpu/shaders and ui/shaders/xesl.xesli are Xenia's XeSL sources at
xenia-project/xenia cbbaae8ead58c5d578ea3150d99c6ea22d0bd959 (2026-01-04), the
commit whose DXBC headers equal every header in ../bytecode/d3d12_5_1 except
our own resolve_downscale_cs.h (byte arrays compared), BSD-3-Clause, see
LICENSE next to this file. The extended-EDRAM change is a port of Xenia Canary
4ae7c9f538a1e0dc758be29d1d8f8df69e47cb37 ("[GPU] Extended 40MB EDRAM path"):
edram.xesli `bool wrap` -> `uint wrap_tiles`, resolve.xesli decodes the base
bit 11 and the period only under XE_EDRAM_EXTENDED.

The recipe is Xenia's own (xenia-build at cbbaae8, `buildshaders`):
  fxc /D SHADING_LANGUAGE_HLSL_XE=1 /Fh <out>.h /T cs_5_1 /Vn <id> /nologo <src>
with the highest Windows 10/11 SDK fxc.exe (FXC 10.1; verified with
10.0.26100.0 x64), plus /D XE_EDRAM_EXTENDED=1 for the extended set.

Modes:
  verify-standard  compile the 25 affected shaders WITHOUT the define into a
                   temporary folder and compare their byte arrays with the
                   checked-in ../bytecode/d3d12_5_1 headers (must all match:
                   proves the edited sources are neutral in standard mode).
  extended         compile the 22 resolve shaders WITH the define into
                   ../bytecode/d3d12_5_1_edram_extended (the host depth store
                   shaders never wrap and are not rebuilt) and print SHA-256
                   of each produced header.

Usage: python -I build_edram_extended_dxbc.py verify-standard|extended
       [--fxc PATH]
Run only when the PC is idle (private/tools/wait-for-idle-pc.ps1 -Check).
"""

import argparse
import glob
import hashlib
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SRC_DIR = os.path.join(HERE, "gpu", "shaders")
DEFAULT_BYTECODE_DIR = os.path.join(HERE, "..", "bytecode", "d3d12_5_1")
EXTENDED_BYTECODE_DIR = os.path.join(HERE, "..", "bytecode",
                                     "d3d12_5_1_edram_extended")

RESOLVE_SHADERS = [
    "resolve_clear_32bpp", "resolve_clear_32bpp_scaled",
    "resolve_clear_64bpp", "resolve_clear_64bpp_scaled",
    "resolve_fast_32bpp_1x2xmsaa", "resolve_fast_32bpp_1x2xmsaa_scaled",
    "resolve_fast_32bpp_4xmsaa", "resolve_fast_32bpp_4xmsaa_scaled",
    "resolve_fast_64bpp_1x2xmsaa", "resolve_fast_64bpp_1x2xmsaa_scaled",
    "resolve_fast_64bpp_4xmsaa", "resolve_fast_64bpp_4xmsaa_scaled",
    "resolve_full_8bpp", "resolve_full_8bpp_scaled",
    "resolve_full_16bpp", "resolve_full_16bpp_scaled",
    "resolve_full_32bpp", "resolve_full_32bpp_scaled",
    "resolve_full_64bpp", "resolve_full_64bpp_scaled",
    "resolve_full_128bpp", "resolve_full_128bpp_scaled",
]
HOST_DEPTH_STORE_SHADERS = [
    "host_depth_store_1xmsaa", "host_depth_store_2xmsaa",
    "host_depth_store_4xmsaa",
]


def find_fxc():
    program_files = (os.environ.get("ProgramFiles(x86)") or
                     os.environ.get("ProgramFiles"))
    if not program_files:
        return None
    paths = glob.glob(os.path.join(program_files, "Windows Kits", "10", "bin",
                                   "*", "x64", "fxc.exe"))
    paths.sort()
    return paths[-1] if paths else None


def compile_cs(fxc, name, out_path, extended):
    identifier = name + "_cs"
    args = [fxc, "/D", "SHADING_LANGUAGE_HLSL_XE=1"]
    if extended:
        args += ["/D", "XE_EDRAM_EXTENDED=1"]
    args += ["/Fh", out_path, "/T", "cs_5_1", "/Vn", identifier, "/nologo",
             os.path.join(SRC_DIR, name + ".cs.xesl")]
    result = subprocess.run(args, stdout=subprocess.DEVNULL,
                            stderr=subprocess.PIPE)
    if result.returncode != 0:
        sys.stderr.write(result.stderr.decode(errors="replace"))
        raise SystemExit("ERROR: fxc failed for " + name)


def header_bytes(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    match = re.search(r"const BYTE \w+\[\]\s*=\s*\{(.*?)\};", text, re.S)
    if not match:
        raise SystemExit("ERROR: no BYTE array in " + path)
    return bytes(int(x) for x in re.findall(r"\d+", match.group(1)))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("mode", choices=["verify-standard", "extended"])
    parser.add_argument("--fxc", default=None)
    options = parser.parse_args()
    fxc = options.fxc or find_fxc()
    if not fxc or not os.path.exists(fxc):
        raise SystemExit("ERROR: fxc.exe not found (pass --fxc)")
    print("fxc:", fxc)

    if options.mode == "verify-standard":
        mismatches = 0
        with tempfile.TemporaryDirectory() as temp_dir:
            for name in RESOLVE_SHADERS + HOST_DEPTH_STORE_SHADERS:
                out_path = os.path.join(temp_dir, name + "_cs.h")
                compile_cs(fxc, name, out_path, False)
                checked_in = os.path.join(DEFAULT_BYTECODE_DIR, name + "_cs.h")
                same = header_bytes(out_path) == header_bytes(checked_in)
                print(("SAME " if same else "DIFF ") + name + "_cs.h")
                mismatches += 0 if same else 1
        print("standard verify: {} of {} identical".format(
            len(RESOLVE_SHADERS) + len(HOST_DEPTH_STORE_SHADERS) - mismatches,
            len(RESOLVE_SHADERS) + len(HOST_DEPTH_STORE_SHADERS)))
        return 1 if mismatches else 0

    os.makedirs(EXTENDED_BYTECODE_DIR, exist_ok=True)
    for name in RESOLVE_SHADERS:
        out_path = os.path.join(EXTENDED_BYTECODE_DIR, name + "_cs.h")
        compile_cs(fxc, name, out_path, True)
        with open(out_path, "rb") as f:
            digest = hashlib.sha256(f.read()).hexdigest()
        print(digest, name + "_cs.h")
    return 0


if __name__ == "__main__":
    sys.exit(main())
