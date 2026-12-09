#!/usr/bin/env python3
"""j218_relift.py (agent an1, 2026-11-25): a region of job 218's SPU code lifted again as ONE C function that runs as a
native chunk, with the SPU registers in C locals.

The lifter (engine/tools/spu_lifter.py) translates every instruction exactly; this driver uses that translation
unchanged and only changes how the region is put together:
  - the whole region is one C function: every branch inside it is a goto (no fragment chain of tail calls);
  - the interrupt windows of Sony's code, `brsl $rN, .+4; ai $rN, $rN, 8; bid / bie / bihz $rN`, branch to the next
    instruction: they become the int_enable update and a fall-through (the native declines when an event mask is set,
    so no interrupt can be due at such a branch);
  - the region's jump tables (`bi $rN` after a table load, targets listed below) become a switch over their targets;
  - registers live in C locals (the lifter's reg_localize), written back to ctx->gpr only where the register file can
    be seen: calls out of the region and the exit. The channel operations and the int_enable stores do not read the
    register file, so they are not write-back points here.
Calls out of the region (brsl, bisl through the callback registers) stay what the lifter makes of them: the callee's
lifted function (which runs its own native when it has one). The exit is the region's one branch out: the native
returns 1 and the lift continues at the continuation.

usage: j218_relift.py <name> <start> <end> <continuation> <jump table spec> [entries=<a>,<b>,...] > out.inc
  jump table spec: "<bi addr>=<t0>,<t1>,...;..."  (hex)
  entries: more entry points (labels inside the region, hex): the function is then <name>_at(ctx, at), entered at its
  start (at = 0) or at one of them, with every register loaded from ctx->gpr as at the start (a register's local is
  only ever a copy of the register file's value at a label reached that way, so the region's own write-backs stay
  right); <name>_body(ctx) = <name>_at(ctx, 0)."""
import os, re, sys

D = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))   # the port's root
sys.path.insert(0, os.path.join(D, "engine/tools"))
import spu_lifter as L                                   # noqa: E402

IMG = os.path.join(D, "work/port/spu/jobmods/jobmod_ab654d30fd90_efe70.bin")
PREFIX = "jobmod_ab654d30fd90_efe70_"

name, start, end = sys.argv[1], int(sys.argv[2], 16), int(sys.argv[3], 16)
cont = None if sys.argv[4] == "-" else int(sys.argv[4], 16)     # "-": a whole function (its `bi $r0` returns end it)
jt = {}
for part in (sys.argv[5].split(";") if len(sys.argv) > 5 and sys.argv[5] else []):
    a, _, ts = part.partition("=")
    jt[int(a, 16)] = [int(t, 16) for t in ts.split(",")]

data = open(IMG, "rb").read()
insns = L.disassemble_spu(data, 0x4000)
by_addr = {i.addr: i for i in insns}


def getpc_window(a):
    """bi/bihz at a whose target register was set by `brsl rN, a-4` + `ai rN, rN, 8` (= a + 4)"""
    p1, p2 = by_addr.get(a - 4), by_addr.get(a - 8)
    if not p1 or not p2 or p1.mnemonic != "ai" or p2.mnemonic != "brsl":
        return None
    rn = p2.raw & 0x7F
    ops = L._ops(p1.operands)
    if L._reg(ops[0]) != str(rn) or L._reg(ops[1]) != str(rn) or int(L._imm(ops[2]), 0) != 8:
        return None
    if L.SPULifter._branch_target(p2) != a - 4:
        return None
    return rn


class Relift(L.SPULifter):
    def _translate(self, insn, func):
        a, mn = insn.addr, insn.mnemonic
        ops = L._ops(insn.operands)
        ied = ("ctx->int_enable = 1;" if insn.raw & 0x40000 else "ctx->int_enable = 0;" if insn.raw & 0x80000 else "")
        if mn == "bi" and a in jt:
            r = L._reg(ops[0])
            lines = ([ied] if ied else []) + [f"if (ctx->gpr[{r}]._u32[0] == 0x{t:X}u) goto loc_{t:08X};" for t in jt[a]]
            lines.append(f"{{ j218_relift_badjump(ctx, 0x{a:X}u, ctx->gpr[{r}]._u32[0]); return; }}")
            return "\n".join(lines)
        if mn in ("bi", "biz", "binz", "bihz", "bihnz"):
            rn = getpc_window(a)
            tr = L._reg(ops[-1])
            if rn is not None and tr == str(rn):
                if mn == "bi":
                    return ied or "/* window */;"
                cond = self._cond(mn[1:], L._reg(ops[0]))
                v = "1u" if insn.raw & 0x40000 else "0u"
                return f"ctx->int_enable = ({cond}) ? {v} : ctx->int_enable;" if ied else "/* window */;"
        return super()._translate(insn, func)


lf = Relift(prefix=PREFIX, reg_locals=True)
bounds = [(start, end)]
lf.bi_r0_jump = L.compute_bi_r0_jumps(insns, bounds)
lf.link_return = L.compute_link_returns(insns, bounds)
lf.const_bi = L.compute_const_bi_targets(insns, bounds, lf.bi_r0_jump, lf.link_return)
lf.func_starts = {cont} if cont is not None else set()
# every jump-table target needs its label: lift_function labels any address that is a const-bi target (it looks the
# map up for every instruction; _translate only for a `bi`), so each target is entered as its own key
for a, ts in jt.items():
    for t in ts:
        if t not in lf.const_bi and by_addr[t].mnemonic != "bi":
            lf.const_bi[t] = t
