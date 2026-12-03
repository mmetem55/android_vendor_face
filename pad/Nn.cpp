/* SPDX-License-Identifier: Apache-2.0 */
#include "Nn.h"

#include <math.h>
#include <string.h>

#include <algorithm>
#include <cstdio>

namespace x6837::face::pad {

namespace {
enum { OP_CONV = 1, OP_PRELU, OP_ADD, OP_MUL, OP_RELU, OP_SIGMOID, OP_GAP, OP_FLATTEN, OP_GEMM, OP_AFFINE };

float halfToFloat(uint16_t h) {
    uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 0x1f, man = h & 0x3ff;
    float v;
    if (exp == 0) {
        v = ldexpf((float)man, -24);
    } else if (exp == 31) {
        v = man ? NAN : INFINITY;
    } else {
        v = ldexpf((float)(man | 0x400), (int)exp - 25);
    }
    return sign ? -v : v;
}

struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;
    template <typename T>
    T get() {
        T v{};
        if ((size_t)(end - p) < sizeof(T)) {
            ok = false;
            return v;
        }
        memcpy(&v, p, sizeof(T));
        p += sizeof(T);
        return v;
    }
    const uint8_t* take(size_t n) {
        if ((size_t)(end - p) < n) {
            ok = false;
            return nullptr;
        }
        const uint8_t* r = p;
        p += n;
        return r;
    }
};
}  // namespace

std::unique_ptr<Nn> Nn::load(const std::string& path, std::string* err) {
    auto fail = [&](const char* m) {
        if (err) *err = std::string(m) + " (" + path + ")";
        return std::unique_ptr<Nn>();
    };
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return fail("cannot open model");
    std::vector<uint8_t> buf;
    uint8_t tmp[65536];
    size_t n;
    while ((n = fread(tmp, 1, sizeof(tmp), f)) > 0) {
        buf.insert(buf.end(), tmp, tmp + n);
        if (buf.size() > (64u << 20)) {
            fclose(f);
            return fail("model too large");
        }
    }
    fclose(f);
    Reader r{buf.data(), buf.data() + buf.size()};
    const uint8_t* magic = r.take(4);
    if (!magic || memcmp(magic, "NN01", 4) != 0) return fail("bad magic");
    uint32_t nTensors = r.get<uint32_t>(), nConsts = r.get<uint32_t>(), nOps = r.get<uint32_t>();
    uint32_t in = r.get<uint32_t>(), out = r.get<uint32_t>(), nIn = r.get<uint32_t>();
    r.get<uint32_t>();
    if (!r.ok || nTensors > 100000 || nIn == 0 || nIn > 8 || in >= nTensors || out >= nTensors)
        return fail("bad header");
    std::unique_ptr<Nn> m(new Nn());
    m->mT.resize(nTensors);
    m->mConst.assign(nTensors, false);
    m->mIn = in;
    m->mOut = out;
    for (uint32_t i = 0; i < nIn; i++) m->mInShape.push_back((int)r.get<uint32_t>());
    for (uint32_t c = 0; c < nConsts; c++) {
        uint32_t id = r.get<uint32_t>(), half = r.get<uint32_t>(), nd = r.get<uint32_t>(), size = r.get<uint32_t>();
        if (!r.ok || id >= nTensors || nd > 8 || size > (32u << 20)) return fail("bad const");
        Tensor& t = m->mT[id];
        for (uint32_t d = 0; d < nd; d++) t.shape.push_back((int)r.get<uint32_t>());
        t.data.resize(size);
        const uint8_t* raw = r.take((size_t)size * (half ? 2 : 4));
        if (!r.ok) return fail("truncated const");
        if (half) {
            for (uint32_t i = 0; i < size; i++) {
                uint16_t h;
                memcpy(&h, raw + 2 * i, 2);
                t.data[i] = halfToFloat(h);
            }
        } else {
            memcpy(t.data.data(), raw, (size_t)size * 4);
        }
        m->mConst[id] = true;
    }
    for (uint32_t i = 0; i < nOps; i++) {
        Op op;
        op.type = r.get<uint32_t>();
        uint32_t ni = r.get<uint32_t>(), np = r.get<uint32_t>();
        if (!r.ok || ni > 4 || np > 8) return fail("bad op");
        for (uint32_t k = 0; k < ni; k++) op.in.push_back(r.get<uint32_t>());
        op.out = r.get<uint32_t>();
        for (uint32_t k = 0; k < np; k++) op.par.push_back(r.get<int32_t>());
        if (!r.ok || op.out >= nTensors) return fail("bad op ids");
        for (uint32_t id : op.in)
            if (id >= nTensors) return fail("bad op input");
        m->mOps.push_back(std::move(op));
    }
    return m;
}

bool Nn::run(const float* in, std::vector<float>* out) {
    Tensor& ti = mT[mIn];
    ti.shape = mInShape;
    size_t sz = 1;
    for (int d : mInShape) sz *= (size_t)d;
    ti.data.assign(in, in + sz);
    for (const Op& op : mOps)
        if (!exec(op)) return false;
    *out = mT[mOut].data;
    return true;
}

