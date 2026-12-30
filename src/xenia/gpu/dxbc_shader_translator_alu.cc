/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2018 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/dxbc_shader_translator.h"

#include <cfloat>
#include <cmath>

#include "xenia/base/assert.h"
#include "xenia/base/math.h"

DEFINE_bool(gv_pso_fake_ieee_mul, false, "Game Vault test only (may draw wrong): plain multiplies without the Xbox 360 zero rule, to measure the driver build time.", "D3D12");

DEFINE_bool(gv_smart_multiply, true, "Game Vault: pixel shaders only check multiplies for the Xbox 360 zero rule where a factor may be infinite - shorter shaders the Xbox builds and runs faster. Same picture.", "D3D12");
DEFINE_bool(gv_abs_compare_constant, true, "Game Vault: |x| >= 0 and -|x| > 0 are written as the constants they always are. The Xbox drew skinned people see-through with the comparisons (The Amazing Spider-Man).", "D3D12");
DEFINE_bool(gv_short_rounding, true, "Game Vault: the reduced precision of rcp, rsq, exp, log and sqrt in 2 instructions instead of 10 (same results).", "D3D12");

namespace xe {
namespace gpu {
using namespace ucode;

// Game Vault: value tracking for pixel shaders (gv_smart_multiply).
//
// On the Xbox 360, 0 * anything is +0. With IEEE multiplication the result only
// differs if the other factor is infinite or NaN (NaN instead of 0), or in the
// sign of the zero, and the sign only matters to 1 / x and 1 / sqrt(x). Written
// out for every multiply, the rule is most of the code the Xbox driver has to
// build. So: follow which register components may hold a special value (results
// of 1 / x, 1 / sqrt(x), log, exp, sqrt and what is computed from them), check
// for zeros only in front of those, and turn -0 into +0 in front of 1 / x.
// Float constants are made finite when uploaded, interpolators and textures are
// treated as finite.

void DxbcShaderTranslator::GvForgetValues() {
  if (!gv_track_values_) {
    return;
  }
  GvValue unknown;
  unknown.special = true;
  unknown.minus_zero = true;
  for (auto& reg : gv_values_) {
    reg.fill(unknown);
  }
  for (auto& reg : gv_versions_) {
    for (uint32_t& version : reg) {
      version = ++gv_version_last_;
    }
  }
  gv_value_ps_ = unknown;
}

DxbcShaderTranslator::GvValue DxbcShaderTranslator::GvGetValue(
    const InstructionOperand& operand, uint32_t component) const {
  GvValue value;
  SwizzleSource source = operand.GetComponent(component);
  if (source > SwizzleSource::kW) {
    return value;
  }
  if (operand.storage_source == InstructionStorageSource::kRegister) {
    if (operand.storage_addressing_mode !=
            InstructionStorageAddressingMode::kAbsolute ||
        operand.storage_index >= gv_values_.size()) {
      value.special = true;
      value.minus_zero = true;
      return value;
    }
    value = gv_values_[operand.storage_index][uint32_t(source)];
  }
  if (operand.is_absolute_value) {
    value.minus_zero = false;
  }
  if (operand.is_negated) {
    // -(+0) - the Xbox 360 has a -0 here too, this isn't a difference, but
    // what comes out of a multiply by it is +0 there.
    value.minus_zero = false;
    // The length of a vector is the same whichever way it points, the sign of
    // the product doesn't matter to whether it's finite.
    if (value.kind == 1) {
      value.kind = 0;
    }
  }
  return value;
}

bool DxbcShaderTranslator::GvIsVectorComponent(
    const GvValue& inverse_length, const InstructionOperand& operand,
    uint32_t component) const {
  if (inverse_length.kind != 2 ||
      operand.storage_source != InstructionStorageSource::kRegister ||
      operand.storage_addressing_mode !=
          InstructionStorageAddressingMode::kAbsolute) {
    return false;
  }
  SwizzleSource source = operand.GetComponent(component);
  if (source > SwizzleSource::kW) {
    return false;
  }
  const GvVector& vector = gv_vectors_[inverse_length.vector];
  return vector.reg == operand.storage_index &&
         vector.versions[uint32_t(source)] &&
         vector.versions[uint32_t(source)] ==
             gv_versions_[operand.storage_index][uint32_t(source)];
}

DxbcShaderTranslator::GvValue DxbcShaderTranslator::GvMultiply(
    const InstructionOperand& operand_0, uint32_t component_0,
    const InstructionOperand& operand_1, uint32_t component_1,
    uint8_t& zero_check_out) const {
  GvValue value_0 = GvGetValue(operand_0, component_0);
  GvValue value_1 = GvGetValue(operand_1, component_1);
  // A factor being special makes a zero in the other one matter.
  zero_check_out = (value_1.special ? 0b01 : 0) | (value_0.special ? 0b10 : 0);
  GvValue result;
  result.special = value_0.special || value_1.special;
  if ((value_0.special && !value_1.special &&
       GvIsVectorComponent(value_0, operand_1, component_1)) ||
      (value_1.special && !value_0.special &&
       GvIsVectorComponent(value_1, operand_0, component_0))) {
    // Normalizing: 1 / length is only infinite if the component is zero too.
    result.special = false;
  }
  // With one of the zeros checked, the other one times something finite still
  // may be -0.
  result.minus_zero = zero_check_out != 0b11;
  return result;
}

void DxbcShaderTranslator::GvStoreValues(const InstructionResult& result,
                                         const GvValue* values, bool replicate,
                                         bool conditional) {
  if (!gv_track_values_ ||
      result.storage_target != InstructionStorageTarget::kRegister) {
    return;
  }
  if (result.storage_addressing_mode !=
          InstructionStorageAddressingMode::kAbsolute ||
      result.storage_index >= gv_values_.size()) {
    GvForgetValues();
    return;
  }
  uint32_t write_mask = result.GetUsedWriteMask();
  for (uint32_t i = 0; i < 4; ++i) {
    if (!(write_mask & (1 << i))) {
      continue;
    }
    GvValue value;
    SwizzleSource source = result.components[i];
    if (source <= SwizzleSource::kW) {
      value = values[replicate ? 0 : uint32_t(source)];
      if (result.is_clamped) {
        // NaN becomes 0 as well.
        value.special = false;
        value.kind = 0;
      }
    }
    GvValue& stored = gv_values_[result.storage_index][i];
    if (conditional) {
      // The old value may stay.
      value.special |= stored.special;
      value.minus_zero |= stored.minus_zero;
      value.kind = 0;
    }
    stored = value;
    gv_versions_[result.storage_index][i] = ++gv_version_last_;
  }
}

void DxbcShaderTranslator::GvAnalyzeAlu(const ParsedAluInstruction& instr) {
  const InstructionOperand* v = instr.vector_operands;
  GvValue unknown;
  unknown.special = true;
  unknown.minus_zero = true;
  gv_result_vector_.fill(unknown);
  for (uint8_t& check : gv_vector_zero_check_) {
    check = 0b11;
  }
  auto any = [&](const InstructionOperand& operand, uint32_t component,
                 GvValue& into) {
    GvValue value = GvGetValue(operand, component);
    into.special |= value.special;
    into.minus_zero |= value.minus_zero;
  };
  auto sum = [](const GvValue& a, const GvValue& b) {
    GvValue value;
    value.special = a.special || b.special;
    value.minus_zero = a.minus_zero && b.minus_zero;
    return value;
  };
  switch (instr.vector_opcode) {
    case AluVectorOpcode::kAdd:
      for (uint32_t i = 0; i < 4; ++i) {
        gv_result_vector_[i] = sum(GvGetValue(v[0], i), GvGetValue(v[1], i));
      }
      break;
    case AluVectorOpcode::kMul:
    case AluVectorOpcode::kMad:
      for (uint32_t i = 0; i < 4; ++i) {
        gv_result_vector_[i] =
            GvMultiply(v[0], i, v[1], i, gv_vector_zero_check_[i]);
        if (instr.vector_opcode == AluVectorOpcode::kMad) {
          gv_result_vector_[i] =
              sum(gv_result_vector_[i], GvGetValue(v[2], i));
        }
      }
      break;
    case AluVectorOpcode::kMax:
    case AluVectorOpcode::kMin:
    case AluVectorOpcode::kMaxA:
      for (uint32_t i = 0; i < 4; ++i) {
        GvValue value;
        any(v[0], i, value);
        any(v[1], i, value);
        if (v[0].GetIdenticalComponents(v[1]) & (1 << i)) {
          // A move.
          value = GvGetValue(v[0], i);
        }
        gv_result_vector_[i] = value;
      }
      break;
    case AluVectorOpcode::kSeq:
    case AluVectorOpcode::kSgt:
    case AluVectorOpcode::kSge:
    case AluVectorOpcode::kSne:
    case AluVectorOpcode::kKillEq:
    case AluVectorOpcode::kKillGt:
    case AluVectorOpcode::kKillGe:
    case AluVectorOpcode::kKillNe:
      gv_result_vector_.fill(GvValue());
      break;
    case AluVectorOpcode::kFrc:
    case AluVectorOpcode::kTrunc:
    case AluVectorOpcode::kFloor:
      for (uint32_t i = 0; i < 4; ++i) {
        // trunc(-0.5) is -0 on both.
        gv_result_vector_[i] = GvGetValue(v[0], i);
        gv_result_vector_[i].kind = 0;
      }
      break;
    case AluVectorOpcode::kCndEq:
    case AluVectorOpcode::kCndGe:
    case AluVectorOpcode::kCndGt:
      for (uint32_t i = 0; i < 4; ++i) {
        GvValue value;
        any(v[1], i, value);
        any(v[2], i, value);
        gv_result_vector_[i] = value;
      }
      break;
    case AluVectorOpcode::kDp4:
    case AluVectorOpcode::kDp3:
    case AluVectorOpcode::kDp2Add: {
      uint32_t count = instr.vector_opcode == AluVectorOpcode::kDp4   ? 4
                       : instr.vector_opcode == AluVectorOpcode::kDp3 ? 3
                                                                      : 2;
      GvValue value;
      for (uint32_t i = 0; i < count; ++i) {
        GvValue product = GvMultiply(v[0], i, v[1], i, gv_vector_zero_check_[i]);
        value = i ? sum(value, product) : product;
      }
      uint32_t count_mask = (uint32_t(1) << count) - 1;
      bool is_length = (v[0].GetIdenticalComponents(v[1]) & count_mask) ==
                       count_mask;
      if (is_length) {
        value.minus_zero = false;
      }
      if (instr.vector_opcode == AluVectorOpcode::kDp2Add) {
        GvValue addend = GvGetValue(v[2], 0);
        is_length &= v[2].GetComponent(0) == SwizzleSource::k0;
        value = sum(value, addend);
      }
      if (is_length && !value.special &&
          v[0].storage_source == InstructionStorageSource::kRegister &&
          v[0].storage_addressing_mode ==
              InstructionStorageAddressingMode::kAbsolute &&
          v[0].storage_index < gv_values_.size()) {
        GvVector vector = {v[0].storage_index, {}};
        for (uint32_t i = 0; i < count; ++i) {
          SwizzleSource source = v[0].GetComponent(i);
          if (source <= SwizzleSource::kW) {
            vector.versions[uint32_t(source)] =
                gv_versions_[v[0].storage_index][uint32_t(source)];
          }
        }
        value.kind = 1;
        value.vector = uint32_t(gv_vectors_.size());
        gv_vectors_.push_back(vector);
      }
      gv_result_vector_.fill(value);
    } break;
    case AluVectorOpcode::kCube:
    case AluVectorOpcode::kMax4: {
      GvValue value;
      for (uint32_t i = 0; i < 4; ++i) {
        any(v[0], i, value);
      }
      gv_result_vector_.fill(value);
    } break;
    default:
      break;
  }

  gv_result_scalar_ = unknown;
  gv_scalar_zero_check_ = 0b11;
  gv_scalar_plus_zero_ = false;
  const InstructionOperand* s = instr.scalar_operands;
  GvValue a = GvGetValue(s[0], 0);
  switch (instr.scalar_opcode) {
    case AluScalarOpcode::kRetainPrev:
      gv_result_scalar_ = gv_value_ps_;
      break;
    case AluScalarOpcode::kAdds:
    case AluScalarOpcode::kSubs:
      gv_result_scalar_ = sum(a, GvGetValue(s[0], 1));
      break;
    case AluScalarOpcode::kAddsPrev:
    case AluScalarOpcode::kSubsPrev:
      gv_result_scalar_ = sum(a, gv_value_ps_);
      break;
    case AluScalarOpcode::kAddsc0:
    case AluScalarOpcode::kAddsc1:
    case AluScalarOpcode::kSubsc0:
    case AluScalarOpcode::kSubsc1:
      gv_result_scalar_ = sum(a, GvGetValue(s[1], 0));
      break;
    case AluScalarOpcode::kMuls:
      gv_result_scalar_ = GvMultiply(s[0], 0, s[0], 1, gv_scalar_zero_check_);
      if (s[0].components[0] == s[0].components[1]) {
        gv_scalar_zero_check_ = 0;
      }
      break;
    case AluScalarOpcode::kMulsc0:
    case AluScalarOpcode::kMulsc1:
      gv_result_scalar_ = GvMultiply(s[0], 0, s[1], 0, gv_scalar_zero_check_);
      if (s[0].GetIdenticalComponents(s[1]) & 0b0001) {
        gv_scalar_zero_check_ = 0;
      }
      break;
    case AluScalarOpcode::kMulsPrev:
      gv_scalar_zero_check_ =
          (gv_value_ps_.special ? 0b01 : 0) | (a.special ? 0b10 : 0);
      gv_result_scalar_.special = gv_value_ps_.special || a.special;
      if (gv_value_ps_.special && !a.special &&
          GvIsVectorComponent(gv_value_ps_, s[0], 0)) {
        gv_result_scalar_.special = false;
      }
      break;
    case AluScalarOpcode::kMaxs:
    case AluScalarOpcode::kMins:
    case AluScalarOpcode::kMaxAs:
    case AluScalarOpcode::kMaxAsf:
      if (s[0].components[0] == s[0].components[1]) {
        gv_result_scalar_ = a;
      } else {
        gv_result_scalar_ = GvValue();
        any(s[0], 0, gv_result_scalar_);
        any(s[0], 1, gv_result_scalar_);
      }
      break;
    case AluScalarOpcode::kSeqs:
    case AluScalarOpcode::kSgts:
    case AluScalarOpcode::kSges:
    case AluScalarOpcode::kSnes:
    case AluScalarOpcode::kSetpEq:
    case AluScalarOpcode::kSetpNe:
    case AluScalarOpcode::kSetpGt:
    case AluScalarOpcode::kSetpGe:
    case AluScalarOpcode::kKillsEq:
    case AluScalarOpcode::kKillsGt:
    case AluScalarOpcode::kKillsGe:
    case AluScalarOpcode::kKillsNe:
    case AluScalarOpcode::kKillsOne:
      gv_result_scalar_ = GvValue();
      break;
    case AluScalarOpcode::kFrcs:
    case AluScalarOpcode::kTruncs:
    case AluScalarOpcode::kFloors:
    case AluScalarOpcode::kSin:
    case AluScalarOpcode::kCos:
      gv_result_scalar_ = a;
      gv_result_scalar_.kind = 0;
      break;
    case AluScalarOpcode::kRcp:
    case AluScalarOpcode::kRcpc:
    case AluScalarOpcode::kRcpf:
    case AluScalarOpcode::kRsq:
    case AluScalarOpcode::kRsqc:
    case AluScalarOpcode::kRsqf:
      gv_scalar_plus_zero_ = a.minus_zero;
      gv_result_scalar_.minus_zero = false;
      if (a.kind == 1 && !s[0].is_negated &&
          (instr.scalar_opcode == AluScalarOpcode::kRsq ||
           instr.scalar_opcode == AluScalarOpcode::kRsqc ||
           instr.scalar_opcode == AluScalarOpcode::kRsqf)) {
        gv_result_scalar_.kind = 2;
        gv_result_scalar_.vector = a.vector;
      }
      break;
    case AluScalarOpcode::kSqrt:
      if (a.kind == 1 && !s[0].is_negated) {
        gv_result_scalar_ = GvValue();
      }
      break;
    default:
      break;
  }
}

void DxbcShaderTranslator::GvZeroCheck(
    const dxbc::Dest& result_dest, const dxbc::Src& result_src,
    const dxbc::Dest& temp_dest, const dxbc::Src& temp_src,
    const dxbc::Src& factor_0, const dxbc::Src& factor_1, uint8_t zero_check) {
  // min isn't required to flush denormals, eq is.
  if (zero_check == 0b11) {
    a_.OpMin(temp_dest, factor_0.Abs(), factor_1.Abs());
    a_.OpEq(temp_dest, temp_src, dxbc::Src::LF(0.0f));
  } else {
    a_.OpEq(temp_dest, zero_check == 0b01 ? factor_0 : factor_1,
            dxbc::Src::LF(0.0f));
  }
  a_.OpMovC(result_dest, temp_src, dxbc::Src::LF(0.0f), result_src);
}

void DxbcShaderTranslator::GvScalarZeroCheck(const dxbc::Src& factor_0,
                                             const dxbc::Src& factor_1) {
  if (!gv_scalar_zero_check_) {
    return;
  }
  uint32_t is_zero_temp = PushSystemTemp();
  GvZeroCheck(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0001),
              dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kXXXX),
              dxbc::Dest::R(is_zero_temp, 0b0001),
              dxbc::Src::R(is_zero_temp, dxbc::Src::kXXXX), factor_0, factor_1,
              gv_scalar_zero_check_);
  PopSystemTemp();
}


