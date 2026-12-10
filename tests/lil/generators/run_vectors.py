# Generates tests/lil/run_vectors.lil with its expected output, computed by its own model of
# LIL semantics: python3 tests/lil/generators/run_vectors.py > tests/lil/run_vectors.lil
# With --avx2, the same for 256-bit vectors on x86-64-v3:
#   python3 tests/lil/generators/run_vectors.py --avx2 > tests/lil/run_vectors_avx2.lil
import struct, math, random, sys
BITS = 256 if '--avx2' in sys.argv else 128
random.seed(7)
N = 5  # runtime argument
out = []          # LIL lines
checks = []       # expected printed values
funcs = []
M64 = (1 << 64) - 1

def sx(v, w): v &= (1 << w) - 1; return v - (1 << w) if v >> (w - 1) else v
def f32(x): return struct.unpack('<f', struct.pack('<f', x))[0]

def vec_type(w, kind='i'):
    n = BITS // w
    return f'<{n} x {kind}{w}>'

class Ctx:
    def __init__(self): self.k = 0
    def tmp(self): self.k += 1; return f'%t{self.k}'

def lit(v, kind):
    if kind == 'f':
        if v == int(v) and abs(v) < 1e15: return f'{float(v)}'
        return repr(float(v))
    return str(v)

def widen(consts, w, kind):
    """The 128-bit constants, and for 256-bit vectors as many again made from them."""
    if BITS == 128: return consts
    if kind == 'f': return consts + [x * 2 + 0.25 for x in consts]
    return consts + [(x * 3 + 5) & ((1 << w) - 1) for x in consts]

def build_input(c, lines, w, kind, consts, scale):
    """vector = consts + splat(n * scale) (ints) or consts * splat(n) (floats)."""
    consts = widen(consts, w, kind)
    n = BITS // w
    t = vec_type(w, kind)
    s = c.tmp()
    if kind == 'i':
        lines.append(f'    {s} = mul i64 %n, {scale}')
        e = s
        if w < 64:
            e = c.tmp(); lines.append(f'    {e} = trunc i64 {s} to i{w}')
        ins = c.tmp(); lines.append(f'    {ins} = insertelement {t} poison, i{w} {e}, i64 0')
        spl = c.tmp(); lines.append(f'    {spl} = shufflevector {t} {ins}, poison, <{n} x i32> <{", ".join(["0"]*n)}>')
        r = c.tmp(); lines.append(f'    {r} = add {t} {spl}, <{", ".join(lit(x, kind) for x in consts)}>')
        vals = [ (x + N * scale) & ((1 << w) - 1) for x in consts]
    else:
        lines.append(f'    {s} = sitofp i64 %n to f{w}')
        ins = c.tmp(); lines.append(f'    {ins} = insertelement {t} poison, f{w} {s}, i64 0')
        spl = c.tmp(); lines.append(f'    {spl} = shufflevector {t} {ins}, poison, <{n} x i32> <{", ".join(["0"]*n)}>')
        r = c.tmp(); lines.append(f'    {r} = fmul {t} {spl}, <{", ".join(lit(x, kind) for x in consts)}>')
        if w == 32: vals = [f32(f32(float(N)) * f32(x)) for x in consts]
        else: vals = [float(N) * x for x in consts]
    return r, vals

def reduce_int(c, lines, v, w, count, signed=False):
    """sum over lanes of ext(lane) * (k+1), as i64."""
    t = vec_type(w) if w != 1 else f'<{count} x i1>'
    acc = None
    for k in range(count):
        e = c.tmp(); lines.append(f'    {e} = extractelement {t} {v}, i64 {k}')
        x = e
        if w < 64:
            x = c.tmp(); lines.append(f'    {x} = {"sext" if signed else "zext"} i{w} {e} to i64')
        m = c.tmp(); lines.append(f'    {m} = mul i64 {x}, {k + 1}')
        if acc is None: acc = m
        else:
            a = c.tmp(); lines.append(f'    {a} = add i64 {acc}, {m}'); acc = a
    return acc

def reduce_int_py(vals, w, signed=False):
    s = 0
    for k, x in enumerate(vals):
        x &= (1 << w) - 1
        if signed: x = sx(x, w)
        s += x * (k + 1)
    return sx(s & M64, 64)

