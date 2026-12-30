"""Linux headless allocation recovery tests. Set VMA_INCLUDE to the vk_mem_alloc.h directory."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    flags = ["-Iruntime", "-I" + os.getenv("VMA_INCLUDE", "/usr/include/vma"), "-O1",
             "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections"]
    with tempfile.TemporaryDirectory() as tmp:
        for case in ("commit", "texture", "resolve", "headroom", "recording"):
            exe = Path(tmp) / case
            sources = [f"tests/{case}_pressure.c"]
            # The texture and resolve fixtures supply their own mutex functions.
            if case == "commit":
                sources += ["runtime/platform/linux.c"]
            subprocess.run(["clang", *flags, *sources, "-lm", "-pthread", "-o", exe], cwd=ROOT, check=True)
            subprocess.run([exe], check=True, timeout=15)


if __name__ == "__main__":
    main()
