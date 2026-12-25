#include "vendor_info.h"

#include <boost/version.hpp>
#include <curl/curl.h>
#include <onnxruntime_cxx_api.h>
#include <openssl/crypto.h>
#include <openssl/opensslv.h>
#include <sqlite3.h>
#include <zlib.h>

#include <Eigen/Core>
#include <format>

namespace ragger {

std::vector<std::pair<std::string, std::string>> vendor_versions() {
    return {
        {"sqlite",       sqlite3_libversion()},
        {"onnxruntime",  Ort::GetVersionString()},
        {"boost",        std::format("{}.{}.{}", BOOST_VERSION / 100000,
                                     BOOST_VERSION / 100 % 1000, BOOST_VERSION % 100)},
        {"eigen",        std::format("{}.{}.{}", EIGEN_WORLD_VERSION,
                                     EIGEN_MAJOR_VERSION, EIGEN_MINOR_VERSION)},
        {"curl",         curl_version_info(CURLVERSION_NOW)->version},
        {"zlib",         zlibVersion()},
        // OPENSSL_VERSION returns "OpenSSL 3.6.5 29 Sep 2026"; 3.x exposes the
        // bare number separately, which matches the other entries.
#ifdef OPENSSL_VERSION_STRING
        {"openssl",      OpenSSL_version(OPENSSL_VERSION_STRING)},
#else
        {"openssl",      OpenSSL_version(OPENSSL_VERSION)},
#endif
    };
}

}  // namespace ragger
