#pragma once

#include <CoreFoundation/CFURL.h>

#include <string>

// Owns the receiving process's temporary access, not the bookmark bytes.
class ModelDirectoryAccess {
public:
    explicit ModelDirectoryAccess(const std::string& bookmark_base64);
    ~ModelDirectoryAccess();
    ModelDirectoryAccess(const ModelDirectoryAccess&) = delete;
    ModelDirectoryAccess& operator=(const ModelDirectoryAccess&) = delete;

    std::string model_path(const std::string& filename) const;

private:
    CFURLRef url_;
};
