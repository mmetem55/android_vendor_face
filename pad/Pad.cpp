/* SPDX-License-Identifier: Apache-2.0 */
#include "Pad.h"

#include <math.h>
#include <string.h>

#include <algorithm>
#include <cstdlib>

#include "third_party/libfacedetection/facedetectcnn.h"

namespace x6837::face::pad {

namespace {

inline void sampleBgr(const uint8_t* img, int w, int h, float fx, float fy, float out[3]) {
    fx = std::min(std::max(fx, 0.f), (float)(w - 1));
    fy = std::min(std::max(fy, 0.f), (float)(h - 1));
    int x0 = (int)fx, y0 = (int)fy;
    int x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
    float ax = fx - x0, ay = fy - y0;
    for (int c = 0; c < 3; c++) {
        float p00 = img[((size_t)y0 * w + x0) * 3 + c], p10 = img[((size_t)y0 * w + x1) * 3 + c];
        float p01 = img[((size_t)y1 * w + x0) * 3 + c], p11 = img[((size_t)y1 * w + x1) * 3 + c];
        out[c] = (p00 * (1 - ax) + p10 * ax) * (1 - ay) + (p01 * (1 - ax) + p11 * ax) * ay;
    }
}

void cropScaled(const uint8_t* img, int w, int h, const FaceBox& b, float scale, int outW, int outH,
                std::vector<float>* chw) {
    scale = std::min((float)(h - 1) / b.h, std::min((float)(w - 1) / b.w, scale));
    float nw = b.w * scale, nh = b.h * scale;
    float cx = b.x + b.w / 2, cy = b.y + b.h / 2;
    float lx = cx - nw / 2, ly = cy - nh / 2, rx = cx + nw / 2, ry = cy + nh / 2;
    if (lx < 0) { rx -= lx; lx = 0; }
    if (ly < 0) { ry -= ly; ly = 0; }
    if (rx > w - 1) { lx -= rx - (w - 1); rx = w - 1; }
    if (ry > h - 1) { ly -= ry - (h - 1); ry = h - 1; }
    lx = floorf(std::max(lx, 0.f)); ly = floorf(std::max(ly, 0.f));
    rx = floorf(rx); ry = floorf(ry);
    float cw = rx - lx + 1, ch = ry - ly + 1;
    chw->assign((size_t)3 * outW * outH, 0.f);
    for (int y = 0; y < outH; y++) {
        for (int x = 0; x < outW; x++) {
            float px[3];
            sampleBgr(img, w, h, lx + (x + 0.5f) * cw / outW - 0.5f, ly + (y + 0.5f) * ch / outH - 0.5f, px);
            for (int c = 0; c < 3; c++) (*chw)[((size_t)c * outH + y) * outW + x] = px[c];
        }
    }
}

void softmax3(const std::vector<float>& v, float p[3]) {
    float m = std::max(v[0], std::max(v[1], v[2])), s = 0;
    for (int i = 0; i < 3; i++) { p[i] = expf(v[i] - m); s += p[i]; }
    for (int i = 0; i < 3; i++) p[i] /= s;
}

}  // namespace

void nv21ToBgr(const uint8_t* nv21, int w, int h, uint8_t* bgr) {
    const uint8_t* yp = nv21;
    const uint8_t* vu = nv21 + (size_t)w * h;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int Y = yp[(size_t)y * w + x];
            const uint8_t* c = vu + (size_t)(y >> 1) * w + (x & ~1);
            int V = c[0] - 128, U = c[1] - 128;
            int r = Y + ((91881 * V) >> 16), g = Y - ((22554 * U + 46802 * V) >> 16), b = Y + ((116130 * U) >> 16);
            uint8_t* o = bgr + ((size_t)y * w + x) * 3;
            o[0] = (uint8_t)std::min(std::max(b, 0), 255);
            o[1] = (uint8_t)std::min(std::max(g, 0), 255);
            o[2] = (uint8_t)std::min(std::max(r, 0), 255);
        }
    }
}

bool Pad::init(const std::string& dir, std::string* err) {
    mFas27 = Nn::load(dir + "/fas_v2.nn", err);
    if (!mFas27) return false;
    mFas40 = Nn::load(dir + "/fas_v1se.nn", err);
    if (!mFas40) return false;
    std::string ignore;
    mMbf = Nn::load(dir + "/mbf.nn", &ignore);
    return true;
}

