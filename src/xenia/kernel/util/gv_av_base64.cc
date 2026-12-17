/**
 ******************************************************************************
 * Game Vault: base64 with FFmpeg's av_base64_* signatures. The Xbox Live code *
 * from Xenia Netplay calls them, and the FFmpeg build in the Xbox app has no  *
 * libavutil base64.                                                          *
 ******************************************************************************
 */

#include <cstdint>
#include <cstring>

namespace {
constexpr char kChars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
}  // namespace

extern "C" {

// Same contract as FFmpeg: out_size must be at least AV_BASE64_SIZE(in_size)
// (4 * ceil(in_size / 3) + 1); writes a null-terminated string; returns out,
// or nullptr when out is too small.
char* av_base64_encode(char* out, int out_size, const uint8_t* in,
                       int in_size) {
  if (in_size < 0 || out_size < (in_size + 2) / 3 * 4 + 1) {
    return nullptr;
  }
  char* dst = out;
  for (int i = 0; i < in_size; i += 3) {
    uint32_t v = uint32_t(in[i]) << 16;
    if (i + 1 < in_size) v |= uint32_t(in[i + 1]) << 8;
    if (i + 2 < in_size) v |= in[i + 2];
    *dst++ = kChars[(v >> 18) & 63];
    *dst++ = kChars[(v >> 12) & 63];
    *dst++ = i + 1 < in_size ? kChars[(v >> 6) & 63] : '=';
    *dst++ = i + 2 < in_size ? kChars[v & 63] : '=';
  }
  *dst = '\0';
  return out;
}

// Same contract as FFmpeg: decodes until '=' or the end of the string, writes
// at most out_size bytes, returns the bytes written or -1 on a bad character.
int av_base64_decode(uint8_t* out, const char* in, int out_size) {
  uint32_t v = 0;
  int bits = 0;
  int written = 0;
  for (const char* p = in; *p && *p != '='; ++p) {
    const char* hit = std::strchr(kChars, *p);
    if (!hit) {
      return -1;
    }
    v = (v << 6) | uint32_t(hit - kChars);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (written >= out_size) {
        return written;
      }
      out[written++] = uint8_t((v >> bits) & 0xFF);
    }
  }
  return written;
}

}  // extern "C"
