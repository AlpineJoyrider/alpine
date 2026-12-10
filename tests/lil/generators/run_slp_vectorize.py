# Generates tests/lil/run_slp_vectorize.lil:
# python3 tests/lil/generators/run_slp_vectorize.py > tests/lil/run_slp_vectorize.lil
# The test has no CHECK lines: the runner compares every level, native and interpreted,
# against the interpreter at O0, where nothing is vectorized.

TYPES = {"i8": 1, "i16": 2, "i32": 4, "i64": 8, "f32": 4, "f64": 8}

out = []
w = out.append
w("""; RUN: run @main 6
; The SLP vectorizer, checked at every level against the interpreter at O0. Each kernel does
; the same thing to every element of a small group in straight-line code: element-wise
; arithmetic of two arrays (operands in either order), with a constant per lane, with one
; value for every lane, with values that are not in memory (gathered), shifts, and stores
; written in reverse order. main runs each kernel on overlapping and separate parts of one
; buffer, so the vectorizer must leave the overlapping cases alone or get them right.

extern func @print_i64(i64)

global @buf : [1024 x i8] = zeroinit
""")

def lanes(t):
    return 16 // TYPES[t]

def kernel(name, t, op, operand_b, reverse=False, swap_odd=False, shift=None):
    """dst[k] = op(a[k], b_k) for each lane k; operand_b(k) gives LIL text of b_k or 'load'."""
    n = lanes(t)
    size = TYPES[t]
    w(f"export func @{name}(ptr %d, ptr %a, ptr %b, {t} %x, {t} %y) {{")
    w("entry:")
    order = list(range(n))
    if reverse:
        order.reverse()
    for k in order:
        w(f"    %d{k} = ptradd %d, i64 {k * size}")
        w(f"    %a{k} = ptradd %a, i64 {k * size}")
        w(f"    %va{k} = load {t}, %a{k}")
        rhs = operand_b(k) if operand_b else None
        if rhs == "load":
            w(f"    %b{k} = ptradd %b, i64 {k * size}")
            w(f"    %vb{k} = load {t}, %b{k}")
            rhs = f"%vb{k}"
        if shift is not None:
            w(f"    %r{k} = {op} {t} %va{k}, {shift}")
        elif swap_odd and k % 2 == 1:
            w(f"    %r{k} = {op} {t} {rhs}, %va{k}")
        else:
            w(f"    %r{k} = {op} {t} %va{k}, {rhs}")
        w(f"    store {t} %r{k}, %d{k}")
    w("    ret")
    w("}")
    w("")

kernel("add32", "i32", "add", lambda k: "load", swap_odd=True)
kernel("sub16", "i16", "sub", lambda k: "load")
kernel("xor8", "i8", "xor", lambda k: str((k * 37 + 11) % 256 - 128))
kernel("mul32", "i32", "mul", lambda k: "%x")
kernel("sub64", "i64", "sub", lambda k: "%x" if k == 0 else "%y")
kernel("shl16", "i16", "shl", None, shift=3)
kernel("lshr32", "i32", "lshr", None, shift=7, reverse=True)
kernel("and64", "i64", "and", lambda k: "load", reverse=True)

# Floats: every lane does exactly what its scalar did, so the results match bit for bit.
kernel("fmul32", "f32", "fmul", lambda k: "%x")
kernel("fadd64", "f64", "fadd", lambda k: "load", swap_odd=True)
kernel("fsub32", "f32", "fsub", lambda k: "load", reverse=True)

# A store in the middle of the group that may overwrite what later lanes load.
w("""export func @clobber(ptr %d, ptr %a, ptr %c) {
entry:
    %a0 = load i32, %a
    %r0 = add i32 %a0, 1
    store i32 %r0, %d
    %a1p = ptradd %a, i64 4
    %a1 = load i32, %a1p
    %r1 = add i32 %a1, 2
    %d1 = ptradd %d, i64 4
    store i32 %r1, %d1
    store i32 77, %c
    %a2p = ptradd %a, i64 8
    %a2 = load i32, %a2p
    %r2 = add i32 %a2, 3
    %d2 = ptradd %d, i64 8
    store i32 %r2, %d2
    %a3p = ptradd %a, i64 12
    %a3 = load i32, %a3p
    %r3 = add i32 %a3, 4
    %d3 = ptradd %d, i64 12
    store i32 %r3, %d3
    ret
}
""")