def reduce_float(c, lines, v, w, count):
    t = vec_type(w, 'f')
    acc = None
    for k in range(count):
        e = c.tmp(); lines.append(f'    {e} = extractelement {t} {v}, i64 {k}')
        sc = c.tmp(); lines.append(f'    {sc} = fmul f{w} {e}, {lit(4.0 * (k + 1), "f")}')
        i = c.tmp(); lines.append(f'    {i} = fptosi f{w} {sc} to i64')
        if acc is None: acc = i
        else:
            a = c.tmp(); lines.append(f'    {a} = add i64 {acc}, {i}'); acc = a
    return acc

def reduce_float_py(vals, w):
    s = 0
    for k, x in enumerate(vals):
        y = f32(x * f32(4.0 * (k + 1))) if w == 32 else x * (4.0 * (k + 1))
        s += int(y)  # truncation toward zero
    return s

def func(name, body_fn):
    c = Ctx(); lines = []
    res, exp = body_fn(c, lines)
    funcs.append((name, lines, res))
    checks.append(exp)

int_consts = {
    8: [0, 1, 127, 128, 255, 3, 100, 200, 17, 250, 64, 65, 129, 7, 254, 31],
    16: [0, 1, 32767, 32768, 65535, 1234, 40000, 77],
    32: [2147483647, 2147483648, 4294967295, 3000000000],
    64: [0x9e3779b97f4a7c15, 0x00000005_00000007],
}
int_consts2 = {
    8: [5, 1, 128, 127, 3, 255, 100, 7, 200, 250, 1, 65, 128, 9, 254, 30],
    16: [1, 2, 32768, 32767, 1, 1234, 39999, 78],
    32: [2147483648, 2147483647, 7, 2999999999],
    64: [0xbf58476d1ce4e5b9, 0x00000009_00000011],
}

def int_binop(op, w, a, b):
    m = (1 << w) - 1
    if op == 'add': return (a + b) & m
    if op == 'sub': return (a - b) & m
    if op == 'mul': return (a * b) & m
    if op == 'and': return a & b
    if op == 'or': return a | b
    if op == 'xor': return a ^ b
    if op == 'udiv': return a // b
    if op == 'urem': return a % b
    if op == 'sdiv':
        q = abs(sx(a, w)) // abs(sx(b, w)); q = q if (sx(a, w) < 0) == (sx(b, w) < 0) else -q
        return q & m
    raise Exception(op)