fn = lf.lift_function(insns, start, end)
body = fn.body_lines
have = {m.group(1) for b in body for m in [L._RL_LABEL.match(b.strip())] if m}
for a, ts in jt.items():
    for t in ts:
        if f"loc_{t:08X}" not in have:
            sys.exit(f"jump-table target 0x{t:X} has no label")

# reg_localize, with the channel operations and int_enable stores as plain statements
_old = L._rl_ctx_free
def _ctx_free(s):
    t = s
    for k in ("spu_rdch(ctx,", "spu_wrch(ctx,", "spu_rchcnt(ctx,", "ctx->int_enable"):
        t = t.replace(k, "")
    return _old(t)
L._rl_ctx_free = _ctx_free
# the lifter's statements are one or more per line; the jump tables' several (one per line after the split)
body = [x for b in body for x in b.split("\n")]
loc = L.reg_localize(body)
if loc is body:
    for raw in body:   # report the first statement shape reg_localize does not take
        st = raw.strip()
        if ('goto' in st and not L._RL_GOTO.match(st) and not (L._rl_split_if(st) and L._RL_GOTO.match(L._rl_split_if(st)[1]))) or st.endswith(':') and not L._RL_LABEL.match(st):
            sys.exit("reg_localize: unmodelled statement: " + st[:200])
    sys.exit("reg_localize left the body as it was (a statement shape it does not model)")
# after a call out of the region the SPU ABI leaves only r3 (the result) for the code that follows; the callee restores
# r1 and r80-r127 (equal to the locals written back before the call), and the compiled SPU code reads no other volatile
# register before writing it. So the full reload reg_localize puts after each call is cut to r0 / r3.
RELOAD = re.compile(r"^(R_\d+ = ctx->gpr\[\d+\]; ?)+$")
out = []
for b in loc:
    s = b
    if RELOAD.match(s.strip()):
        keep = [m for m in re.findall(r"R_(\d+) = ctx->gpr\[\d+\];", s.strip()) if m in ("0", "3")]
        s = " ".join(f"R_{m} = ctx->gpr[{m}];" for m in keep) or "/* no reload */;"
    if cont is not None:
        s = s.replace(f"SPU_DIRECT(ctx, 0x{cont:X}, {PREFIX}spu_func_{cont:08X});", "return 1;")
    s = s.replace("SPU_RET(ctx);", "return 1;")
    s = re.sub(r"\breturn;", "return 1;", s)
    if "SPU_DIRECT(" in s or "SPU_RET" in s or "g_spu_trampoline_fn" in s:
        sys.exit("a transfer out of the region the native cannot take: " + s.strip()[:200])
    out.append(s)
# Before a call out of the region only the volatile registers (the arguments among them) and r0 / r1 need to be in the
# register file: the callee keeps r80-r127 (it saves and restores whatever ctx->gpr holds, below our stack pointer,
# where nothing is read again), and they stay current in the locals; the exit writes everything back. The frames
# below the evaluator's stack pointer are declared dead to the job replay by the wrapper.
FLUSH = re.compile(r"^ctx->gpr\[(\d+)\] = R_\d+;$")
out2 = []
i = 0
while i < len(out):
    j = i
    while j < len(out) and FLUSH.match(out[j].strip()):
        j += 1
    if j > i and j < len(out) and "spu_drain_call(" in out[j]:
        out2 += [x for x in out[i:j] if int(FLUSH.match(x.strip()).group(1)) < 80]
    else:
        out2 += out[i:j]
    if j < len(out):
        out2.append(out[j])
    i = j + 1
out = out2
# the callbacks (bisl through r97 / r98 / r103): the target's lifted function directly when it is a known one and no
# stop is requested (spu_indirect_branch's fast path does exactly the lookup and the call)
out = [x.replace("spu_indirect_branch(ctx); spu_drain_call(", "j218_relift_call(ctx, _tg); spu_drain_call(") for x in out]
calls = sorted(set(re.findall(rf"\b({PREFIX}spu_func_[0-9A-F]{{8}})\(ctx\)", "\n".join(out))))
entries = []
for a in sys.argv[6:]:
    if a.startswith("entries="):
        entries = [int(x, 16) for x in a[len("entries="):].split(",") if x]
have = {m.group(1) for b in out for m in [L._RL_LABEL.match(b.strip())] if m}
for e in entries:
    if f"loc_{e:08X}" not in have:
        sys.exit(f"entry 0x{e:X} has no label")
print(f"/* generated by natives/spu/gen/j218_relift.py {' '.join(sys.argv[1:5])} ... {' '.join(sys.argv[6:])} -- do not edit */")
for c in calls:
    print(f"void {c}(spu_context* ctx);")
print(f"static int {name}_at(spu_context* ctx, uint32_t at)" if entries else f"static int {name}_body(spu_context* ctx)")
print("{")
k = 0
while k < len(out) and out[k].strip().startswith("u128 R_"):
    print("    " + out[k]); k += 1
if entries:
    print("    switch (at) {")
    for e in entries:
        print(f"    case 0x{e:X}u: goto loc_{e:08X};")
    print("    default: break;")
    print("    }")
for s in out[k:]:
    print(s if s.endswith(":") else "    " + s)
print("    return 1;")
print("}")
if entries:
    print(f"static inline int {name}_body(spu_context* ctx) {{ return {name}_at(ctx, 0); }}")
