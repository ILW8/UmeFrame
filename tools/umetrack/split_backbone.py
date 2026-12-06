# Splits the hand tracking models into their image backbone (the convolutions that read each 96x96 crop: ~96% of
# the work) and the rest ("head"), so the backbone can run in ncnn, which is ~1.9x (int8) faster than ONNX Runtime
# on the Frame's cores (umetrack_backbone in handtracking.conf). The installers run it on the PC after building the
# models; frame_install.sh then makes the 8-bit backbone on the Frame with ncnn2int8.
#
# Usage: split_backbone.py <models_dir> [<name> ...]     (names default to fwdpe, Meta's models; or umetrack)
# Reads <name>_{2view,1view}.onnx (+ <name>_2view_int8.onnx for the int8 scales) and writes, next to them:
#   <name>_backbone.ncnn.param / .bin   the backbone for ncnn (float weights; one input crop, 1x96x96 -> CxHxW)
#   <name>_backbone.table               int8 scales for ncnn2int8, taken from the int8 model's calibration
#   <name>_{2view,1view}_head.onnx      the rest, with the backbone's output as an extra input "backbone_features"
# Both models share one backbone (checked: the weights must be identical).
import os
import struct
import sys

import numpy as np
import onnx
import onnx.shape_inference
from onnx import numpy_helper
from onnx.utils import Extractor

# Node-name prefixes of the backbone: Meta's DPE as rebuilt by docs/meta_runtime/tools; UmeTrack's export.
BACKBONES = ("/d/qe/", "/_image_backbone/")
FEATURES = "backbone_features"
BACKBONE = BACKBONES[0]  # the one this model uses (backbone_nodes)


def consts(m):
    c = {t.name: numpy_helper.to_array(t) for t in m.graph.initializer}
    for n in m.graph.node:
        if n.op_type == "Constant":
            c[n.output[0]] = numpy_helper.to_array(n.attribute[0].t)
    return c


def backbone_nodes(m):
    global BACKBONE
    BACKBONE = next((p for p in BACKBONES if any(n.name.startswith(p) for n in m.graph.node)), "")
    nodes = [n for n in m.graph.node if BACKBONE and n.name.startswith(BACKBONE) and n.op_type != "Constant"]
    if not nodes:
        sys.exit(f"no backbone nodes ({' or '.join(BACKBONES)}) in the model")
    produced = {o for n in nodes for o in n.output}
    c = consts(m)
    ins = {i for n in nodes for i in n.input if i and i not in produced and i not in c}
    users = {}
    for n in m.graph.node:
        for i in n.input:
            users.setdefault(i, []).append(n)
    outs = [o for o in produced if any(not u.name.startswith(BACKBONE) for u in users.get(o, []))]
    if len(ins) != 1 or len(outs) != 1:
        sys.exit(f"backbone must have one input and one output, found {sorted(ins)} -> {sorted(outs)}")
    return nodes, ins.pop(), outs[0], users


def attr(n, name, default):
    for a in n.attribute:
        if a.name == name:
            return list(a.ints) if a.ints else a.i
    return default


