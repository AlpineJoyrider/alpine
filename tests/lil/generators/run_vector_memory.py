# Generates tests/lil/run_vector_memory.lil with its expected output:
# python3 tests/lil/generators/run_vector_memory.py > tests/lil/run_vector_memory.lil
import struct
M=(1<<64)-1
def sx(v,w): v&=(1<<w)-1; return v-(1<<w) if v>>(w-1) else v
def f32(x): return struct.unpack('<f',struct.pack('<f',x))[0]
N=37
L=[]
L.append('; RUN: run @main 37')
L.append('; Vectors in memory, loops, calls and registers: unaligned loads and stores, vector')
L.append('; accumulators as block parameters, vector arguments and results, more vectors live')
L.append('; across a call than there are xmm registers (so they spill), and lane indexes past')
L.append('; the end (poison, but they must not touch memory outside the vector).')
L.append('')
L.append('extern func @print_i64(i64)')
L.append('')
# dot: arrays of i32 at a 4-byte offset; sum a[i]*b[i] with vector accumulator, n multiple of 4
L.append('''func @dot(ptr %a, ptr %b, i64 %n) -> i64 {
entry:
    jmp loop(0, <0, 0, 0, 0>)
loop(i64 %i, <4 x i32> %acc):
    %off = mul i64 %i, 4
    %pa = ptradd %a, i64 %off
    %pb = ptradd %b, i64 %off
    %va = load <4 x i32>, %pa, align 4
    %vb = load <4 x i32>, %pb, align 4
    %m = mul <4 x i32> %va, %vb
    %acc2 = add <4 x i32> %acc, %m
    %i2 = add i64 %i, 4
    %done = icmp.uge i64 %i2, %n
    br %done, exit(%acc2), loop(%i2, %acc2)
exit(<4 x i32> %r):
    %h = shufflevector <4 x i32> %r, poison, <4 x i32> <2, 3, 0, 1>
    %s = add <4 x i32> %r, %h
    %h2 = shufflevector <4 x i32> %s, poison, <4 x i32> <1, 0, 3, 2>
    %s2 = add <4 x i32> %s, %h2
    %x = extractelement <4 x i32> %s2, i64 0
    %w = sext i32 %x to i64
    ret %w
}
''')
# fill arrays: a[i] = i*n % 1000 - 300, b[i] = (i*7 + n) % 50 ; write via vector stores at odd alignment
L.append('''func @fill(ptr %p, i64 %count, i64 %k, i64 %c) {
entry:
    jmp loop(0)
loop(i64 %i):
    %ki = mul i64 %i, %k
    %v = add i64 %ki, %c
    %r = urem i64 %v, 1000
    %t = trunc i64 %r to i32
    %off = mul i64 %i, 4
    %q = ptradd %p, i64 %off
    store i32 %t, %q, align 4
    %i2 = add i64 %i, 1
    %done = icmp.uge i64 %i2, %count
    br %done, exit, loop(%i2)
exit:
    ret
}
''')
# vector args/results
L.append('''func @blend(<4 x f32> %x, <2 x i64> %y, <4 x i1> %m, f64 %s) -> <4 x f32> {
entry:
    %yy = bitcast <2 x i64> %y to <4 x i32>
    %yf = sitofp <4 x i32> %yy to <4 x f32>
    %sel = select <4 x i1> %m, <4 x f32> %x, %yf
    %s32 = fptrunc f64 %s to f32
    %si = insertelement <4 x f32> poison, f32 %s32, i64 0
    %ss = shufflevector <4 x f32> %si, poison, <4 x i32> <0, 0, 0, 0>
    %r = fmul <4 x f32> %sel, %ss
    ret %r
}
''')
L.append('''func @call_blend(i64 %n) -> i64 {
entry:
    %f = sitofp i64 %n to f32
    %v0 = insertelement <4 x f32> <1.5, 2.5, 3.5, 4.5>, f32 %f, i64 2
    %y0 = insertelement <2 x i64> <0, 0>, i64 %n, i64 1
    %y = add <2 x i64> %y0, <8589934593, 3>
    %c = icmp.ugt <4 x i32> <1, 5, 9, 13>, <4, 4, 4, 4>
    %r = call <4 x f32> @blend(<4 x f32> %v0, <2 x i64> %y, <4 x i1> %c, f64 0.5)
    %r0 = extractelement <4 x f32> %r, i64 0
    %r1 = extractelement <4 x f32> %r, i64 1
    %r2 = extractelement <4 x f32> %r, i64 2
    %r3 = extractelement <4 x f32> %r, i64 3
    %a = fadd f32 %r0, %r1
    %b = fadd f32 %r2, %r3
    %t = fadd f32 %a, %b
    %t8 = fmul f32 %t, 8.0
    %i = fptosi f32 %t8 to i64
    ret %i
}
''')
# python: blend
n=N
v0=[1.5,2.5,f32(float(n)),4.5]
y=[(0+8589934593)&M,(n+3)&M]
yy=[y[0]&0xffffffff,(y[0]>>32)&0xffffffff,y[1]&0xffffffff,(y[1]>>32)&0xffffffff]
yf=[f32(float(sx(x,32))) for x in yy]
c=[1>4,5>4,9>4,13>4]
sel=[x if m else z for x,z,m in zip(v0,yf,c)]
r=[f32(x*f32(0.5)) for x in sel]
a=f32(r[0]+r[1]); b=f32(r[2]+r[3]); t=f32(a+b); t8=f32(t*8.0)
blend_expect=int(t8)
# spills: 20 vectors live across a call
lines=['func @spill(i64 %n) -> i64 {','entry:','    %b0 = insertelement <2 x i64> poison, i64 %n, i64 0','    %b = shufflevector <2 x i64> %b0, poison, <2 x i32> <0, 0>']
vals=[]
for k in range(20):
    lines.append(f'    %v{k} = add <2 x i64> %b, <{k*3+1}, {k*5+2}>')
    vals.append([n+k*3+1, n+k*5+2])