void DxbcShaderTranslator::KillPixel(
    bool condition, const dxbc::Src& condition_src,
    uint8_t memexport_eM_potentially_written_before) {
  a_.OpIf(condition, condition_src);
  // Perform outstanding memory exports before the invocation becomes inactive
  // and UAV writes are disabled.
  ExportToMemory(memexport_eM_potentially_written_before);
  // Discard the pixel, but continue execution if other lanes in the quad need
  // this lane for derivatives. The driver may also perform early exiting
  // internally if all lanes are discarded if deemed beneficial.
  a_.OpDiscard(true, dxbc::Src::LU(UINT32_MAX));
  if (edram_rov_used_) {
    // Even though discarding disables all subsequent UAV/ROV writes, also skip
    // as much of the Render Backend emulation logic as possible by setting the
    // coverage and the mask of the written render targets to zero.
    a_.OpMov(dxbc::Dest::R(system_temp_rov_params_, 0b0001), dxbc::Src::LU(0));
  }
  a_.OpEndIf();
}

void DxbcShaderTranslator::ProcessVectorAluOperation(
    const ParsedAluInstruction& instr,
    uint8_t memexport_eM_potentially_written_before, uint32_t& result_swizzle,
    bool& predicate_written) {
  result_swizzle = dxbc::Src::kXYZW;
  predicate_written = false;

  uint32_t used_result_components =
      instr.vector_and_constant_result.GetUsedResultComponents();
  if (!used_result_components &&
      !ucode::GetAluVectorOpcodeInfo(instr.vector_opcode).changed_state) {
    return;
  }

  // Load operands.
  // A small shortcut, operands of cube are the same, but swizzled.
  uint32_t operand_count;
  if (instr.vector_opcode == AluVectorOpcode::kCube) {
    operand_count = 1;
  } else {
    operand_count = instr.vector_operand_count;
  }
  uint32_t operand_needed_components[3];
  for (uint32_t i = 0; i < operand_count; ++i) {
    operand_needed_components[i] = ucode::GetAluVectorOpNeededSourceComponents(
        instr.vector_opcode, i + 1, used_result_components);
  }
  // .zzxy - don't need duplicated Z.
  if (instr.vector_opcode == AluVectorOpcode::kCube) {
    operand_needed_components[0] &= 0b1101;
  }
  dxbc::Src operands[3]{dxbc::Src::LF(0.0f), dxbc::Src::LF(0.0f),
                        dxbc::Src::LF(0.0f)};
  uint32_t operand_temps = 0;
  for (uint32_t i = 0; i < operand_count; ++i) {
    bool operand_temp_pushed = false;
    operands[i] =
        LoadOperand(instr.vector_operands[i], operand_needed_components[i],
                    operand_temp_pushed);
    operand_temps += uint32_t(operand_temp_pushed);
  }
  // Don't return without PopSystemTemp(operand_temps) from now on!

  dxbc::Dest per_component_dest(
      dxbc::Dest::R(system_temp_result_, used_result_components));
  switch (instr.vector_opcode) {
    case AluVectorOpcode::kAdd:
      a_.OpAdd(per_component_dest, operands[0], operands[1]);
      break;
    case AluVectorOpcode::kMul:
    case AluVectorOpcode::kMad: {
      // Not using DXBC mad to prevent fused multiply-add (mul followed by add
      // may be optimized into non-fused mad by the driver in the identical
      // operands case also).
      a_.OpMul(per_component_dest, operands[0], operands[1]);
      uint32_t multiplicands_different =
          used_result_components &
          ~instr.vector_operands[0].GetIdenticalComponents(
              instr.vector_operands[1]);
      if (gv_track_values_ && !cvars::gv_pso_fake_ieee_mul) {
        uint32_t is_zero_temp = UINT32_MAX;
        for (uint8_t check = 1; check <= 0b11; ++check) {
          uint32_t check_components = 0;
          for (uint32_t i = 0; i < 4; ++i) {
            if (gv_vector_zero_check_[i] == check) check_components |= 1 << i;
          }
          check_components &= multiplicands_different;
          if (!check_components) continue;
          if (is_zero_temp == UINT32_MAX) is_zero_temp = PushSystemTemp();
          GvZeroCheck(dxbc::Dest::R(system_temp_result_, check_components),
                      dxbc::Src::R(system_temp_result_),
                      dxbc::Dest::R(is_zero_temp, check_components),
                      dxbc::Src::R(is_zero_temp), operands[0], operands[1],
                      check);
        }
        if (is_zero_temp != UINT32_MAX) PopSystemTemp();
      } else if (multiplicands_different && !cvars::gv_pso_fake_ieee_mul) {
        // Shader Model 3: +-0 or denormal * anything = +0.
        uint32_t is_zero_temp = PushSystemTemp();
        a_.OpMin(dxbc::Dest::R(is_zero_temp, multiplicands_different),
                 operands[0].Abs(), operands[1].Abs());
        // min isn't required to flush denormals, eq is.
        a_.OpEq(dxbc::Dest::R(is_zero_temp, multiplicands_different),
                dxbc::Src::R(is_zero_temp), dxbc::Src::LF(0.0f));
        // Not replacing true `0 + term` with movc of the term because +0 + -0
        // should result in +0, not -0.
        a_.OpMovC(dxbc::Dest::R(system_temp_result_, multiplicands_different),
                  dxbc::Src::R(is_zero_temp), dxbc::Src::LF(0.0f),
                  dxbc::Src::R(system_temp_result_));
        // Release is_zero_temp.
        PopSystemTemp();
      }
      if (instr.vector_opcode == AluVectorOpcode::kMad) {
        a_.OpAdd(per_component_dest, dxbc::Src::R(system_temp_result_),
                 operands[2]);
      }
    } break;

    case AluVectorOpcode::kMax:
    case AluVectorOpcode::kMin: {
      // max is commonly used as mov.
      uint32_t identical = instr.vector_operands[0].GetIdenticalComponents(
                               instr.vector_operands[1]) &
                           used_result_components;
      uint32_t different = used_result_components & ~identical;
      if (different) {
        // Shader Model 3 NaN behavior (a op b ? a : b, not fmax/fmin).
        if (instr.vector_opcode == AluVectorOpcode::kMin) {
          a_.OpLT(dxbc::Dest::R(system_temp_result_, different), operands[0],
                  operands[1]);
        } else {
          a_.OpGE(dxbc::Dest::R(system_temp_result_, different), operands[0],
                  operands[1]);
        }
        a_.OpMovC(dxbc::Dest::R(system_temp_result_, different),
                  dxbc::Src::R(system_temp_result_), operands[0], operands[1]);
      }
      if (identical) {
        a_.OpMov(dxbc::Dest::R(system_temp_result_, identical), operands[0]);
      }
    } break;

    case AluVectorOpcode::kSeq:
      a_.OpEq(per_component_dest, operands[0], operands[1]);
      a_.OpAnd(per_component_dest, dxbc::Src::R(system_temp_result_),
               dxbc::Src::LF(1.0f));
      break;
    case AluVectorOpcode::kSgt:
      a_.OpLT(per_component_dest, operands[1], operands[0]);
      a_.OpAnd(per_component_dest, dxbc::Src::R(system_temp_result_),
               dxbc::Src::LF(1.0f));
      break;
    case AluVectorOpcode::kSge:
      a_.OpGE(per_component_dest, operands[0], operands[1]);
      a_.OpAnd(per_component_dest, dxbc::Src::R(system_temp_result_),
               dxbc::Src::LF(1.0f));
      break;
    case AluVectorOpcode::kSne:
      a_.OpNE(per_component_dest, operands[0], operands[1]);
      a_.OpAnd(per_component_dest, dxbc::Src::R(system_temp_result_),
               dxbc::Src::LF(1.0f));
      break;

    case AluVectorOpcode::kFrc:
      a_.OpFrc(per_component_dest, operands[0]);
      break;
    case AluVectorOpcode::kTrunc:
      a_.OpRoundZ(per_component_dest, operands[0]);
      break;
    case AluVectorOpcode::kFloor:
      a_.OpRoundNI(per_component_dest, operands[0]);
      break;

    case AluVectorOpcode::kCndEq:
      a_.OpEq(per_component_dest, operands[0], dxbc::Src::LF(0.0f));
      a_.OpMovC(per_component_dest, dxbc::Src::R(system_temp_result_),
                operands[1], operands[2]);
      break;
    case AluVectorOpcode::kCndGe:
      a_.OpGE(per_component_dest, operands[0], dxbc::Src::LF(0.0f));
      a_.OpMovC(per_component_dest, dxbc::Src::R(system_temp_result_),
                operands[1], operands[2]);
      break;
    case AluVectorOpcode::kCndGt:
      a_.OpLT(per_component_dest, dxbc::Src::LF(0.0f), operands[0]);
      a_.OpMovC(per_component_dest, dxbc::Src::R(system_temp_result_),
                operands[1], operands[2]);
      break;

    case AluVectorOpcode::kDp4:
    case AluVectorOpcode::kDp3:
    case AluVectorOpcode::kDp2Add: {
      uint32_t component_count;
      if (instr.vector_opcode == AluVectorOpcode::kDp2Add) {
        component_count = 2;
      } else if (instr.vector_opcode == AluVectorOpcode::kDp3) {
        component_count = 3;
      } else {
        component_count = 4;
      }
      result_swizzle = dxbc::Src::kXXXX;
      uint32_t different = uint32_t((1 << component_count) - 1) &
                           ~instr.vector_operands[0].GetIdenticalComponents(
                               instr.vector_operands[1]);
      for (uint32_t i = 0; i < component_count; ++i) {
        a_.OpMul(dxbc::Dest::R(system_temp_result_, i ? 0b0010 : 0b0001),
                 operands[0].SelectFromSwizzled(i),
                 operands[1].SelectFromSwizzled(i));
        if (gv_track_values_ && !cvars::gv_pso_fake_ieee_mul) {
          if ((different & (1 << i)) && gv_vector_zero_check_[i]) {
            GvZeroCheck(
                dxbc::Dest::R(system_temp_result_, i ? 0b0010 : 0b0001),
                dxbc::Src::R(system_temp_result_,
                             i ? dxbc::Src::kYYYY : dxbc::Src::kXXXX),
                dxbc::Dest::R(system_temp_result_, 0b0100),
                dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ),
                operands[0].SelectFromSwizzled(i),
                operands[1].SelectFromSwizzled(i), gv_vector_zero_check_[i]);
          }
        } else if ((different & (1 << i)) != 0 &&
                   !cvars::gv_pso_fake_ieee_mul) {
          // Shader Model 3: +-0 or denormal * anything = +0 (also not replacing
          // true `0 + term` with movc of the term because +0 + -0 should result
          // in +0, not -0).
          a_.OpMin(dxbc::Dest::R(system_temp_result_, 0b0100),
                   operands[0].SelectFromSwizzled(i).Abs(),
                   operands[1].SelectFromSwizzled(i).Abs());
          a_.OpEq(dxbc::Dest::R(system_temp_result_, 0b0100),
                  dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ),
                  dxbc::Src::LF(0.0f));
          a_.OpMovC(dxbc::Dest::R(system_temp_result_, i ? 0b0010 : 0b0001),
                    dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ),
                    dxbc::Src::LF(0.0f),
                    dxbc::Src::R(system_temp_result_,
                                 i ? dxbc::Src::kYYYY : dxbc::Src::kXXXX));
        }
        if (i) {
          // Not using DXBC dp# to avoid fused multiply-add, PC GPUs are scalar
          // as of 2020 anyway, and not using mad for the same reason (mul
          // followed by add may be optimized into non-fused mad by the driver
          // in the identical operands case also).
          a_.OpAdd(dxbc::Dest::R(system_temp_result_, 0b0001),
                   dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                   dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
        }
      }
      if (component_count == 2) {
        a_.OpAdd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 operands[2].SelectFromSwizzled(0));
      }
    } break;

    case AluVectorOpcode::kCube: {
      // operands[0] is .z_xy.
      // Result is T coordinate, S coordinate, 2 * major axis, face ID.
      constexpr uint32_t kCubeX = 2, kCubeY = 3, kCubeZ = 0;
      dxbc::Src cube_x_src(operands[0].SelectFromSwizzled(kCubeX));
      dxbc::Src cube_y_src(operands[0].SelectFromSwizzled(kCubeY));
      dxbc::Src cube_z_src(operands[0].SelectFromSwizzled(kCubeZ));
      // result.xy = bool2(abs(z) >= abs(x), abs(z) >= abs(y))
      a_.OpGE(dxbc::Dest::R(system_temp_result_, 0b0011), cube_z_src.Abs(),
              operands[0].SwizzleSwizzled(kCubeX | (kCubeY << 2)).Abs());
      // result.x = abs(z) >= abs(x) && abs(z) >= abs(y)
      a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
      dxbc::Dest tc_dest(dxbc::Dest::R(system_temp_result_, 0b0001));
      dxbc::Dest sc_dest(dxbc::Dest::R(system_temp_result_, 0b0010));
      dxbc::Dest ma_dest(dxbc::Dest::R(system_temp_result_, 0b0100));
      dxbc::Dest id_dest(dxbc::Dest::R(system_temp_result_, 0b1000));
      a_.OpIf(true, dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX));
      {
        // Z is the major axis.
        // z < 0 needed for SC and ID, but the last to use is ID.
        uint32_t ma_neg_component = (used_result_components & 0b1000) ? 3 : 1;
        if (used_result_components & 0b1010) {
          a_.OpLT(dxbc::Dest::R(system_temp_result_, 1 << ma_neg_component),
                  cube_z_src, dxbc::Src::LF(0.0f));
        }
        if (used_result_components & 0b0001) {
          a_.OpMov(tc_dest, -cube_y_src);
        }
        if (used_result_components & 0b0010) {
          a_.OpMovC(sc_dest,
                    dxbc::Src::R(system_temp_result_).Select(ma_neg_component),
                    -cube_x_src, cube_x_src);
        }
        if (used_result_components & 0b0100) {
          a_.OpMul(ma_dest, dxbc::Src::LF(2.0f), cube_z_src);
        }
        if (used_result_components & 0b1000) {
          a_.OpMovC(id_dest,
                    dxbc::Src::R(system_temp_result_).Select(ma_neg_component),
                    dxbc::Src::LF(5.0f), dxbc::Src::LF(4.0f));
        }
      }
      a_.OpElse();
      {
        // result.x = abs(y) >= abs(x)
        a_.OpGE(dxbc::Dest::R(system_temp_result_, 0b0001), cube_y_src.Abs(),
                cube_x_src.Abs());
        a_.OpIf(true, dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX));
        {
          // Y is the major axis.
          // y < 0 needed for TC and ID, but the last to use is ID.
          uint32_t ma_neg_component = (used_result_components & 0b1000) ? 3 : 0;
          if (used_result_components & 0b1001) {
            a_.OpLT(dxbc::Dest::R(system_temp_result_, 1 << ma_neg_component),
                    cube_y_src, dxbc::Src::LF(0.0f));
          }
          if (used_result_components & 0b0001) {
            a_.OpMovC(
                tc_dest,
                dxbc::Src::R(system_temp_result_).Select(ma_neg_component),
                -cube_z_src, cube_z_src);
          }
          if (used_result_components & 0b0010) {
            a_.OpMov(sc_dest, cube_x_src);
          }
          if (used_result_components & 0b0100) {
            a_.OpMul(ma_dest, dxbc::Src::LF(2.0f), cube_y_src);
          }
          if (used_result_components & 0b1000) {
            a_.OpMovC(
                id_dest,
                dxbc::Src::R(system_temp_result_).Select(ma_neg_component),
                dxbc::Src::LF(3.0f), dxbc::Src::LF(2.0f));
          }
        }
        a_.OpElse();
        {
          // X is the major axis.
          // x < 0 needed for SC and ID, but the last to use is ID.
          uint32_t ma_neg_component = (used_result_components & 0b1000) ? 3 : 1;
          if (used_result_components & 0b1010) {
            a_.OpLT(dxbc::Dest::R(system_temp_result_, 1 << ma_neg_component),
                    cube_x_src, dxbc::Src::LF(0.0f));
          }
          if (used_result_components & 0b0001) {
            a_.OpMov(tc_dest, -cube_y_src);
          }
          if (used_result_components & 0b0010) {
            a_.OpMovC(
                sc_dest,
                dxbc::Src::R(system_temp_result_).Select(ma_neg_component),
                cube_z_src, -cube_z_src);
          }
          if (used_result_components & 0b0100) {
            a_.OpMul(ma_dest, dxbc::Src::LF(2.0f), cube_x_src);
          }
          if (used_result_components & 0b1000) {
            a_.OpAnd(id_dest,
                     dxbc::Src::R(system_temp_result_).Select(ma_neg_component),
                     dxbc::Src::LF(1.0f));
          }
        }
        a_.OpEndIf();
      }
      a_.OpEndIf();
    } break;

    case AluVectorOpcode::kMax4: {
      result_swizzle = dxbc::Src::kXXXX;
      // Find max of all different components of the first operand.
      // FIXME(Triang3l): Not caring about NaN because no info about the
      // correct order, just using SM4 max here, which replaces them with the
      // non-NaN component (however, there's one nice thing about it is that it
      // may be compiled into max3 + max on GCN).
      uint32_t remaining_components = 0;
      for (uint32_t i = 0; i < 4; ++i) {
        remaining_components |= 1 << ((operands[0].swizzle_ >> (i * 2)) & 3);
      }
      uint32_t unique_component_0;
      xe::bit_scan_forward(remaining_components, &unique_component_0);
      remaining_components &= ~uint32_t(1 << unique_component_0);
      if (remaining_components) {
        uint32_t unique_component_1;
        xe::bit_scan_forward(remaining_components, &unique_component_1);
        remaining_components &= ~uint32_t(1 << unique_component_1);
        a_.OpMax(dxbc::Dest::R(system_temp_result_, 0b0001),
                 operands[0].Select(unique_component_0),
                 operands[0].Select(unique_component_1));
        while (remaining_components) {
          uint32_t unique_component;
          xe::bit_scan_forward(remaining_components, &unique_component);
          remaining_components &= ~uint32_t(1 << unique_component);
          a_.OpMax(dxbc::Dest::R(system_temp_result_, 0b0001),
                   dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                   operands[0].Select(unique_component));
        }
      } else {
        a_.OpMov(dxbc::Dest::R(system_temp_result_, 0b0001),
                 operands[0].Select(unique_component_0));
      }
    } break;

    case AluVectorOpcode::kSetpEqPush:
      predicate_written = true;
      result_swizzle = dxbc::Src::kXXXX;
      // result.xy = src0.xw == 0.0 (x only if needed).
      a_.OpEq(dxbc::Dest::R(system_temp_result_,
                            used_result_components ? 0b0011 : 0b0010),
              operands[0].SwizzleSwizzled(0b1100), dxbc::Src::LF(0.0f));
      // result.zw = src1.xw == 0.0 (z only if needed).
      a_.OpEq(dxbc::Dest::R(system_temp_result_,
                            used_result_components ? 0b1100 : 0b1000),
              operands[1].SwizzleSwizzled(0b11000000), dxbc::Src::LF(0.0f));
      // p0 = src0.w == 0.0 && src1.w == 0.0
      a_.OpAnd(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kWWWW));
      if (used_result_components) {
        // result = (src0.x == 0.0 && src1.x == 0.0) ? 0.0 : src0.x + 1.0
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ));
        // If the condition is true, 1 will be added to make it 0.
        a_.OpMovC(dxbc::Dest::R(system_temp_result_, 0b0001),
                  dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                  dxbc::Src::LF(-1.0f), operands[0].SelectFromSwizzled(0));
        a_.OpAdd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::LF(1.0f));
      }
      break;
    case AluVectorOpcode::kSetpNePush:
      predicate_written = true;
      result_swizzle = dxbc::Src::kXXXX;
      // result.xy = src0.xw == 0.0 (x only if needed).
      a_.OpEq(dxbc::Dest::R(system_temp_result_,
                            used_result_components ? 0b0011 : 0b0010),
              operands[0].SwizzleSwizzled(0b1100), dxbc::Src::LF(0.0f));
      // result.zw = src1.xw != 0.0 (z only if needed).
      a_.OpNE(dxbc::Dest::R(system_temp_result_,
                            used_result_components ? 0b1100 : 0b1000),
              operands[1].SwizzleSwizzled(0b11000000), dxbc::Src::LF(0.0f));
      // p0 = src0.w == 0.0 && src1.w != 0.0
      a_.OpAnd(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kWWWW));
      if (used_result_components) {
        // result = (src0.x == 0.0 && src1.x != 0.0) ? 0.0 : src0.x + 1.0
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ));
        // If the condition is true, 1 will be added to make it 0.
        a_.OpMovC(dxbc::Dest::R(system_temp_result_, 0b0001),
                  dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                  dxbc::Src::LF(-1.0f), operands[0].SelectFromSwizzled(0));
        a_.OpAdd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::LF(1.0f));
      }
      break;
    case AluVectorOpcode::kSetpGtPush:
      predicate_written = true;
      result_swizzle = dxbc::Src::kXXXX;
      // result.xy = src0.xw == 0.0 (x only if needed).
      a_.OpEq(dxbc::Dest::R(system_temp_result_,
                            used_result_components ? 0b0011 : 0b0010),
              operands[0].SwizzleSwizzled(0b1100), dxbc::Src::LF(0.0f));
      // result.zw = src1.xw > 0.0 (z only if needed).
      a_.OpLT(dxbc::Dest::R(system_temp_result_,
                            used_result_components ? 0b1100 : 0b1000),
              dxbc::Src::LF(0.0f), operands[1].SwizzleSwizzled(0b11000000));
      // p0 = src0.w == 0.0 && src1.w > 0.0
      a_.OpAnd(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kWWWW));
      if (used_result_components) {
        // result = (src0.x == 0.0 && src1.x > 0.0) ? 0.0 : src0.x + 1.0
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ));
        // If the condition is true, 1 will be added to make it 0.
        a_.OpMovC(dxbc::Dest::R(system_temp_result_, 0b0001),
                  dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                  dxbc::Src::LF(-1.0f), operands[0].SelectFromSwizzled(0));
        a_.OpAdd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::LF(1.0f));
      }
      break;
    case AluVectorOpcode::kSetpGePush:
      predicate_written = true;
      result_swizzle = dxbc::Src::kXXXX;
      // result.xy = src0.xw == 0.0 (x only if needed).
      a_.OpEq(dxbc::Dest::R(system_temp_result_,
                            used_result_components ? 0b0011 : 0b0010),
              operands[0].SwizzleSwizzled(0b1100), dxbc::Src::LF(0.0f));
      // result.zw = src1.xw >= 0.0 (z only if needed).
      a_.OpGE(dxbc::Dest::R(system_temp_result_,
                            used_result_components ? 0b1100 : 0b1000),
              operands[1].SwizzleSwizzled(0b11000000), dxbc::Src::LF(0.0f));
      // p0 = src0.w == 0.0 && src1.w >= 0.0
      a_.OpAnd(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY),
               dxbc::Src::R(system_temp_result_, dxbc::Src::kWWWW));
      if (used_result_components) {
        // result = (src0.x == 0.0 && src1.x >= 0.0) ? 0.0 : src0.x + 1.0
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ));
        // If the condition is true, 1 will be added to make it 0.
        a_.OpMovC(dxbc::Dest::R(system_temp_result_, 0b0001),
                  dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                  dxbc::Src::LF(-1.0f), operands[0].SelectFromSwizzled(0));
        a_.OpAdd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::LF(1.0f));
      }
      break;

    case AluVectorOpcode::kKillEq:
      result_swizzle = dxbc::Src::kXXXX;
      a_.OpEq(dxbc::Dest::R(system_temp_result_), operands[0], operands[1]);
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0011),
              dxbc::Src::R(system_temp_result_, 0b0100),
              dxbc::Src::R(system_temp_result_, 0b1110));
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0001),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
      KillPixel(true, dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                memexport_eM_potentially_written_before);
      if (used_result_components) {
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::LF(1.0f));
      }
      break;
    case AluVectorOpcode::kKillGt:
      result_swizzle = dxbc::Src::kXXXX;
      a_.OpLT(dxbc::Dest::R(system_temp_result_), operands[1], operands[0]);
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0011),
              dxbc::Src::R(system_temp_result_, 0b0100),
              dxbc::Src::R(system_temp_result_, 0b1110));
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0001),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
      KillPixel(true, dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                memexport_eM_potentially_written_before);
      if (used_result_components) {
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::LF(1.0f));
      }
      break;
    case AluVectorOpcode::kKillGe:
      result_swizzle = dxbc::Src::kXXXX;
      a_.OpGE(dxbc::Dest::R(system_temp_result_), operands[0], operands[1]);
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0011),
              dxbc::Src::R(system_temp_result_, 0b0100),
              dxbc::Src::R(system_temp_result_, 0b1110));
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0001),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
      KillPixel(true, dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                memexport_eM_potentially_written_before);
      if (used_result_components) {
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::LF(1.0f));
      }
      break;
    case AluVectorOpcode::kKillNe:
      result_swizzle = dxbc::Src::kXXXX;
      a_.OpNE(dxbc::Dest::R(system_temp_result_), operands[0], operands[1]);
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0011),
              dxbc::Src::R(system_temp_result_, 0b0100),
              dxbc::Src::R(system_temp_result_, 0b1110));
      a_.OpOr(dxbc::Dest::R(system_temp_result_, 0b0001),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
              dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
      KillPixel(true, dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                memexport_eM_potentially_written_before);
      if (used_result_components) {
        a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX),
                 dxbc::Src::LF(1.0f));
      }
      break;

    case AluVectorOpcode::kDst:
      if (used_result_components & 0b0001) {
        a_.OpMov(dxbc::Dest::R(system_temp_result_, 0b0001),
                 dxbc::Src::LF(1.0f));
      }
      if (used_result_components & 0b0010) {
        a_.OpMul(dxbc::Dest::R(system_temp_result_, 0b0010),
                 operands[0].SelectFromSwizzled(1),
                 operands[1].SelectFromSwizzled(1));
        if (!(instr.vector_operands[0].GetIdenticalComponents(
                  instr.vector_operands[1]) &
              0b0010)) {
          // Shader Model 3: +-0 or denormal * anything = +0.
          a_.OpMin(dxbc::Dest::R(system_temp_result_, 0b0100),
                   operands[0].SelectFromSwizzled(1).Abs(),
                   operands[1].SelectFromSwizzled(1).Abs());
          // min isn't required to flush denormals, eq is.
          a_.OpEq(dxbc::Dest::R(system_temp_result_, 0b0100),
                  dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ),
                  dxbc::Src::LF(0.0f));
          a_.OpMovC(dxbc::Dest::R(system_temp_result_, 0b0010),
                    dxbc::Src::R(system_temp_result_, dxbc::Src::kZZZZ),
                    dxbc::Src::LF(0.0f),
                    dxbc::Src::R(system_temp_result_, dxbc::Src::kYYYY));
        }
      }
      if (used_result_components & 0b0100) {
        a_.OpMov(dxbc::Dest::R(system_temp_result_, 0b0100),
                 operands[0].SelectFromSwizzled(2));
      }
      if (used_result_components & 0b1000) {
        a_.OpMov(dxbc::Dest::R(system_temp_result_, 0b1000),
                 operands[1].SelectFromSwizzled(2));
      }
      break;

    case AluVectorOpcode::kMaxA:
      a_.OpAdd(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
               operands[0].SelectFromSwizzled(3), dxbc::Src::LF(0.5f));
      a_.OpRoundNI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
                   dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW));
      a_.OpMax(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
               dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW),
               dxbc::Src::LF(-256.0f));
      a_.OpMin(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
               dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW),
               dxbc::Src::LF(255.0f));
      a_.OpFToI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
                dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW));
      if (used_result_components) {
        uint32_t identical = instr.vector_operands[0].GetIdenticalComponents(
                                 instr.vector_operands[1]) &
                             used_result_components;
        uint32_t different = used_result_components & ~identical;
        if (different) {
          // Shader Model 3 NaN behavior (a >= b ? a : b, not fmax).
          a_.OpGE(dxbc::Dest::R(system_temp_result_, different), operands[0],
                  operands[1]);
          a_.OpMovC(dxbc::Dest::R(system_temp_result_, different),
                    dxbc::Src::R(system_temp_result_), operands[0],
                    operands[1]);
        }
        if (identical) {
          a_.OpMov(dxbc::Dest::R(system_temp_result_, identical), operands[0]);
        }
      }
      break;

    default:
      assert_unhandled_case(instr.vector_opcode);
      EmitTranslationError("Unknown ALU vector operation");
      a_.OpMov(dxbc::Dest::R(system_temp_result_), dxbc::Src::LF(0.0f));
  }

  PopSystemTemp(operand_temps);
}

