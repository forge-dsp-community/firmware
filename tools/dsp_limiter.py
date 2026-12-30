#!/usr/bin/env python3
"""Output limiter for DSP program 2 (cores 2/3, the outputs), issue #58.

Per output word W (the value DO1..DO4 send in the next frame) with its gain g (coefficient
memory, written by the DSP like the smoothed output gains):

    y  = W * g                          soft part: g falls fast while over the threshold (attack),
                                        returns slowly to 1 below it (release)
    u  = clip32(y + o) - o              hard part: y clipped at T exactly, sign kept; o = FS * (1 - T)
    W  = clip32(u - o) + o              moves the threshold to full scale, where CLP32 clips
    over = |y - W| > 1                  "CLP32 had to clip"; COMP(|y - W|, eps = -1): it compares
                                        magnitudes only for operands of opposite sign
    g  = over ? g * att : g * (1 - rel) + rel

Threshold as one coefficient O = 1 - T (5.23), 0 = off. Below the threshold y passes bit for bit
whatever O is, so O can be written while the outputs play (#108): the 8051 of the TAS3108 hands
over a register word by word, not in one sample. The first version scaled with a pair [1/T, T]; a
sample between the two words was multiplied by T_old / T_new, an audible click.
Off: O = 0 and att = 1, then g stays exactly 1 and every DO value is bit identical to the program
without the block (CLP32 at the output clips the same). The block runs after the last output word is
written and before STOP, so the latency does not change.

I2C (written by the MCU, kind 1 = coefficients), five free subaddresses from 0xF0 (subs_of):
    subs[k] (k = DO slot 0..3): [1 - T] of that output
    subs[4]:                    [att, 1 - rel, rel] for all outputs
Not reachable over I2C: g (state, starts at 1.0) and the constants FS, -2 FS and eps, in data memory
(MC and L can be loaded from there): the coefficient memory of program 2 is nearly full (#70).

    dsp_limiter.py check FLAVOUR_DATA.h     add the block to program 2 of a flavour, check rules
                                            and transparency in the simulator
License: MIT
"""
import os
import random
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import dsp_image  # noqa: E402
import tas3108_asm as asm  # noqa: E402
import tas3108_dis as dis  # noqa: E402
import tas3108_sim as sim  # noqa: E402

COEF_BASE = 1001        # default start of the 7 coefficient words; add_limiter takes the first free run
N_COEF = 7
DATA_TEMPS = (0x1D6, 0x1D7)
DATA_STATE = 0x1D8      # default start of the 7 data words g0..g3, FS, -2 FS, eps (add_limiter takes free ones)
N_DATA = 7
SUB_MIN = 0xF0         # the five subaddresses: the first free (kind 0) from here
ONE = 1 << 23           # 1.0 in 5.23
FS = sim.FS            # full scale of a data word (2^39): where CLP32 clips


def layout(base=COEF_BASE, dbase=DATA_STATE):
    """coefficient addresses: per output 1 - T, then att, 1-rel, rel; data addresses: g per output,
    FS, -2 FS, eps"""
    c = {}
    for k in range(4):
        c[f"o{k}"] = base + k
        c[f"g{k}"] = dbase + k
    c["att"], c["omr"], c["rel"] = base + 4, base + 5, base + 6
    c["fs"], c["m2fs"], c["eps"] = dbase + 4, dbase + 5, dbase + 6
    return c


def defaults(base=COEF_BASE):
    """coefficients when off: thresholds at full scale, no attack; release 1/1024 per sample"""
    c, v = layout(base), {}
    rel = 1 << 13
    for k in range(4):
        v[c[f"o{k}"]] = 0
    v[c["att"]], v[c["omr"]], v[c["rel"]] = ONE, ONE - rel, rel
    return v


def data_defaults(dbase=DATA_STATE):
    """start values of the data words: g = 1.0, the constants"""
    c = layout(dbase=dbase)
    v = {c[f"g{k}"]: ONE for k in range(4)}
    v[c["fs"]], v[c["m2fs"]], v[c["eps"]] = FS, -2 * FS, -1
    return v