lines.append('    call void @print_i64(i64 %n)')
acc='%v0'; av=vals[0]
for k in range(1,20):
    lines.append(f'    %a{k} = mul <2 x i64> {acc}, <3, 5>' if False else f'    %a{k} = xor <2 x i64> {acc}, %v{k}')
    av=[x^y for x,y in zip(av,vals[k])]
    lines.append(f'    %s{k} = add <2 x i64> %a{k}, %v{k}')
    av=[(x+y)&M for x,y in zip(av,vals[k])]
    acc=f'%s{k}'
lines.append(f'    %e0 = extractelement <2 x i64> {acc}, i64 0')
lines.append(f'    %e1 = extractelement <2 x i64> {acc}, i64 1')
lines.append('    %e1x = mul i64 %e1, 1000')
lines.append('    %r = add i64 %e0, %e1x')
lines.append('    ret %r')
lines.append('}')
L.append('\n'.join(lines)+'\n')
spill_expect=sx(av[0]+av[1]*1000,64)
# out of range lanes: must not write outside
L.append('''func @out_of_range(i64 %n) -> i64 {
entry:
    %slot = alloca [4 x i64], align 16
    store i64 1111, %slot, align 8
    %p2 = ptradd %slot, i64 24
    store i64 2222, %p2, align 8
    %idx = add i64 %n, 100
    %v = insertelement <2 x i64> <5, 6>, i64 99, i64 %idx
    %v2 = insertelement <4 x i32> <1, 2, 3, 4>, i32 7, i64 %idx
    %e = extractelement <2 x i64> <5, 6>, i64 %idx
    %x = load i64, %slot, align 8
    %y = load i64, %p2, align 8
    %r = add i64 %x, %y
    ret %r
}
''')
L.append('''func @main(i64 %n) {
entry:
    %a = alloca [70 x i32], align 16
    %b = alloca [70 x i32], align 16
    %a1 = ptradd %a, i64 4
    %b1 = ptradd %b, i64 4
    call void @fill(ptr %a1, i64 64, i64 %n, i64 17)
    call void @fill(ptr %b1, i64 64, i64 7, i64 %n)
    %d = call i64 @dot(ptr %a1, ptr %b1, i64 64)
    call void @print_i64(i64 %d)
    %c = call i64 @call_blend(i64 %n)
    call void @print_i64(i64 %c)
    %s = call i64 @spill(i64 %n)
    call void @print_i64(i64 %s)
    %o = call i64 @out_of_range(i64 %n)
    call void @print_i64(i64 %o)
    ret
}''')
A=[((i*n+17)%1000) for i in range(64)]
B=[((i*7+n)%1000) for i in range(64)]
dot=sum(sx(x*y,32) for x,y in zip(A,B))
dot=sx(dot&0xffffffff,32)
exp=[dot,blend_expect,n,spill_expect,3333]
print('\n'.join(L))
print('; CHECK: print: %d' % exp[0])
for e in exp[1:]: print('; CHECK-NEXT: print: %d' % e)
