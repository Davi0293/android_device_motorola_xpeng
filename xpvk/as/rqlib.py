#!/usr/bin/env python3
"""rqlib.py NAME lib.spv : one version of the ray query library as tables for spv_rq.c (struct rl_lib rl_NAME), to stdout.
Drops main; the rq_* functions get their ray query (and its two stacks) as a Private pointer and everything else by value; marks which words are ids."""
import struct, sys
name = sys.argv[1]; d = open(sys.argv[2], 'rb').read(); w = list(struct.unpack('<%dI' % (len(d) // 4), d)); bound = w[3]; ins = []; i = 5
while i < len(w): n = w[i] >> 16; ins.append([w[i] & 0xffff] + w[i + 1:i + n]); i += n
def new():
    global bound; bound += 1; return bound - 1
# operands that are ids, per opcode: 'i' id, 'l' literal, last letter repeats
S = { 19: 'i', 20: 'i', 21: 'il', 22: 'il', 23: 'iil', 24: 'iil', 25: 'iil', 28: 'i', 29: 'i', 30: 'i', 32: 'ili', 33: 'i', 39: 'il', 41: 'i', 42: 'i', 43: 'iil', 44: 'i', 54: 'iili', 55: 'i', 56: 'i', 57: 'i', 59: 'iili', 61: 'iiil', 62: 'iil', 65: 'i',
      71: 'il', 72: 'il', 79: 'iiiil', 80: 'i', 81: 'iiil', 95: 'i', 12: 'iiili', 245: 'i', 246: 'iil', 247: 'il', 248: 'i', 249: 'i', 250: 'iiil', 253: 'i', 254: 'i' }
for o in [109, 110, 111, 112, 113, 114, 115, 124, 126, 127, 128, 129, 130, 131, 132, 133, 136, 142, 143, 144, 145, 146, 147, 148, 154, 155, 156, 157, 164, 165, 166, 167, 168, 169, 170, 171, 172, 173, 174, 175, 176, 177, 178, 179, 180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191, 194, 195, 196, 197, 198, 199, 200, 205, 84]: S.setdefault(o, 'i')
def mask(x):
    s = S[x[0]]; return [s[min(k, len(s) - 1)] == 'i' for k in range(len(x) - 1)]
names = { x[1]: b''.join(struct.pack('<I', v) for v in x[2:]).split(b'\0')[0].decode() for x in ins if x[0] == 5 }
ext = [x[1] for x in ins if x[0] == 11][0]; first = [k for k, x in enumerate(ins) if x[0] == 54][0]
tb = [x for x in ins[:first] if x[0] == 59 and x[3] == 0]	# the texel buffer: its variable and types are the shader's
glob = [x for x in ins[:first] if x[0] in (19, 20, 21, 22, 23, 24, 25, 28, 29, 30, 32, 33, 39, 41, 42, 43, 44)]; ann = [x for x in ins[:first] if x[0] in (71, 72)]
ids = lambda pred: [x[1] for x in glob if pred(x)]
rq = [k for k, v in names.items() if v == 'RQ'][0]; ptype = { x[1]: (x[2], x[3]) for x in glob if x[0] == 32 }; arrays = { x[1] for x in glob if x[0] == 28 }; ann = [x for x in ann if x[1] in { g[1] for g in glob }]
funcs = []; cur = None
for x in ins[first:]:
    if x[0] == 54: cur = []
    cur.append(x)
    if x[0] == 56: funcs.append(cur)
priv = {}
def private(pt):	# the Private twin of a Function pointer type
    if pt not in priv: priv[pt] = new(); glob.append([32, priv[pt], 6, ptype[pt][1]])
    return priv[pt]
out = []; table = {}; stk = []
for f in funcs:
    n = names.get(f[0][2], ''); short = n.split('(')[0]
    if short == 'main': continue
    if short.startswith('rq_'):
        par = [x for x in f if x[0] == 55]; q = par[0][2]; assert ptype[par[0][1]] == (7, rq); par[0][1] = private(par[0][1]); mine = { q }; extra = []; types = [par[0][1]]
        for p in par[1:]:
            if ptype[p[1]][1] in arrays: stk.append(ptype[p[1]][1]); p[1] = private(p[1]); mine.add(p[2]); types.append(p[1]); continue
            t = ptype[p[1]][1]; v = new(); extra.append(([59, p[1], p[2], 7], [62, p[2], v])); p[1], p[2] = t, v; types.append(t)
        for x in f:
            if x[0] in (65, 66) and x[3] in mine: x[1] = private(x[1]); mine.add(x[2])
            assert x[0] != 57 or not mine & set(x[4:]), n
        same = [x[1] for x in glob if x[0] == 33 and x[2:] == [f[0][1]] + types]; ft = same[0] if same else new()
        if not same: glob.append([33, ft, f[0][1]] + types)
        f[0][4] = ft; lab = [k for k, x in enumerate(f) if x[0] == 248][0]; v = lab + 1
        while f[v][0] == 59: v += 1
        f[v:v] = [e[1] for e in extra]; f[lab + 1:lab + 1] = [e[0] for e in extra]; table[short] = f[0][2]
    out += f
while True:	# types and constants nobody uses
    used = { v for x in out + [g for g in glob if g[0] != 39] for v, m in zip(x[1:], mask(x)) if m and not (x in glob and v == x[2 if x[0] in (41, 42, 43, 44) else 1]) }
    keep = [x for x in glob if x[2 if x[0] in (41, 42, 43, 44) else 1] in used or x[0] in (19,)]
    if len(keep) == len(glob): break
    glob = keep
ann = [x for x in ann if x[1] in { g[1] for g in glob }]
def words(l):
    a, b = [], []
    for x in l: a.append((len(x)) << 16 | x[0]); b.append(0); a += x[1:]; b += [1 if m else 0 for m in mask(x)]
    return a, b
o = sys.stdout
for n, l in (('ann', ann), ('glob', glob), ('fn', out)):
    a, b = words(l); o.write('static const uint32_t %s_%s[%d] = {%s};\n' % (name, n, len(a), ','.join('0x%x' % v for v in a))); b += [0] * (-len(b) % 32)
    o.write('static const uint32_t %s_%s_id[%d] = {%s};\n' % (name, n, len(b) // 32, ','.join('0x%xu' % sum(b[k + j] << j for j in range(32)) for k in range(0, len(b), 32))))
g = lambda op, *r: [x[1] for x in glob if x[0] == op and x[2:] == list(r)][0]; f32 = g(22, 32); u32 = g(21, 32, 0)
pt = lambda t: [x[1] for x in glob if x[0] == 32 and x[2:] == [6, t]][0]	# the Private pointer
id = { 'BOUND': bound, 'EXT': ext, 'RQ': rq, 'VOID': g(19), 'UINT': u32, 'UVEC2': g(23, u32, 2), 'UVEC4': g(23, u32, 4), 'TRUE': [x[2] for x in glob if x[0] == 41][0], 'FALSE': [x[2] for x in glob if x[0] == 42][0], 'F16': int(any(x[0] == 22 and x[2] == 16 for x in glob)),
    'STACK': stk[0], 'PSTACK': pt(stk[0]), 'DEEP': stk[1], 'PDEEP': pt(stk[1]), 'PRQ': pt(rq), 'TB': tb[0][2] if tb else 0, 'TBTYPE': ptype[tb[0][1]][1] if tb else 0 }
id.update({ k[3:].upper(): v for k, v in table.items() })
o.write('static const rl_lib rl_%s = { %s, { %s } };\n' % (name, ', '.join('%s_%s, %s_%s_id, sizeof(%s_%s) / 4' % ((name, n) * 3) for n in ('ann', 'glob', 'fn')), ', '.join('[RL_%s] = %d' % x for x in id.items())))
print('library %s: %d words of code, %d ids' % (name, len(words(out)[0]), bound), file=sys.stderr)
