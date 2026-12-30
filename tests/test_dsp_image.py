"""#43: the TAS3108 boot images in all flavours parse with valid checksums and rebuild bit identical."""
import glob
import os
import re
import sys
import random
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
import dsp_image  # noqa: E402
import tas3108_dis  # noqa: E402
import tas3108_flow  # noqa: E402
import c51_dis  # noqa: E402
import tas3108_asm  # noqa: E402
import tas3108_sim  # noqa: E402
import tas3108_opt  # noqa: E402


class DspImageTest(unittest.TestCase):
    def test_all_flavours(self):
        headers = sorted(glob.glob(os.path.join(HERE, "..", "src", "flavours", "*", "flavour_data.h")))
        self.assertTrue(headers)
        n = 0
        for h in headers:
            for p in (1, 2):
                img = dsp_image.extract(h, p)
                blocks, rest, errors = dsp_image.check(img)
                self.assertEqual(errors, [], (h, p))
                self.assertTrue(blocks[-1].terminator, (h, p))
                self.assertEqual(rest, bytes(8), (h, p))
                mems = {b.mem for b in blocks if not b.terminator}
                self.assertTrue({0, 1, 2, 3, 4} <= mems, (h, p))
                n += 1
        self.assertEqual(n, 2 * len(headers))

    def test_register_tables(self):
        """Every register the MCU firmware writes (biquads, input and output volume) is a
        coefficient entry of the matching length in the subaddress table of the program the
        core runs (core 1: dsp_1_code, cores 2 and 3: dsp_2_code)."""
        headers = sorted(glob.glob(os.path.join(HERE, "..", "src", "flavours", "*", "flavour_data.h")))
        for h in headers:
            t = open(h).read()
            regs = {p: dsp_image.regmap(dsp_image.parse(dsp_image.extract(h, p))[0]) for p in (1, 2)}

            def table(name):
                m = re.search(r"BAS_DATA_TABLE\(%s, \d+\) = \{(.*?)\};" % name, t, re.S)
                return [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", m.group(1))] if m else []

            def check(core, reg, length, what):
                s, addr, n, kind = regs[1 if core == 1 else 2][reg]
                self.assertEqual((kind, n), (1, length), (h, what, core, hex(reg)))

            n = 0
            for core, reg in zip(table("data_flow_dsp_bq_core")[1:], table("data_flow_dsp_bq_reg")[1:]):
                check(core, reg, 20, "biquad")
                n += 1
            self.assertGreater(n, 300, h)
            for reg in table("data_flow_dsp_input_vol_reg")[1:]:
                check(1, reg, 4, "input volume")
            for core, reg in zip(table("data_flow_dsp_output_vol_dsp")[1:], table("data_flow_dsp_output_vol_reg")[1:]):
                check(core, reg, 4, "output volume")

    def test_disassembler(self):
        """All DSP programs decode with the SLEU067A tables; the only unknown field is ALU2 0x4F.
        Every program starts with JMP to the SAP block (ST(DI,DATA,0..7), outputs DO1..DO8)."""
        headers = sorted(glob.glob(os.path.join(HERE, "..", "src", "flavours", "*", "flavour_data.h")))
        for h in headers:
            for p in (1, 2):
                blocks = dsp_image.parse(dsp_image.extract(h, p))[0]
                prog = tas3108_dis.program(blocks)
                lines, unknown = [], set()
                for w in prog:
                    text, u = tas3108_dis.disasm(w)
                    lines.append(text)
                    unknown.update(u)
                self.assertLessEqual(unknown, {"ALU2=0x4f"}, (h, p))
                self.assertEqual(lines[0], "JMP | NOP | NOP | NOP | PCADDR(0x00c)", (h, p))
                block = "\n".join(lines[0x0C:0x16])
                for n in range(8):
                    self.assertIn(f"ST(DI,DATA,D_{n:03X})", block, (h, p))
                    self.assertIn(f"CLP32,DO{n + 1})", block, (h, p))

    def test_flow(self):
        """The signal flow analysis reaches every biquad, volume and inversion register the MCU
        firmware writes. V40-96ELN program 2: four chains in1..in4 -> delay -> output volume."""
        headers = sorted(glob.glob(os.path.join(HERE, "..", "src", "flavours", "*", "flavour_data.h")))
        for h in headers:
            t = open(h).read()

            def table(name):
                m = re.search(r"BAS_DATA_TABLE\(%s, \d+\) = \{(.*?)\};" % name, t, re.S)
                return [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", m.group(1))][1:] if m else []

            want = {1: set(), 2: set()}
            for core, reg in zip(table("data_flow_dsp_bq_core"), table("data_flow_dsp_bq_reg")):
                want[1 if core == 1 else 2].add(f"s{reg:02X}")
            want[1] |= {f"s{r:02X}" for r in table("data_flow_dsp_input_vol_reg")}
            for kind in ("output_vol", "output_inv"):
                for core, reg in zip(table(f"data_flow_dsp_{kind}_dsp"), table(f"data_flow_dsp_{kind}_reg")):
                    want[1 if core == 1 else 2].add(f"s{reg:02X}")
            for p in (1, 2):
                f = tas3108_flow.Flow(dsp_image.parse(dsp_image.extract(h, p))[0])
                self.assertEqual(want[p] - f.subaddresses(), set(), (h, p))
        h = os.path.join(HERE, "..", "src", "flavours", "V40-96ELN", "flavour_data.h")
        rows = tas3108_flow.Flow(dsp_image.parse(dsp_image.extract(h, 2))[0]).lines()
        self.assertIn(("D_01C", "in1", "1F-28"), rows)
        self.assertIn(("D_1BE", "dly16", "FA"), rows)
        self.assertIn(("DO1", "~D_1BE", ""), rows)

    def test_mixer_commands(self):
        """mixer.C.G of the MCU firmware (data_flow_mix_cmd2array -> storage index b, written in
        4-word registers from data_flow_mix_dsp_reg) addresses one mixer output per channel C and
        one signal per gain G in the DSP program of core 1. i2c_wbuffer sends the buffer
        backwards, so word w of a register lands at coefficient word 3 - w."""
        headers = sorted(glob.glob(os.path.join(HERE, "..", "src", "flavours", "*", "flavour_data.h")))
        for h in headers:
            t = open(h).read()

            def table(name):
                m = re.search(r"BAS_DATA_TABLE\(%s, \d+\) = \{(.*?)\};" % name, t, re.S)
                return [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", m.group(1))]

            blocks = dsp_image.parse(dsp_image.extract(h, 1))[0]
            regs = dsp_image.regmap(blocks)
            mixregs = table("data_flow_mix_dsp_reg")[1:]
            f = tas3108_flow.Flow(blocks)
            use = {}  # coefficient address -> (output word, signal)
            for a in f.wires:
                for sig, c in f.terms(a):
                    use.setdefault(c, set()).add((a, sig))
            c2a = table("data_flow_mix_cmd2array")
            per_c, per_g = {}, {}
            for i, b in enumerate(c2a[1:]):
                if b in (0, 0xFF):
                    continue
                c, g = i // 10 + 1, i % 10 + 1
                w = b - 1
                coef = regs[mixregs[w // 4]][1] + 3 - w % 4
                self.assertIn(coef, use, (h, c, g))
                self.assertEqual(len(use[coef]), 1, (h, c, g))
                out, sig = next(iter(use[coef]))
                if g <= 8:
                    per_c.setdefault(c, set()).add(out)
                    per_g.setdefault(g, set()).add(sig)
            for c, outs in per_c.items():
                self.assertEqual(len(outs), 1, (h, c, outs))
            for g, sigs in per_g.items():
                self.assertEqual(len(sigs), 1, (h, g, sigs))
            self.assertGreaterEqual(len(per_c), 8, h)

    def test_8051(self):
        """The 8051 program dispatches the subaddress kinds through a table of read/write handlers;
        all handlers and the code reachable from them and the vectors decode without invalid
        opcodes. Unused subaddresses (kind 0) read through the default handler."""
        headers = sorted(glob.glob(os.path.join(HERE, "..", "src", "flavours", "*", "flavour_data.h")))
        for h in headers:
            for p in (1, 2):
                m = dsp_image.c51(dsp_image.parse(dsp_image.extract(h, p))[0])
                self.assertIsNotNone(c51_dis.handler_table(m), (h, p))
                kinds = {k for _, _, _, k in dsp_image.regmap(dsp_image.parse(dsp_image.extract(h, p))[0])}
                hs = c51_dis.handlers(m, kinds)
                entries = [v for v in c51_dis.VECTORS if m[v]] + [a for rw in hs.values() for a in rw]
                for a in entries:
                    self.assertLess(a, 0x2B00, (h, p, hex(a)))
                code, _ = c51_dis.disassemble(m, entries)
                bad = [hex(pc) for pc, (_, text) in code.items() if text.startswith("DB")]
                self.assertEqual(bad, [], (h, p))

    def test_assembler_roundtrip(self):
        """#47: disassembly (with register names) -> assembler -> the same words and a bit
        identical boot image, for all programs; the originals pass the hardware rules."""
        headers = sorted(glob.glob(os.path.join(HERE, "..", "src", "flavours", "*", "flavour_data.h")))
        for h in headers:
            for p in (1, 2):
                img = dsp_image.extract(h, p)
                blocks, rest = dsp_image.parse(img)
                prog = tas3108_dis.program(blocks)
                names = tas3108_dis.coef_names(dsp_image.regmap(blocks))
                src = "\n".join(f"{pc:04X}  {w:014X}  {tas3108_dis.disasm(w, names)[0]}"
                                for pc, w in enumerate(prog))
                words = tas3108_asm.assemble(src)
                self.assertEqual(words, prog, (h, p))
                self.assertEqual(dsp_image.build(tas3108_asm.replace_program(blocks, words), rest), img, (h, p))
                self.assertEqual(tas3108_asm.check(prog), [], (h, p))

    def test_checker(self):
        """The checker finds broken hardware rules; labels work."""
        nop = "NOP | NOP | NOP | NOP | NOP"
        ok = tas3108_asm.assemble("\n".join([
            "JMP | NOP | NOP | NOP | PCADDR(start)", nop, nop, nop,
            "end:", "STOP | NOP | NOP | NOP | PCADDR(0)", nop, nop, nop,
            "start:", "NOP | ADD(ACC,LR,NONE,DLYI) | NOP | NOP | DLYPTR(3)"] + [nop] * 13 + [
            "NOP | NOP | NOP | NOP | ST(DLYO,DATA,D_010)",
            "JMP | NOP | NOP | NOP | PCADDR(end)", nop, nop, nop]))
        self.assertEqual(ok[0] & 0x3FF, 8)
        self.assertEqual(tas3108_asm.check(ok), [])
        short = list(ok)
        del short[9]  # DLYPTR -> ST(DLYO) only 13 instructions
        self.assertTrue(any("DLYO" in e for e in tas3108_asm.check(short)))
        jmp = tas3108_asm.assemble("JMP | NOP | NOP | NOP | PCADDR(0x004)")[0]
        far = ok[:-4] + [0] * (0x400 - len(ok) + 4) + [jmp, 0, 0, 0]  # last JMP at 0x400
        self.assertTrue(any("1K" in e for e in tas3108_asm.check(far)))
        busy = list(ok)
        busy[1] = tas3108_asm.assemble("NOP | CLRACC | NOP | NOP | NOP")[0]
        self.assertTrue(any("NOPs" in e for e in tas3108_asm.check(busy)))
        long = ok[:8] + [0] * 1500 + ok[8:]
        long[0] = tas3108_asm.assemble("JMP | NOP | NOP | NOP | PCADDR(0x0C)")[0]
        self.assertTrue(any("budget" in e for e in tas3108_asm.check(long)))
        with self.assertRaises(tas3108_asm.AsmError):
            tas3108_asm.assemble("NOP | FOO | NOP | NOP | NOP")

    def test_simulator(self):
        """#47: the equivalence check finds changed programs (swapped MACs, a changed coefficient
        address, ST(DLYO) too early, a dropped MAC in the level meter) and the volume blocks
        produce the register value as gain (C_007 = 0.99988 trim)."""
        import random
        h = os.path.join(HERE, "..", "src", "flavours", "V40-96ELN", "flavour_data.h")
        for p in (1, 2):
            img = dsp_image.extract(h, p)
            blocks, rest = dsp_image.parse(img)
            prog = tas3108_dis.program(blocks)
            self.assertIsNone(tas3108_sim.compare(img, img, frames=2), p)
            names = tas3108_dis.coef_names(dsp_image.regmap(blocks))
            i = next(pc for pc, w in enumerate(prog) if "b2>" in tas3108_dis.disasm(w, names)[0])
            j = next(pc for pc, w in enumerate(prog) if tas3108_dis.fields(w)[6] == 4)
            k = max(pc for pc, w in enumerate(prog) if "ADD(ACC,MR,NONE,ACC)" in tas3108_dis.disasm(w)[0])
            muts = []
            w = list(prog); w[i + 1], w[i + 2] = w[i + 2], w[i + 1]; muts.append(w)  # noqa: E702
            w = list(prog); w[i + 3] ^= 1 << 14; muts.append(w)  # noqa: E702
            w = list(prog); w[j - 1], w[j] = w[j], w[j - 1]; muts.append(w)  # noqa: E702
            w = list(prog); w[k] = 0; muts.append(w)  # noqa: E702
            for n, w in enumerate(muts):
                other = dsp_image.build(tas3108_asm.replace_program(blocks, w), rest)
                self.assertIsNotNone(tas3108_sim.compare(img, other, frames=2), (p, n))
        blocks = dsp_image.parse(dsp_image.extract(h, 2))[0]
        coef, data = tas3108_sim.initial_memory(blocks, random.Random(1))
        core = tas3108_sim.Core(tas3108_dis.program(blocks), coef, data)
        for _ in range(3000):  # four ramps with alpha = 1/128
            core.frame([0] * 8)
        self.assertAlmostEqual(core.coef[0x005] / coef[0x3D1], 0.99988, delta=0.0005)

    def test_optimised_programs(self):
        """#47: delay waits filled (program 1: volume blocks, program 2: next chain) for all
        96ELN/CORED8 flavours: rules ok, fewer cycles, bit identical outputs and memory."""
        headers = sorted(glob.glob(os.path.join(HERE, "..", "src", "flavours", "*", "flavour_data.h")))
        for h in headers:
            if "96LN" in h:
                continue  # other structure (waits partly used already)
            for p in (1, 2):
                img = dsp_image.extract(h, p)
                blocks, rest = dsp_image.parse(img)
                prog = tas3108_dis.program(blocks)
                if p == 1:
                    new = tas3108_opt.interleave_delays(prog)
                else:
                    new = tas3108_opt.fill_waits_forward(prog, dsp_image.regmap(blocks))
                self.assertEqual(tas3108_asm.check(new), [], (h, p))
                self.assertLess(tas3108_asm.cycles(new), tas3108_asm.cycles(prog) - (100 if p == 1 else 30), (h, p))
                other = dsp_image.build(tas3108_asm.replace_program(blocks, new), rest)
                self.assertIsNone(tas3108_sim.compare(img, other, frames=6), (h, p))


if __name__ == "__main__":
    unittest.main()


class OptHeaderTest(unittest.TestCase):
    """#47: dsp_opt.h holds the optimized programs; they pass the rules and differ from the original."""

    def test_headers(self):
        import re
        sys.path.insert(0, os.path.join(HERE, "..", "tools"))
        import dsp_image as di
        import tas3108_asm as asm
        import tas3108_dis as dis
        for f in ("V40-96ELN", "V40-96ELN-3", "V30-96ELN"):
            base = os.path.join(HERE, "..", "src", "flavours", f)
            t = open(os.path.join(base, "dsp_opt.h")).read()
            for n in (1, 2):
                body = re.search(r"BAS_DATA_TABLE\(dsp_%d_code_opt, \d+\) = \{(.*?)\};" % n, t, re.S).group(1)
                b = bytes(int(x, 16) for x in re.findall(r"0x([0-9A-F]{2})", body))
                img = b[2:2 + (b[0] | b[1] << 8)]
                words = dis.program(di.parse(img)[0])
                self.assertEqual(asm.check(words), [], (f, n))
                orig = asm.cycles(dis.program(di.parse(di.extract(os.path.join(base, "flavour_data.h"), n))[0]))
                # program 2 carries the output limiter (#58, 4 x 25 instructions): without it shorter than the original
                extra = 4 * 25 if n == 2 else 0
                self.assertLess(asm.cycles(words) - extra, orig, (f, n))
                self.assertLessEqual(asm.cycles(words), 1408, (f, n))


class ChainTest(unittest.TestCase):
    """#47 step 2: biquad chains found, re-emitted exactly, redistributed within a core."""

    @staticmethod
    def program(f, n):
        blocks, rest = dsp_image.parse(dsp_image.extract(os.path.join(HERE, "..", "src", "flavours", f, "flavour_data.h"), n))
        return blocks, rest, tas3108_dis.program(blocks)

    def test_chains_and_identity(self):
        import tas3108_chains as tc
        for f, n, want in (("V40-96ELN", 1, [72, 72]), ("V40-96ELN", 2, [38, 38, 60, 60]),
                           ("V40-96ELN-3", 2, [38, 60, 60, 38]), ("V30-96ELN", 2, [38, 38, 60, 60])):
            blocks, _, words = self.program(f, n)
            self.assertEqual([sum(s.n for s in c) for c in tc.chains(words)], want, (f, n))
            new, moved = tc.relayout(words, want)
            self.assertEqual(new, words, (f, n))                                   # same lengths: bit-identical
            self.assertEqual(moved, [])
            regs = tc.registers(words, blocks)
            self.assertEqual(sum(map(len, regs)), sum(want))
            self.assertEqual(len({r for ch in regs for r in ch}), sum(want))       # every biquad its own subaddress

    def _run(self, words, coef, data, frames=120):
        r = random.Random(2)
        state = {a: r.randrange(-(1 << 38), 1 << 38) for a in range(1022)}
        core = tas3108_sim.Core(words, coef, {**state, **data}, 1)
        rng = random.Random(3)
        return [core.frame([rng.randrange(-(1 << 23), 1 << 23) for _ in range(8)]) for _ in range(frames)]

    def test_redistribution(self):
        import tas3108_chains as tc
        import tas3108_opt as opt
        blocks, rest, words = self.program("V40-96ELN", 2)
        new, moved = tc.relayout(words, [30, 46, 50, 70])
        self.assertEqual([sum(s.n for s in c) for c in tc.chains(new)], [30, 46, 50, 70])
        self.assertEqual(len(moved), 18)
        self.assertEqual(tas3108_asm.check(new), [])
        coef, data = tas3108_sim.initial_memory(blocks, random.Random(1))
        # 1. moved biquads as bypass: the new program computes exactly what the old one does
        byp = dict(coef)
        for s in moved:
            byp.update({s.coef: 1 << 23, **{s.coef + k: 0 for k in range(1, 5)}})
        self.assertEqual(self._run(words, byp, data), self._run(new, byp, data))
        # 2. moved biquads with gain 0.5: only the outputs of the chains that took or gave them change
        half = dict(byp)
        for s in moved:
            half[s.coef] = 1 << 22
        a, b = self._run(new, byp, data), self._run(new, half, data)
        changed = {i for fa, fb in zip(a, b) for i in range(8) if fa[i] != fb[i]}
        self.assertEqual(changed, {1, 3})                                           # DO2 and DO4: chains 2 and 4 grew
        # 3. the optimizer still applies and stays bit-identical
        regs = dsp_image.regmap(dsp_image.parse(dsp_image.build(tas3108_asm.replace_program(blocks, new), rest))[0])
        fast = opt.fill_waits_forward(new, regs)
        self.assertEqual(tas3108_asm.check(fast), [])
        self.assertLess(tas3108_asm.cycles(fast), tas3108_asm.cycles(new))
        self.assertEqual(self._run(new, coef, data, 60), self._run(fast, coef, data, 60))


class PoolTest(unittest.TestCase):
    """#47 step 3: pool tables and the reference generator the MCU mirrors"""

    @classmethod
    def setUpClass(cls):
        import dsp_opt_gen
        import dsp_pool
        cls.path = os.path.join(HERE, "..", "src", "flavours", "V40-96ELN", "flavour_data.h")
        imgs = {n: dsp_opt_gen.optimize(dsp_image.extract(cls.path, n), n)[0] for n in (1, 2)}
        imgs[1] = dsp_opt_gen.spare_biquads(cls.path, imgs[1])[0]          # step 7: 28 spare biquads
        cls.imgs = imgs
        cls.progs, cls.cores = dsp_pool.programs(cls.path, imgs)

    def test_default_is_base(self):
        for n, p in self.progs.items():
            self.assertEqual(p.image(p.default_lengths()), self.imgs[n])
        self.assertEqual([c for c, _, _ in self.progs[1].channels], [35, 36])
        self.assertEqual(self.progs[2].default_lengths(), [60, 60, 38, 38])

    def _run(self, p, lengths, frames=40):
        coef, data = tas3108_sim.initial_memory(p.blocks, random.Random(1))
        off = 0
        for q, n in enumerate(lengths):   # pure gains, powers of two: exact in any order
            for j in range(n):
                c = p.slots[off + j][0]
                coef[c] = 1 << (22 - q) if j == 0 else 1 << 23
                coef.update({c + k: 0 for k in range(1, 5)})
            off += n
        r = random.Random(2)
        state = {a: r.randrange(-(1 << 38), 1 << 38) for a in range(1022)}
        core = tas3108_sim.Core(p.generate(lengths), coef, {**state, **data}, 1)
        rng = random.Random(3)
        return [core.frame([rng.randrange(-(1 << 23), 1 << 23) for _ in range(8)]) for _ in range(frames)]

    def test_redistributed(self):
        for n, lengths in ((1, [143, 1]), (1, [20, 124]), (1, [150, 22]), (1, [1, 171]), (1, [30, 40]), (2, [189, 3, 1, 3]), (2, [3, 3, 187, 3]), (2, [8, 128, 31, 29])):
            p = self.progs[n]
            words = p.generate(lengths)
            self.assertEqual(tas3108_asm.check(words), [], lengths)
            more = max(0, sum(lengths) - sum(p.default_lengths()))              # spare biquads in use
            self.assertLessEqual(tas3108_asm.cycles(words), tas3108_asm.cycles(p.words) + 5 * more)
            self.assertEqual(self._run(p, lengths), self._run(p, p.default_lengths()), lengths)
            img = p.image(lengths)
            self.assertEqual(dsp_image.check(img)[2], [])

    def test_limits(self):
        p = self.progs[2]
        with self.assertRaises(ValueError):
            p.generate([60, 60, 38, 39])          # more than the pool
        with self.assertRaises(ValueError):
            p.generate([193, 1, 1, 1])            # below the minimum of a channel with a merged store
        self.assertEqual([c[2] for c in p.channels], [3, 3, 1, 3])
        self.assertEqual(len(self.progs[1].slots), 172)
        self.assertEqual(self.progs[1].generate([72, 72]), self.progs[1].words)  # spares unused: same program


class LimiterTest(unittest.TestCase):
    """#58: output limiter of program 2 (tools/dsp_limiter.py)"""

    def setUp(self):
        import dsp_limiter
        self.L = dsp_limiter

    def run_block(self, amp, t_db, n=3000, f=1000.0, rate=96000.0, **kw):
        import math
        core = self.L.block_core(t_db=t_db, **kw)
        fs = tas3108_sim.FS
        g_addr = self.L.layout()["g0"]
        out, gains = [], []
        for i in range(n):
            core.data[0x100] = int(amp * fs * math.sin(2 * math.pi * f * i / rate))
            core.frame([0] * 8)
            out.append(core.data[0x100] / fs)
            gains.append(core.data[g_addr] / self.L.ONE)   # g lives in data memory (#70)
        return out, gains

    def test_never_above_the_threshold(self):
        for t_db in (-1.0, -6.0, -12.0, -20.0):
            out, gains = self.run_block(0.9, t_db)
            t = 10 ** (t_db / 20)
            self.assertLessEqual(max(abs(v) for v in out), t * (1 + 2 ** -20), t_db)
            self.assertLess(min(gains), 1.0, t_db)                        # the soft part works
            # after the attack the gain holds the peaks near the threshold (soft, little clipping)
            tail = out[-500:]
            self.assertGreater(max(abs(v) for v in tail), 0.8 * t, t_db)

    def test_quiet_signal_untouched_and_release(self):
        out, gains = self.run_block(0.3, -6.0, n=400)
        self.assertEqual(min(gains), 1.0)                                 # below the threshold: no change
        core = self.L.block_core(t_db=-6.0)
        g = self.L.layout()["g0"]
        for i in range(200):                                              # loud, then silence
            core.data[0x100] = tas3108_sim.FS - 1 if i % 2 else -tas3108_sim.FS
            core.frame([0] * 8)
        low = core.data[g]
        for i in range(2000):
            core.data[0x100] = 0
            core.frame([0] * 8)
        self.assertLess(low, 0.6 * self.L.ONE)
        self.assertGreater(core.data[g], 0.85 * self.L.ONE)               # release: back towards 1 (1/1024 per sample)

    def test_threshold_change_above_the_signal_is_silent(self):
        """#108: thresholds written while a tone plays, none below it: every sample stays bit identical"""
        import math
        core = self.L.block_core(t_db=0)
        o = self.L.layout()["o0"]
        core.coef[self.L.layout()["att"]] = self.L.ONE // 2
        for i in range(2000):
            core.coef[o] = self.L.coefs((0, -1, -6, -6.5, -12)[i % 5])[0]   # each sample another one
            w = int(0.2 * tas3108_sim.FS * math.sin(2 * math.pi * 1234 * i / 96000))
            core.data[0x100] = w
            core.frame([0] * 8)
            self.assertEqual(core.data[0x100], w, i)
        self.assertEqual(core.data[self.L.layout()["g0"]], self.L.ONE)

    def test_compare_flag(self):
        """COMP after SLEU067A table 15: magnitudes count only with opposite signs"""
        from tas3108_sim import compare_flag
        for a, b, f in ((5, 3, 0), (3, 5, 0), (0, 0, 0), (-5, -3, 1), (-3, -5, 1), (-3, -3, 1),
                        (5, -3, 1), (3, -5, 0), (-5, 3, 1), (-3, 5, 0), (3, -3, 1), (-3, 3, 0), (0, -1, 0)):
            self.assertEqual(compare_flag(a, b), f, (a, b))

    def test_gain_stays_below_the_threshold(self):
        """#108, bench 96ELN: with a threshold on any output of the core (attack active) the tone below it fell
        by 20.9 dB with attack 10 ms and into the noise with 0.1 ms: COMP of two operands of equal sign"""
        import math
        for attack_ms in (0.1, 10):
            att, rel = math.exp(-1000 / (attack_ms * 96000)), 1 - math.exp(-1000 / (100 * 96000))
            for t_db in (0, -6):                          # 0: only another output of the core has one
                core = self.L.block_core(t_db=-6, attack=att, release=rel)
                core.coef[self.L.layout()["o0"]] = self.L.coefs(t_db)[0]
                for i in range(5000):
                    w = int(10 ** (-29.7 / 20) * tas3108_sim.FS * math.sin(2 * math.pi * 1234 * i / 96000))
                    core.data[0x100] = w
                    core.frame([0] * 8)
                    self.assertEqual(core.data[0x100], w, (attack_ms, t_db, i))

    def test_limits_each_half_wave(self):
        """only positive or only negative peaks over the threshold: both take the gain down"""
        for sign in (1, -1):
            core = self.L.block_core(t_db=-6)
            for _ in range(50):
                core.data[0x100] = sign * int(0.9 * tas3108_sim.FS)
                core.frame([0] * 8)
            self.assertLess(core.data[self.L.layout()["g0"]], 0.6 * self.L.ONE, sign)

    def test_output_words_hold_only_limited_values(self):
        """#114: the level display reads the DO words at any time of a sample: the shipped programs write
        each of them once, in the limiter block"""
        for h in sorted(glob.glob(os.path.join(HERE, "..", "src", "flavours", "*", "dsp_opt.h"))):
            with open(h) as f:
                t = f.read()
            b = bytes(int(x, 16) for x in re.findall(r"0x([0-9A-F]{2})", re.search(
                r"BAS_DATA_TABLE\(dsp_2_code_opt, \d+\) = \{(.*?)\};", t, re.S).group(1)))
            words = tas3108_dis.program(dsp_image.parse(b[2:2 + (b[0] | b[1] << 8)])[0])
            do = [int(x, 16) for x in re.search(r"dsp_2_do_word\[4\] = \{(.*?)\}", t).group(1).split(",")]
            stores = [tas3108_dis.fields(w)[7] for w in words if tas3108_dis.fields(w)[6] in (1, 2, 3, 4)]
            limited = [tas3108_dis.fields(w)[7] for w in words if tas3108_dis.fields(w)[6] == 3]  # ST(L,DATA)
            for a in do:
                self.assertEqual(stores.count(a), 1, (h, hex(a)))
                self.assertIn(a, limited, (h, hex(a)))

    def test_off_is_bit_identical(self):
        """off (defaults): DO of the program with the block equal to the program without it"""
        import dsp_opt_gen
        for f in ("V40-96ELN", "V40-96ELN-3"):
            path = os.path.join(HERE, "..", "src", "flavours", f, "flavour_data.h")
            base, _, _ = dsp_opt_gen.optimize(dsp_image.extract(path, 2), 2)
            lim = self.L.add_limiter(base, dsp_opt_gen.do_words(base)[:4])
            self.assertEqual(tas3108_asm.check(tas3108_dis.program(dsp_image.parse(lim)[0])), [], f)
            self.assertIsNone(self.L.transparent(base, lim, frames=200), f)
