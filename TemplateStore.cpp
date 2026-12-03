// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "FaceHal.Store"

#include "TemplateStore.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string.h>

#include <vector>

#include "FaceGuard.h"

namespace x6837::face {

namespace {
constexpr const char* kPlain = "template_file.data";
constexpr const char* kSealed = "template.sealed";
constexpr const char* kEmbSealed = "embed.sealed";
constexpr const char* kEmbPlain = "embed.data";
constexpr uint32_t kEmbMagic = 0x31424d45;
constexpr const char* kRamRoot = "/mnt/vendor/face_ram";

bool readAll(const std::string& path, std::vector<uint8_t>* out) {
    std::string s;
    if (!android::base::ReadFileToString(path, &s)) return false;
    out->assign(s.begin(), s.end());
    return true;
}

bool writeAtomic(const std::string& path, const std::vector<uint8_t>& data) {
    std::string tmp = path + ".tmp";
    std::string s(data.begin(), data.end());
    if (!android::base::WriteStringToFile(s, tmp, 0600, 1000, 1000)) return false;
    return rename(tmp.c_str(), path.c_str()) == 0;
}

void wipe(std::vector<uint8_t>* v) {
    if (!v->empty()) memset_explicit(v->data(), 0, v->size());
    v->clear();
}

void unlinkWiped(const std::string& path) {
    struct stat st;
    if (stat(path.c_str(), &st) == 0 && st.st_size > 0) {
        std::string zeros(st.st_size, '\0');
        android::base::WriteStringToFile(zeros, path);
    }
    unlink(path.c_str());
}
}  // namespace

std::string TemplateStore::persistDir() const { return "/data/vendor_de/" + std::to_string(mUser) + "/facedata"; }
std::string TemplateStore::ramDir() const { return std::string(kRamRoot) + "/" + std::to_string(mUser); }

bool TemplateStore::exists() const {
    struct stat st;
    if (stat((persistDir() + "/" + kSealed).c_str(), &st) == 0 && st.st_size > 0) return true;
    return stat((mSealed ? ramDir() : persistDir()).append("/").append(kPlain).c_str(), &st) == 0 && st.st_size > 0;
}

std::string TemplateStore::prepare() {
    FaceGuard& g = FaceGuard::get();
    if (!g.hasSeal()) {
        LOG(WARNING) << "no kernel sealing key: template stays in " << persistDir();
        mSealed = false;
        return persistDir();
    }
    unlink((persistDir() + "/faceIdEnroll.yuv").c_str());
    unlink((persistDir() + "/cameraChoose.txt").c_str());

    mkdir(kRamRoot, 0700);
    mkdir(ramDir().c_str(), 0700);
    chown(ramDir().c_str(), 1000, 1000);
    mSealed = true;

    const std::string ramPlain = ramDir() + "/" + kPlain;
    const std::string flashPlain = persistDir() + "/" + kPlain;
    const std::string flashSealed = persistDir() + "/" + kSealed;
    struct stat st;

    if (stat(ramPlain.c_str(), &st) != 0) {
        std::vector<uint8_t> blob, plain;
        if (readAll(flashSealed, &blob)) {
            if (g.unseal(mUser, blob, &plain)) {
                writeAtomic(ramPlain, plain);
            } else {
                LOG(ERROR) << "sealed template rejected (tampered or from another device), dropping it";
                unlink(flashSealed.c_str());
            }
            wipe(&plain);
        } else if (readAll(flashPlain, &plain)) {
            if (g.seal(mUser, plain, &blob) && writeAtomic(flashSealed, blob)) {
                writeAtomic(ramPlain, plain);
                unlinkWiped(flashPlain);
                LOG(INFO) << "migrated plain template to sealed storage";
            }
            wipe(&plain);
        }
    }
    return ramDir();
}

bool TemplateStore::commit() {
    if (!mSealed) return true;
    std::vector<uint8_t> plain, blob;
    if (!readAll(ramDir() + "/" + kPlain, &plain)) return false;
    bool ok = FaceGuard::get().seal(mUser, plain, &blob) && writeAtomic(persistDir() + "/" + kSealed, blob);
    wipe(&plain);
    unlinkWiped(persistDir() + "/" + kPlain);
    return ok;
}

bool TemplateStore::saveEmbeddings(const std::vector<std::vector<float>>& e) {
    std::vector<uint8_t> plain, blob;
    uint32_t n = (uint32_t)e.size(), dim = e.empty() ? 0 : (uint32_t)e[0].size();
    plain.resize(12 + (size_t)n * dim * 4);
    memcpy(plain.data(), &kEmbMagic, 4);
    memcpy(plain.data() + 4, &n, 4);
    memcpy(plain.data() + 8, &dim, 4);
    for (uint32_t i = 0; i < n; i++) {
        if (e[i].size() != dim) return false;
        memcpy(plain.data() + 12 + (size_t)i * dim * 4, e[i].data(), (size_t)dim * 4);
    }
    FaceGuard& g = FaceGuard::get();
    bool ok;
    if (g.hasSeal()) {
        ok = g.seal(mUser, plain, &blob) && writeAtomic(persistDir() + "/" + kEmbSealed, blob);
        unlink((persistDir() + "/" + kEmbPlain).c_str());
    } else {
        ok = writeAtomic(persistDir() + "/" + kEmbPlain, plain);
    }
    wipe(&plain);
    return ok;
}

std::vector<std::vector<float>> TemplateStore::loadEmbeddings() {
    std::vector<std::vector<float>> out;
    std::vector<uint8_t> blob, plain;
    FaceGuard& g = FaceGuard::get();
    if (g.hasSeal()) {
        if (!readAll(persistDir() + "/" + kEmbSealed, &blob) || !g.unseal(mUser, blob, &plain)) return out;
    } else if (!readAll(persistDir() + "/" + kEmbPlain, &plain)) {
        return out;
    }
    uint32_t magic = 0, n = 0, dim = 0;
    if (plain.size() >= 12) {
        memcpy(&magic, plain.data(), 4);
        memcpy(&n, plain.data() + 4, 4);
        memcpy(&dim, plain.data() + 8, 4);
    }
    if (magic == kEmbMagic && n > 0 && n <= 64 && dim > 0 && dim <= 4096 && plain.size() == 12 + (size_t)n * dim * 4) {
        for (uint32_t i = 0; i < n; i++) {
            std::vector<float> v(dim);
            memcpy(v.data(), plain.data() + 12 + (size_t)i * dim * 4, (size_t)dim * 4);
            out.push_back(std::move(v));
        }
    }
    wipe(&plain);
    return out;
}

void TemplateStore::remove() {
    unlink((persistDir() + "/" + kEmbSealed).c_str());
    unlink((persistDir() + "/" + kEmbPlain).c_str());
    unlinkWiped(ramDir() + "/" + kPlain);
    unlinkWiped(persistDir() + "/" + kPlain);
    unlink((persistDir() + "/" + kSealed).c_str());
}

}  // namespace x6837::face