def source(out_words, base=COEF_BASE, temps=DATA_TEMPS, dbase=DATA_STATE, in_words=None):
    """assembler text of the block for the output words of DO1..DO4; in_words: the words before the
    limiter (default: the output words themselves)"""
    c = layout(base, dbase)
    ta, tr = (f"D_{a:03X}" for a in temps)
    C = lambda n: f"C_{c[n]:03X}"
    D = lambda n: f"D_{c[n]:03X}"
    lines = []
    for k, word in enumerate(out_words):
        v = f"D_{(in_words or out_words)[k]:03X}"                              # W before the limiter
        w, g, o = f"D_{word:03X}", D(f"g{k}"), C(f"o{k}")
        lines += [
            f"; limiter DO{k + 1} ({w})",
            f"NOP | CLRACC | LD({v},MD) | NOP | NOP",                            # MD = W
            f"NOP | NOP | LD({g},MC) | NOP | NOP",                               # MC = g (from data memory)
            f"NOP | NOP | LD({D('fs')},MD) | LD({o},MC) | NOP",                  # MR = W * g; MD = FS, MC = O
            "NOP | ADD(ACC,MR,NONE,B) | NOP | NOP | NOP",                         # B = y (ACC = 0); MR = o
            f"THRU(B) | NOP | LD({D('m2fs')},MD) | NOP | ST(B,DATA,{ta})",       # BR = y
            "NOP | ADD(BR,MR,NONE,B) | NOP | NOP | NOP",                         # B = y + o; MR = -2 o
            "THRU(B) | NOP | NOP | NOP | NOP",
            "NOP | ADD(BR,ZERO,CLP32,B) | NOP | NOP | NOP",                       # B = clip32(y + o) = u + o
            f"THRU(B) | NOP | LD({D('fs')},MD) | NOP | NOP",
            "NOP | ADD(BR,MR,NONE,B) | NOP | NOP | NOP",                          # B = u - o; MR = o
            "THRU(B) | NOP | NOP | NOP | NOP",
            "NOP | ADD(BR,ZERO,CLP32,B) | NOP | NOP | NOP",                       # B = clip32(u - o)
            f"THRU(B) | NOP | LD({ta},B) | NOP | NOP",                           # B = y
            "THRU(B) | ADD(BR,MR,NONE,L) | NOP | NOP | NOP",                      # L = new W; BR = y
            f"NEG(L) | NOP | LD({g},MD) | LD({C('att')},MC) | ST(L,DATA,{w})",   # LR = -W, W stored
            f"NOP | ADD(BR,LR,NONE,B) | NOP | LD({C('omr')},MC) | NOP",          # B = y - W; MR = g * att
            f"ABS(B) | ADD(ACC,MR,NONE,B) | LD({D('eps')},L) | NOP | NOP",       # BR = |y - W|, B = g * att
            f"THRU(L) | ADD(ACC,MR,NONE,ACC) | NOP | LD({C('rel')},L) | ST(B,DATA,{ta})",  # ACC = g * (1 - rel)
            "THRU(L) | COMP(BR,LR) | NOP | NOP | NOP",                            # over = |y - W| > eps; LR = rel
            "NOP | ADD(ACC,LR,NONE,B) | NOP | NOP | NOP",                         # B = g * (1 - rel) + rel
            f"NOP | NOP | NOP | NOP | ST(B,DATA,{tr})",
            "NOP | NOP | NOP | NOP | NOP",                                        # no load right after the store
            f"NOP | NOP | LD({tr},B) | NOP | NOP",
            f"NOP | NOP | LDC({ta},B) | NOP | NOP",                              # over: the attack value
            f"NOP | NOP | NOP | NOP | ST(B,DATA,{g})",
        ]
    return "\n".join(lines)


def _last_stop(words):
    stops = [i for i, w in enumerate(words) if dis.fields(w)[0] == 0x15]
    if len(stops) < 2:
        raise SystemExit("no final STOP in program 2")
    return stops[-1]


