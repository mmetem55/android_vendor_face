// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>
#include <vector>

namespace x6837::face {

// Template storage: plain copy in tmpfs, sealed copy in flash.
class TemplateStore {
  public:
    explicit TemplateStore(int user) : mUser(user) {}

    std::string prepare();
    bool commit();
    bool exists() const;
    void remove();

    bool sealed() const { return mSealed; }

    bool saveEmbeddings(const std::vector<std::vector<float>>& e);
    std::vector<std::vector<float>> loadEmbeddings();

  private:
    std::string persistDir() const;
    std::string ramDir() const;

    int mUser;
    bool mSealed = false;
};

}  // namespace x6837::face
