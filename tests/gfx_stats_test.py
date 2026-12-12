"""Check the real graphics summary reads the translator's failure count, without game files or a GPU."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
FIXTURE = r'''
#include <stdio.h>
#include <stdlib.h>
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
static uint64_t failures;
uint64_t gfx_shader_failures(void) { return failures; }
// COFF keeps the backend table with this translation unit. These callbacks must not run in a summary query.
const GfxBackend gfx_vulkan_backend = {0};
const RtConfig *rt_config(void) { abort(); }
const GfxBackend *rec_wrap(const GfxBackend *b) { (void)b; abort(); }
const pool_t *nvn_pool_find(uint64_t a, uint64_t n) { (void)a; (void)n; abort(); }
uint64_t kern_now_ns(void) { abort(); }
_Noreturn void rt_fatal(const char *fmt, ...) { (void)fmt; abort(); }
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    failures = strtoull(argv[1], NULL, 0);
    GfxStats stats = gfx_stats();
    printf("producer %llu summary %llu\n", (unsigned long long)failures,
           (unsigned long long)stats.shader_failures);
    return stats.shader_failures != failures;
}
'''


class GraphicsStatsTest(unittest.TestCase):
    def test_translator_failures_reach_the_summary(self):
        default = r'C:\msys64\ucrt64\bin\clang.exe' if os.name == 'nt' else 'clang'
        cc = shutil.which(os.environ.get('CC', default))
        if not cc:
            self.skipTest('Clang required')
        with tempfile.TemporaryDirectory(prefix='xc2 stats ') as tmp:
            tmp = Path(tmp)
            fixture, exe = tmp/'fixture.c', tmp/('stats.exe' if os.name == 'nt' else 'stats')
            fixture.write_text(FIXTURE)
            source = os.environ.get('GFX_STATS_SOURCE', str(ROOT/'runtime/gfx_null.c'))
            built = subprocess.run([cc, '-O2', '-march=x86-64', '-ffunction-sections', '-fdata-sections',
                                    '-fuse-ld=lld', '-Wl,--gc-sections', '-I', str(ROOT/'runtime'),
                                    str(fixture), source, '-o', str(exe), *([] if os.name == 'nt' else ['-lm'])],
                                   capture_output=True, text=True, timeout=60)
            self.assertEqual(built.returncode, 0, built.stdout+built.stderr)
            for count in (0, 1, 7, (1 << 32) + 5):
                with self.subTest(failures=count):
                    run = subprocess.run([str(exe), str(count)], capture_output=True, text=True, timeout=10)
                    self.assertEqual(run.returncode, 0, run.stdout+run.stderr)


if __name__ == '__main__':
    unittest.main()