def write_ncnn(m, path):
    """Backbone -> ncnn param/bin. Supports what the backbone uses: Conv (+Relu fused), Relu, Add, MaxPool."""
    nodes, x_in, x_out, users = backbone_nodes(m)
    c = consts(m)
    layers, weights = [], bytearray()
    blob = {x_in: "in0", x_out: "out0"}
    name = lambda t: blob.setdefault(t, "b%d" % len(blob))
    fused = set()
    for n in nodes:
        if n.op_type == "Conv":
            if attr(n, "group", 1) != 1 or attr(n, "dilations", [1, 1]) != [1, 1]:
                sys.exit(f"{n.name}: grouped/dilated convolutions aren't supported")
            w = c[n.input[1]].astype(np.float32)
            b = c[n.input[2]].astype(np.float32) if len(n.input) > 2 and n.input[2] else None
            kh, kw = w.shape[2], w.shape[3]
            sh, sw = attr(n, "strides", [1, 1])
            pt, pl, pb, pr = attr(n, "pads", [0, 0, 0, 0])
            out, act = n.output[0], 0
            u = users.get(out, [])
            if len(u) == 1 and u[0].op_type == "Relu" and out != x_out:
                out, act = u[0].output[0], 1
                fused.add(u[0].name)
            p = (f"0={w.shape[0]} 1={kw} 11={kh} 3={sw} 13={sh} 4={pl} 15={pr} 14={pt} 16={pb} "
                 f"5={1 if b is not None else 0} 6={w.size}" + (" 9=1" if act else ""))
            layers.append(["Convolution", n.name, [n.input[0]], [out], p])
            weights += struct.pack("<I", 0) + w.tobytes()  # 0 = plain float32 weights follow
            if b is not None:
                weights += b.tobytes()
        elif n.op_type == "Relu":
            if n.name not in fused:
                layers.append(["ReLU", n.name, [n.input[0]], [n.output[0]], ""])
        elif n.op_type == "Add":
            layers.append(["BinaryOp", n.name, list(n.input), [n.output[0]], "0=0"])
        elif n.op_type == "MaxPool":
            if attr(n, "ceil_mode", 0) or attr(n, "pads", [0, 0, 0, 0]) != [0, 0, 0, 0]:
                sys.exit(f"{n.name}: only unpadded floor-mode max pooling is supported")
            kh, kw = attr(n, "kernel_shape", [2, 2])
            sh, sw = attr(n, "strides", [1, 1])
            layers.append(["Pooling", n.name, [n.input[0]], [n.output[0]],
                           f"0=0 1={kw} 11={kh} 2={sw} 12={sh} 3=0 5=1"])
        else:
            sys.exit(f"{n.name}: {n.op_type} isn't supported in the backbone")
    # A blob used by several layers goes through a Split (ncnn: one consumer per blob).
    consumers = {}
    for L in layers:
        for t in L[2]:
            consumers.setdefault(t, []).append(L)
    out_layers = [["Input", "input", [], [x_in], ""]]
    for L in layers:
        out_layers.append(L)
        for t in L[3]:
            if len(consumers.get(t, [])) > 1:
                parts = [f"{t}#{k}" for k in range(len(consumers[t]))]
                out_layers.append(["Split", f"split_{name(t)}", [t], parts, ""])
                for k, C in enumerate(consumers[t]):
                    C[2] = [parts[k] if i == t else i for i in C[2]]
    blobs = {t for L in out_layers for t in L[3]}
    lines = ["7767517", f"{len(out_layers)} {len(blobs)}"]
    for kind, lname, ins, outs, p in out_layers:
        lines.append(f"{kind:<16} {lname.strip('/').replace('/', '_'):<24} {len(ins)} {len(outs)} "
                     + " ".join(name(t) for t in ins + outs) + (" " + p if p else ""))
    open(path + ".ncnn.param", "w").write("\n".join(lines) + "\n")
    open(path + ".ncnn.bin", "wb").write(bytes(weights))
    return [n for n in nodes if n.op_type == "Conv"]


