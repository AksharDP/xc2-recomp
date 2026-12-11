"""Run actual speculative allocation and release branches without a GPU."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class HeadroomIntegrationTest(unittest.TestCase):
    def test_pressure_drops_anchor_without_allocating(self):
        cc = shutil.which(os.environ.get('CC','C:/msys64/ucrt64/bin/clang.exe' if os.name=='nt' else 'clang'))
        self.assertIsNotNone(cc,'Clang required')
        inc = Path(cc).parent.parent/'include'
        vma = Path(os.environ.get('VMA_INCLUDE_DIR',str(inc/'vma' if os.name=='nt' else Path('/usr/include'))))
        vulkan = Path(os.environ.get('VULKAN_INCLUDE_DIR', str(inc if os.name == 'nt' else Path('/usr/include'))))
        self.assertTrue((vma / 'vk_mem_alloc.h').is_file(), 'VMA headers required')
        self.assertTrue((vulkan / 'vulkan/vulkan.h').is_file(), 'Vulkan headers required')
        build = ROOT/'build'; build.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='headroom-integration-',dir=build) as tmp:
            exe=Path(tmp)/'fixture.exe'
            cmd=[cc,'-std=gnu17','-O2','-ffunction-sections','-fdata-sections','-fno-unwind-tables',
                 '-fno-asynchronous-unwind-tables','-I',str(ROOT/'runtime'),'-I',str(vma),'-I',str(vulkan),
                 str(ROOT/'tests/headroom_integration_fixture.c'),'-Wl,--gc-sections','-o',str(exe)]
            r=subprocess.run(cmd,capture_output=True,text=True,timeout=60)
            self.assertEqual(r.returncode,0,r.stdout+r.stderr)
            r=subprocess.run([str(exe)],capture_output=True,text=True,timeout=10)
            self.assertEqual(r.returncode,0,r.stdout+r.stderr)


if __name__=='__main__': unittest.main()
