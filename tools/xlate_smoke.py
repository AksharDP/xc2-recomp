"""Smoke test for build/xlate/xc2_xlate(.exe): no game files needed.

Sends one hand-assembled Maxwell fragment shader (writes the constant colour 1.0, 0.5, 0.25, 1.0 to render target 0)
through --serve, checks the reply, validates the SPIR-V with spirv-val, then sends a malformed line and checks the
service survives and still answers. Then sends the conditional-assignment shader of conditional_code (colour.r is
1.0 only when 0 <= c[3][0]: patch 0011 keeps that conditional outside debug mode, where BranchElimination used to
drop it) and checks the SPIR-V still has an OpBranchConditional in both modes.

  python tools/xlate_smoke.py
"""

import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EXE = ROOT / "build" / "xlate" / ("xc2_xlate.exe" if os.name == "nt" else "xc2_xlate")
SPIRV_VAL = (Path(r"C:\msys64\ucrt64\bin\spirv-val.exe") if os.name == "nt"
             else Path(shutil.which("spirv-val") or "/usr/bin/spirv-val"))

PT = 7 << 16  # predicate "always"


def mov32i(dest: int, value: float) -> int:
    imm = struct.unpack("<I", struct.pack("<f", value))[0]
    return 0x0100000000000000 | (imm << 20) | (0xF << 12) | PT | dest


EXIT = 0xE30000000000000F | PT
SCHED = 0x001F8000FC0007E0  # scheduling control word; the decoder skips it


def fragment_code() -> bytes:
    header = [0] * 20
    header[0] = 2 | (3 << 5) | (5 << 10)  # SPH type 2, version 3, stage fragment
    header[18] = 0xF  # OMAP: render target 0, components xyzw
    words = [SCHED, mov32i(0, 1.0), mov32i(1, 0.5), mov32i(2, 0.25),
             SCHED, mov32i(3, 1.0), EXIT, 0]
    return struct.pack("<20I", *header) + struct.pack(f"<{len(words)}Q", *words)


NOP = 0x50B0000000070F00


def _ssy(addr: int, target: int) -> int:
    return 0xE29 << 52 | ((target - addr - 8) & 0xFFFFFF) << 20 | PT


def _sync(pred: int = 7, inv: bool = False) -> int:
    return 0x1E1F << 51 | (1 << 19 if inv else 0) | pred << 16 | 0xF


def conditional_code() -> bytes:
    # Hand-encoded pattern from circerio's MIT repro (XC2-Recomp-Contributions, translator/branch-phi); instruction
    # encodings are facts from Ryujinx's Decoders/InstTable.cs. R0 starts 0.0; P0 = (0 <= c[3][0]); the sync pair
    # makes R0 = 1.0 conditional on P0, so colour.r = c[3][0] >= 0 ? 1.0 : 0.0.
    fsetp = 0x4BB << 52 | 3 << 48 | 7 << 39 | 3 << 34 | 0 << 20 | PT | 255 << 8 | 0 << 3 | 7  # FSETP.LE.AND P0, PT, RZ, c[3][0], PT
    exit_ = 0xE30 << 52 | PT | 0xF
    bra_self = 0xE24 << 52 | ((0x70 - 0x70 - 8) & 0xFFFFFF) << 20 | PT | 0xF
    code = {
        0x08: mov32i(0, 0.0), 0x10: mov32i(1, 0.0), 0x18: mov32i(2, 0.0),
        0x28: mov32i(3, 1.0), 0x30: fsetp, 0x38: _ssy(0x38, 0x68),
        0x48: _sync(0, inv=True), 0x50: mov32i(0, 1.0), 0x58: _sync(),
        0x68: exit_, 0x70: bra_self,
    }
    header = [0] * 20
    header[0] = 2 | (3 << 5) | (5 << 10) | 3 << 17  # SPH type 2, version 3, stage fragment, SASS version 3
    header[18] = 0xF
    words = [code.get(addr, 0 if addr & 0x1F == 0 else NOP) for addr in range(0, 0x80, 8)]
    return struct.pack("<20I", *header) + struct.pack(f"<{len(words)}Q", *words)


def branch_conditionals(data: bytes) -> int:
    words = struct.unpack(f"<{len(data) // 4}I", data[:len(data) // 4 * 4])
    i, n = 5, 0
    while i < len(words):
        wc, op = words[i] >> 16, words[i] & 0xFFFF
        if wc == 0:
            break
        if op == 250:  # OpBranchConditional
            n += 1
        i += wc
    return n


def main() -> int:
    if not EXE.is_file():
        print(f"missing {EXE}; run tools/build_xlate.py", file=sys.stderr)
        return 2
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        code = tmp / "ps.bin"
        code.write_bytes(fragment_code())
        out = tmp / "out"
        job = {"key": "const_ps", "stage": "ps", "code": str(code), "debug": False, "fout": {"0": "float"}}
        lines = [
            json.dumps({"job": job, "out": str(out)}),
            "this is not json",
            json.dumps({"job": dict(job, key="again"), "out": str(out)}),
        ]
        r = subprocess.run([str(EXE), "--serve"], input="\n".join(lines) + "\n", capture_output=True, text=True, timeout=60)
        replies = r.stdout.splitlines()
        print("replies:", replies)
        if len(replies) != 3 or replies[0] != "ok const_ps" or not replies[1].startswith("fail ") or replies[2] != "ok again":
            print("unexpected replies; stderr:", r.stderr, file=sys.stderr)
            return 1
        spv = out / "const_ps.spv"
        data = spv.read_bytes()
        if len(data) < 20 or struct.unpack("<I", data[:4])[0] != 0x07230203:
            print("reply is not SPIR-V", file=sys.stderr)
            return 1
        v = subprocess.run([str(SPIRV_VAL), "--target-env", "vulkan1.3", str(spv)], capture_output=True, text=True)
        print(f"spirv-val exit {v.returncode} ({len(data)} bytes) {v.stdout}{v.stderr}")
        if v.returncode:
            return v.returncode
        cond = tmp / "cond.bin"
        cond.write_bytes(conditional_code())
        lines = [json.dumps({"job": {"key": k, "stage": "ps", "code": str(cond), "debug": d, "fout": {"0": "float"}}, "out": str(out)})
                 for k, d in (("cond_ps", False), ("cond_ps_debug", True))]
        r = subprocess.run([str(EXE), "--serve"], input="\n".join(lines) + "\n", capture_output=True, text=True, timeout=60)
        if r.stdout.splitlines() != ["ok cond_ps", "ok cond_ps_debug"]:
            print("unexpected conditional replies; stderr:", r.stderr, file=sys.stderr)
            return 1
        for key in ("cond_ps", "cond_ps_debug"):
            spv = out / f"{key}.spv"
            n = branch_conditionals(spv.read_bytes())
            v = subprocess.run([str(SPIRV_VAL), "--target-env", "vulkan1.3", str(spv)], capture_output=True, text=True)
            print(f"{key}: {n} OpBranchConditional, spirv-val exit {v.returncode}")
            if v.returncode or n < 1:
                print(f"{key} lost its conditional branch (issue #74)", file=sys.stderr)
                return 1
        return 0


if __name__ == "__main__":
    sys.exit(main())
