#!/usr/bin/env python3
"""ONNX -> compact .nn blob (own tiny engine). usage: onnx2nn.py in.onnx out.nn [--fp16]"""
import sys, struct, numpy as np, onnx
from onnx import numpy_helper, helper
OPS = dict(Conv=1, PRelu=2, Add=3, Mul=4, Relu=5, Sigmoid=6, GAP=7, Flatten=8, Gemm=9, Affine=10)
src, dst = sys.argv[1], sys.argv[2]; fp16 = '--fp16' in sys.argv
m = onnx.load(src); g = m.graph
init = {i.name: numpy_helper.to_array(i).astype(np.float32) if i.data_type in (1,) else numpy_helper.to_array(i) for i in g.initializer}
for n in g.node:
    if n.op_type == 'Constant':
        init[n.output[0]] = numpy_helper.to_array(n.attribute[0].t)
ids = {}; consts = []; ops = []
def tid(name):
    if name not in ids: ids[name] = len(ids)
    return ids[name]
def const(arr):
    name = f'__c{len(consts)}'; i = tid(name); consts.append((i, np.ascontiguousarray(arr, dtype=np.float32))); return i
inp = g.input[0].name if g.input[0].name not in init else [i for i in g.input if i.name not in init][0].name
tid(inp); ishape = [d.dim_value or 1 for d in g.input[0].type.tensor_type.shape.dim]
for n in g.node:
    t = n.op_type; at = {a.name: helper.get_attribute_value(a) for a in n.attribute}
    if t == 'Constant': continue
    o = tid(n.output[0])
    if t == 'Conv':
        w = init[n.input[1]]; b = init[n.input[2]] if len(n.input) > 2 else np.zeros(w.shape[0], np.float32)
        assert at.get('dilations', [1,1]) == [1,1]
        p = at.get('pads', [0,0,0,0]); s = at.get('strides', [1,1])
        assert p[0] == p[2] and p[1] == p[3]
        ops.append((OPS['Conv'], [tid(n.input[0]), const(w), const(b)], o, [at.get('group', 1), s[0], s[1], p[0], p[1]]))
    elif t == 'PRelu':
        ops.append((OPS['PRelu'], [tid(n.input[0]), const(init[n.input[1]].reshape(-1))], o, []))
    elif t in ('Add', 'Mul'):
        ops.append((OPS[t], [tid(n.input[0]), tid(n.input[1])], o, []))
    elif t in ('Relu', 'Sigmoid'):
        ops.append((OPS[t], [tid(n.input[0])], o, []))
    elif t == 'GlobalAveragePool':
        ops.append((OPS['GAP'], [tid(n.input[0])], o, []))
    elif t in ('Flatten', 'Reshape'):
        ops.append((OPS['Flatten'], [tid(n.input[0])], o, []))
    elif t in ('Gemm', 'MatMul'):
        W = init[n.input[1]]
        if t == 'Gemm':
            if not at.get('transB', 0): W = W.T
            b = init[n.input[2]] if len(n.input) > 2 else np.zeros(W.shape[0], np.float32)
        else:  # x[1,in] @ W[in,out]
            W = W.T; b = np.zeros(W.shape[0], np.float32)
        ops.append((OPS['Gemm'], [tid(n.input[0]), const(W), const(b)], o, []))
    elif t == 'BatchNormalization':
        sc, bi, mu, var = (init[n.input[i]] for i in range(1, 5))
        s = sc / np.sqrt(var + at.get('epsilon', 1e-5)); sh = bi - mu * s
        ops.append((OPS['Affine'], [tid(n.input[0]), const(s), const(sh)], o, []))
    else:
        raise SystemExit('unsupported op ' + t)
out = tid(g.output[0].name)
blob = bytearray(b'NN01')
blob += struct.pack('<7I', len(ids), len(consts), len(ops), tid(inp), out, len(ishape), 0)
blob += struct.pack('<%dI' % len(ishape), *ishape)
for i, a in consts:
    half = fp16 and a.size > 256
    blob += struct.pack('<4I', i, 1 if half else 0, a.ndim, a.size) + struct.pack('<%dI' % a.ndim, *a.shape)
    blob += (a.astype('<f2') if half else a.astype('<f4')).tobytes()
for t, ins, o, par in ops:
    blob += struct.pack('<III', t, len(ins), len(par)) + struct.pack('<%dI' % len(ins), *ins) + struct.pack('<I', o)
    blob += struct.pack('<%di' % len(par), *par)
open(dst, 'wb').write(bytes(blob))
print(dst, len(blob), 'bytes', len(ops), 'ops', len(consts), 'consts')
