/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/util/curl_utils.h"

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"

DEFINE_bool(live_curl_verbose, false,
            "Log each Xbox Live web request step by step (for problem reports).", "Live");

#if XE_PLATFORM_LINUX || XE_PLATFORM_WINRT
// Generated from third_party/cacert/cacert.pem (third_party/CMakeLists.txt).
extern "C" const unsigned char xe_cacert_pem[];
extern "C" const size_t xe_cacert_pem_size;
#endif

namespace xe {
namespace kernel {
namespace util {

CURLcode SetCurlCABundle(CURL* curl) {
#if XE_PLATFORM_LINUX || XE_PLATFORM_WINRT
  curl_blob blob = {};
  blob.data = const_cast<unsigned char*>(xe_cacert_pem);
  blob.len = xe_cacert_pem_size;
  blob.flags = CURL_BLOB_NOCOPY;

  const CURLcode result = curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &blob);
  if (result != CURLE_OK) {
    return result;
  }

  if (cvars::live_curl_verbose) {
    curl_easy_setopt(curl, CURLOPT_VERBOSE, 1L);
    curl_easy_setopt(
        curl, CURLOPT_DEBUGFUNCTION,
        +[](CURL*, curl_infotype type, char* data, size_t size, void*) -> int {
          if (type == CURLINFO_TEXT) {
            XELOGI("curl: {}", std::string_view(data, size));
          }
          return 0;
        });
  }

#if XE_PLATFORM_WINRT
  // Game Vault (Xbox app): the bundle only; curl cannot open the Windows certificate store from an app.
  return CURLE_OK;
#else
  // Also trust the OS store (/etc/ssl/certs etc.) so roots added after this
  // build still verify. curl continues with the bundle if loading it fails.
  return curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS,
                          static_cast<long>(CURLSSLOPT_NATIVE_CA));
#endif
#else
  return CURLE_OK;
#endif
}

}  // namespace util
}  // namespace kernel
}  // namespace xe
