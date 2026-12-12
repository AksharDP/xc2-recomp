"""Run the Blade Special rate patch against synthetic battle steps without game files."""
from pathlib import Path
import struct
import sys
import unittest

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
from unicorn.arm64_const import UC_ARM64_REG_S0, UC_ARM64_REG_S1, UC_ARM64_REG_S8

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'recomp'))
import patches


def bits(value):
    return struct.unpack('<I', struct.pack('<f', value))[0]


class ChallengeRate(unittest.TestCase):
    def test_preserves_battle_speed(self):
        base = 0x100000
        table = patches.load(ROOT / 'recomp/patches-v301.txt', [('main', base, 0x2000000)])
        pc = base + 0x1d0c4
        [(index, words)] = table.for_module('main', base)[pc]
        self.assertEqual(table.sets[index][0], 'xc2qte')
        code = struct.pack(f'<{len(words)}I', *words)
        cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        cpu.mem_map(pc & ~4095, 4096)
        cpu.mem_map(table.page, 4096)
        cpu.mem_write(pc, code)
        for fps in (15, 30, 59.94, 60, 120, 144, 360):
            cpu.mem_write(table.page + 0x4c, struct.pack('<f', 30 / fps))
            for speed in (0, 0.125, 0.5, 1, 1.5):
                with self.subTest(fps=fps, speed=speed):
                    cpu.reg_write(UC_ARM64_REG_S0, bits(speed / fps))
                    cpu.reg_write(UC_ARM64_REG_S1, bits(30))
                    cpu.emu_start(pc, pc + len(code))
                    rate = struct.unpack('<f', struct.pack('<I', cpu.reg_read(UC_ARM64_REG_S8)))[0]
                    self.assertAlmostEqual(rate, speed, places=6)


if __name__ == '__main__':
    unittest.main()