bool Nn::exec(const Op& op) {
    Tensor& o = mT[op.out];
    const Tensor& a = mT[op.in[0]];
    switch (op.type) {
        case OP_CONV: {
            const Tensor& w = mT[op.in[1]];
            const Tensor& b = mT[op.in[2]];
            if (a.shape.size() != 4 || w.shape.size() != 4 || op.par.size() < 5) return false;
            const int G = op.par[0], sh = op.par[1], sw = op.par[2], ph = op.par[3], pw = op.par[4];
            const int ci = a.shape[1], H = a.shape[2], W = a.shape[3];
            const int co = w.shape[0], cg = w.shape[1], kh = w.shape[2], kw = w.shape[3];
            if (G <= 0 || ci != cg * G || co % G != 0 || sh <= 0 || sw <= 0) return false;
            const int oh = (H + 2 * ph - kh) / sh + 1, ow = (W + 2 * pw - kw) / sw + 1;
            if (oh <= 0 || ow <= 0) return false;
            o.shape = {1, co, oh, ow};
            o.data.assign((size_t)co * oh * ow, 0.f);
            const int cpg = co / G;
            const float* in = a.data.data();
            float* out = o.data.data();
            for (int oc = 0; oc < co; oc++) {
                float* op_ = out + (size_t)oc * oh * ow;
                const int g = oc / cpg;
                const float bias = b.data[oc];
                for (int i = 0; i < oh * ow; i++) op_[i] = bias;
                for (int ic = 0; ic < cg; ic++) {
                    const float* ip = in + (size_t)(g * cg + ic) * H * W;
                    const float* wp = w.data.data() + (((size_t)oc * cg + ic) * kh) * kw;
                    for (int ky = 0; ky < kh; ky++) {
                        for (int kx = 0; kx < kw; kx++) {
                            const float wv = wp[ky * kw + kx];
                            if (wv == 0.f) continue;
                            for (int y = 0; y < oh; y++) {
                                const int iy = y * sh - ph + ky;
                                if (iy < 0 || iy >= H) continue;
                                const float* irow = ip + (size_t)iy * W;
                                float* orow = op_ + (size_t)y * ow;
                                if (sw == 1) {
                                    const int x0 = std::max(0, pw - kx), x1 = std::min(ow, W + pw - kx);
                                    const float* is = irow + (x0 - pw + kx);
                                    for (int x = x0; x < x1; x++) orow[x] += wv * is[x - x0];
                                } else {
                                    for (int x = 0; x < ow; x++) {
                                        const int ix = x * sw - pw + kx;
                                        if (ix >= 0 && ix < W) orow[x] += wv * irow[ix];
                                    }
                                }
                            }
                        }
                    }
                }
            }
            return true;
        }
        case OP_PRELU: {
            const Tensor& s = mT[op.in[1]];
            o.shape = a.shape;
            o.data = a.data;
            const int C = a.shape.size() > 1 ? a.shape[1] : 1;
            const size_t hw = a.data.size() / (size_t)std::max(C, 1);
            if (s.data.size() != (size_t)C && s.data.size() != 1) return false;
            for (int c = 0; c < C; c++) {
                const float sl = s.data.size() == 1 ? s.data[0] : s.data[c];
                float* p = o.data.data() + c * hw;
                for (size_t i = 0; i < hw; i++)
                    if (p[i] < 0) p[i] *= sl;
            }
            return true;
        }
        case OP_ADD:
        case OP_MUL: {
            const Tensor& b = mT[op.in[1]];
            o.shape = a.shape;
            o.data = a.data;
            const size_t n = a.data.size(), nb = b.data.size();
            if (nb == 0 || n % nb != 0) return false;
            if (nb == n) {
                for (size_t i = 0; i < n; i++)
                    o.data[i] = op.type == OP_ADD ? a.data[i] + b.data[i] : a.data[i] * b.data[i];
            } else {
                const size_t hw = n / nb;
                for (size_t c = 0; c < nb; c++)
                    for (size_t i = 0; i < hw; i++)
                        o.data[c * hw + i] = op.type == OP_ADD ? a.data[c * hw + i] + b.data[c]
                                                               : a.data[c * hw + i] * b.data[c];
            }
            return true;
        }
        case OP_RELU:
            o.shape = a.shape;
            o.data = a.data;
            for (float& v : o.data)
                if (v < 0) v = 0;
            return true;
        case OP_SIGMOID:
            o.shape = a.shape;
            o.data = a.data;
            for (float& v : o.data) v = 1.f / (1.f + expf(-v));
            return true;
        case OP_GAP: {
            if (a.shape.size() != 4) return false;
            const int C = a.shape[1];
            const size_t hw = (size_t)a.shape[2] * a.shape[3];
            o.shape = {1, C, 1, 1};
            o.data.assign(C, 0.f);
            for (int c = 0; c < C; c++) {
                float s = 0;
                for (size_t i = 0; i < hw; i++) s += a.data[c * hw + i];
                o.data[c] = s / (float)hw;
            }
            return true;
        }
        case OP_FLATTEN:
            o.shape = {1, (int)a.data.size()};
            o.data = a.data;
            return true;
        case OP_GEMM: {
            const Tensor& w = mT[op.in[1]];
            const Tensor& b = mT[op.in[2]];
            if (w.shape.size() != 2 || (size_t)w.shape[1] != a.data.size()) return false;
            const int N = w.shape[0], K = w.shape[1];
            o.shape = {1, N};
            o.data.resize(N);
            for (int n = 0; n < N; n++) {
                float s = b.data[n];
                const float* wr = w.data.data() + (size_t)n * K;
                for (int k = 0; k < K; k++) s += wr[k] * a.data[k];
                o.data[n] = s;
            }
            return true;
        }
        case OP_AFFINE: {
            const Tensor& sc = mT[op.in[1]];
            const Tensor& sf = mT[op.in[2]];
            o.shape = a.shape;
            o.data = a.data;
            const size_t C = sc.data.size();
            if (C == 0 || a.data.size() % C != 0) return false;
            const size_t hw = a.data.size() / C;
            for (size_t c = 0; c < C; c++)
                for (size_t i = 0; i < hw; i++) o.data[c * hw + i] = a.data[c * hw + i] * sc.data[c] + sf.data[c];
            return true;
        }
    }
    return false;
}

}  // namespace x6837::face::pad
