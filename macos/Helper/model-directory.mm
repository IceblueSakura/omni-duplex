#include "model-directory.hpp"

#import <Foundation/Foundation.h>

#include <filesystem>
#include <stdexcept>

ModelDirectoryAccess::ModelDirectoryAccess(const std::string& bookmark_base64) {
    @autoreleasepool {
        NSString* encoded = [[NSString alloc] initWithBytes:bookmark_base64.data()
                                                     length:bookmark_base64.size() encoding:NSASCIIStringEncoding];
        NSData* data = encoded ? [[NSData alloc] initWithBase64EncodedString:encoded options:0] : nil;
        if (!data.length) throw std::invalid_argument("invalid model directory bookmark encoding");

        BOOL stale = NO;
        NSURL* resolved = [NSURL URLByResolvingBookmarkData:data
            options:NSURLBookmarkResolutionWithoutUI | NSURLBookmarkResolutionWithoutMounting
                | NSURLBookmarkResolutionWithoutImplicitStartAccessing
            relativeToURL:nil bookmarkDataIsStale:&stale error:nil];
        if (!resolved) throw std::invalid_argument("cannot resolve model directory bookmark");
        if (stale || ![resolved startAccessingSecurityScopedResource]) {
            throw std::invalid_argument(stale ? "stale model directory bookmark; reselect the directory"
                                              : "model directory bookmark did not grant access");
        }
        url_ = (__bridge_retained CFURLRef)resolved;
    }
}

ModelDirectoryAccess::~ModelDirectoryAccess() {
    CFURLStopAccessingSecurityScopedResource(url_);
    CFRelease(url_);
}

std::string ModelDirectoryAccess::model_path(const std::string& filename) const {
    const std::filesystem::path name(filename);
    if (name.empty() || name.filename() != name || name == "." || name == "..") {
        throw std::invalid_argument("model_filename must be a single filename in the selected directory");
    }
    UInt8 path[PATH_MAX];
    std::error_code error;
    if (!CFURLGetFileSystemRepresentation(url_, true, path, sizeof(path)) ||
        !std::filesystem::is_directory(reinterpret_cast<const char*>(path), error)) {
        throw std::invalid_argument("model directory bookmark must refer to an accessible local directory");
    }
    return (std::filesystem::path(reinterpret_cast<const char*>(path)) / name).string();
}
