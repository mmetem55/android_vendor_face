// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace x6837::face::pad {

// Small CPU inference engine for the liveness and embedding networks.
class Nn {
  public:
    static std::unique_ptr<Nn> load(const std::string& path, std::string* err);

    bool run(const float* in, std::vector<float>* out);

    int inputC() const { return mInShape.size() > 1 ? mInShape[1] : 0; }
    int inputH() const { return mInShape.size() > 2 ? mInShape[2] : 0; }
    int inputW() const { return mInShape.size() > 3 ? mInShape[3] : 0; }

  private:
    struct Tensor {
        std::vector<int> shape;
        std::vector<float> data;
    };
    struct Op {
        uint32_t type;
        std::vector<uint32_t> in;
        uint32_t out;
        std::vector<int32_t> par;
    };
    Nn() = default;

    bool exec(const Op& op);

    std::vector<Tensor> mT;
    std::vector<bool> mConst;
    std::vector<Op> mOps;
    std::vector<int> mInShape;
    uint32_t mIn = 0, mOut = 0;
};

}  // namespace x6837::face::pad