w("""; Fills the buffer with pseudo-random bytes.
func @fill(i64 %seed) {
entry:
    jmp head(0, %seed)
head(i64 %i, i64 %s):
    %c = icmp.ult i64 %i, 1024
    br %c, body, exit
body:
    %s1 = mul i64 %s, 6364136223846793005
    %s2 = add i64 %s1, 1442695040888963407
    %b = lshr i64 %s2, 33
    %t = trunc i64 %b to i8
    %p = ptradd @buf, i64 %i
    store i8 %t, %p
    %i2 = add i64 %i, 1
    jmp head(%i2, %s2)
exit:
    ret
}

func @hash() -> i64 {
entry:
    jmp head(0, 17)
head(i64 %i, i64 %h):
    %c = icmp.ult i64 %i, 128
    br %c, body, exit
body:
    %o = shl i64 %i, 3
    %p = ptradd @buf, i64 %o
    %x = load i64, %p
    %h1 = mul i64 %h, 1099511628211
    %h2 = xor i64 %h1, %x
    %i2 = add i64 %i, 1
    jmp head(%i2, %h2)
exit:
    ret %h
}
""")

# Offsets (destination, a, b) of each case: separate arrays, in place, and overlapping by
# part of a vector either way. Kernel j of a case works 16 * j bytes further on, so no kernel's
# stores are dead. All multiples of 8, so every type is aligned.
cases = [(0, 256, 512), (256, 256, 512), (264, 256, 512), (256, 264, 520), (512, 512, 512),
         (40, 32, 48)]
calls = [("add32", "i32", "5", "6"), ("sub16", "i16", "5", "6"), ("xor8", "i8", "5", "6"),
         ("mul32", "i32", "-7", "6"), ("sub64", "i64", "1234567", "-99"),
         ("shl16", "i16", "0", "0"), ("lshr32", "i32", "0", "0"), ("and64", "i64", "0", "0"),
         ("fmul32", "f32", "1.5", "0.0"), ("fadd64", "f64", "0.0", "0.0"),
         ("fsub32", "f32", "0.0", "0.0")]
w("export func @main(i64 %rounds) -> i32 {")
w("entry:")
w("    call void @fill(i64 3)")
w("    jmp head(0)")
w("head(i64 %r):")
w("    %go = icmp.ult i64 %r, %rounds")
w("    br %go, body, done")
w("body:")
for ci, (d, a, b) in enumerate(cases):
    for j, (name, t, x, y) in enumerate(calls):
        v = f"{ci}_{j}"
        w(f"    %d{v} = ptradd @buf, i64 {d + 16 * j}")
        w(f"    %a{v} = ptradd @buf, i64 {a + 16 * j}")
        w(f"    %b{v} = ptradd @buf, i64 {b + 16 * j}")
        w(f"    call void @{name}(ptr %d{v}, ptr %a{v}, ptr %b{v}, {t} {x}, {t} {y})")
    w(f"    %h{ci} = call i64 @hash()")
    w(f"    call void @print_i64(i64 %h{ci})")
    c = (d + 4) if ci % 2 == 0 else (a + 8)
    w(f"    %c{ci} = ptradd @buf, i64 {c}")
    w(f"    call void @clobber(ptr %d{ci}_0, ptr %a{ci}_0, ptr %c{ci})")
    w(f"    %k{ci} = call i64 @hash()")
    w(f"    call void @print_i64(i64 %k{ci})")
w("    %r2 = add i64 %r, 1")
w("    jmp head(%r2)")
w("done:")
w("    ret 0")
w("}")
print("\n".join(out))