for w in (8, 16, 32, 64):
    for op in ('add', 'sub', 'mul', 'and', 'or', 'xor', 'udiv', 'urem', 'sdiv'):
        def body(c, lines, w=w, op=op):
            a, av = build_input(c, lines, w, 'i', int_consts[w], 3)
            b, bv = build_input(c, lines, w, 'i', int_consts2[w], 1)
            if op in ('udiv', 'urem', 'sdiv'):
                # divisors made nonzero: b | 1
                b2 = c.tmp(); lines.append(f'    {b2} = or {vec_type(w)} {b}, <{", ".join(["1"] * (BITS // w))}>'); b = b2
                bv = [x | 1 for x in bv]
            r = c.tmp(); lines.append(f'    {r} = {op} {vec_type(w)} {a}, {b}')
            res = reduce_int(c, lines, r, w, BITS // w)
            return res, reduce_int_py([int_binop(op, w, x, y) for x, y in zip(av, bv)], w)
        func(f'i{w}_{op}', body)
    # shifts: splat constant and varying
    for op in ('shl', 'lshr', 'ashr'):
        for kind in ('splat', 'vary'):
            def body(c, lines, w=w, op=op, kind=kind):
                a, av = build_input(c, lines, w, 'i', int_consts[w], 3)
                n = BITS // w
                amts = [3] * n if kind == 'splat' else [(k * 5 + 1) % w for k in range(n)]
                r = c.tmp(); lines.append(f'    {r} = {op} {vec_type(w)} {a}, <{", ".join(map(str, amts))}>')
                m = (1 << w) - 1
                def sh(x, s):
                    if op == 'shl': return (x << s) & m
                    if op == 'lshr': return x >> s
                    return (sx(x, w) >> s) & m
                res = reduce_int(c, lines, r, w, n)
                return res, reduce_int_py([sh(x, s) for x, s in zip(av, amts)], w)
            func(f'i{w}_{op}_{kind}', body)
    # compares (masks have at most 16 lanes)
    for p in ('eq', 'ne', 'ult', 'ule', 'ugt', 'uge', 'slt', 'sle', 'sgt', 'sge') if BITS // w <= 16 else ():
        def body(c, lines, w=w, p=p):
            a, av = build_input(c, lines, w, 'i', int_consts[w], 3)
            b, bv = build_input(c, lines, w, 'i', int_consts2[w], 1)
            # make some lanes equal
            n = BITS // w
            r = c.tmp(); lines.append(f'    {r} = icmp.{p} {vec_type(w)} {a}, {b}')
            # select picks a or b per lane
            s = c.tmp(); lines.append(f'    {s} = select <{n} x i1> {r}, {vec_type(w)} {a}, {b}')
            res1 = reduce_int(c, lines, r, 1, n)
            res2 = reduce_int(c, lines, s, w, n)
            res = c.tmp(); lines.append(f'    {res} = mul i64 {res1}, 1000003'); res3 = c.tmp(); lines.append(f'    {res3} = add i64 {res}, {res2}')
            def cmp(x, y):
                if p[0] == 's': x, y = sx(x, w), sx(y, w)
                return {'eq': x == y, 'ne': x != y, 'ult': x < y, 'ule': x <= y, 'ugt': x > y, 'uge': x >= y,
                        'slt': x < y, 'sle': x <= y, 'sgt': x > y, 'sge': x >= y}[p]
            bits = [1 if cmp(x, y) else 0 for x, y in zip(av, bv)]
            sel = [x if t else y for x, y, t in zip(av, bv, bits)]
            v1 = reduce_int_py(bits, 1); v2 = reduce_int_py(sel, w)
            return res3, sx((v1 * 1000003 + v2) & M64, 64)
        func(f'i{w}_icmp_{p}', body)

# floats
fconsts = {32: [1.5, -2.25, 0.0, 100.125], 64: [1.5, -2.25]}
fconsts2 = {32: [0.5, -2.25, 3.0, -7.5], 64: [-0.75, -2.25]}
for w in (32, 64):
    n = BITS // w
    rnd = f32 if w == 32 else (lambda x: x)
    for op in ('fadd', 'fsub', 'fmul', 'fdiv', 'fneg'):
        def body(c, lines, w=w, op=op, n=n, rnd=rnd):
            a, av = build_input(c, lines, w, 'f', fconsts[w], 1)
            b, bv = build_input(c, lines, w, 'f', fconsts2[w], 1)
            r = c.tmp()
            if op == 'fneg':
                lines.append(f'    {r} = fneg {vec_type(w, "f")} {a}'); vals = [-x for x in av]
            else:
                lines.append(f'    {r} = {op} {vec_type(w, "f")} {a}, {b}')
                f = {'fadd': lambda x, y: x + y, 'fsub': lambda x, y: x - y, 'fmul': lambda x, y: x * y,
                     'fdiv': lambda x, y: x / y}[op]
                vals = [rnd(f(x, y)) for x, y in zip(av, bv)]
            return reduce_float(c, lines, r, w, n), reduce_float_py(vals, w)
        func(f'f{w}_{op}', body)
    for p in ('oeq', 'one', 'olt', 'ole', 'ogt', 'oge', 'ord', 'ueq', 'une', 'ult', 'ule', 'ugt', 'uge', 'uno'):
        def body(c, lines, w=w, p=p, n=n):
            a, av = build_input(c, lines, w, 'f', fconsts[w], 1)
            b, bv = build_input(c, lines, w, 'f', fconsts2[w], 1)
            # lane 1 of b becomes NaN: 0/0
            z = c.tmp(); lines.append(f'    {z} = fsub f{w} 0.0, 0.0')
            nan = c.tmp(); lines.append(f'    {nan} = fdiv f{w} {z}, {z}')
            b2 = c.tmp(); lines.append(f'    {b2} = insertelement {vec_type(w, "f")} {b}, f{w} {nan}, i64 1')
            bv = list(bv); bv[1] = float('nan')
            r = c.tmp(); lines.append(f'    {r} = fcmp.{p} {vec_type(w, "f")} {a}, {b2}')
            def cmp(x, y):
                un = math.isnan(x) or math.isnan(y)
                o = {'eq': x == y, 'ne': x != y, 'lt': x < y, 'le': x <= y, 'gt': x > y, 'ge': x >= y, 'rd': True, 'no': False}[p[1:] if p not in ('ord', 'uno') else ('rd' if p == 'ord' else 'no')]
                if p == 'ord': return not un
                if p == 'uno': return un
                if p[0] == 'o': return (not un) and o
                return un or o
            bits = [1 if cmp(x, y) else 0 for x, y in zip(av, bv)]
            return reduce_int(c, lines, r, 1, n), reduce_int_py(bits, 1)
        func(f'f{w}_fcmp_{p}', body)

# casts
def body(c, lines):
    a, av = build_input(c, lines, 32, 'i', [7, 4294967295, 1000, 2147483648], 3)
    f = c.tmp(); lines.append(f'    {f} = sitofp {vec_type(32)} {a} to {vec_type(32, "f")}')
    vals = [f32(float(sx(x, 32))) for x in av]
    return reduce_float(c, lines, f, 32, BITS // 32), reduce_float_py(vals, 32)
func('sitofp_4x32', body)
def body(c, lines):
    a, av = build_input(c, lines, 32, 'f', [1.75, -2.5, 1000.25, -0.5], 1)
    i = c.tmp(); lines.append(f'    {i} = fptosi {vec_type(32, "f")} {a} to {vec_type(32)}')
    return reduce_int(c, lines, i, 32, BITS // 32, signed=True), reduce_int_py([int(x) & 0xffffffff for x in av], 32, signed=True)
func('fptosi_4x32', body)
def body(c, lines):
    a, av = build_input(c, lines, 32, 'i', [7, 4294967295, 1000, 2147483648], 3)
    f = c.tmp(); lines.append(f'    {f} = uitofp {vec_type(32)} {a} to {vec_type(32, "f")}')
    return reduce_float(c, lines, f, 32, BITS // 32), reduce_float_py([f32(float(x)) for x in av], 32)
func('uitofp_4x32', body)
def body(c, lines):
    a, av = build_input(c, lines, 64, 'f', [1.75, -1000.25], 1)
    i = c.tmp(); lines.append(f'    {i} = fptosi {vec_type(64, "f")} {a} to {vec_type(64)}')
    return reduce_int(c, lines, i, 64, BITS // 64), reduce_int_py([int(x) & M64 for x in av], 64)
func('fptosi_2x64', body)
for w in (8, 16, 32, 64):
    n = BITS // w
    for ext in ('zext', 'sext') if n <= 16 else ():
        def body(c, lines, w=w, n=n, ext=ext):
            a, av = build_input(c, lines, w, 'i', int_consts[w], 3)
            b, bv = build_input(c, lines, w, 'i', int_consts2[w], 1)
            m = c.tmp(); lines.append(f'    {m} = icmp.ult {vec_type(w)} {a}, {b}')
            e = c.tmp(); lines.append(f'    {e} = {ext} <{n} x i1> {m} to {vec_type(w)}')
            bits = [1 if x < y else 0 for x, y in zip(av, bv)]
            vals = [(((1 << w) - 1) if ext == 'sext' else 1) if t else 0 for t in bits]
            return reduce_int(c, lines, e, w, n), reduce_int_py(vals, w)
        func(f'{ext}_mask_{w}', body)
    def body(c, lines, w=w, n=n):
        a, av = build_input(c, lines, w, 'i', int_consts[w], 3)
        t = c.tmp(); lines.append(f'    {t} = trunc {vec_type(w)} {a} to <{n} x i1>')
        nt = c.tmp(); lines.append(f'    {nt} = xor <{n} x i1> {t}, <{", ".join(["true"] * n)}>')
        return reduce_int(c, lines, nt, 1, n), reduce_int_py([1 - (x & 1) for x in av], 1)
    if n <= 16:
        func(f'trunc_mask_{w}', body)
    # bitcast to other lane width and back through arithmetic
    def body(c, lines, w=w, n=n):
        a, av = build_input(c, lines, w, 'i', int_consts[w], 3)
        w2 = 32 if w != 32 else 16
        bc = c.tmp(); lines.append(f'    {bc} = bitcast {vec_type(w)} {a} to {vec_type(w2)}')
        raw = 0
        for k, x in enumerate(av): raw |= (x & ((1 << w) - 1)) << (k * w)
        lanes = [(raw >> (k * w2)) & ((1 << w2) - 1) for k in range(BITS // w2)]
        return reduce_int(c, lines, bc, w2, BITS // w2), reduce_int_py(lanes, w2)
    func(f'bitcast_{w}', body)

# select with a scalar condition, extract/insert with variable index, shuffles
for w in (8, 16, 32, 64):
    n = BITS // w
    def body(c, lines, w=w, n=n):
        a, av = build_input(c, lines, w, 'i', int_consts[w], 3)
        b, bv = build_input(c, lines, w, 'i', int_consts2[w], 1)
        cond = c.tmp(); lines.append(f'    {cond} = icmp.sgt i64 %n, 3')
        s = c.tmp(); lines.append(f'    {s} = select i1 {cond}, {vec_type(w)} {a}, {b}')
        # variable index insert and extract
        idx = c.tmp(); lines.append(f'    {idx} = add i64 %n, 1')     # 6 -> wraps? keep in range by and
        idx2 = c.tmp(); lines.append(f'    {idx2} = and i64 {idx}, {n - 1}')
        e = c.tmp(); lines.append(f'    {e} = extractelement {vec_type(w)} {b}, i64 {idx2}')
        ins = c.tmp(); lines.append(f'    {ins} = insertelement {vec_type(w)} {s}, i{w} {e}, i64 {idx2}')
        ins2 = c.tmp(); lines.append(f'    {ins2} = insertelement {vec_type(w)} {ins}, i{w} 77, i64 0')
        k = (N + 1) & (n - 1)
        vals = list(av)
        vals[k] = bv[k]
        vals[0] = 77
        return reduce_int(c, lines, ins2, w, n), reduce_int_py(vals, w)
    func(f'select_insert_{w}', body)
    # shuffles: reverse of a, interleave a/b, single-source from b, with a poison lane (not read)
    for kind in ('reverse', 'interleave', 'second', 'rotate'):
        def body(c, lines, w=w, n=n, kind=kind):
            a, av = build_input(c, lines, w, 'i', int_consts[w], 3)
            b, bv = build_input(c, lines, w, 'i', int_consts2[w], 1)
            if kind == 'reverse': mask = [n - 1 - k for k in range(n)]
            elif kind == 'interleave': mask = [(k // 2) + (n if k % 2 else 0) for k in range(n)]
            elif kind == 'second': mask = [n + ((k * 3) % n) for k in range(n)]
            else: mask = [(k + 1) % n for k in range(n)]
            s = c.tmp(); lines.append(f'    {s} = shufflevector {vec_type(w)} {a}, {b}, <{n} x i32> <{", ".join(map(str, mask))}>')
            src = av + bv
            return reduce_int(c, lines, s, w, n), reduce_int_py([src[k] for k in mask], w)
        func(f'shuffle_{kind}_{w}', body)
    if BITS == 256:
        # The shapes the backend has single instructions for: the high half moved down (with
        # the high half of the result poison), a shuffle within the low half (and the low half
        # as it is), and a broadcast.
        for kind in ('high', 'low', 'same', 'cross', 'broadcast'):
            def body(c, lines, w=w, n=n, kind=kind):
                a, av = build_input(c, lines, w, 'i', int_consts[w], 3)
                b, bv = build_input(c, lines, w, 'i', int_consts2[w], 1)
                h = n // 2
                if kind == 'high': mask = [h + k for k in range(h)] + [None] * h
                elif kind == 'low': mask = [n + (k + 1) % h for k in range(h)] + [None] * h
                elif kind == 'same': mask = list(range(h)) + [None] * h
                elif kind == 'cross': mask = [h + (k + 1) % h for k in range(h)] + [None] * h
                else: mask = [n] * n
                text = ", ".join('poison' if k is None else str(k) for k in mask)
                s = c.tmp(); lines.append(f'    {s} = shufflevector {vec_type(w)} {a}, {b}, <{n} x i32> <{text}>')
                src = av + bv
                used = [k for k in mask if k is not None]
                return reduce_int(c, lines, s, w, len(used)), reduce_int_py([src[k] for k in used], w)
            func(f'shuffle_{kind}_{w}', body)

if BITS == 256:
    # More vectors live at once than there are registers: the allocator spills whole ymm
    # registers.
    def body(c, lines):
        w = 32
        a, av = build_input(c, lines, w, 'i', int_consts[w], 3)
        vs = []
        vals = []
        for k in range(20):
            v = c.tmp(); lines.append(f'    {v} = mul {vec_type(w)} {a}, <{", ".join([str(k + 3)] * (BITS // w))}>')
            vs.append(v); vals.append([(x * (k + 3)) & 0xffffffff for x in av])
        acc, accv = vs[0], vals[0]
        for v, vv in zip(vs[1:], vals[1:]):
            t = c.tmp(); lines.append(f'    {t} = add {vec_type(w)} {acc}, {v}')
            acc, accv = t, [(x + y) & 0xffffffff for x, y in zip(accv, vv)]
        for v, vv in zip(reversed(vs), reversed(vals)):
            t = c.tmp(); lines.append(f'    {t} = xor {vec_type(w)} {acc}, {v}')
            acc, accv = t, [x ^ y for x, y in zip(accv, vv)]
        return reduce_int(c, lines, acc, w, BITS // w), reduce_int_py(accv, w)
    func('spills', body)

for f32kind in (32, 64):
    def body(c, lines, w=f32kind):
        n = BITS // w
        a, av = build_input(c, lines, w, 'f', fconsts[w], 1)
        b, bv = build_input(c, lines, w, 'f', fconsts2[w], 1)
        mask = [(k + 1) % n + (n if k % 2 else 0) for k in range(n)]
        s = c.tmp(); lines.append(f'    {s} = shufflevector {vec_type(w, "f")} {a}, {b}, <{n} x i32> <{", ".join(map(str, mask))}>')
        idx = c.tmp(); lines.append(f'    {idx} = and i64 %n, {n - 1}')
        e = c.tmp(); lines.append(f'    {e} = extractelement {vec_type(w, "f")} {a}, i64 {idx}')
        ins = c.tmp(); lines.append(f'    {ins} = insertelement {vec_type(w, "f")} {s}, f{w} {e}, i64 0')
        src = av + bv
        vals = [src[k] for k in mask]; vals[0] = av[N & (n - 1)]
        return reduce_float(c, lines, ins, w, n), reduce_float_py(vals, w)
    func(f'float_lanes_{f32kind}', body)

print('; RUN: run @main', N)
print('; Generated by a script that computes every expected value with its own model of LIL')
if BITS == 128:
    print('; semantics. Every 128-bit vector shape: arithmetic, division (lane by lane), shifts by')
    print('; one amount and by varying ones, every compare predicate, conversions, masks, selects,')
    print('; lane access by constant and variable index, and shuffles. The backend selects SSE2 for')
    print('; what it can and scalarizes the rest; the interpreter and native code must agree.')
else:
    print('; semantics. Every 256-bit vector shape on x86-64-v3, in ymm registers: arithmetic,')
    print('; division (lane by lane), shifts by one amount and by varying ones, every compare')
    print('; predicate (whose masks are 128 bits, so compares go lane by lane), conversions, masks,')
    print('; selects, lane access by constant and variable index, and shuffles. The backend selects')
    print('; AVX2 for what it can and scalarizes the rest; the interpreter and native code must')
    print('; agree (natively only on hosts with AVX2).')
    print()
    print('cpu "x86-64-v3"')
print()
print('extern func @print_i64(i64)')
print()
for name, lines, res in funcs:
    print(f'func @{name}(i64 %n) -> i64 {{')
    print('entry:')
    for l in lines: print(l)
    print(f'    ret {res}')
    print('}')
    print()
print('func @main(i64 %n) {')
print('entry:')
for k, (name, lines, res) in enumerate(funcs):
    print(f'    %r{k} = call i64 @{name}(i64 %n)')
    print(f'    call void @print_i64(i64 %r{k})')
print('    ret')
print('}')
for k, v in enumerate(checks):
    print(f'; CHECK{"-NEXT" if k else ""}: print: {v}')
