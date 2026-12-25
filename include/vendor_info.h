/**
 * Versions of the libraries ragger links against, for `ragger -V`.
 *
 * Runtime accessors are preferred over compile-time macros wherever the
 * library offers one (SQLite, cURL, zlib, OpenSSL, ONNX Runtime): a shared
 * library can be swapped under an installed binary, and the number that
 * matters in a bug report is the one actually loaded. Boost and Eigen are
 * header-only here, so their macros ARE the truth.
 */
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace ragger {

/// Library name + version, in link order. Name is stable and lowercase.
std::vector<std::pair<std::string, std::string>> vendor_versions();

}  // namespace ragger