void DxbcShaderTranslator::ReduceFloatPrecision(const dxbc::Dest& dest,
                                                const dxbc::Src& value,
                                                uint32_t mantissa_bits) {
  // Round to nearest, with halfway values away from zero. We don't know the
  // actual midpoint behavior, this is the one 4E4D07D1 needs. Signed zero stays
  // signed. Denormals still follow the host float controls.
  assert_true(mantissa_bits > 0 && mantissa_bits < 23);

  uint32_t truncate_bits = 23 - mantissa_bits;
  uint32_t discarded_mask = (uint32_t(1) << truncate_bits) - 1;
  uint32_t truncate_mask = ~discarded_mask;
  uint32_t round_bit = uint32_t(1) << (truncate_bits - 1);
  uint32_t reduced_ulp = uint32_t(1) << truncate_bits;

  if (cvars::gv_short_rounding) {
    // Adding half of the reduced unit to the bits and cutting the rest off is
    // the same rounding, carries included. Infinity (all mantissa bits 0) and
    // the NaN the GPU makes stay what they are, and none of the functions this
    // is used for has a finite result close enough to infinity to reach it.
    a_.OpIAdd(dest, value, dxbc::Src::LU(round_bit));
    a_.OpAnd(dest, dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kXXXX),
             dxbc::Src::LU(truncate_mask));
    return;
  }

  // x keeps the original, y is truncated, z is rounded, and w is scratch.
  uint32_t temp = PushSystemTemp();
  dxbc::Dest temp_x_dest(dxbc::Dest::R(temp, 0b0001));
  dxbc::Dest temp_y_dest(dxbc::Dest::R(temp, 0b0010));
  dxbc::Dest temp_z_dest(dxbc::Dest::R(temp, 0b0100));
  dxbc::Dest temp_w_dest(dxbc::Dest::R(temp, 0b1000));
  dxbc::Src temp_x_src(dxbc::Src::R(temp, dxbc::Src::kXXXX));
  dxbc::Src temp_y_src(dxbc::Src::R(temp, dxbc::Src::kYYYY));
  dxbc::Src temp_z_src(dxbc::Src::R(temp, dxbc::Src::kZZZZ));
  dxbc::Src temp_w_src(dxbc::Src::R(temp, dxbc::Src::kWWWW));

  a_.OpMov(temp_x_dest, value);
  a_.OpAnd(temp_y_dest, temp_x_src, dxbc::Src::LU(truncate_mask));
  a_.OpIAdd(temp_z_dest, temp_y_src, dxbc::Src::LU(reduced_ulp));

  // Don't let this rounding turn a finite host result into infinity.
  // Keep the truncated value when it would.
  a_.OpAnd(temp_w_dest, temp_z_src, dxbc::Src::LU(0x7F800000u));
  a_.OpIEq(temp_w_dest, temp_w_src, dxbc::Src::LU(0x7F800000u));
  a_.OpMovC(temp_z_dest, temp_w_src, temp_y_src, temp_z_src);

  a_.OpAnd(temp_w_dest, temp_x_src, dxbc::Src::LU(discarded_mask));
  a_.OpUGE(temp_w_dest, temp_w_src, dxbc::Src::LU(round_bit));
  a_.OpMovC(temp_y_dest, temp_w_src, temp_z_src, temp_y_src);

  // Keep Inf and NaN exactly as the host instruction gave them. This only
  // reduces finite results and shouldn't make a nonfinite value look finite.
  a_.OpAnd(temp_w_dest, temp_x_src, dxbc::Src::LU(0x7F800000u));
  a_.OpIEq(temp_w_dest, temp_w_src, dxbc::Src::LU(0x7F800000u));
  a_.OpMovC(dest, temp_w_src, temp_x_src, temp_y_src);

  PopSystemTemp();
}

