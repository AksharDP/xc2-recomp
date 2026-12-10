"""Physical RAM admission decisions for optional GPU allocations, on native C."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
FIXTURE = r'''
#include <stdio.h>
#include "vk_headroom_policy.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"failed line %d\n",__LINE__); return 1; } } while (0)
int main(void) {
    const uint64_t block = 256ull << 20;
    CHECK(!vk_headroom_system_room(3000,4096,block));
    CHECK(vk_headroom_system_room(2560,4096,block));
    CHECK(!vk_headroom_system_room(2561,4096,block));
    CHECK(vk_headroom_system_room(8192,16384,block));
    CHECK(!vk_headroom_system_room(14000,16384,block));
    CHECK(!vk_headroom_system_room(-1,4096,block));
    CHECK(!vk_headroom_system_room(1,-1,block));
    CHECK(!vk_headroom_system_room(4097,4096,block));
    CHECK(!vk_headroom_system_room(0,0,block));
    CHECK(!vk_headroom_system_room(NAN,4096,block));
    CHECK(!vk_headroom_system_room(0,INFINITY,block));
    CHECK(!vk_headroom_system_room(0,4096,UINT64_MAX));
    // One admitted block exhausts room for another memory type in this check.
    float used = 2500;
    CHECK(vk_headroom_system_room(used,4096,block));
    used += block / 1048576.0f;
    CHECK(!vk_headroom_system_room(used,4096,block));
    // Recovery after external memory pressure subsides.
    CHECK(vk_headroom_system_room(2000,4096,block));
    return 0;
}
'''


class HeadroomPolicyTest(unittest.TestCase):
    def test_memory_pressure_and_unknown_readings(self):
        cc = shutil.which(os.environ.get('CC', 'C:/msys64/ucrt64/bin/clang.exe' if os.name == 'nt' else 'clang'))
        self.assertIsNotNone(cc, 'Clang required')
        build = ROOT / 'build'
        build.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='headroom-', dir=build) as tmp:
            src, exe = Path(tmp)/'fixture.c', Path(tmp)/'fixture.exe'
            src.write_text(FIXTURE)
            subprocess.run([cc,'-std=c17','-O2','-Wall','-Wextra','-Werror','-I',str(ROOT/'runtime'),
                            str(src),'-o',str(exe)],check=True,capture_output=True,text=True,timeout=60)
            subprocess.run([str(exe)],check=True,capture_output=True,text=True,timeout=10)


if __name__ == '__main__':
    unittest.main()