def write_table(convs, fc, int8_path, path):
    """ncnn2int8 scales for the convolutions the int8 model quantized (the others stay float in ncnn too): per output
    channel for the weights (127 / max |w|, from the float weights `fc`), per layer for its input blob (127 / the
    largest value the int8 model's quantizer for that input can represent)."""
    q = onnx.load(int8_path)
    c = consts(q)
    by_out = {o: n for n in q.graph.node for o in n.output}
    by_name = {n.name: n for n in q.graph.node}
    weight_lines, input_lines = [], []
    for conv in convs:
        qn = by_name.get(conv.name)
        dq = by_out.get(qn.input[0]) if qn is not None else None
        if dq is None or dq.op_type != "DequantizeLinear":
            continue
        lname = conv.name.strip("/").replace("/", "_")
        w = fc[conv.input[1]]
        wmax = np.maximum(np.abs(w).reshape(w.shape[0], -1).max(axis=1), 1e-12)
        weight_lines.append(f"{lname}_param_0 " + " ".join("%g" % s for s in 127.0 / wmax))
        scale = float(c[dq.input[1]])
        zp = c[dq.input[2]] if len(dq.input) > 2 else np.uint8(0)
        lo, hi = (-128, 127) if zp.dtype == np.int8 else (0, 255)
        lo, hi = lo - int(zp), hi - int(zp)
        input_lines.append(f"{lname} %g" % (127.0 / (max(abs(lo), abs(hi)) * scale)))
    if not weight_lines:
        sys.exit(f"{int8_path}: no quantized backbone convolutions")
    open(path + ".table", "w").write("\n".join(weight_lines + input_lines) + "\n")
    return len(weight_lines)


def write_head(m, path, x_out, dims):
    """The model without its backbone: the backbone's output becomes the input "backbone_features"."""
    g = m.graph
    for i in g.input:  # concrete sizes for shape inference only; the saved head keeps the original inputs
        for d in i.type.tensor_type.shape.dim:
            if d.dim_param:
                d.dim_value = 2
    inferred = onnx.shape_inference.infer_shapes(m, data_prop=True)
    head = Extractor(inferred).extract_model([i.name for i in g.input] + [x_out], [o.name for o in g.output])
    used = {i for n in head.graph.node for i in n.input}
    keep = [i for i in head.graph.input if i.name in used]
    del head.graph.input[:]
    head.graph.input.extend(keep)
    for n in head.graph.node:
        n.input[:] = [FEATURES if i == x_out else i for i in n.input]
    for i in head.graph.input:
        if i.name == x_out:
            i.name = FEATURES
            dims = i.type.tensor_type.shape.dim
            dims[0].ClearField("dim_value")
            dims[0].dim_param = "crops"
        else:
            for d, orig in zip(i.type.tensor_type.shape.dim, dims[i.name]):
                if orig:
                    d.ClearField("dim_value")
                    d.dim_param = orig
    del head.graph.value_info[:]
    onnx.checker.check_model(head)
    onnx.save(head, path)


if __name__ == "__main__":
    d = sys.argv[1] if len(sys.argv) > 1 else "."
    names = sys.argv[2:] or ["fwdpe"]
    for nm in names:
        ref = None
        for part in ("2view", "1view"):
            src = os.path.join(d, f"{nm}_{part}.onnx")
            if not os.path.exists(src):
                continue
            m = onnx.load(src)
            dims = {i.name: [x.dim_param for x in i.type.tensor_type.shape.dim] for i in m.graph.input}
            nodes, _, x_out, _ = backbone_nodes(m)
            w = [consts(m)[n.input[1]] for n in nodes if n.op_type == "Conv"]
            if ref is None:
                ref = w
                convs = write_ncnn(m, os.path.join(d, f"{nm}_backbone"))
                q = os.path.join(d, f"{nm}_{part}_int8.onnx")
                if os.path.exists(q):
                    n8 = write_table(convs, consts(m), q, os.path.join(d, f"{nm}_backbone"))
                    print(f"{nm}_backbone: 8-bit scales for {n8} of {len(convs)} convolutions (as {os.path.basename(q)})")
            elif len(w) != len(ref) or any(not np.array_equal(a, b) for a, b in zip(w, ref)):
                sys.exit(f"{src}: its backbone differs from the {nm}_2view one")
            write_head(m, os.path.join(d, f"{nm}_{part}_head.onnx"), x_out, dims)
            print(f"{nm}_{part}: head written")
        if ref is None:
            sys.exit(f"no {nm}_*.onnx models in {d}")
        print(f"{nm}_backbone: {len(ref)} convolutions -> ncnn")