def add_limiter(img, out_words):
    """program 2 image with the limiter block before the last STOP, its coefficients as an
    initialised block (off) and its subaddresses in the table -> image"""
    blocks, rest = dsp_image.parse(img)
    words = dis.program(blocks)
    used_coef, used_data = set(), set()
    for w in words:
        t = dis.disasm(w)[0]
        import re
        used_coef |= {int(a, 16) for a in re.findall(r"C_([0-9A-F]{3})", t)}
        used_data |= {int(a, 16) for a in re.findall(r"D_([0-9A-F]{3})", t)}
    regs = dsp_image.regmap(blocks)
    for s, a, n, k in regs:
        if k == 1:
            used_coef |= set(range(a, a + n // 4))
    for b in blocks:
        if b.mem == 3:
            used_coef |= set(range(b.addr, b.addr + len(b.words)))
        if b.mem == 4:
            used_data |= set(range(b.addr, b.addr + len(b.words)))
    base = next((a for a in range(0x3FE - N_COEF + 1) if not used_coef & set(range(a, a + N_COEF))), None)
    if base is None:
        raise SystemExit(f"no {N_COEF} free coefficient words for the limiter")
    free_data = [a for a in range(0x1C0, 0x3FE) if a not in used_data]
    temps = free_data[:2]
    dbase = next((a for a in free_data[2:] if all(a + i in free_data for i in range(N_DATA))), None)
    # #114: the level block writes its words here, so that a DO word only ever holds the limited value
    # (the level display reads it by PEEK at any time of the sample)
    state = set(range(dbase, dbase + N_DATA)) if dbase is not None else set()
    pre = [a for a in free_data[2:] if a not in state][:4]
    if len(temps) < 2 or dbase is None or len(pre) < 4:
        raise SystemExit("no free data words for the limiter")
    c = layout(base, dbase)
    subs = [s for s, a, n, k in regs if k == 0 and SUB_MIN <= s < 0xFE][:5]
    if len(subs) < 5:
        raise SystemExit("no five free subaddresses for the limiter")
    new = asm.assemble(source(out_words, base, temps, dbase, pre))
    i = _last_stop(words)
    for k, a in enumerate(out_words):
        at = [j for j, w in enumerate(words) if dis.fields(w)[6] in (1, 2, 3) and dis.fields(w)[7] == a]
        if len(at) != 1:
            raise SystemExit(f"DO word 0x{a:03X} is stored {len(at)} times, not once")
        words[at[0]] = words[at[0]] & ~0x3FF | pre[k]
    prog = words[:i] + new + words[i:]
    # branch targets behind the insertion point move along (none in the Forge programs)
    for w in words[i:]:
        if dis.fields(w)[0] in (0x12, 0x13, 0x14) and dis.fields(w)[7] > i:
            raise SystemExit("branch behind the limiter block")
    out = []
    dv = defaults(base)
    coef_block = dsp_image.Block(3, base, b"".join((dv[a] & 0xFFFFFFFF).to_bytes(4, "little") for a in range(base, base + N_COEF)), 4)
    dd = data_defaults(dbase)
    data_block = dsp_image.Block(4, dbase, b"".join((dd[a] & ((1 << 48) - 1)).to_bytes(6, "little") for a in range(dbase, dbase + N_DATA)), 6)
    for b in asm.replace_program(blocks, prog):
        if b.mem == 0 and b.addr <= dsp_image.REG_TABLE < b.addr + len(b.data):
            d = bytearray(b.data)
            entries = [(c[f"o{k}"], 4) for k in range(4)] + [(c["att"], 12)]
            for sub, (a, n) in zip(subs, entries):
                o = dsp_image.REG_TABLE - b.addr + 4 * sub
                d[o:o + 4] = bytes([a >> 8, a & 0xFF, n, 1])
            b = dsp_image.Block(b.mem, b.addr, bytes(d), b.trailer_len)
        if b.terminator:
            out.append(coef_block)
            out.append(data_block)
        out.append(b)
    return dsp_image.build(out, rest)


def subs_of(img):
    """the limiter subaddresses of an image: the five 4/4/4/4/12-byte coefficient entries from 0xF0
    that point at a run of 7 words -> [sub per DO slot 0..3, shared] or None"""
    regs = dsp_image.regmap(dsp_image.parse(img)[0])
    cand = [(s, a, n) for s, a, n, k in regs if k == 1 and s >= SUB_MIN and n in (4, 12)]
    for i in range(len(cand) - 4):
        run = cand[i:i + 5]
        if [n for _, _, n in run] == [4, 4, 4, 4, 12] and all(run[j][1] == run[0][1] + j for j in range(4)) \
                and run[4][1] == run[0][1] + 4:
            return [s for s, _, _ in run]
    return None


def base_of(img):
    """start of the limiter coefficients of an image"""
    subs = subs_of(img)
    return dsp_image.regmap(dsp_image.parse(img)[0])[subs[0]][1] if subs else None


def run(img, frames, inputs, coef_override=None, seed=1, like=None):
    """DO1..DO8 per frame of a boot image in the simulator; inputs(n) -> 8 input ints.
    like: another image whose coefficient and data start values are used (initial_memory draws
    random register values in table order, so added subaddresses would shift them)"""
    blocks, _ = dsp_image.parse(img)
    coef, data = sim.initial_memory(dsp_image.parse(like)[0] if like else blocks, random.Random(seed))
    own, own_data = sim.initial_memory(blocks, random.Random(seed))
    base = base_of(img)
    if base is not None:
        for a in range(base, base + N_COEF):
            coef[a] = defaults(base)[a]
    data = {**own_data, **data}
    coef.update(coef_override or {})
    core = sim.Core(dis.program(blocks), coef, data)
    return [core.frame(inputs(n)) for n in range(frames)], core


def transparent(base, lim, frames=400, seed=3):
    """off: DO of both images equal for random inputs (also beyond full scale) -> None or text"""
    rng = random.Random(seed)
    ins = [[rng.randrange(-(1 << 23), 1 << 23) for _ in range(8)] for _ in range(frames)]
    a, _ = run(base, frames, lambda n: ins[n], seed=seed)
    b, _ = run(lim, frames, lambda n: ins[n], seed=seed, like=base)
    for n, (x, y) in enumerate(zip(a, b)):
        if x != y:
            return f"sample {n}: {x} vs {y}"
    return None


def coefs(t_db, attack=0.5, release=1 / 1024):
    """coefficient values of one threshold (dBFS, 0 = off) and the shared attack/release factors
    -> (1 - T, (att, omr, rel)) as 5.23 integers; off is exact: 0, att = 1"""
    if t_db >= 0:
        return 0, (ONE, ONE - round(release * ONE), round(release * ONE))
    t = 10 ** (t_db / 20)
    rel = round(release * ONE)
    return ONE - round(t * ONE), (round(attack * ONE), ONE - rel, rel)


def block_core(out_word=0x100, t_db=-6.0, attack=0.5, release=1 / 1024):
    """only the limiter block of one output in the simulator (W set from outside)"""
    words = asm.assemble(source([out_word]) + "\nSTOP | NOP | NOP | NOP | PCADDR(0x000)")
    c = layout()
    coef = defaults()
    o, (att, omr, rel) = coefs(t_db, attack, release)
    coef.update({c["o0"]: o, c["att"]: att, c["omr"]: omr, c["rel"]: rel})
    return sim.Core(words, coef, data_defaults())


def main(argv):
    if len(argv) == 2 and argv[0] == "check":
        import dsp_opt_gen
        path = argv[1]
        base, _, _ = dsp_opt_gen.optimize(dsp_image.extract(path, 2), 2)
        outs = dsp_opt_gen.do_words(base)[:4]
        lim = add_limiter(base, outs)
        blocks, _ = dsp_image.parse(lim)
        words = dis.program(blocks)
        errs = asm.check(words)
        print("rules:", errs[:5] or "ok", "| cycles", asm.cycles(dis.program(dsp_image.parse(base)[0])), "->", asm.cycles(words))
        print("transparent when off:", transparent(base, lim) or "yes")
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
