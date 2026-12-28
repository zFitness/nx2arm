import struct
import unittest
import capstone
from nxnative.dm.tools import nso_asm

class TestPatchNsoLargeText(unittest.TestCase):
    def test_direct_branch_within_128mb(self):
        insn = nso_asm.B(0x1000, 0x7ff0000)
        md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
        md.detail = True
        res = list(md.disasm(struct.pack("<I", insn), 0x1000))
        self.assertEqual(len(res), 1)
        self.assertEqual(res[0].mnemonic, "b")
        self.assertEqual(res[0].operands[0].imm, 0x7ff0000)

    def test_island_two_hop_reaches_over_128mb(self):
        frm = 0x0a000000
        island = 0x05000000
        target = -0x780000
        hop1 = nso_asm.B(frm, island)
        hop2 = nso_asm.B(island, target)
        md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
        md.detail = True
        d1 = list(md.disasm(struct.pack("<I", hop1), frm))[0]
        d2 = list(md.disasm(struct.pack("<I", hop2), island))[0]
        self.assertEqual(d1.operands[0].imm, island)
        self.assertEqual(d2.operands[0].imm, target)

if __name__ == "__main__":
    unittest.main()
