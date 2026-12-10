# Generates tests/lil/run_loop_vectorize.lil:
# python3 tests/lil/generators/run_loop_vectorize.py > tests/lil/run_loop_vectorize.lil
# The kernels are written as loops that test at the top, as a front end emits them; the
# pipeline rotates them before the vectorizer sees them. The test has no CHECK lines: the
# runner compares every level, native and interpreted, against the interpreter at O0.
out = []
out.append("""; RUN: run @main 40
; The loop vectorizer, checked at every level against the interpreter at O0: reductions of
; every kind and width, element-wise arithmetic, compares and selects, the induction variable
; used as a value, values passed out of the loop, every trip count from 0 to 40 (so the
; vector loop, the remainder and the skipped vector loop all run), start indexes past the
; bound, and arrays that overlap (where the run-time check must send the loop to the scalar
; version) or that are read ahead of where they are written.

extern func @print_i64(i64)

global @buf : [4096 x i8] = zeroinit
""")
src = r"""
; Fills the buffer with pseudo-random bytes.
func @fill(i64 %seed) {
entry:
    jmp head(0, %seed)
head(i64 %i, i64 %s):
    %c = icmp.ult i64 %i, 4096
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

; A hash of the whole buffer, so stores out of place show, after each round of kernels.
func @hash() -> i64 {
entry:
    jmp head(0, 17)
head(i64 %i, i64 %h):
    %c = icmp.ult i64 %i, 512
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

; Sum of i32 elements a[s..n), signed bounds; also the final index.
func @sum32(ptr %a, i64 %s, i64 %n) -> i64 {
entry:
    jmp head(%s, 0)
head(i64 %i, i32 %acc):
    %c = icmp.slt i64 %i, %n
    br %c, body, exit
body:
    %off = mul i64 %i, 4
    %p = ptradd %a, i64 %off
    %v = load i32, %p, align 4
    %acc2 = add i32 %acc, %v
    %i2 = add i64 %i, 1
    jmp head(%i2, %acc2)
exit:
    %w = sext i32 %acc to i64
    %k = mul i64 %i, 1000003
    %r = add i64 %w, %k
    ret %r
}

; y[i] = x[i] * k + y[i], unsigned bound.
func @saxpy(ptr %x, ptr %y, i32 %k, i64 %n) {
entry:
    jmp head(0)
head(i64 %i):
    %c = icmp.ult i64 %i, %n
    br %c, body, exit
body:
    %off = shl i64 %i, 2
    %px = ptradd %x, i64 %off
    %py = ptradd %y, i64 %off
    %vx = load i32, %px, align 4
    %vy = load i32, %py, align 4
    %m = mul i32 %vx, %k
    %s = add i32 %m, %vy
    store i32 %s, %py, align 4
    %i2 = add i64 %i, 1
    jmp head(%i2)
exit:
    ret
}

; Byte reductions: xor, or, and, add, in one loop.
func @bytes(ptr %a, i64 %n) -> i64 {
entry:
    jmp head(0, 0, 0, -1, 0)
head(i64 %i, i8 %x, i8 %o, i8 %an, i8 %ad):
    %c = icmp.ne i64 %i, %n
    br %c, body, exit
body:
    %p = ptradd %a, i64 %i
    %v = load i8, %p
    %x2 = xor i8 %x, %v
    %o2 = or i8 %v, %o
    %an2 = and i8 %an, %v
    %ad2 = add i8 %ad, %v
    %i2 = add i64 %i, 1
    jmp head(%i2, %x2, %o2, %an2, %ad2)
exit:
    %x3 = zext i8 %x to i64
    %o3 = zext i8 %o to i64
    %an3 = zext i8 %an to i64
    %ad3 = zext i8 %ad to i64
    %o4 = shl i64 %o3, 8
    %an4 = shl i64 %an3, 16
    %ad4 = shl i64 %ad3, 24
    %r1 = or i64 %x3, %o4
    %r2 = or i64 %r1, %an4
    %r3 = or i64 %r2, %ad4
    ret %r3
}

; 16-bit: c[i] = (a[i] * 3) >> 2 (arithmetic) + b[i]; sum of products as a reduction.
func @shorts(ptr %a, ptr %b, ptr %c, i64 %n) -> i64 {
entry:
    jmp head(0, 0)
head(i64 %i, i16 %acc):
    %t = icmp.ult i64 %i, %n
    br %t, body, exit
body:
    %off = mul i64 %i, 2
    %pa = ptradd %a, i64 %off
    %pb = ptradd %b, i64 %off
    %pc = ptradd %c, i64 %off
    %va = load i16, %pa
    %vb = load i16, %pb
    %m = mul i16 %va, 3
    %sh = ashr i16 %m, 2
    %s = add i16 %sh, %vb
    store i16 %s, %pc
    %pr = mul i16 %va, %vb
    %acc2 = add i16 %acc, %pr
    %i2 = add i64 %i, 1
    jmp head(%i2, %acc2)
exit:
    %r = sext i16 %acc to i64
    ret %r
}

; 64-bit: product reduction is not vectorized (no 64-bit multiply), sum is; the induction
; variable as a value.
func @longs(ptr %a, i64 %n) -> i64 {
entry:
    jmp head(0, 0, 1)
head(i64 %i, i64 %s, i64 %p):
    %t = icmp.slt i64 %i, %n
    br %t, body, exit
body:
    %off = shl i64 %i, 3
    %pa = ptradd %a, i64 %off
    %v = load i64, %pa
    %w = add i64 %v, %i
    store i64 %w, %pa
    %s2 = add i64 %s, %w
    %p2 = mul i64 %p, %v
    %i2 = add i64 %i, 1
    jmp head(%i2, %s2, %p2)
exit:
    %r = xor i64 %s, %p
    ret %r
}

; 64-bit sum with the induction variable stored: a[i] = i + k.
func @iota(ptr %a, i64 %k, i64 %n) -> i64 {
entry:
    jmp head(0, 0)
head(i64 %i, i64 %s):
    %t = icmp.ult i64 %i, %n
    br %t, body, exit
body:
    %off = shl i64 %i, 3
    %pa = ptradd %a, i64 %off
    %w = add i64 %i, %k
    store i64 %w, %pa
    %s2 = add i64 %s, %w
    %i2 = add i64 %i, 1
    jmp head(%i2, %s2)
exit:
    ret %s
}

; c[i] = max(a[i], b[i]) as signed i32, and a count of a[i] < b[i].
func @maxes(ptr %a, ptr %b, ptr %c, i64 %n) -> i64 {
entry:
    jmp head(0, 0)
head(i64 %i, i32 %cnt):
    %t = icmp.ult i64 %i, %n
    br %t, body, exit
body:
    %off = shl i64 %i, 2
    %pa = ptradd %a, i64 %off
    %pb = ptradd %b, i64 %off
    %pc = ptradd %c, i64 %off
    %va = load i32, %pa
    %vb = load i32, %pb
    %lt = icmp.slt i32 %va, %vb
    %mx = select i1 %lt, i32 %vb, %va
    store i32 %mx, %pc
    %one = zext i1 %lt to i32
    %cnt2 = add i32 %cnt, %one
    %i2 = add i64 %i, 1
    jmp head(%i2, %cnt2)
exit:
    %r = zext i32 %cnt to i64
    ret %r
}

; Floats: c[i] = a[i] * b[i] + 0.5 in f32.
func @floats(ptr %a, ptr %b, ptr %c, i64 %n) {
entry:
    jmp head(0)
head(i64 %i):
    %t = icmp.ult i64 %i, %n
    br %t, body, exit
body:
    %o4 = shl i64 %i, 2
    %pa = ptradd %a, i64 %o4
    %pb = ptradd %b, i64 %o4
    %pc = ptradd %c, i64 %o4
    %ia = load i32, %pa
    %ib = load i32, %pb
    %fa = sitofp i32 %ia to f32
    %fb = sitofp i32 %ib to f32
    %m = fmul f32 %fa, %fb
    %s = fadd f32 %m, 0.5
    %lt = fcmp.olt f32 %s, 1000.0
    %cl = select i1 %lt, f32 %s, 1000.0
    store f32 %cl, %pc
    %i2 = add i64 %i, 1
    jmp head(%i2)
exit:
    ret
}

; A reassociable f64 sum of squares of small integers (made exactly with the 2^52 trick, so
; the sum is the same in any order), and a product that may not be reassociated.
func @doubles(ptr %d, i64 %n) -> i64 {
entry:
    jmp head(0, 0.0)
head(i64 %i, f64 %acc):
    %t = icmp.ult i64 %i, %n
    br %t, body, exit
body:
    %o8 = shl i64 %i, 3
    %pd = ptradd %d, i64 %o8
    %id = load i64, %pd
    %sm = and i64 %id, 1023
    %big = or i64 %sm, 4841369599423283200
    %fb2 = bitcast i64 %big to f64
    %fd = fsub f64 %fb2, 4503599627370496.0
    %sq = fmul f64 %fd, %fd
    %acc2 = fadd.reassoc f64 %acc, %sq
    %i2 = add i64 %i, 1
    jmp head(%i2, %acc2)
exit:
    %r = bitcast f64 %acc to i64
    ret %r
}

func @product(ptr %d, i64 %n) -> i64 {
entry:
    jmp head(0, 1.0)
head(i64 %i, f64 %acc):
    %t = icmp.ult i64 %i, %n
    br %t, body, exit
body:
    %o8 = shl i64 %i, 3
    %pd = ptradd %d, i64 %o8
    %x = load f64, %pd
    %acc2 = fmul f64 %acc, %x
    %i2 = add i64 %i, 1
    jmp head(%i2, %acc2)
exit:
    %r = bitcast f64 %acc to i64
    ret %r
}

; Loop-carried: a[i] = a[i + 1] + 1 reads ahead, b[i + 1] = b[i] + 1 reads behind; neither
; may be vectorized as written (the vectorizer leaves both alone).
func @shift(ptr %a, i64 %n) {
entry:
    jmp head(0)
head(i64 %i):
    %t = icmp.ult i64 %i, %n
    br %t, body, exit
body:
    %off = shl i64 %i, 2
    %p = ptradd %a, i64 %off
    %q = ptradd %p, i64 4
    %v = load i32, %q
    %w = add i32 %v, 1
    store i32 %w, %p
    %i2 = add i64 %i, 1
    jmp head(%i2)
exit:
    ret
}

func @shift_back(ptr %a, i64 %n) {
entry:
    jmp head(0)
head(i64 %i):
    %t = icmp.ult i64 %i, %n
    br %t, body, exit
body:
    %off = shl i64 %i, 2
    %p = ptradd %a, i64 %off
    %q = ptradd %p, i64 4
    %v = load i32, %p
    %w = add i32 %v, 1
    store i32 %w, %q
    %i2 = add i64 %i, 1
    jmp head(%i2)
exit:
    ret
}

; A rotated loop that leaves on eq, passing out the index after the last trip and the last
; trip's own;
; logical shifts.
func @rotated(ptr %a, i64 %s, i64 %n) -> i64 {
entry:
    %e = icmp.eq i64 %s, %n
    br %e, out(0, 0, 0), loop(%s, 0)
loop(i64 %i, i32 %x):
    %off = shl i64 %i, 2
    %p = ptradd %a, i64 %off
    %v = load i32, %p
    %l = lshr i32 %v, 3
    %h = shl i32 %v, 5
    %m = xor i32 %l, %h
    store i32 %m, %p
    %x2 = xor i32 %x, %m
    %i2 = add i64 %i, 1
    %done = icmp.eq i64 %i2, %n
    br %done, out(%i2, %i, %x2), loop(%i2, %x2)
out(i64 %last, i64 %prev, i32 %r):
    %r64 = zext i32 %r to i64
    %k = shl i64 %last, 32
    %z = xor i64 %k, %r64
    %q = shl i64 %prev, 48
    %z2 = xor i64 %z, %q
    ret %z2
}

func @report(i64 %v) {
entry:
    call void @print_i64(i64 %v)
    ret
}

export func @main(i64 %max) -> i32 {
entry:
    call void @fill(i64 1)
    jmp head(0)
head(i64 %n):
    %t = icmp.ule i64 %n, %max
    br %t, body, done
body:
    %b8 = ptradd @buf, i64 8
    %b260 = ptradd @buf, i64 260
    %b1024 = ptradd @buf, i64 1024
    %b1028 = ptradd @buf, i64 1028
    %b2048 = ptradd @buf, i64 2048
    %b2052 = ptradd @buf, i64 2052
    %b3000 = ptradd @buf, i64 3000
    %b3500 = ptradd @buf, i64 3504
    %r1 = call i64 @sum32(ptr %b8, i64 3, i64 %n)
    call void @report(i64 %r1)
    %neg = sub i64 0, 3
    %r1b = call i64 @sum32(ptr %b260, i64 %neg, i64 %n)
    call void @report(i64 %r1b)
    %r1c = call i64 @sum32(ptr %b260, i64 %n, i64 5)
    call void @report(i64 %r1c)
    call void @saxpy(ptr %b1024, ptr %b2048, i32 7, i64 %n)
    call void @report(i64 0)
    call void @saxpy(ptr %b1024, ptr %b1028, i32 -3, i64 %n)
    call void @report(i64 1)
    call void @saxpy(ptr %b1028, ptr %b1024, i32 5, i64 %n)
    call void @report(i64 2)
    call void @saxpy(ptr %b2048, ptr %b2048, i32 3, i64 %n)
    call void @report(i64 3)
    %r2 = call i64 @bytes(ptr %b3000, i64 %n)
    call void @report(i64 %r2)
    %r3 = call i64 @shorts(ptr %b1024, ptr %b2052, ptr %b3000, i64 %n)
    call void @report(i64 %r3)
    %r3b = call i64 @shorts(ptr %b1024, ptr %b2052, ptr %b1028, i64 %n)
    call void @report(i64 %r3b)
    %r4 = call i64 @longs(ptr %b3500, i64 %n)
    call void @report(i64 %r4)
    %r5 = call i64 @iota(ptr %b2048, i64 %n, i64 %n)
    call void @report(i64 %r5)
    %r6 = call i64 @maxes(ptr %b1024, ptr %b1028, ptr %b2048, i64 %n)
    call void @report(i64 %r6)
    %r6b = call i64 @maxes(ptr %b1024, ptr %b2048, ptr %b1028, i64 %n)
    call void @report(i64 %r6b)
    call void @floats(ptr %b1024, ptr %b2048, ptr %b3000, i64 %n)
    call void @report(i64 6)
    %r7 = call i64 @doubles(ptr %b3500, i64 %n)
    call void @report(i64 %r7)
    %b3600 = ptradd @buf, i64 3600
    %r7b = call i64 @product(ptr %b3600, i64 %n)
    call void @report(i64 %r7b)
    call void @shift(ptr %b1024, i64 %n)
    call void @report(i64 4)
    call void @shift_back(ptr %b2048, i64 %n)
    call void @report(i64 5)
    %r8 = call i64 @rotated(ptr %b3000, i64 0, i64 %n)
    call void @report(i64 %r8)
    %h = call i64 @hash()
    call void @print_i64(i64 %h)
    %n2 = add i64 %n, 1
    jmp head(%n2)
done:
    ret 0
}
"""
out.append(src)
print("\n".join(out))
