"""Headless Linux regression for the optional ray-query pass. Set VMA_INCLUDE to the vk_mem_alloc.h directory."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compile-only", action="store_true", help="Create both Vulkan pipelines without submitting GPU work")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        obj = Path(tmp) / "vma.o"
        exe = Path(tmp) / "rtao"
        inc = ["-Iruntime", "-I" + os.getenv("VMA_INCLUDE", "/usr/include/vma")]
        subprocess.run(["clang++", "-Wno-nullability-completeness", *inc, "-c", "runtime/vk_vma.cpp", "-o", obj], cwd=ROOT, check=True)
        subprocess.run(["clang", *inc, "-O1", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                        "tests/rtao_probe.c", obj, "-lvulkan", "-lstdc++", "-lm", "-o", exe], cwd=ROOT, check=True)
        # The probe explicitly requires the validation layer at instance creation.
        env = dict(os.environ, VK_LAYER_VALIDATE_SYNC="1")
        run = subprocess.run([exe, "--compile-only"] if args.compile_only else [exe], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=90)
        print(run.stdout, end="")
        if "VUID-" in run.stdout or "Validation Error" in run.stdout or "SYNC-HAZARD" in run.stdout:
            return 1
        if run.returncode == 77:
            print("Skipped rendering on a device without required Vulkan features")
        return run.returncode


if __name__ == "__main__":
    raise SystemExit(main())