FaceBox Pad::detect(const uint8_t* bgr, int w, int h) const {
    FaceBox best;
    std::vector<unsigned char> buf(FACEDETECTION_RESULT_BUFFER_SIZE);
    const int dw = w / 2, dh = h / 2;
    std::vector<uint8_t> small((size_t)dw * dh * 3);
    for (int y = 0; y < dh; y++)
        for (int x = 0; x < dw; x++) {
            const uint8_t* a = bgr + ((size_t)(2 * y) * w + 2 * x) * 3;
            const uint8_t* b = a + 3;
            const uint8_t* c = a + (size_t)w * 3;
            const uint8_t* d = c + 3;
            uint8_t* o = &small[((size_t)y * dw + x) * 3];
            for (int k = 0; k < 3; k++) o[k] = (uint8_t)((a[k] + b[k] + c[k] + d[k] + 2) >> 2);
        }
    int* res = facedetect_cnn(buf.data(), small.data(), dw, dh, dw * 3);
    int n = res ? *res : 0;
    float bestArea = 0;
    for (int i = 0; i < n && i < 16; i++) {
        const short* p = ((const short*)(res + 1)) + FACEDETECTION_RESULT_STRIDE_SHORTS * i;
        float area = (float)p[3] * p[4];
        if (p[0] < 60 || area <= bestArea) continue;
        bestArea = area;
        best.valid = true;
        best.conf = p[0];
        best.x = p[1] * 2.f; best.y = p[2] * 2.f; best.w = p[3] * 2.f; best.h = p[4] * 2.f;
        for (int k = 0; k < 10; k++) best.lm[k] = p[5 + k] * 2.f;
    }
    if (best.valid && (best.w < 40 || best.h < 40)) best.valid = false;
    return best;
}

float Pad::liveness(const uint8_t* bgr, int w, int h, const FaceBox& box) const {
    if (!box.valid || !mFas27 || !mFas40) return -1.f;
    std::vector<float> in, out;
    float sum[3] = {0, 0, 0};
    struct { Nn* m; float scale; } models[2] = {{mFas27.get(), 2.7f}, {mFas40.get(), 4.0f}};
    for (auto& mm : models) {
        cropScaled(bgr, w, h, box, mm.scale, mm.m->inputW(), mm.m->inputH(), &in);
        if (!mm.m->run(in.data(), &out) || out.size() != 3) return -1.f;
        float p[3];
        softmax3(out, p);
        for (int i = 0; i < 3; i++) sum[i] += p[i];
    }
    return sum[1] / 2.f;
}

bool Pad::embed(const uint8_t* bgr, int w, int h, const FaceBox& box, std::vector<float>* out) const {
    if (!box.valid || !mMbf) return false;
    static const float T[10] = {38.2946f, 51.6963f, 73.5318f, 51.5014f, 56.0252f, 71.7366f, 41.5493f, 92.3655f, 70.7299f, 92.2041f};
    double mx = 0, my = 0, tx = 0, ty = 0;
    for (int i = 0; i < 5; i++) { mx += box.lm[2 * i]; my += box.lm[2 * i + 1]; tx += T[2 * i]; ty += T[2 * i + 1]; }
    mx /= 5; my /= 5; tx /= 5; ty /= 5;
    double a = 0, b = 0, d = 0;
    for (int i = 0; i < 5; i++) {
        double px = T[2 * i] - tx, py = T[2 * i + 1] - ty;
        double qx = box.lm[2 * i] - mx, qy = box.lm[2 * i + 1] - my;
        a += px * qx + py * qy;
        b += px * qy - py * qx;
        d += px * px + py * py;
    }
    if (d < 1e-6) return false;
    a /= d; b /= d;
    double ox = mx - (a * tx - b * ty), oy = my - (b * tx + a * ty);
    std::vector<float> in((size_t)3 * 112 * 112);
    for (int y = 0; y < 112; y++)
        for (int x = 0; x < 112; x++) {
            float sx = (float)(a * x - b * y + ox), sy = (float)(b * x + a * y + oy);
            float px[3];
            sampleBgr(bgr, w, h, sx, sy, px);
            in[(size_t)0 * 112 * 112 + y * 112 + x] = (px[2] - 127.5f) / 127.5f;
            in[(size_t)1 * 112 * 112 + y * 112 + x] = (px[1] - 127.5f) / 127.5f;
            in[(size_t)2 * 112 * 112 + y * 112 + x] = (px[0] - 127.5f) / 127.5f;
        }
    if (!mMbf->run(in.data(), out) || (int)out->size() != kEmbeddingSize) return false;
    double n = 0;
    for (float v : *out) n += (double)v * v;
    n = sqrt(n);
    if (n < 1e-6) return false;
    for (float& v : *out) v = (float)(v / n);
    return true;
}

float Pad::cosine(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size() || a.empty()) return -1.f;
    double s = 0;
    for (size_t i = 0; i < a.size(); i++) s += (double)a[i] * b[i];
    return (float)s;
}

}  // namespace x6837::face::pad
