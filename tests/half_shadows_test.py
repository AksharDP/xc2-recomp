"""Check the constructor and scene update agree without requiring game files."""
from pathlib import Path
import struct
import sys
import unittest

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
from unicorn.arm64_const import UC_ARM64_REG_S0, UC_ARM64_REG_W8, UC_ARM64_REG_W9

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'recomp'))
import patches


class HalfShadows(unittest.TestCase):
    def test_requested_size_matches_initial_allocation(self):
        base = 0x100000
        table = patches.load(ROOT / 'recomp/patches-v301.txt', [('main', base, 0x2000000)])
        sites = table.for_module('main', base)
        cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        init, update = base + 0x7a1d10, base + 0x7894ec
        for pc in (init, update):
            [(index, words)] = sites[pc]
            self.assertEqual(table.sets[index], ('xc2halfshadow', 'XC2_HALF_SHADOWS', 0))
            cpu.mem_map(pc & ~4095, 4096)
            cpu.mem_write(pc, struct.pack('<I', *words))
        cpu.emu_start(init, init + 4)
        initial = cpu.reg_read(UC_ARM64_REG_W9)
        self.assertEqual(initial, 512)
        for scale in (1, 2, 3, 4, 6, 8):
            cpu.reg_write(UC_ARM64_REG_S0, struct.unpack('<I', struct.pack('<f', scale))[0])
            cpu.emu_start(update, update + 4)
            self.assertEqual(cpu.reg_read(UC_ARM64_REG_W8), scale * 128)
            if scale == 4:
                self.assertEqual(cpu.reg_read(UC_ARM64_REG_W8), initial)


if __name__ == '__main__':
    unittest.main()
