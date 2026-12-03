// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "Nn.h"

namespace x6837::face::pad {

struct FaceBox {
    float x = 0, y = 0, w = 0, h = 0;
    float conf = 0;
    float lm[10] = {0};
    bool valid = false;
};

constexpr int kEmbeddingSize = 512;

// Face detection, liveness and embedding on the front camera frame.
class Pad {
  public:
    bool init(const std::string& modelDir, std::string* err);
    bool hasEmbedder() const { return mMbf != nullptr; }

    FaceBox detect(const uint8_t* bgr, int w, int h) const;

    float liveness(const uint8_t* bgr, int w, int h, const FaceBox& box) const;

    bool embed(const uint8_t* bgr, int w, int h, const FaceBox& box, std::vector<float>* out) const;

    static float cosine(const std::vector<float>& a, const std::vector<float>& b);

  private:
    std::unique_ptr<Nn> mFas27, mFas40, mMbf;
};

void nv21ToBgr(const uint8_t* nv21, int w, int h, uint8_t* bgr);

}  // namespace x6837::face::pad