void DxbcShaderTranslator::ProcessScalarAluOperation(
    const ParsedAluInstruction& instr,
    uint8_t memexport_eM_potentially_written_before, bool& predicate_written) {
  predicate_written = false;

  if (instr.scalar_opcode == ucode::AluScalarOpcode::kRetainPrev) {
    return;
  }

  // Load operands.
  dxbc::Src operands_loaded[2]{dxbc::Src::LF(0.0f), dxbc::Src::LF(0.0f)};
  uint32_t operand_temps = 0;
  for (uint32_t i = 0; i < instr.scalar_operand_count; ++i) {
    bool operand_temp_pushed = false;
    operands_loaded[i] =
        LoadOperand(instr.scalar_operands[i],
                    (1 << instr.scalar_operands[i].component_count) - 1,
                    operand_temp_pushed);
    operand_temps += uint32_t(operand_temp_pushed);
  }
  // Don't return without PopSystemTemp(operand_temps) from now on!
  dxbc::Src operand_0_a(operands_loaded[0].SelectFromSwizzled(0));
  dxbc::Src operand_0_b(operands_loaded[0].SelectFromSwizzled(1));
  dxbc::Src operand_1(operands_loaded[1].SelectFromSwizzled(0));

  dxbc::Dest ps_dest(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0001));
  dxbc::Src ps_src(dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kXXXX));
  uint32_t gv_plus_zero_temp = UINT32_MAX;
  if (gv_track_values_ && gv_scalar_plus_zero_) {
    // 1 / -0 would be -Infinity where the Xbox 360 has 1 / +0.
    gv_plus_zero_temp = PushSystemTemp();
    a_.OpAdd(dxbc::Dest::R(gv_plus_zero_temp, 0b0001), operand_0_a,
             dxbc::Src::LF(0.0f));
    operand_0_a = dxbc::Src::R(gv_plus_zero_temp, dxbc::Src::kXXXX);
  }
  switch (instr.scalar_opcode) {
    case AluScalarOpcode::kAdds:
      a_.OpAdd(ps_dest, operand_0_a, operand_0_b);
      break;
    case AluScalarOpcode::kAddsPrev:
      a_.OpAdd(ps_dest, operand_0_a, ps_src);
      break;
    case AluScalarOpcode::kMuls:
      a_.OpMul(ps_dest, operand_0_a, operand_0_b);
      if (gv_track_values_ && !cvars::gv_pso_fake_ieee_mul) {
        GvScalarZeroCheck(operand_0_a, operand_0_b);
      } else if (instr.scalar_operands[0].components[0] !=
                     instr.scalar_operands[0].components[1] &&
                 !cvars::gv_pso_fake_ieee_mul) {
        // Shader Model 3: +-0 or denormal * anything = +0.
        uint32_t is_zero_temp = PushSystemTemp();
        a_.OpMin(dxbc::Dest::R(is_zero_temp, 0b0001), operand_0_a.Abs(),
                 operand_0_b.Abs());
        // min isn't required to flush denormals, eq is.
        a_.OpEq(dxbc::Dest::R(is_zero_temp, 0b0001),
                dxbc::Src::R(is_zero_temp, dxbc::Src::kXXXX),
                dxbc::Src::LF(0.0f));
        a_.OpMovC(ps_dest, dxbc::Src::R(is_zero_temp, dxbc::Src::kXXXX),
                  dxbc::Src::LF(0.0f), ps_src);
        // Release is_zero_temp.
        PopSystemTemp();
      }
      break;
    case AluScalarOpcode::kMulsPrev:
    case AluScalarOpcode::kMulsPrev2: {
      uint32_t test_temp = PushSystemTemp();
      if (instr.scalar_opcode == AluScalarOpcode::kMulsPrev2) {
        // Check if need to select the src0.a * ps case.
        // ps != -FLT_MAX.
        a_.OpNE(dxbc::Dest::R(test_temp, 0b0001), ps_src,
                dxbc::Src::LF(-FLT_MAX));
        // isfinite(ps), or |ps| <= FLT_MAX, or -|ps| >= -FLT_MAX, since
        // -FLT_MAX is already loaded to an SGPR, this is also false if it's
        // NaN.
        a_.OpGE(dxbc::Dest::R(test_temp, 0b0010), -ps_src.Abs(),
                dxbc::Src::LF(-FLT_MAX));
        a_.OpAnd(dxbc::Dest::R(test_temp, 0b0001),
                 dxbc::Src::R(test_temp, dxbc::Src::kXXXX),
                 dxbc::Src::R(test_temp, dxbc::Src::kYYYY));
        // isfinite(src0.b).
        a_.OpGE(dxbc::Dest::R(test_temp, 0b0010), -operand_0_b.Abs(),
                dxbc::Src::LF(-FLT_MAX));
        a_.OpAnd(dxbc::Dest::R(test_temp, 0b0001),
                 dxbc::Src::R(test_temp, dxbc::Src::kXXXX),
                 dxbc::Src::R(test_temp, dxbc::Src::kYYYY));
        // src0.b > 0 (need !(src0.b <= 0), but src0.b has already been checked
        // for NaN).
        a_.OpLT(dxbc::Dest::R(test_temp, 0b0010), dxbc::Src::LF(0.0f),
                operand_0_b);
        a_.OpAnd(dxbc::Dest::R(test_temp, 0b0001),
                 dxbc::Src::R(test_temp, dxbc::Src::kXXXX),
                 dxbc::Src::R(test_temp, dxbc::Src::kYYYY));
        a_.OpIf(true, dxbc::Src::R(test_temp, dxbc::Src::kXXXX));
      }
      uint8_t zero_check =
          gv_track_values_ ? gv_scalar_zero_check_ : uint8_t(0b11);
      // Shader Model 3: +-0 or denormal * anything = +0.
      if (zero_check == 0b11) {
        a_.OpMin(dxbc::Dest::R(test_temp, 0b0001), operand_0_a.Abs(),
                 ps_src.Abs());
        // min isn't required to flush denormals, eq is.
        a_.OpEq(dxbc::Dest::R(test_temp, 0b0001),
                dxbc::Src::R(test_temp, dxbc::Src::kXXXX),
                dxbc::Src::LF(0.0f));
      } else if (zero_check) {
        a_.OpEq(dxbc::Dest::R(test_temp, 0b0001),
                zero_check == 0b01 ? operand_0_a : ps_src,
                dxbc::Src::LF(0.0f));
      }
      a_.OpMul(ps_dest, operand_0_a, ps_src);
      if (zero_check) {
        a_.OpMovC(ps_dest, dxbc::Src::R(test_temp, dxbc::Src::kXXXX),
                  dxbc::Src::LF(0.0f), ps_src);
      }
      if (instr.scalar_opcode == AluScalarOpcode::kMulsPrev2) {
        a_.OpElse();
        a_.OpMov(ps_dest, dxbc::Src::LF(-FLT_MAX));
        a_.OpEndIf();
      }
      // Release test_temp.
      PopSystemTemp();
    } break;

    case AluScalarOpcode::kMaxs:
    case AluScalarOpcode::kMins:
      // max is commonly used as mov.
      if (instr.scalar_operands[0].components[0] ==
          instr.scalar_operands[0].components[1]) {
        a_.OpMov(ps_dest, operand_0_a);
      } else {
        // Shader Model 3 NaN behavior (a op b ? a : b, not fmax/fmin).
        if (instr.scalar_opcode == AluScalarOpcode::kMins) {
          a_.OpLT(ps_dest, operand_0_a, operand_0_b);
        } else {
          a_.OpGE(ps_dest, operand_0_a, operand_0_b);
        }
        a_.OpMovC(ps_dest, ps_src, operand_0_a, operand_0_b);
      }
      break;

    case AluScalarOpcode::kSeqs:
      a_.OpEq(ps_dest, operand_0_a, dxbc::Src::LF(0.0f));
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kSgts:
      if (cvars::gv_abs_compare_constant && instr.scalar_operands[0].is_absolute_value && instr.scalar_operands[0].is_negated) {
        a_.OpMov(ps_dest, dxbc::Src::LF(0.0f));
        break;
      }
      a_.OpLT(ps_dest, dxbc::Src::LF(0.0f), operand_0_a);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kSges:
      if (cvars::gv_abs_compare_constant && instr.scalar_operands[0].is_absolute_value && !instr.scalar_operands[0].is_negated) {
        a_.OpMov(ps_dest, dxbc::Src::LF(1.0f));
        break;
      }
      a_.OpGE(ps_dest, operand_0_a, dxbc::Src::LF(0.0f));
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kSnes:
      a_.OpNE(ps_dest, operand_0_a, dxbc::Src::LF(0.0f));
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;

    case AluScalarOpcode::kFrcs:
      a_.OpFrc(ps_dest, operand_0_a);
      break;
    case AluScalarOpcode::kTruncs:
      a_.OpRoundZ(ps_dest, operand_0_a);
      break;
    case AluScalarOpcode::kFloors:
      a_.OpRoundNI(ps_dest, operand_0_a);
      break;

    case AluScalarOpcode::kExp:
      a_.OpExp(ps_dest, operand_0_a);
      ReduceFloatPrecision(ps_dest, ps_src, 21);
      break;
    case AluScalarOpcode::kLogc: {
      a_.OpLog(ps_dest, operand_0_a);
      ReduceFloatPrecision(ps_dest, ps_src, 21);
      uint32_t is_neg_infinity_temp = PushSystemTemp();
      a_.OpEq(dxbc::Dest::R(is_neg_infinity_temp, 0b0001), ps_src,
              dxbc::Src::LF(-INFINITY));
      a_.OpMovC(ps_dest, dxbc::Src::R(is_neg_infinity_temp, dxbc::Src::kXXXX),
                dxbc::Src::LF(-FLT_MAX), ps_src);
      // Release is_neg_infinity_temp.
      PopSystemTemp();
    } break;
    case AluScalarOpcode::kLog:
      a_.OpLog(ps_dest, operand_0_a);
      ReduceFloatPrecision(ps_dest, ps_src, 21);
      break;
    case AluScalarOpcode::kRcpc:
    case AluScalarOpcode::kRsqc: {
      if (instr.scalar_opcode == AluScalarOpcode::kRsqc) {
        a_.OpSqRt(ps_dest, operand_0_a);
        a_.OpDiv(ps_dest, dxbc::Src::LF(1.0f), ps_src);
      } else {
        a_.OpDiv(ps_dest, dxbc::Src::LF(1.0f), operand_0_a);
      }
      ReduceFloatPrecision(ps_dest, ps_src, 21);
      uint32_t is_infinity_temp = PushSystemTemp();
      a_.OpEq(dxbc::Dest::R(is_infinity_temp, 0b0001), ps_src.Abs(),
              dxbc::Src::LF(INFINITY));
      // If +-Infinity (0x7F800000 or 0xFF800000), add -1 (0xFFFFFFFF) to turn
      // into +-FLT_MAX (0x7F7FFFFF or 0xFF7FFFFF).
      a_.OpIAdd(ps_dest, ps_src,
                dxbc::Src::R(is_infinity_temp, dxbc::Src::kXXXX));
      // Release is_infinity_temp.
      PopSystemTemp();
    } break;
    case AluScalarOpcode::kRcpf:
    case AluScalarOpcode::kRsqf: {
      if (instr.scalar_opcode == AluScalarOpcode::kRsqf) {
        a_.OpSqRt(ps_dest, operand_0_a);
        a_.OpDiv(ps_dest, dxbc::Src::LF(1.0f), ps_src);
      } else {
        a_.OpDiv(ps_dest, dxbc::Src::LF(1.0f), operand_0_a);
      }
      ReduceFloatPrecision(ps_dest, ps_src, 21);
      uint32_t is_not_infinity_temp = PushSystemTemp();
      a_.OpNE(dxbc::Dest::R(is_not_infinity_temp, 0b0001), ps_src.Abs(),
              dxbc::Src::LF(INFINITY));
      // Keep the sign bit if infinity.
      a_.OpOr(dxbc::Dest::R(is_not_infinity_temp, 0b0001),
              dxbc::Src::R(is_not_infinity_temp, dxbc::Src::kXXXX),
              dxbc::Src::LU(uint32_t(1) << 31));
      a_.OpAnd(ps_dest, ps_src,
               dxbc::Src::R(is_not_infinity_temp, dxbc::Src::kXXXX));
      // Release is_not_infinity_temp.
      PopSystemTemp();
    } break;
    case AluScalarOpcode::kRcp:
      a_.OpDiv(ps_dest, dxbc::Src::LF(1.0f), operand_0_a);
      ReduceFloatPrecision(ps_dest, ps_src, 21);
      break;
    case AluScalarOpcode::kRsq:
      a_.OpSqRt(ps_dest, operand_0_a);
      a_.OpDiv(ps_dest, dxbc::Src::LF(1.0f), ps_src);
      ReduceFloatPrecision(ps_dest, ps_src, 21);
      break;

    case AluScalarOpcode::kMaxAs:
    case AluScalarOpcode::kMaxAsf:
      if (instr.scalar_opcode == AluScalarOpcode::kMaxAsf) {
        a_.OpRoundNI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
                     operand_0_a);
      } else {
        a_.OpAdd(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000), operand_0_a,
                 dxbc::Src::LF(0.5f));
        a_.OpRoundNI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
                     dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW));
      }
      a_.OpMax(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
               dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW),
               dxbc::Src::LF(0.0f));
      a_.OpMin(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
               dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW),
               dxbc::Src::LF(255.0f));
      a_.OpFToI(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b1000),
                dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kWWWW));
      if (instr.scalar_operands[0].components[0] ==
          instr.scalar_operands[0].components[1]) {
        a_.OpMov(ps_dest, operand_0_a);
      } else {
        // Shader Model 3 NaN behavior (a >= b ? a : b, not fmax).
        a_.OpGE(ps_dest, operand_0_a, operand_0_b);
        a_.OpMovC(ps_dest, ps_src, operand_0_a, operand_0_b);
      }
      break;

    case AluScalarOpcode::kSubs:
      a_.OpAdd(ps_dest, operand_0_a, -operand_0_b);
      break;
    case AluScalarOpcode::kSubsPrev:
      a_.OpAdd(ps_dest, operand_0_a, -ps_src);
      break;

    case AluScalarOpcode::kSetpEq:
      predicate_written = true;
      a_.OpEq(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), operand_0_a,
              dxbc::Src::LF(0.0f));
      a_.OpMovC(ps_dest,
                dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kSetpNe:
      predicate_written = true;
      a_.OpNE(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), operand_0_a,
              dxbc::Src::LF(0.0f));
      a_.OpMovC(ps_dest,
                dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kSetpGt:
      predicate_written = true;
      a_.OpLT(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
              dxbc::Src::LF(0.0f), operand_0_a);
      a_.OpMovC(ps_dest,
                dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kSetpGe:
      predicate_written = true;
      a_.OpGE(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), operand_0_a,
              dxbc::Src::LF(0.0f));
      a_.OpMovC(ps_dest,
                dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kSetpInv:
      predicate_written = true;
      // Calculate ps as if src0.a != 1.0 (the false predicate value case).
      a_.OpEq(ps_dest, operand_0_a, dxbc::Src::LF(0.0f));
      a_.OpMovC(ps_dest, ps_src, dxbc::Src::LF(1.0f), operand_0_a);
      // Set the predicate to src0.a == 1.0, and, if it's true, zero ps.
      a_.OpEq(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), operand_0_a,
              dxbc::Src::LF(1.0f));
      a_.OpMovC(ps_dest,
                dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), ps_src);
      break;
    case AluScalarOpcode::kSetpPop:
      predicate_written = true;
      a_.OpAdd(ps_dest, operand_0_a, dxbc::Src::LF(-1.0f));
      a_.OpGE(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
              dxbc::Src::LF(0.0f), ps_src);
      a_.OpMovC(ps_dest,
                dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), ps_src);
      break;
    case AluScalarOpcode::kSetpClr:
      predicate_written = true;
      a_.OpMov(ps_dest, dxbc::Src::LF(FLT_MAX));
      a_.OpMov(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100),
               dxbc::Src::LU(0));
      break;
    case AluScalarOpcode::kSetpRstr:
      predicate_written = true;
      a_.OpEq(dxbc::Dest::R(system_temp_ps_pc_p0_a0_, 0b0100), operand_0_a,
              dxbc::Src::LF(0.0f));
      // Just copying src0.a to ps (since it's set to 0 if it's 0) could work,
      // but flush denormals and zero sign just for safety.
      a_.OpMovC(ps_dest,
                dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kZZZZ),
                dxbc::Src::LF(0.0f), operand_0_a);
      break;

    case AluScalarOpcode::kKillsEq:
      a_.OpEq(ps_dest, operand_0_a, dxbc::Src::LF(0.0f));
      KillPixel(true, ps_src, memexport_eM_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kKillsGt:
      a_.OpLT(ps_dest, dxbc::Src::LF(0.0f), operand_0_a);
      KillPixel(true, ps_src, memexport_eM_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kKillsGe:
      a_.OpGE(ps_dest, operand_0_a, dxbc::Src::LF(0.0f));
      KillPixel(true, ps_src, memexport_eM_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kKillsNe:
      a_.OpNE(ps_dest, operand_0_a, dxbc::Src::LF(0.0f));
      KillPixel(true, ps_src, memexport_eM_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;
    case AluScalarOpcode::kKillsOne:
      a_.OpEq(ps_dest, operand_0_a, dxbc::Src::LF(1.0f));
      KillPixel(true, ps_src, memexport_eM_potentially_written_before);
      a_.OpAnd(ps_dest, ps_src, dxbc::Src::LF(1.0f));
      break;

    case AluScalarOpcode::kSqrt:
      a_.OpSqRt(ps_dest, operand_0_a);
      ReduceFloatPrecision(ps_dest, ps_src, 21);
      break;

    case AluScalarOpcode::kMulsc0:
    case AluScalarOpcode::kMulsc1:
      a_.OpMul(ps_dest, operand_0_a, operand_1);
      if (gv_track_values_ && !cvars::gv_pso_fake_ieee_mul) {
        GvScalarZeroCheck(operand_0_a, operand_1);
      } else if (!(instr.scalar_operands[0].GetIdenticalComponents(
                       instr.scalar_operands[1]) &
                   0b0001) &&
                 !cvars::gv_pso_fake_ieee_mul) {
        // Shader Model 3: +-0 or denormal * anything = +0.
        uint32_t is_zero_temp = PushSystemTemp();
        a_.OpMin(dxbc::Dest::R(is_zero_temp, 0b0001), operand_0_a.Abs(),
                 operand_1.Abs());
        // min isn't required to flush denormals, eq is.
        a_.OpEq(dxbc::Dest::R(is_zero_temp, 0b0001),
                dxbc::Src::R(is_zero_temp, dxbc::Src::kXXXX),
                dxbc::Src::LF(0.0f));
        a_.OpMovC(ps_dest, dxbc::Src::R(is_zero_temp, dxbc::Src::kXXXX),
                  dxbc::Src::LF(0.0f), ps_src);
        // Release is_zero_temp.
        PopSystemTemp();
      }
      break;
    case AluScalarOpcode::kAddsc0:
    case AluScalarOpcode::kAddsc1:
      a_.OpAdd(ps_dest, operand_0_a, operand_1);
      break;
    case AluScalarOpcode::kSubsc0:
    case AluScalarOpcode::kSubsc1:
      a_.OpAdd(ps_dest, operand_0_a, -operand_1);
      break;

    case AluScalarOpcode::kSin:
      a_.OpSinCos(ps_dest, dxbc::Dest::Null(), operand_0_a);
      break;
    case AluScalarOpcode::kCos:
      a_.OpSinCos(dxbc::Dest::Null(), ps_dest, operand_0_a);
      break;

    default:
      assert_unhandled_case(instr.scalar_opcode);
      EmitTranslationError("Unknown ALU scalar operation");
      a_.OpMov(ps_dest, dxbc::Src::LF(0.0f));
  }

  if (gv_plus_zero_temp != UINT32_MAX) PopSystemTemp();
  PopSystemTemp(operand_temps);
}

void DxbcShaderTranslator::ProcessAluInstruction(
    const ParsedAluInstruction& instr,
    uint8_t memexport_eM_potentially_written_before) {
  if (instr.IsNop()) {
    // Don't even disassemble or update predication.
    return;
  }

  if (emit_source_map_) {
    instruction_disassembly_buffer_.Reset();
    instr.Disassemble(&instruction_disassembly_buffer_);
  }
  UpdateInstructionPredicationAndEmitDisassembly(instr.is_predicated,
                                                 instr.predicate_condition);

  // Whether the instruction has changed the predicate, and it needs to be
  // checked again later.
  if (gv_track_values_) GvAnalyzeAlu(instr);
  bool predicate_written_vector = false;
  uint32_t vector_result_swizzle = dxbc::Src::kXYZW;
  ProcessVectorAluOperation(instr, memexport_eM_potentially_written_before,
                            vector_result_swizzle, predicate_written_vector);
  bool predicate_written_scalar = false;
  ProcessScalarAluOperation(instr, memexport_eM_potentially_written_before,
                            predicate_written_scalar);

  StoreResult(instr.vector_and_constant_result,
              dxbc::Src::R(system_temp_result_, vector_result_swizzle),
              instr.GetMemExportStreamConstant() != UINT32_MAX);
  StoreResult(instr.scalar_result,
              dxbc::Src::R(system_temp_ps_pc_p0_a0_, dxbc::Src::kXXXX));
  if (gv_track_values_) {
    bool conditional = instr.is_predicated || GvInConditional();
    GvStoreValues(instr.vector_and_constant_result, gv_result_vector_.data(),
                  false, conditional);
    GvStoreValues(instr.scalar_result, &gv_result_scalar_, true, conditional);
    if (conditional) {
      gv_value_ps_.special |= gv_result_scalar_.special;
      gv_value_ps_.minus_zero |= gv_result_scalar_.minus_zero;
      gv_value_ps_.kind = 0;
    } else {
      gv_value_ps_ = gv_result_scalar_;
    }
  }

  if (predicate_written_vector || predicate_written_scalar) {
    cf_exec_predicate_written_ = true;
    CloseInstructionPredication();
  }
}

}  // namespace gpu
}  // namespace xe
