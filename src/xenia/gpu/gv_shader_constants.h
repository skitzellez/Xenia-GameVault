// Game Vault: system constants worked out on the CPU for shorter shaders
// (gv_compact_textures, gv_compact_output). Used by the emulator and by the
// shader comparison tool.
#ifndef XENIA_GPU_GV_SHADER_CONSTANTS_H_
#define XENIA_GPU_GV_SHADER_CONSTANTS_H_

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

#include "xenia/base/cvar.h"
#include "xenia/gpu/dxbc_shader_translator.h"
#include "xenia/gpu/xenos.h"

DECLARE_bool(use_fuzzy_alpha_epsilon);

namespace xe {
namespace gpu {

// Game Vault: works out what pixel and vertex shaders need to know about a
// texture (gv_compact_textures), returns whether anything has changed.
inline bool GvUpdateTextureConstants(
    DxbcShaderTranslator::SystemConstants& constants, uint32_t index,
    const xenos::xe_gpu_texture_fetch_t& fetch, uint8_t signs,
    uint32_t integer_scale_bits) {
  float scale[4], bias[4];
  DxbcShaderTranslator::SystemConstants::GvTexture texture;
  uint32_t flags = 0;
  // Rounding of normalized samples to 16 fractional bits. For other textures,
  // 2^60 - what has no fractional bits after that isn't changed by rounding.
  const bool is_rounded = (integer_scale_bits & (UINT32_C(1) << 24)) != 0;
  texture.rounding = is_rounded ? 65536.0f : 1152921504606846976.0f;
  const float result_scale =
      std::ldexp(1.0f, fetch.exp_adjust) / texture.rounding;
  const float result_exponent = std::ldexp(1.0f, fetch.exp_adjust);
  for (uint32_t i = 0; i < 4; ++i) {
    xenos::TextureSign sign = xenos::TextureSign((signs >> (i * 2)) & 0b11);
    float component_scale = 1.0f, component_bias = 0.0f;
    if (sign == xenos::TextureSign::kSigned) {
      flags |= uint32_t(1) << i;
    } else if (sign == xenos::TextureSign::kGamma) {
      flags |= uint32_t(1) << (4 + i);
    } else if (sign == xenos::TextureSign::kUnsignedBiased) {
      component_scale = 2.0f;
      component_bias = -1.0f;
    }
    if (integer_scale_bits && !is_rounded) {
      uint32_t bits = (integer_scale_bits >> (i * 6)) & 0b111111;
      float integer_scale = float(
          (uint32_t(1) << ((bits & 0b1111) + 1 - ((bits >> 4) & 1))) - 1);
      float integer_bias = 0.0f;
      if (bits & (1 << 5)) {
        integer_scale *= 0.5f;
        integer_bias = -0.5f;
      }
      component_scale *= integer_scale;
      component_bias = component_bias * integer_scale + integer_bias;
    }
    scale[i] = component_scale * result_scale;
    bias[i] = component_bias * result_exponent;
  }
  texture.inverse_size[0] = 1.0f / float(fetch.size_2d.width + 1);
  texture.inverse_size[1] = 1.0f / float(fetch.size_2d.height + 1);
  // A gradient multiplied by 2^n is a LOD bias of n.
  texture.lod_bias =
      float(fetch.lod_bias) * (1.0f / 32.0f) +
      0.5f * float(fetch.grad_exp_adjust_h + fetch.grad_exp_adjust_v);
  if (constants.gv_texture_flags[index] == flags &&
      !std::memcmp(constants.gv_texture_scale[index], scale, sizeof(scale)) &&
      !std::memcmp(constants.gv_texture_bias[index], bias, sizeof(bias)) &&
      !std::memcmp(&constants.gv_texture[index], &texture, sizeof(texture))) {
    return false;
  }
  constants.gv_texture_flags[index] = flags;
  std::memcpy(constants.gv_texture_scale[index], scale, sizeof(scale));
  std::memcpy(constants.gv_texture_bias[index], bias, sizeof(bias));
  constants.gv_texture[index] = texture;
  return true;
}

// Game Vault: the bounds for the alpha test and alpha to coverage
// (gv_compact_output), returns whether anything has changed.
inline bool GvUpdateOutputConstants(
    DxbcShaderTranslator::SystemConstants& constants, uint32_t alpha_function,
    float reference, uint32_t sample_count_log2, bool msaa_2x_supported) {
  constexpr float kInfinity = std::numeric_limits<float>::infinity();
  constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
  float bounds[2] = {-kInfinity, kInfinity};
  uint32_t invert = 0;
  // The nearest value the GPU can tell from the reference (it flushes
  // denormals).
  auto next = [](float value, float direction) {
    float result = std::nextafter(value, direction);
    if (std::fabs(result) < std::numeric_limits<float>::min()) {
      result = std::fabs(value) < std::numeric_limits<float>::min()
                   ? std::copysign(std::numeric_limits<float>::min(), direction)
                   : 0.0f;
    }
    return result;
  };
  const float epsilon = cvars::use_fuzzy_alpha_epsilon ? 1e-3f : 0.0f;
  float below = epsilon ? next(reference + epsilon, -kInfinity)
                        : next(reference, -kInfinity);
  float above = epsilon ? next(reference - epsilon, kInfinity)
                        : next(reference, kInfinity);
  switch (xenos::CompareFunction(alpha_function)) {
    case xenos::CompareFunction::kNever:
      bounds[0] = kInfinity;
      bounds[1] = -kInfinity;
      break;
    case xenos::CompareFunction::kLess:
      bounds[1] = below;
      break;
    case xenos::CompareFunction::kEqual:
    case xenos::CompareFunction::kNotEqual:
      bounds[0] = epsilon ? above : reference;
      bounds[1] = epsilon ? below : reference;
      if (xenos::CompareFunction(alpha_function) ==
          xenos::CompareFunction::kNotEqual) {
        invert = UINT32_MAX;
      }
      break;
    case xenos::CompareFunction::kLessEqual:
      bounds[1] = epsilon ? below : reference;
      break;
    case xenos::CompareFunction::kGreater:
      bounds[0] = above;
      break;
    case xenos::CompareFunction::kGreaterEqual:
      bounds[0] = epsilon ? above : reference;
      break;
    case xenos::CompareFunction::kAlways:
      bounds[0] = kInfinity;
      bounds[1] = -kInfinity;
      invert = UINT32_MAX;
      break;
  }
  float offset_scale = 1.0f / 4.0f;
  float thresholds[4] = {1.0f, kNaN, kNaN, kNaN};
  if (sample_count_log2 == 2) {
    offset_scale = 1.0f / 16.0f;
    thresholds[0] = 0.75f;
    thresholds[1] = 0.25f;
    thresholds[2] = 0.5f;
    thresholds[3] = 1.0f;
  } else if (sample_count_log2 == 1) {
    // See CompletePixelShader_AlphaToMask for the order of the host samples.
    offset_scale = 1.0f / 8.0f;
    thresholds[0] = msaa_2x_supported ? 1.0f : 0.5f;
    thresholds[msaa_2x_supported ? 1 : 3] = msaa_2x_supported ? 0.5f : 1.0f;
  }
  if (!std::memcmp(constants.gv_alpha_test_bounds, bounds, sizeof(bounds)) &&
      constants.gv_alpha_test_invert == invert &&
      constants.gv_alpha_to_mask_offset_scale == offset_scale &&
      !std::memcmp(constants.gv_alpha_to_mask_thresholds, thresholds,
                   sizeof(thresholds))) {
    return false;
  }
  std::memcpy(constants.gv_alpha_test_bounds, bounds, sizeof(bounds));
  constants.gv_alpha_test_invert = invert;
  constants.gv_alpha_to_mask_offset_scale = offset_scale;
  std::memcpy(constants.gv_alpha_to_mask_thresholds, thresholds,
              sizeof(thresholds));
  return true;
}

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_GV_SHADER_CONSTANTS_H_
