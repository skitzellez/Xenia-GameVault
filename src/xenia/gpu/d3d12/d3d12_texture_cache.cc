/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/base/gv_perf.h"
#include "xenia/base/spartan_trace.h"
#include "xenia/gpu/d3d12/d3d12_texture_cache.h"

#include <array>
#include <cfloat>
#include <cstddef>
#include <cstring>

#include "xenia/base/assert.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/profiling.h"
#include "xenia/gpu/d3d12/d3d12_command_processor.h"
#include "xenia/gpu/d3d12/d3d12_shared_memory.h"
#include "xenia/gpu/gpu_flags.h"
#include "xenia/gpu/texture_info.h"
#include "xenia/gpu/texture_util.h"
#include "xenia/gpu/xenos.h"
#include "xenia/ui/d3d12/d3d12_upload_buffer_pool.h"
#include "xenia/ui/d3d12/d3d12_util.h"

DEFINE_bool(
    d3d12_tiled_scaled_resolve, !XE_PLATFORM_WINRT,
    "Use Direct3D 12 tiled resources for the draw resolution scaling memory. "
    "When disabled or unsupported, memory is committed per resolved range. "
    "Off by default on UWP, where the Xbox driver crashes in "
    "UpdateTileMappings.",
    "D3D12");

DEFINE_int32(gv_texture_reuse_mb, 128,
             "Game Vault: megabytes of host textures of destroyed game textures kept for reuse by new textures of the "
             "same size and format (games that stream textures make and drop them all the time). 0 = off.",
             "D3D12");

DEFINE_bool(gv_texture_blocks, true,
            "Game Vault: textures share big blocks of memory instead of asking the system for memory one by one.",
            "D3D12");

DEFINE_bool(gv_texture_helper, true,
            "Game Vault: a second thread frees textures and keeps one ready of the kinds a game keeps making (needs "
            "gv_texture_reuse_mb).",
            "D3D12");

DEFINE_bool(gv_decompress_cubes, false,
            "Game Vault: compressed cube maps are unpacked when they are loaded. On the Xbox Series X a small mip of one "
            "face of a compressed cube can stay black (Disney Infinity 3.0: the floors' reflections).",
            "D3D12");

namespace xe {
namespace gpu {
namespace d3d12 {

void GvProbeAddPending(ID3D12Resource* buffer, uint32_t size, uint64_t submission, std::string name);
void GvSeqAddPublic(std::string line);
uint32_t GvProbeNextIndex();

void D3D12TextureCache::GvProbeBinding(uint32_t fetch_constant, const std::string& tag) {
  const TextureBinding* binding = GetValidTextureBinding(fetch_constant);
  GvSeqAddPublic(fmt::format("   BINDING tf{} valid {} texture {} signed {} key fmt {} base {:08X} {}x{} signs {:02X}",
                             fetch_constant, binding ? 1 : 0, binding && binding->texture ? 1 : 0,
                             binding && binding->texture_signed ? 1 : 0,
                             binding ? uint32_t(binding->key.format) : 0,
                             binding ? binding->key.base_page << 12 : 0, binding ? binding->key.GetWidth() : 0,
                             binding ? binding->key.GetHeight() : 0, binding ? binding->swizzled_signs : 0));
  if (!binding || !binding->texture) return;
  auto& texture = *static_cast<D3D12Texture*>(binding->texture);
  ID3D12Resource* resource = texture.resource();
  D3D12_RESOURCE_DESC rdesc = resource->GetDesc();
  ID3D12Device* device = command_processor_.GetD3D12Provider().GetDevice();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
  UINT64 total = 0;
  device->GetCopyableFootprints(&rdesc, 0, 1, 0, &fp, nullptr, nullptr, &total);
  D3D12_RESOURCE_DESC bdesc;
  ui::d3d12::util::FillBufferResourceDesc(bdesc, total, D3D12_RESOURCE_FLAG_NONE);
  ID3D12Resource* buffer = nullptr;
  if (FAILED(device->CreateCommittedResource(&ui::d3d12::util::kHeapPropertiesReadback, D3D12_HEAP_FLAG_NONE, &bdesc,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)))) {
    return;
  }
  D3D12_RESOURCE_STATES old_state = texture.SetResourceState(D3D12_RESOURCE_STATE_COPY_SOURCE);
  command_processor_.PushTransitionBarrier(resource, old_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
  command_processor_.SubmitBarriers();
  D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
  dst.pResource = buffer;
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint = fp;
  src.pResource = resource;
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  command_processor_.GetDeferredCommandList().D3DCopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  texture.SetResourceState(old_state);
  command_processor_.PushTransitionBarrier(resource, D3D12_RESOURCE_STATE_COPY_SOURCE, old_state);
  command_processor_.SubmitBarriers();
  GvProbeAddPending(buffer, uint32_t(total), command_processor_.GetCurrentSubmission(),
                    fmt::format("p{:02}_tex_{}_fmt{}_w{}_h{}_rowpitch{}", GvProbeNextIndex(), tag,
                                uint32_t(rdesc.Format), uint32_t(rdesc.Width), rdesc.Height,
                                fp.Footprint.RowPitch));
}


// Generated with `xb buildshaders`.
namespace shaders {
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_128bpb_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_128bpb_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_16bpb_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_16bpb_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_32bpb_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_32bpb_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_64bpb_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_64bpb_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_8bpb_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_8bpb_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_bgrg8_rgb8_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_bgrg8_rgbg8_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_ctx1_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_depth_float_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_depth_float_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_depth_unorm_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_depth_unorm_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_dxn_rg8_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_dxt1_rgba8_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_dxt3_rgba8_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_dxt3a_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_dxt3aas1111_bgra4_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_dxt5_rgba8_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_dxt5a_r8_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_gbgr8_grgb8_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_gbgr8_rgb8_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r10g11b11_rgba16_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r10g11b11_rgba16_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r10g11b11_rgba16_snorm_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r10g11b11_rgba16_snorm_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r11g11b10_rgba16_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r11g11b10_rgba16_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r11g11b10_rgba16_snorm_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r11g11b10_rgba16_snorm_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r4g4b4a4_b4g4r4a4_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r4g4b4a4_b4g4r4a4_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r5g5b5a1_b5g5r5a1_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r5g5b5a1_b5g5r5a1_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r5g5b6_b5g6r5_swizzle_rbga_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r5g5b6_b5g6r5_swizzle_rbga_scaled_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r5g6b5_b5g6r5_cs.h"
#include "xenia/gpu/shaders/bytecode/d3d12_5_1/texture_load_r5g6b5_b5g6r5_scaled_cs.h"
}  // namespace shaders

/*
        chrispy: we're getting cache misses in GetHostFormatSwizzle, use a
   denser array todo: not all 65536 possible swizzles are used, this could
   probably be one cache line
*/
using SwizzleArray = std::array<unsigned short, 64>;

static constexpr SwizzleArray build_xenos_swizzle_for_format() {
  SwizzleArray result{0};

  for (int i = 0; i < 64; ++i) {
    result[i] =
        static_cast<uint16_t>(D3D12TextureCache::host_formats_[i].swizzle);
  }
  return result;
}
alignas(64) constexpr SwizzleArray xenos_swizzle_for_format =
    build_xenos_swizzle_for_format();

D3D12TextureCache::D3D12TextureCache(const RegisterFile& register_file,
                                     D3D12SharedMemory& shared_memory,
                                     uint32_t draw_resolution_scale_x,
                                     uint32_t draw_resolution_scale_y,
                                     D3D12CommandProcessor& command_processor,
                                     bool bindless_resources_used)
    : TextureCache(register_file, shared_memory, draw_resolution_scale_x,
                   draw_resolution_scale_y),
      command_processor_(command_processor),
      bindless_resources_used_(bindless_resources_used) {}

bool D3D12TextureCache::IsScaledResolveTiled(
    const ui::d3d12::D3D12Provider& provider) {
  return cvars::d3d12_tiled_scaled_resolve &&
         provider.GetTiledResourcesTier() >= D3D12_TILED_RESOURCES_TIER_1;
}

bool D3D12TextureCache::EnsureScaledResolveSegment(uint64_t first_scaled,
                                                   uint64_t last_scaled,
                                                   size_t& segment_index_out) {
  assert_true(scaled_resolve_committed_);
  const uint64_t address_space_size =
      uint64_t(SharedMemory::kBufferSize) *
      (draw_resolution_scale_x() * draw_resolution_scale_y());
  if (first_scaled > last_scaled || first_scaled >= address_space_size) {
    return false;
  }
  last_scaled = std::min(last_scaled, address_space_size - 1);
  // Round the range outward to whole kScaledResolveHeapSize granules.
  constexpr uint64_t kGranularityBits = uint64_t(kScaledResolveHeapSize) - 1;
  const uint64_t segment_first = first_scaled & ~kGranularityBits;
  const uint64_t segment_last =
      std::min(address_space_size - 1, last_scaled | kGranularityBits);

  // Segments are sorted and disjoint, so the overlapping ones are contiguous.
  size_t overlap_first = SIZE_MAX;
  size_t overlap_last = 0;
  for (size_t i = 0; i < scaled_resolve_segments_.size(); ++i) {
    const ScaledResolveSegment& segment = scaled_resolve_segments_[i];
    const uint64_t segment_end = segment.start_scaled + segment.length_scaled;
    if (segment_end <= segment_first || segment.start_scaled > segment_last) {
      continue;
    }
    if (segment.start_scaled <= first_scaled && segment_end > last_scaled) {
      // Already fully backed by one segment.
      segment_index_out = i;
      return true;
    }
    if (overlap_first == SIZE_MAX) {
      overlap_first = i;
    }
    overlap_last = i;
  }
  const bool merging = overlap_first != SIZE_MAX;
  uint64_t union_first = segment_first;
  uint64_t union_last = segment_last;
  if (merging) {
    union_first = std::min(
        union_first, scaled_resolve_segments_[overlap_first].start_scaled);
    const ScaledResolveSegment& last_overlapping =
        scaled_resolve_segments_[overlap_last];
    union_last = std::max(union_last, last_overlapping.start_scaled +
                                          last_overlapping.length_scaled - 1);
  }
  if (merging) {
    // Size the merged segment to twice the largest merged one, capped at 2 GB
    // but never below the union, with the extra space split around the union.
    uint64_t largest_merged = 0;
    for (size_t i = overlap_first; i <= overlap_last; ++i) {
      largest_merged =
          std::max(largest_merged, scaled_resolve_segments_[i].length_scaled);
    }
    const uint64_t union_length_needed = union_last - union_first + 1;
    const uint64_t headroom_length = std::max(
        union_length_needed, std::min(largest_merged * 2, uint64_t(1) << 31));
    const uint64_t extra_below =
        (headroom_length - (union_last - union_first + 1)) / 2;
    union_first = (union_first >= extra_below ? union_first - extra_below : 0) &
                  ~kGranularityBits;
    union_last =
        std::min(address_space_size - 1,
                 (union_first + headroom_length - 1) | kGranularityBits);
    // Clamp the extra space to the neighbouring segments.
    if (overlap_first > 0) {
      const ScaledResolveSegment& previous =
          scaled_resolve_segments_[overlap_first - 1];
      union_first =
          std::max(union_first, previous.start_scaled + previous.length_scaled);
    }
    if (overlap_last + 1 < scaled_resolve_segments_.size()) {
      union_last =
          std::min(union_last,
                   scaled_resolve_segments_[overlap_last + 1].start_scaled - 1);
    }
  }
  const uint64_t union_length = union_last - union_first + 1;

  const ui::d3d12::D3D12Provider& provider =
      command_processor_.GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();
  D3D12_RESOURCE_DESC buffer_desc;
  ui::d3d12::util::FillBufferResourceDesc(
      buffer_desc, union_length, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  const D3D12_RESOURCE_STATES initial_state =
      merging ? D3D12_RESOURCE_STATE_COPY_DEST
              : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  ID3D12Resource* resource;
  if (FAILED(device->CreateCommittedResource(
          &ui::d3d12::util::kHeapPropertiesDefault,
          provider.GetHeapFlagCreateNotZeroed(), &buffer_desc, initial_state,
          nullptr, IID_PPV_ARGS(&resource)))) {
    // Only the first failures are logged, as every access to the range
    // retries.
    if (++scaled_resolve_allocation_failures_ <= 4) {
      XELOGE(
          "D3D12TextureCache: Failed to create a {} MB committed buffer for "
          "draw resolution scaling ({} MB in use, {} MB awaiting release)",
          union_length >> 20, scaled_resolve_committed_bytes_ >> 20,
          scaled_resolve_retired_bytes_ >> 20);
    }
    return false;
  }
  ScaledResolveSegment new_segment;
  new_segment.start_scaled = union_first;
  new_segment.length_scaled = union_length;
  new_segment.buffer = std::unique_ptr<ScaledResolveVirtualBuffer>(
      new ScaledResolveVirtualBuffer(resource, initial_state));
  resource->Release();
  scaled_resolve_committed_bytes_ += union_length;

  size_t insert_index = 0;
  if (merging) {
    // Copy the overlapping segments into the new buffer in this submission.
    // Their buffers are released once it has completed.
    for (size_t i = overlap_first; i <= overlap_last; ++i) {
      ScaledResolveVirtualBuffer& old_buffer =
          *scaled_resolve_segments_[i].buffer;
      command_processor_.PushTransitionBarrier(
          old_buffer.resource(),
          old_buffer.SetResourceState(D3D12_RESOURCE_STATE_COPY_SOURCE),
          D3D12_RESOURCE_STATE_COPY_SOURCE);
    }
    command_processor_.SubmitBarriers();
    auto& command_list = command_processor_.GetDeferredCommandList();
    const uint64_t retire_submission =
        command_processor_.GetCurrentSubmission();
    for (size_t i = overlap_first; i <= overlap_last; ++i) {
      ScaledResolveSegment& old_segment = scaled_resolve_segments_[i];
      command_list.D3DCopyBufferRegion(new_segment.buffer->resource(),
                                       old_segment.start_scaled - union_first,
                                       old_segment.buffer->resource(), 0,
                                       old_segment.length_scaled);
      if (scaled_resolve_current_segment_ == old_segment.buffer.get()) {
        // Move the current range to the merged segment.
        scaled_resolve_current_segment_ = new_segment.buffer.get();
        scaled_resolve_current_segment_start_scaled_ = union_first;
      }
      scaled_resolve_retired_buffers_.push_back(
          RetiredScaledResolveBuffer{retire_submission,
                                     Microsoft::WRL::ComPtr<ID3D12Resource>(
                                         old_segment.buffer->resource()),
                                     old_segment.length_scaled});
      scaled_resolve_committed_bytes_ -= old_segment.length_scaled;
      scaled_resolve_retired_bytes_ += old_segment.length_scaled;
    }
    XELOGI(
        "D3D12TextureCache: Merged {} scaled resolve segments into a {} MB one "
        "({} MB total)",
        overlap_last - overlap_first + 1, union_length >> 20,
        scaled_resolve_committed_bytes_ >> 20);
    scaled_resolve_segments_.erase(
        scaled_resolve_segments_.begin() + overlap_first,
        scaled_resolve_segments_.begin() + (overlap_last + 1));
    insert_index = overlap_first;
  } else {
    while (insert_index < scaled_resolve_segments_.size() &&
           scaled_resolve_segments_[insert_index].start_scaled < union_first) {
      ++insert_index;
    }
    XELOGI(
        "D3D12TextureCache: Allocated a {} MB scaled resolve segment at {} MB "
        "({} MB total)",
        union_length >> 20, union_first >> 20,
        scaled_resolve_committed_bytes_ >> 20);
  }
  scaled_resolve_segments_.insert(
      scaled_resolve_segments_.begin() + insert_index, std::move(new_segment));
  COUNT_profile_set("gpu/texture_cache/scaled_resolve_buffer_used_mb",
                    uint32_t((scaled_resolve_committed_bytes_ +
                              scaled_resolve_retired_bytes_) >>
                             20));
  segment_index_out = insert_index;
  return true;
}

void D3D12TextureCache::CompletedSubmissionUpdated(
    uint64_t completed_submission_index) {
  TextureCache::CompletedSubmissionUpdated(completed_submission_index);
  // Release the buffers of merged segments whose copy submission completed.
  std::erase_if(scaled_resolve_retired_buffers_,
                [this, completed_submission_index](
                    const RetiredScaledResolveBuffer& retired) {
                  if (retired.submission > completed_submission_index) {
                    return false;
                  }
                  scaled_resolve_retired_bytes_ -= retired.length;
                  return true;
                });
}

D3D12TextureCache::~D3D12TextureCache() {
  // While the texture descriptor cache still exists (referenced by
  // ~D3D12Texture), destroy all textures.
  DestroyAllTextures(true);
  GvHelperStop();

  // The command processor has awaited the GPU before destroying the caches.
  scaled_resolve_current_segment_ = nullptr;
  scaled_resolve_segments_.clear();
  scaled_resolve_retired_buffers_.clear();

  // First release the buffers to detach them from the heaps.
  for (std::unique_ptr<ScaledResolveVirtualBuffer>& scaled_resolve_buffer_ptr :
       scaled_resolve_2gb_buffers_) {
    scaled_resolve_buffer_ptr.reset();
  }
  scaled_resolve_heaps_.clear();
  COUNT_profile_set("gpu/texture_cache/scaled_resolve_buffer_used_mb", 0);
}

bool D3D12TextureCache::Initialize() {
  const ui::d3d12::D3D12Provider& provider =
      command_processor_.GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();

  if (IsDrawResolutionScaled()) {
    // Buffers not used yet - no need aliasing barriers to change ownership of
    // gigabytes between even and odd buffers.
    std::memset(scaled_resolve_1gb_buffer_indices_, UINT8_MAX,
                sizeof(scaled_resolve_1gb_buffer_indices_));
    assert_true(scaled_resolve_heaps_.empty());
    uint64_t scaled_resolve_address_space_size =
        uint64_t(SharedMemory::kBufferSize) *
        (draw_resolution_scale_x() * draw_resolution_scale_y());
    scaled_resolve_heaps_.resize(size_t(scaled_resolve_address_space_size >>
                                        kScaledResolveHeapSizeLog2));
    scaled_resolve_committed_ = !IsScaledResolveTiled(provider);
    if (scaled_resolve_committed_) {
      XELOGI(
          "D3D12TextureCache: Draw resolution scaling memory is committed per "
          "resolved range because tiled resources are not used");
    }
  }
  scaled_resolve_heap_count_ = 0;

  // GetSamplerParameters drops samplers for non-filterable formats.
  for (uint32_t i = 0; i < xe::countof(host_formats_); ++i) {
    const HostFormat& host_format = host_formats_[i];
    uint64_t format_bit = uint64_t(1) << i;
    if (host_format.dxgi_format_unsigned != DXGI_FORMAT_UNKNOWN) {
      D3D12_FEATURE_DATA_FORMAT_SUPPORT format_support = {
          host_format.dxgi_format_unsigned};
      if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                                &format_support,
                                                sizeof(format_support))) &&
          (format_support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)) {
        host_filterable_unsigned_ |= format_bit;
      }
    }
    if (host_format.dxgi_format_signed != DXGI_FORMAT_UNKNOWN) {
      D3D12_FEATURE_DATA_FORMAT_SUPPORT format_support = {
          host_format.dxgi_format_signed};
      if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                                &format_support,
                                                sizeof(format_support))) &&
          (format_support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)) {
        host_filterable_signed_ |= format_bit;
      }
    }
  }

  // Create the loading root signature.
  D3D12_ROOT_PARAMETER root_parameters[3];
  // Parameter 0 is constants (changed multiple times when untiling).
  root_parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  root_parameters[0].Constants.ShaderRegister = 0;
  root_parameters[0].Constants.RegisterSpace = 0;
  root_parameters[0].Constants.Num32BitValues =
      sizeof(LoadConstants) / sizeof(uint32_t);
  root_parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  // Parameter 1 is the source (may be changed multiple times for the same
  // destination).
  root_parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  root_parameters[1].Descriptor.ShaderRegister = 0;
  root_parameters[1].Descriptor.RegisterSpace = 0;
  root_parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  // Parameter 2 is the destination.
  root_parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  root_parameters[2].Descriptor.ShaderRegister = 0;
  root_parameters[2].Descriptor.RegisterSpace = 0;
  root_parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_ROOT_SIGNATURE_DESC root_signature_desc;
  root_signature_desc.NumParameters = UINT(xe::countof(root_parameters));
  root_signature_desc.pParameters = root_parameters;
  root_signature_desc.NumStaticSamplers = 0;
  root_signature_desc.pStaticSamplers = nullptr;
  root_signature_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
  *(load_root_signature_.ReleaseAndGetAddressOf()) =
      ui::d3d12::util::CreateRootSignature(provider, root_signature_desc);
  if (!load_root_signature_) {
    XELOGE(
        "D3D12TextureCache: Failed to create the texture loading root "
        "signature");
    return false;
  }

  // Specify the load shader code.
  D3D12_SHADER_BYTECODE load_shader_code[kLoadShaderCount] = {};
  load_shader_code[kLoadShaderIndex8bpb] = D3D12_SHADER_BYTECODE{
      shaders::texture_load_8bpb_cs, sizeof(shaders::texture_load_8bpb_cs)};
  load_shader_code[kLoadShaderIndex16bpb] = D3D12_SHADER_BYTECODE{
      shaders::texture_load_16bpb_cs, sizeof(shaders::texture_load_16bpb_cs)};
  load_shader_code[kLoadShaderIndex32bpb] = D3D12_SHADER_BYTECODE{
      shaders::texture_load_32bpb_cs, sizeof(shaders::texture_load_32bpb_cs)};
  load_shader_code[kLoadShaderIndex64bpb] = D3D12_SHADER_BYTECODE{
      shaders::texture_load_64bpb_cs, sizeof(shaders::texture_load_64bpb_cs)};
  load_shader_code[kLoadShaderIndex128bpb] = D3D12_SHADER_BYTECODE{
      shaders::texture_load_128bpb_cs, sizeof(shaders::texture_load_128bpb_cs)};
  load_shader_code[kLoadShaderIndexR5G5B5A1ToB5G5R5A1] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_r5g5b5a1_b5g5r5a1_cs,
                            sizeof(shaders::texture_load_r5g5b5a1_b5g5r5a1_cs)};
  load_shader_code[kLoadShaderIndexR5G6B5ToB5G6R5] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_r5g6b5_b5g6r5_cs,
                            sizeof(shaders::texture_load_r5g6b5_b5g6r5_cs)};
  load_shader_code[kLoadShaderIndexR5G5B6ToB5G6R5WithRBGASwizzle] =
      D3D12_SHADER_BYTECODE{
          shaders::texture_load_r5g5b6_b5g6r5_swizzle_rbga_cs,
          sizeof(shaders::texture_load_r5g5b6_b5g6r5_swizzle_rbga_cs)};
  load_shader_code[kLoadShaderIndexRGBA4ToBGRA4] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_r4g4b4a4_b4g4r4a4_cs,
                            sizeof(shaders::texture_load_r4g4b4a4_b4g4r4a4_cs)};
  load_shader_code[kLoadShaderIndexGBGR8ToGRGB8] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_gbgr8_grgb8_cs,
                            sizeof(shaders::texture_load_gbgr8_grgb8_cs)};
  load_shader_code[kLoadShaderIndexGBGR8ToRGB8] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_gbgr8_rgb8_cs,
                            sizeof(shaders::texture_load_gbgr8_rgb8_cs)};
  load_shader_code[kLoadShaderIndexBGRG8ToRGBG8] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_bgrg8_rgbg8_cs,
                            sizeof(shaders::texture_load_bgrg8_rgbg8_cs)};
  load_shader_code[kLoadShaderIndexBGRG8ToRGB8] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_bgrg8_rgb8_cs,
                            sizeof(shaders::texture_load_bgrg8_rgb8_cs)};
  load_shader_code[kLoadShaderIndexR10G11B11ToRGBA16] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_r10g11b11_rgba16_cs,
                            sizeof(shaders::texture_load_r10g11b11_rgba16_cs)};
  load_shader_code[kLoadShaderIndexR10G11B11ToRGBA16SNorm] =
      D3D12_SHADER_BYTECODE{
          shaders::texture_load_r10g11b11_rgba16_snorm_cs,
          sizeof(shaders::texture_load_r10g11b11_rgba16_snorm_cs)};
  load_shader_code[kLoadShaderIndexR11G11B10ToRGBA16] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_r11g11b10_rgba16_cs,
                            sizeof(shaders::texture_load_r11g11b10_rgba16_cs)};
  load_shader_code[kLoadShaderIndexR11G11B10ToRGBA16SNorm] =
      D3D12_SHADER_BYTECODE{
          shaders::texture_load_r11g11b10_rgba16_snorm_cs,
          sizeof(shaders::texture_load_r11g11b10_rgba16_snorm_cs)};
  load_shader_code[kLoadShaderIndexDXT1ToRGBA8] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_dxt1_rgba8_cs,
                            sizeof(shaders::texture_load_dxt1_rgba8_cs)};
  load_shader_code[kLoadShaderIndexDXT3ToRGBA8] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_dxt3_rgba8_cs,
                            sizeof(shaders::texture_load_dxt3_rgba8_cs)};
  load_shader_code[kLoadShaderIndexDXT5ToRGBA8] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_dxt5_rgba8_cs,
                            sizeof(shaders::texture_load_dxt5_rgba8_cs)};
  load_shader_code[kLoadShaderIndexDXNToRG8] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_dxn_rg8_cs,
                            sizeof(shaders::texture_load_dxn_rg8_cs)};
  load_shader_code[kLoadShaderIndexDXT3A] = D3D12_SHADER_BYTECODE{
      shaders::texture_load_dxt3a_cs, sizeof(shaders::texture_load_dxt3a_cs)};
  load_shader_code[kLoadShaderIndexDXT3AAs1111ToBGRA4] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_dxt3aas1111_bgra4_cs,
                            sizeof(shaders::texture_load_dxt3aas1111_bgra4_cs)};
  load_shader_code[kLoadShaderIndexDXT5AToR8] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_dxt5a_r8_cs,
                            sizeof(shaders::texture_load_dxt5a_r8_cs)};
  load_shader_code[kLoadShaderIndexCTX1] = D3D12_SHADER_BYTECODE{
      shaders::texture_load_ctx1_cs, sizeof(shaders::texture_load_ctx1_cs)};
  load_shader_code[kLoadShaderIndexDepthUnorm] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_depth_unorm_cs,
                            sizeof(shaders::texture_load_depth_unorm_cs)};
  load_shader_code[kLoadShaderIndexDepthFloat] =
      D3D12_SHADER_BYTECODE{shaders::texture_load_depth_float_cs,
                            sizeof(shaders::texture_load_depth_float_cs)};
  D3D12_SHADER_BYTECODE load_shader_code_scaled[kLoadShaderCount] = {};
  if (IsDrawResolutionScaled()) {
    load_shader_code_scaled[kLoadShaderIndex8bpb] =
        D3D12_SHADER_BYTECODE{shaders::texture_load_8bpb_scaled_cs,
                              sizeof(shaders::texture_load_8bpb_scaled_cs)};
    load_shader_code_scaled[kLoadShaderIndex16bpb] =
        D3D12_SHADER_BYTECODE{shaders::texture_load_16bpb_scaled_cs,
                              sizeof(shaders::texture_load_16bpb_scaled_cs)};
    load_shader_code_scaled[kLoadShaderIndex32bpb] =
        D3D12_SHADER_BYTECODE{shaders::texture_load_32bpb_scaled_cs,
                              sizeof(shaders::texture_load_32bpb_scaled_cs)};
    load_shader_code_scaled[kLoadShaderIndex64bpb] =
        D3D12_SHADER_BYTECODE{shaders::texture_load_64bpb_scaled_cs,
                              sizeof(shaders::texture_load_64bpb_scaled_cs)};
    load_shader_code_scaled[kLoadShaderIndex128bpb] =
        D3D12_SHADER_BYTECODE{shaders::texture_load_128bpb_scaled_cs,
                              sizeof(shaders::texture_load_128bpb_scaled_cs)};
    load_shader_code_scaled[kLoadShaderIndexR5G5B5A1ToB5G5R5A1] =
        D3D12_SHADER_BYTECODE{
            shaders::texture_load_r5g5b5a1_b5g5r5a1_scaled_cs,
            sizeof(shaders::texture_load_r5g5b5a1_b5g5r5a1_scaled_cs)};
    load_shader_code_scaled[kLoadShaderIndexR5G6B5ToB5G6R5] =
        D3D12_SHADER_BYTECODE{
            shaders::texture_load_r5g6b5_b5g6r5_scaled_cs,
            sizeof(shaders::texture_load_r5g6b5_b5g6r5_scaled_cs)};
    load_shader_code_scaled[kLoadShaderIndexR5G5B6ToB5G6R5WithRBGASwizzle] =
        D3D12_SHADER_BYTECODE{
            shaders::texture_load_r5g5b6_b5g6r5_swizzle_rbga_scaled_cs,
            sizeof(shaders::texture_load_r5g5b6_b5g6r5_swizzle_rbga_scaled_cs)};
    load_shader_code_scaled[kLoadShaderIndexRGBA4ToBGRA4] =
        D3D12_SHADER_BYTECODE{
            shaders::texture_load_r4g4b4a4_b4g4r4a4_scaled_cs,
            sizeof(shaders::texture_load_r4g4b4a4_b4g4r4a4_scaled_cs)};
    load_shader_code_scaled[kLoadShaderIndexR10G11B11ToRGBA16] =
        D3D12_SHADER_BYTECODE{
            shaders::texture_load_r10g11b11_rgba16_scaled_cs,
            sizeof(shaders::texture_load_r10g11b11_rgba16_scaled_cs)};
    load_shader_code_scaled[kLoadShaderIndexR10G11B11ToRGBA16SNorm] =
        D3D12_SHADER_BYTECODE{
            shaders::texture_load_r10g11b11_rgba16_snorm_scaled_cs,
            sizeof(shaders::texture_load_r10g11b11_rgba16_snorm_scaled_cs)};
    load_shader_code_scaled[kLoadShaderIndexR11G11B10ToRGBA16] =
        D3D12_SHADER_BYTECODE{
            shaders::texture_load_r11g11b10_rgba16_scaled_cs,
            sizeof(shaders::texture_load_r11g11b10_rgba16_scaled_cs)};
    load_shader_code_scaled[kLoadShaderIndexR11G11B10ToRGBA16SNorm] =
        D3D12_SHADER_BYTECODE{
            shaders::texture_load_r11g11b10_rgba16_snorm_scaled_cs,
            sizeof(shaders::texture_load_r11g11b10_rgba16_snorm_scaled_cs)};
    load_shader_code_scaled[kLoadShaderIndexDepthUnorm] = D3D12_SHADER_BYTECODE{
        shaders::texture_load_depth_unorm_scaled_cs,
        sizeof(shaders::texture_load_depth_unorm_scaled_cs)};
    load_shader_code_scaled[kLoadShaderIndexDepthFloat] = D3D12_SHADER_BYTECODE{
        shaders::texture_load_depth_float_scaled_cs,
        sizeof(shaders::texture_load_depth_float_scaled_cs)};
  }

  // Create the loading pipelines.
  // Game Vault 1.1.8.520: all built at once on several threads (were ~2 s one by one).
  {
    std::vector<ui::d3d12::util::ComputePipelineJob> gv_jobs;
    for (size_t i = 0; i < kLoadShaderCount; ++i) {
      if (!load_shader_code[i].pShaderBytecode) {
        continue;
      }
      gv_jobs.push_back({load_shader_code[i].pShaderBytecode, load_shader_code[i].BytecodeLength,
                         load_root_signature_.Get(), load_pipelines_[i].ReleaseAndGetAddressOf()});
      if (IsDrawResolutionScaled() && load_shader_code_scaled[i].pShaderBytecode) {
        gv_jobs.push_back({load_shader_code_scaled[i].pShaderBytecode,
                           load_shader_code_scaled[i].BytecodeLength, load_root_signature_.Get(),
                           load_pipelines_scaled_[i].ReleaseAndGetAddressOf()});
      }
    }
    ui::d3d12::util::CreateComputePipelinesParallel(device, gv_jobs.data(), gv_jobs.size());
  }
  for (size_t i = 0; i < kLoadShaderCount; ++i) {
    const D3D12_SHADER_BYTECODE& current_load_shader_code = load_shader_code[i];
    if (!current_load_shader_code.pShaderBytecode) {
      continue;
    }
    if (!load_pipelines_[i]) {
      XELOGE(
          "D3D12TextureCache: Failed to create the texture loading pipeline "
          "for shader {}",
          i);
      return false;
    }
    if (IsDrawResolutionScaled()) {
      const D3D12_SHADER_BYTECODE& current_load_shader_code_scaled =
          load_shader_code_scaled[i];
      if (current_load_shader_code_scaled.pShaderBytecode) {
        if (!load_pipelines_scaled_[i]) {
          XELOGE(
              "D3D12TextureCache: Failed to create the resolution-scaled "
              "texture loading pipeline for shader {}",
              i);
          return false;
        }
      }
    }
  }

  srv_descriptor_cache_allocated_ = 0;

  // Create a heap with null SRV descriptors, since it's faster to copy a
  // descriptor than to create an SRV, and null descriptors are used a lot (for
  // the signed version when only unsigned is used, for instance).
  D3D12_DESCRIPTOR_HEAP_DESC null_srv_descriptor_heap_desc;
  null_srv_descriptor_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  null_srv_descriptor_heap_desc.NumDescriptors =
      uint32_t(NullSRVDescriptorIndex::kCount);
  null_srv_descriptor_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
  null_srv_descriptor_heap_desc.NodeMask = 0;
  if (FAILED(device->CreateDescriptorHeap(
          &null_srv_descriptor_heap_desc,
          IID_PPV_ARGS(&null_srv_descriptor_heap_)))) {
    XELOGE(
        "D3D12TextureCache: Failed to create the descriptor heap for null "
        "SRVs");
    return false;
  }
  null_srv_descriptor_heap_start_ =
      null_srv_descriptor_heap_->GetCPUDescriptorHandleForHeapStart();
  D3D12_SHADER_RESOURCE_VIEW_DESC null_srv_desc;
  null_srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  null_srv_desc.Shader4ComponentMapping =
      D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
          D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
          D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
          D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
          D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0);
  null_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
  null_srv_desc.Texture2DArray.MostDetailedMip = 0;
  null_srv_desc.Texture2DArray.MipLevels = 1;
  null_srv_desc.Texture2DArray.FirstArraySlice = 0;
  null_srv_desc.Texture2DArray.ArraySize = 1;
  null_srv_desc.Texture2DArray.PlaneSlice = 0;
  null_srv_desc.Texture2DArray.ResourceMinLODClamp = 0.0f;
  device->CreateShaderResourceView(
      nullptr, &null_srv_desc,
      provider.OffsetViewDescriptor(
          null_srv_descriptor_heap_start_,
          uint32_t(NullSRVDescriptorIndex::k2DArray)));
  null_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
  null_srv_desc.Texture3D.MostDetailedMip = 0;
  null_srv_desc.Texture3D.MipLevels = 1;
  null_srv_desc.Texture3D.ResourceMinLODClamp = 0.0f;
  device->CreateShaderResourceView(
      nullptr, &null_srv_desc,
      provider.OffsetViewDescriptor(null_srv_descriptor_heap_start_,
                                    uint32_t(NullSRVDescriptorIndex::k3D)));
  null_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
  null_srv_desc.TextureCube.MostDetailedMip = 0;
  null_srv_desc.TextureCube.MipLevels = 1;
  null_srv_desc.TextureCube.ResourceMinLODClamp = 0.0f;
  device->CreateShaderResourceView(
      nullptr, &null_srv_desc,
      provider.OffsetViewDescriptor(null_srv_descriptor_heap_start_,
                                    uint32_t(NullSRVDescriptorIndex::kCube)));

  return true;
}

void D3D12TextureCache::ClearCache() {
  TextureCache::ClearCache();
  for (auto& kind : gv_pool_) {
    for (GvPooledResource& pooled : kind.second) {
      pooled.resource.Reset();
      GvPlaceGive(pooled.place, pooled.bytes);
    }
  }
  gv_pool_.clear();
  gv_pool_bytes_ = 0;

  // Clear texture descriptor cache.
  srv_descriptor_cache_free_.clear();
  srv_descriptor_cache_allocated_ = 0;
  srv_descriptor_cache_.clear();
}

void D3D12TextureCache::BeginSubmission(uint64_t new_submission_index) {
  TextureCache::BeginSubmission(new_submission_index);

  // ExecuteCommandLists is a full UAV and aliasing barrier.
  if (IsDrawResolutionScaled() && scaled_resolve_committed_) {
    for (ScaledResolveSegment& segment : scaled_resolve_segments_) {
      segment.buffer->ClearUAVBarrierPending();
    }
  } else if (IsDrawResolutionScaled()) {
    size_t scaled_resolve_buffer_count = GetScaledResolveBufferCount();
    for (size_t i = 0; i < scaled_resolve_buffer_count; ++i) {
      ScaledResolveVirtualBuffer* scaled_resolve_buffer =
          scaled_resolve_2gb_buffers_[i].get();
      if (scaled_resolve_buffer) {
        scaled_resolve_buffer->ClearUAVBarrierPending();
      }
    }
    std::memset(scaled_resolve_1gb_buffer_indices_, UINT8_MAX,
                sizeof(scaled_resolve_1gb_buffer_indices_));
  }
}

void D3D12TextureCache::BeginFrame() {
  TextureCache::BeginFrame();

  std::memset(unsupported_format_features_used_, 0,
              sizeof(unsupported_format_features_used_));
}

void D3D12TextureCache::EndFrame() {
  // Report used unsupported texture formats.
  bool unsupported_header_written = false;
  for (uint32_t i = 0; i < 64; ++i) {
    uint32_t unsupported_features = unsupported_format_features_used_[i];
    if (unsupported_features == 0) {
      continue;
    }
    if (!unsupported_header_written) {
      XELOGE("Unsupported texture formats used in the frame:");
      unsupported_header_written = true;
    }
    XELOGE("* {}{}{}{}", FormatInfo::GetName(xenos::TextureFormat(i)),
           unsupported_features & kUnsupportedResourceBit ? " resource" : "",
           unsupported_features & kUnsupportedUnormBit ? " unsigned" : "",
           unsupported_features & kUnsupportedSnormBit ? " signed" : "");
    unsupported_format_features_used_[i] = 0;
  }
}

void D3D12TextureCache::RequestTextures(uint32_t used_texture_mask) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  TextureCache::RequestTextures(used_texture_mask);

  // Pre-create 3D-as-2D wrappers for any 3D textures while we're still in
  // the texture loading phase (before graphics pipeline setup). LoadTextureData
  // dispatches compute shaders, which must not happen during draw call setup
  // as VKD3D asserts a graphics pipeline is active at that point.
  if (cvars::gpu_3d_to_2d_texture) {
    uint32_t textures_3d = used_texture_mask;
    uint32_t index_3d;
    while (xe::bit_scan_forward(textures_3d, &index_3d)) {
      textures_3d = xe::clear_lowest_bit(textures_3d);
      const TextureBinding* binding = GetValidTextureBinding(index_3d);
      if (!binding || binding->key.dimension != xenos::DataDimension::k3D) {
        continue;
      }
      D3D12Texture* texture = static_cast<D3D12Texture*>(binding->texture);
      if (texture) {
        texture->GetOrCreate3DAs2DResource(
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      }
      D3D12Texture* texture_signed =
          static_cast<D3D12Texture*>(binding->texture_signed);
      if (texture_signed) {
        texture_signed->GetOrCreate3DAs2DResource(
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      }
    }
  }

  // Transition the textures to the needed usage - always in
  // NON_PIXEL_SHADER_RESOURCE | PIXEL_SHADER_RESOURCE states because barriers
  // between read-only stages, if needed, are discouraged (also if these were
  // tracked separately, checks would be needed to make sure, if the same
  // texture is bound through different fetch constants to both VS and PS, it
  // would be in both states).
  uint32_t textures_remaining = used_texture_mask;
  uint32_t index;
  while (xe::bit_scan_forward(textures_remaining, &index)) {
    textures_remaining = xe::clear_lowest_bit(textures_remaining);
    const TextureBinding* binding = GetValidTextureBinding(index);
    if (!binding) {
      continue;
    }
    D3D12Texture* binding_texture =
        static_cast<D3D12Texture*>(binding->texture);
    if (binding_texture != nullptr) {
      // Will be referenced by the command list, so mark as used.
      binding_texture->MarkAsUsed();
      command_processor_.PushTransitionBarrier(
          binding_texture->resource(),
          binding_texture->SetResourceState(
              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    D3D12Texture* binding_texture_signed =
        static_cast<D3D12Texture*>(binding->texture_signed);
    if (binding_texture_signed != nullptr) {
      binding_texture_signed->MarkAsUsed();
      command_processor_.PushTransitionBarrier(
          binding_texture_signed->resource(),
          binding_texture_signed->SetResourceState(
              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
  }
}
// chrispy: optimize this further
bool D3D12TextureCache::AreActiveTextureSRVKeysUpToDate(
    const TextureSRVKey* keys,
    const D3D12Shader::TextureBinding* host_shader_bindings,
    size_t host_shader_binding_count) const {
  for (size_t i = 0; i < host_shader_binding_count; ++i) {
    if (i + 8 < host_shader_binding_count) {
      PrefetchTextureBinding<swcache::PrefetchTag::Nontemporal>(
          host_shader_bindings[i + 8].fetch_constant);
    }
    const TextureSRVKey& key = keys[i];
    const TextureBinding* binding =
        GetValidTextureBinding(host_shader_bindings[i].fetch_constant);
    if (!binding) {
      if (key.key.is_valid) {
        return false;
      }
      continue;
    }
    if ((key.key != binding->key) |
        (key.host_swizzle != binding->host_swizzle) |
        (key.swizzled_signs != binding->swizzled_signs)) {
      return false;
    }
  }
  return true;
}

void D3D12TextureCache::WriteActiveTextureSRVKeys(
    TextureSRVKey* keys,
    const D3D12Shader::TextureBinding* host_shader_bindings,
    size_t host_shader_binding_count) const {
  for (size_t i = 0; i < host_shader_binding_count; ++i) {
    TextureSRVKey& key = keys[i];
    const TextureBinding* binding =
        GetValidTextureBinding(host_shader_bindings[i].fetch_constant);
    if (!binding) {
      key.key.MakeInvalid();
      key.host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_0000;
      key.swizzled_signs = kSwizzledSignsUnsigned;
      continue;
    }
    key.key = binding->key;
    key.host_swizzle = binding->host_swizzle;
    key.swizzled_signs = binding->swizzled_signs;
  }
}

void D3D12TextureCache::WriteActiveTextureBindfulSRV(
    const D3D12Shader::TextureBinding& host_shader_binding,
    D3D12_CPU_DESCRIPTOR_HANDLE handle) {
  assert_false(bindless_resources_used_);
  uint32_t descriptor_index = UINT32_MAX;
  Texture* texture = nullptr;
  uint32_t fetch_constant_index = host_shader_binding.fetch_constant;
  const TextureBinding* binding = GetValidTextureBinding(fetch_constant_index);
  if (binding && AreDimensionsCompatible(host_shader_binding.dimension,
                                         binding->key.dimension)) {
    bool force_special_view =
        (host_shader_binding.dimension == xenos::FetchOpDimension::k2D &&
         binding->key.dimension == xenos::DataDimension::k3D);

    const D3D12TextureBinding& d3d12_binding =
        d3d12_texture_bindings_[fetch_constant_index];
    if (host_shader_binding.is_signed) {
      // Not supporting signed compressed textures - hopefully DXN and DXT5A are
      // not used as signed.
      if (texture_util::IsAnySignSigned(binding->swizzled_signs)) {
        texture = IsSignedVersionSeparateForFormat(binding->key)
                      ? binding->texture_signed
                      : binding->texture;

        if (force_special_view && texture) {
          // Request the 2D view of the 3D texture on demand
          descriptor_index = FindOrCreateTextureDescriptor(
              *static_cast<D3D12Texture*>(texture),
              xenos::DataDimension::k2DOrStacked, true, binding->host_swizzle);
        } else {
          descriptor_index = d3d12_binding.descriptor_index_signed;
        }
      }
    } else {
      if (texture_util::IsAnySignNotSigned(binding->swizzled_signs)) {
        texture = binding->texture;

        if (force_special_view && texture) {
          // Request the 2D view of the 3D texture on demand
          descriptor_index = FindOrCreateTextureDescriptor(
              *static_cast<D3D12Texture*>(texture),
              xenos::DataDimension::k2DOrStacked, false, binding->host_swizzle);
        } else {
          descriptor_index = d3d12_binding.descriptor_index;
        }
      }
    }
  }
  const ui::d3d12::D3D12Provider& provider =
      command_processor_.GetD3D12Provider();
  D3D12_CPU_DESCRIPTOR_HANDLE source_handle;
  if (descriptor_index != UINT32_MAX) {
    assert_not_null(texture);
    texture->MarkAsUsed();
    source_handle = GetTextureDescriptorCPUHandle(descriptor_index);
  } else {
    NullSRVDescriptorIndex null_descriptor_index;
    switch (host_shader_binding.dimension) {
      case xenos::FetchOpDimension::k3DOrStacked:
        null_descriptor_index = NullSRVDescriptorIndex::k3D;
        break;
      case xenos::FetchOpDimension::kCube:
        null_descriptor_index = NullSRVDescriptorIndex::kCube;
        break;
      default:
        assert_true(
            host_shader_binding.dimension == xenos::FetchOpDimension::k1D ||
            host_shader_binding.dimension == xenos::FetchOpDimension::k2D);
        null_descriptor_index = NullSRVDescriptorIndex::k2DArray;
    }
    source_handle = provider.OffsetViewDescriptor(
        null_srv_descriptor_heap_start_, uint32_t(null_descriptor_index));
  }
  auto device = provider.GetDevice();
  {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
    SCOPE_profile_cpu_i(
        "gpu",
        "xe::gpu::d3d12::D3D12TextureCache::WriteActiveTextureBindfulSRV->"
        "CopyDescriptorsSimple");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES
    device->CopyDescriptorsSimple(1, handle, source_handle,
                                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  }
}

uint32_t D3D12TextureCache::GetActiveTextureBindlessSRVIndex(
    const D3D12Shader::TextureBinding& host_shader_binding) {
  assert_true(bindless_resources_used_);
  uint32_t descriptor_index = UINT32_MAX;
  uint32_t fetch_constant_index = host_shader_binding.fetch_constant;
  const TextureBinding* binding = GetValidTextureBinding(fetch_constant_index);
  if (binding && AreDimensionsCompatible(host_shader_binding.dimension,
                                         binding->key.dimension)) {
    // 3D Texture on 2D Request
    bool force_special_view =
        (host_shader_binding.dimension == xenos::FetchOpDimension::k2D &&
         binding->key.dimension == xenos::DataDimension::k3D);

    const D3D12TextureBinding& d3d12_binding =
        d3d12_texture_bindings_[fetch_constant_index];

    // Helper lambda to get standard index
    uint32_t standard_index = host_shader_binding.is_signed
                                  ? d3d12_binding.descriptor_index_signed
                                  : d3d12_binding.descriptor_index;

    if (force_special_view) {
      // Determine which texture object to use
      // Respect swizzled_signs from fetch constant, not just shader request
      Texture* texture = nullptr;
      bool use_signed = host_shader_binding.is_signed &&
                        texture_util::IsAnySignSigned(binding->swizzled_signs);
      if (use_signed) {
        texture = IsSignedVersionSeparateForFormat(binding->key)
                      ? binding->texture_signed
                      : binding->texture;
        if (texture) {
          descriptor_index = FindOrCreateTextureDescriptor(
              *static_cast<D3D12Texture*>(texture),
              xenos::DataDimension::k2DOrStacked, true, binding->host_swizzle);
        }
      } else {
        texture = binding->texture;
        if (texture) {
          descriptor_index = FindOrCreateTextureDescriptor(
              *static_cast<D3D12Texture*>(texture),
              xenos::DataDimension::k2DOrStacked, false, binding->host_swizzle);
        }
      }
    } else {
      descriptor_index = standard_index;
    }
  }

  if (descriptor_index == UINT32_MAX) {
    switch (host_shader_binding.dimension) {
      case xenos::FetchOpDimension::k3DOrStacked:
        descriptor_index =
            uint32_t(D3D12CommandProcessor::SystemBindlessView::kNullTexture3D);
        break;
      case xenos::FetchOpDimension::kCube:
        descriptor_index = uint32_t(
            D3D12CommandProcessor::SystemBindlessView::kNullTextureCube);
        break;
      default:
        assert_true(
            host_shader_binding.dimension == xenos::FetchOpDimension::k1D ||
            host_shader_binding.dimension == xenos::FetchOpDimension::k2D);
        descriptor_index = uint32_t(
            D3D12CommandProcessor::SystemBindlessView::kNullTexture2DArray);
    }
  }
  return descriptor_index;
}
void D3D12TextureCache::PrefetchSamplerParameters(
    const D3D12Shader::SamplerBinding& binding) const {
  swcache::PrefetchL1(&register_file()[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 +
                                       binding.fetch_constant * 6]);
}
D3D12TextureCache::SamplerParameters D3D12TextureCache::GetSamplerParameters(
    const D3D12Shader::SamplerBinding& binding) const {
  const auto& regs = register_file();
  xenos::xe_gpu_texture_fetch_t fetch =
      regs.GetTextureFetch(binding.fetch_constant);

  SamplerParameters parameters;

  xenos::ClampMode fetch_clamp_x, fetch_clamp_y, fetch_clamp_z;
  texture_util::GetClampModesForDimension(fetch, fetch_clamp_x, fetch_clamp_y,
                                          fetch_clamp_z);
  parameters.clamp_x = NormalizeClampMode(fetch_clamp_x);
  parameters.clamp_y = NormalizeClampMode(fetch_clamp_y);
  parameters.clamp_z = NormalizeClampMode(fetch_clamp_z);
  if (xenos::ClampModeUsesBorder(parameters.clamp_x) ||
      xenos::ClampModeUsesBorder(parameters.clamp_y) ||
      xenos::ClampModeUsesBorder(parameters.clamp_z)) {
    parameters.border_color = fetch.border_color;
    parameters.force_bc_w_to_max = fetch.force_bc_w_to_max;
  } else {
    parameters.border_color = xenos::BorderColor::k_ABGR_Black;
  }

  uint32_t base_page, mip_min_level, mip_max_level;
  texture_util::GetSubresourcesFromFetchConstant(
      fetch, nullptr, nullptr, nullptr, &base_page, nullptr, &mip_min_level,
      &mip_max_level);
  xenos::TextureFilter mag_filter =
      binding.mag_filter == xenos::TextureFilter::kUseFetchConst
          ? fetch.mag_filter
          : binding.mag_filter;
  xenos::TextureFilter min_filter =
      binding.min_filter == xenos::TextureFilter::kUseFetchConst
          ? fetch.min_filter
          : binding.min_filter;
  xenos::TextureFilter mip_filter =
      binding.mip_filter == xenos::TextureFilter::kUseFetchConst
          ? fetch.mip_filter
          : binding.mip_filter;
  bool min_mag_linear = (mag_filter == xenos::TextureFilter::kLinear) &&
                        (min_filter == xenos::TextureFilter::kLinear);
  bool mip_filter_bilinear_or_trilinear =
      mip_filter == xenos::TextureFilter::kPoint ||
      mip_filter == xenos::TextureFilter::kLinear;
  bool mip_base_map = mip_filter == xenos::TextureFilter::kBaseMap;
  if (mip_base_map && base_page != 0) {
    mip_min_level = 0;
  }
  parameters.mip_min_level = mip_min_level;
  bool has_mips = mip_max_level > mip_min_level;
  // high cache miss count here, prefetch fetch earlier
  xenos::AnisoFilter aniso_filter =
      binding.aniso_filter == xenos::AnisoFilter::kUseFetchConst
          ? fetch.aniso_filter
          : binding.aniso_filter;
  // Apply anisotropic override, but only for mipmapped textures
  // that are already using bilinear/trilinear filtering.
  if (cvars::anisotropic_override > -1 && cvars::anisotropic_override < 6 &&
      has_mips && !mip_base_map && min_mag_linear &&
      mip_filter_bilinear_or_trilinear) {
    aniso_filter = xenos::AnisoFilter(cvars::anisotropic_override);
  }
  aniso_filter = std::min(aniso_filter, xenos::AnisoFilter::kMax_16_1);
  parameters.aniso_filter = aniso_filter;
  if (aniso_filter != xenos::AnisoFilter::kDisabled) {
    parameters.mag_linear = 1;
    parameters.min_linear = 1;
    parameters.mip_linear = 1;
  } else {
    parameters.mag_linear = mag_filter == xenos::TextureFilter::kLinear;
    parameters.min_linear = min_filter == xenos::TextureFilter::kLinear;
    parameters.mip_linear = mip_filter == xenos::TextureFilter::kLinear;
  }
  parameters.mip_base_map = mip_base_map;

  // Fall back to point sampling if the host formats don't report
  // D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE.
  if (parameters.mag_linear || parameters.min_linear || parameters.mip_linear ||
      parameters.aniso_filter != xenos::AnisoFilter::kDisabled) {
    TextureKey texture_key;
    uint8_t texture_swizzled_signs;
    BindingInfoFromFetchConstant(fetch, texture_key, &texture_swizzled_signs);
    uint64_t format_bit =
        texture_key.is_valid ? uint64_t(1) << uint32_t(texture_key.format) : 0;
    if (!texture_key.is_valid ||
        (texture_util::IsAnySignNotSigned(texture_swizzled_signs) &&
         (host_filterable_unsigned_ & format_bit) == 0) ||
        (texture_util::IsAnySignSigned(texture_swizzled_signs) &&
         (host_filterable_signed_ & format_bit) == 0)) {
      parameters.mag_linear = 0;
      parameters.min_linear = 0;
      parameters.mip_linear = 0;
      parameters.aniso_filter = xenos::AnisoFilter::kDisabled;
    }
  }

  return parameters;
}

void D3D12TextureCache::WriteSampler(SamplerParameters parameters,
                                     D3D12_CPU_DESCRIPTOR_HANDLE handle) const {
  D3D12_SAMPLER_DESC desc;
  if (parameters.aniso_filter != xenos::AnisoFilter::kDisabled) {
    desc.Filter = D3D12_FILTER_ANISOTROPIC;
    desc.MaxAnisotropy = 1u << (uint32_t(parameters.aniso_filter) - 1);
  } else {
    D3D12_FILTER_TYPE d3d_filter_min = parameters.min_linear
                                           ? D3D12_FILTER_TYPE_LINEAR
                                           : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE d3d_filter_mag = parameters.mag_linear
                                           ? D3D12_FILTER_TYPE_LINEAR
                                           : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE d3d_filter_mip = parameters.mip_linear
                                           ? D3D12_FILTER_TYPE_LINEAR
                                           : D3D12_FILTER_TYPE_POINT;
    desc.Filter = D3D12_ENCODE_BASIC_FILTER(
        d3d_filter_min, d3d_filter_mag, d3d_filter_mip,
        D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    desc.MaxAnisotropy = 1;
  }
  static constexpr D3D12_TEXTURE_ADDRESS_MODE kAddressModeMap[] = {
      /* kRepeat               */ D3D12_TEXTURE_ADDRESS_MODE_WRAP,
      /* kMirroredRepeat       */ D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
      /* kClampToEdge          */ D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
      /* kMirrorClampToEdge    */ D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
      // No GL_CLAMP (clamp to half edge, half border) equivalent in Direct3D
      // 12, but there's no Direct3D 9 equivalent anyway, and too weird to be
      // suitable for intentional real usage.
      /* kClampToHalfway       */ D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
      // No mirror and clamp to border equivalents in Direct3D 12, but they
      // aren't there in Direct3D 9 either.
      /* kMirrorClampToHalfway */ D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
      /* kClampToBorder        */ D3D12_TEXTURE_ADDRESS_MODE_BORDER,
      /* kMirrorClampToBorder  */ D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
  };
  desc.AddressU = kAddressModeMap[uint32_t(parameters.clamp_x)];
  desc.AddressV = kAddressModeMap[uint32_t(parameters.clamp_y)];
  desc.AddressW = kAddressModeMap[uint32_t(parameters.clamp_z)];
  // LOD biasing is performed in shaders.
  desc.MipLODBias = 0.0f;
  desc.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
  switch (parameters.border_color) {
    case xenos::BorderColor::k_ABGR_White:
      desc.BorderColor[0] = 1.0f;
      desc.BorderColor[1] = 1.0f;
      desc.BorderColor[2] = 1.0f;
      desc.BorderColor[3] = 1.0f;
      break;
    case xenos::BorderColor::k_ACBYCR_Black:
      desc.BorderColor[0] = 0.5f;
      desc.BorderColor[1] = 0.0f;
      desc.BorderColor[2] = 0.5f;
      desc.BorderColor[3] = 0.0f;
      break;
    case xenos::BorderColor::k_ACBCRY_Black:
      desc.BorderColor[0] = 0.0f;
      desc.BorderColor[1] = 0.5f;
      desc.BorderColor[2] = 0.5f;
      desc.BorderColor[3] = 0.0f;
      break;
    default:
      assert_true(parameters.border_color == xenos::BorderColor::k_ABGR_Black);
      desc.BorderColor[0] = 0.0f;
      desc.BorderColor[1] = 0.0f;
      desc.BorderColor[2] = 0.0f;
      desc.BorderColor[3] = 0.0f;
      break;
  }
  if (parameters.force_bc_w_to_max) {
    desc.BorderColor[3] = 1.0f;
  }
  desc.MinLOD = float(parameters.mip_min_level);
  if (parameters.mip_base_map) {
    // "It is undefined whether LOD clamping based on MinLOD and MaxLOD Sampler
    // states should happen before or after deciding if magnification is
    // occuring" - Direct3D 11.3 Functional Specification.
    // Using the GL_NEAREST / GL_LINEAR minification filter emulation logic
    // described in the Vulkan VkSamplerCreateInfo specification, preserving
    // magnification vs. minification - point mip sampling (usable only without
    // anisotropic filtering on Direct3D 12) and MaxLOD 0.25. With anisotropic
    // filtering, magnification vs. minification doesn't matter as the filter is
    // always linear for both on Direct3D 12 - but linear filtering specifically
    // is what must not be done for kBaseMap, so setting MaxLOD to MinLOD.
    desc.MaxLOD = desc.MinLOD;
    if (parameters.aniso_filter == xenos::AnisoFilter::kDisabled) {
      assert_false(parameters.mip_linear);
      desc.MaxLOD += 0.25f;
    }
  } else {
    // Maximum mip level is in the texture resource itself.
    desc.MaxLOD = FLT_MAX;
  }
  ID3D12Device* device = command_processor_.GetD3D12Provider().GetDevice();
  device->CreateSampler(&desc, handle);
}

bool D3D12TextureCache::EnsureScaledResolveMemoryCommitted(
    uint32_t start_unscaled, uint32_t length_unscaled,
    uint32_t length_scaled_alignment_log2) {
  assert_true(IsDrawResolutionScaled());

  if (length_unscaled == 0) {
    return true;
  }
  if (start_unscaled > SharedMemory::kBufferSize ||
      (SharedMemory::kBufferSize - start_unscaled) < length_unscaled) {
    // Exceeds the physical address space.
    return false;
  }

  uint32_t draw_resolution_scale_area =
      draw_resolution_scale_x() * draw_resolution_scale_y();
  uint64_t first_scaled = uint64_t(start_unscaled) * draw_resolution_scale_area;
  uint64_t length_scaled_alignment_bits =
      (UINT64_C(1) << length_scaled_alignment_log2) - 1;
  uint64_t last_scaled = (uint64_t(start_unscaled + (length_unscaled - 1)) *
                              draw_resolution_scale_area +
                          length_scaled_alignment_bits) &
                         ~length_scaled_alignment_bits;

  if (scaled_resolve_committed_) {
    // Segments are allocated by MakeScaledResolveRangeCurrent.
    return true;
  }

  const ui::d3d12::D3D12Provider& provider =
      command_processor_.GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();

  // Ensure GPU virtual memory for buffers that may be used to access the range
  // is allocated - buffers are created. Always creating both buffers for all
  // addresses before creating the heaps so when creating a new buffer, it can
  // be safely assumed that no existing heaps should be mapped to it.
  std::array<size_t, 2> possible_buffers_first =
      GetPossibleScaledResolveBufferIndices(first_scaled);
  std::array<size_t, 2> possible_buffers_last =
      GetPossibleScaledResolveBufferIndices(last_scaled);
  size_t possible_buffer_first =
      std::min(possible_buffers_first[0], possible_buffers_first[1]);
  size_t possible_buffer_last =
      std::max(possible_buffers_last[0], possible_buffers_last[1]);
  for (size_t i = possible_buffer_first; i <= possible_buffer_last; ++i) {
    if (scaled_resolve_2gb_buffers_[i]) {
      continue;
    }
    D3D12_RESOURCE_DESC scaled_resolve_buffer_desc;
    // Buffer indices are gigabytes.
    ui::d3d12::util::FillBufferResourceDesc(
        scaled_resolve_buffer_desc,
        std::min(uint64_t(1) << 31, uint64_t(SharedMemory::kBufferSize) *
                                            draw_resolution_scale_area -
                                        (uint64_t(i) << 30)),
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    // The first access will be a resolve.
    constexpr D3D12_RESOURCE_STATES kScaledResolveVirtualBufferInitialState =
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ID3D12Resource* scaled_resolve_buffer_resource;
    if (FAILED(device->CreateReservedResource(
            &scaled_resolve_buffer_desc,
            kScaledResolveVirtualBufferInitialState, nullptr,
            IID_PPV_ARGS(&scaled_resolve_buffer_resource)))) {
      XELOGE(
          "D3D12TextureCache: Failed to create a 2 GB tiled buffer for draw "
          "resolution scaling");
      return false;
    }
    scaled_resolve_2gb_buffers_[i] =
        std::unique_ptr<ScaledResolveVirtualBuffer>(
            new ScaledResolveVirtualBuffer(
                scaled_resolve_buffer_resource,
                kScaledResolveVirtualBufferInitialState));
    scaled_resolve_buffer_resource->Release();
  }

  uint32_t heap_first = uint32_t(first_scaled >> kScaledResolveHeapSizeLog2);
  uint32_t heap_last = uint32_t(last_scaled >> kScaledResolveHeapSizeLog2);
  for (uint32_t i = heap_first; i <= heap_last; ++i) {
    if (scaled_resolve_heaps_[i]) {
      continue;
    }
    auto direct_queue = provider.GetDirectQueue();
    D3D12_HEAP_DESC heap_desc = {};
    heap_desc.SizeInBytes = kScaledResolveHeapSize;
    heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS |
                      provider.GetHeapFlagCreateNotZeroed();
    Microsoft::WRL::ComPtr<ID3D12Heap> scaled_resolve_heap;
    if (FAILED(device->CreateHeap(&heap_desc,
                                  IID_PPV_ARGS(&scaled_resolve_heap)))) {
      XELOGE("D3D12TextureCache: Failed to create a scaled resolve tile heap");
      return false;
    }
    scaled_resolve_heaps_[i] = scaled_resolve_heap;
    ++scaled_resolve_heap_count_;
    COUNT_profile_set(
        "gpu/texture_cache/scaled_resolve_buffer_used_mb",
        scaled_resolve_heap_count_ << (kScaledResolveHeapSizeLog2 - 20));
    D3D12_TILED_RESOURCE_COORDINATE region_start_coordinates;
    region_start_coordinates.Y = 0;
    region_start_coordinates.Z = 0;
    region_start_coordinates.Subresource = 0;
    D3D12_TILE_REGION_SIZE region_size;
    region_size.NumTiles =
        kScaledResolveHeapSize / D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
    region_size.UseBox = false;
    D3D12_TILE_RANGE_FLAGS range_flags = D3D12_TILE_RANGE_FLAG_NONE;
    UINT heap_range_start_offset = 0;
    UINT range_tile_count =
        kScaledResolveHeapSize / D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
    std::array<size_t, 2> buffer_indices =
        GetPossibleScaledResolveBufferIndices(uint64_t(i)
                                              << kScaledResolveHeapSizeLog2);
    for (size_t j = 0; j < 2; ++j) {
      size_t buffer_index = buffer_indices[j];
      if (j && buffer_index == buffer_indices[0]) {
        break;
      }
      region_start_coordinates.X =
          UINT(((uint64_t(i) << kScaledResolveHeapSizeLog2) -
                (uint64_t(buffer_index) << 30)) /
               D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES);
      direct_queue->UpdateTileMappings(
          scaled_resolve_2gb_buffers_[buffer_index]->resource(), 1,
          &region_start_coordinates, &region_size, scaled_resolve_heap.Get(), 1,
          &range_flags, &heap_range_start_offset, &range_tile_count,
          D3D12_TILE_MAPPING_FLAG_NONE);
    }
    command_processor_.NotifyQueueOperationsDoneDirectly();
  }
  return true;
}

bool D3D12TextureCache::MakeScaledResolveRangeCurrent(
    uint32_t start_unscaled, uint32_t length_unscaled,
    uint32_t length_scaled_alignment_log2) {
  assert_true(IsDrawResolutionScaled());

  if (!length_unscaled || start_unscaled >= SharedMemory::kBufferSize ||
      (SharedMemory::kBufferSize - start_unscaled) < length_unscaled) {
    // If length is 0, the needed buffer can't be chosen because no buffer is
    // needed.
    return false;
  }

  uint32_t draw_resolution_scale_area =
      draw_resolution_scale_x() * draw_resolution_scale_y();
  uint64_t start_scaled = uint64_t(start_unscaled) * draw_resolution_scale_area;
  uint64_t length_scaled_alignment_bits =
      (UINT64_C(1) << length_scaled_alignment_log2) - 1;
  uint64_t length_scaled =
      (uint64_t(length_unscaled) * draw_resolution_scale_area +
       length_scaled_alignment_bits) &
      ~length_scaled_alignment_bits;
  uint64_t last_scaled = start_scaled + (length_scaled - 1);

  if (scaled_resolve_committed_) {
    // Bind the committed segment containing the whole range.
    size_t segment_index;
    if (!EnsureScaledResolveSegment(start_scaled, last_scaled, segment_index)) {
      return false;
    }
    const ScaledResolveSegment& segment =
        scaled_resolve_segments_[segment_index];
    scaled_resolve_current_segment_ = segment.buffer.get();
    scaled_resolve_current_segment_start_scaled_ = segment.start_scaled;
    scaled_resolve_current_range_start_scaled_ = start_scaled;
    scaled_resolve_current_range_length_scaled_ = length_scaled;
    return true;
  }

  // Get one or two buffers that can hold the whole range.
  std::array<size_t, 2> possible_buffer_indices_first =
      GetPossibleScaledResolveBufferIndices(start_scaled);
  std::array<size_t, 2> possible_buffer_indices_last =
      GetPossibleScaledResolveBufferIndices(last_scaled);
  size_t possible_buffer_indices_common[2];
  size_t possible_buffer_indices_common_count = 0;
  for (size_t i = 0; i <= size_t(possible_buffer_indices_first[0] !=
                                 possible_buffer_indices_first[1]);
       ++i) {
    size_t possible_buffer_index_first = possible_buffer_indices_first[i];
    for (size_t j = 0; j <= size_t(possible_buffer_indices_last[0] !=
                                   possible_buffer_indices_last[1]);
         ++j) {
      if (possible_buffer_indices_last[j] == possible_buffer_index_first) {
        bool possible_buffer_index_already_added = false;
        for (size_t k = 0; k < possible_buffer_indices_common_count; ++k) {
          if (possible_buffer_indices_common[k] ==
              possible_buffer_index_first) {
            possible_buffer_index_already_added = true;
            break;
          }
        }
        if (!possible_buffer_index_already_added) {
          assert_true(possible_buffer_indices_common_count < 2);
          possible_buffer_indices_common
              [possible_buffer_indices_common_count++] =
                  possible_buffer_index_first;
        }
      }
    }
  }
  if (!possible_buffer_indices_common_count) {
    // Too wide range requested - no buffer that contains both the start and the
    // end.
    return false;
  }

  size_t gigabyte_first = size_t(start_scaled >> 30);
  size_t gigabyte_last = size_t(last_scaled >> 30);

  // Choose the buffer that the range will be accessed through.
  size_t new_buffer_index;
  if (possible_buffer_indices_common_count >= 2) {
    // Prefer the buffer that is already used to make less aliasing barriers.
    assert_true(gigabyte_first + 1 >= gigabyte_last);
    size_t possible_buffer_indices_already_used[2] = {};
    for (size_t i = gigabyte_first; i <= gigabyte_last; ++i) {
      size_t gigabyte_current_buffer_index =
          scaled_resolve_1gb_buffer_indices_[i];
      for (size_t j = 0; j < possible_buffer_indices_common_count; ++j) {
        if (possible_buffer_indices_common[j] ==
            gigabyte_current_buffer_index) {
          ++possible_buffer_indices_already_used[j];
        }
      }
    }
    new_buffer_index = possible_buffer_indices_common[size_t(
        possible_buffer_indices_already_used[1] >
        possible_buffer_indices_already_used[0])];
  } else {
    // The range can be accessed only by one buffer.
    new_buffer_index = possible_buffer_indices_common[0];
  }

  // Switch the current buffer for the range.
  const ScaledResolveVirtualBuffer* new_buffer =
      scaled_resolve_2gb_buffers_[new_buffer_index].get();
  assert_not_null(new_buffer);
  ID3D12Resource* new_buffer_resource = new_buffer->resource();
  for (size_t i = gigabyte_first; i <= gigabyte_last; ++i) {
    size_t gigabyte_current_buffer_index =
        scaled_resolve_1gb_buffer_indices_[i];
    if (gigabyte_current_buffer_index == new_buffer_index) {
      continue;
    }
    if (gigabyte_current_buffer_index != SIZE_MAX) {
      ScaledResolveVirtualBuffer* gigabyte_current_buffer =
          scaled_resolve_2gb_buffers_[gigabyte_current_buffer_index].get();
      assert_not_null(gigabyte_current_buffer);
      command_processor_.PushAliasingBarrier(
          gigabyte_current_buffer->resource(), new_buffer_resource);
      // An aliasing barrier synchronizes and flushes everything.
      gigabyte_current_buffer->ClearUAVBarrierPending();
    }
    scaled_resolve_1gb_buffer_indices_[i] = new_buffer_index;
  }

  scaled_resolve_current_range_start_scaled_ = start_scaled;
  scaled_resolve_current_range_length_scaled_ = length_scaled;
  return true;
}

void D3D12TextureCache::TransitionCurrentScaledResolveRange(
    D3D12_RESOURCE_STATES new_state) {
  assert_true(IsDrawResolutionScaled());
  ScaledResolveVirtualBuffer& buffer = GetCurrentScaledResolveBuffer();
  command_processor_.PushTransitionBarrier(
      buffer.resource(), buffer.SetResourceState(new_state), new_state);
}

D3D12_GPU_VIRTUAL_ADDRESS
D3D12TextureCache::GetCurrentScaledResolveRangeGPUAddress() const {
  assert_true(IsDrawResolutionScaled());
  if (scaled_resolve_committed_) {
    assert_not_null(scaled_resolve_current_segment_);
    return scaled_resolve_current_segment_->resource()->GetGPUVirtualAddress() +
           (scaled_resolve_current_range_start_scaled_ -
            scaled_resolve_current_segment_start_scaled_);
  }
  const size_t buffer_index = GetCurrentScaledResolveBufferIndex();
  const ScaledResolveVirtualBuffer* buffer =
      scaled_resolve_2gb_buffers_[buffer_index].get();
  assert_not_null(buffer);
  return buffer->resource()->GetGPUVirtualAddress() +
         (scaled_resolve_current_range_start_scaled_ -
          (uint64_t(buffer_index) << 30));
}

ID3D12Resource* D3D12TextureCache::RequestSwapTexture(
    D3D12_SHADER_RESOURCE_VIEW_DESC& srv_desc_out,
    xenos::TextureFormat& format_out) {
  const auto& regs = register_file();
  xenos::xe_gpu_texture_fetch_t fetch = regs.GetTextureFetch(0);
  TextureKey key;
  BindingInfoFromFetchConstant(fetch, key, nullptr);
  if (!key.is_valid || key.base_page == 0 ||
      key.dimension != xenos::DataDimension::k2DOrStacked) {
    return nullptr;
  }
  D3D12Texture* texture = static_cast<D3D12Texture*>(FindOrCreateTexture(key));
  if (texture == nullptr || !LoadTextureData(*texture)) {
    return nullptr;
  }
  texture->MarkAsUsed();
  // The swap texture is likely to be used only for the presentation compute
  // shader, and not during emulation, where it'd be NON_PIXEL_SHADER_RESOURCE |
  // PIXEL_SHADER_RESOURCE.
  ID3D12Resource* texture_resource = texture->resource();
  command_processor_.PushTransitionBarrier(
      texture_resource,
      texture->SetResourceState(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  srv_desc_out.Format = GetDXGIUnormFormat(key);
  srv_desc_out.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  srv_desc_out.Shader4ComponentMapping =
      GuestToHostSwizzle(fetch.swizzle, GetHostFormatSwizzle(key)) |
      D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES;
  srv_desc_out.Texture2D.MostDetailedMip = 0;
  srv_desc_out.Texture2D.MipLevels = 1;
  srv_desc_out.Texture2D.PlaneSlice = 0;
  srv_desc_out.Texture2D.ResourceMinLODClamp = 0.0f;
  format_out = key.format;
  return texture_resource;
}

D3D12TextureCache::D3D12Texture::D3D12Texture(
    D3D12TextureCache& texture_cache, const TextureKey& key,
    ID3D12Resource* resource, D3D12_RESOURCE_STATES resource_state,
    bool track_usage, uint64_t gv_bytes)
    : Texture(texture_cache, key, track_usage),
      resource_(resource),
      resource_state_(resource_state) {
  if (gv_bytes) {
    SetHostMemoryUsage(gv_bytes);
    return;
  }
  ID3D12Device* device =
      texture_cache.command_processor_.GetD3D12Provider().GetDevice();
  D3D12_RESOURCE_DESC resource_desc = resource_->GetDesc();
  SetHostMemoryUsage(
      device->GetResourceAllocationInfo(0, 1, &resource_desc).SizeInBytes);
}

D3D12TextureCache::D3D12Texture::~D3D12Texture() {
  auto& d3d12_texture_cache = static_cast<D3D12TextureCache&>(texture_cache());
  for (const auto& descriptor_pair : srv_descriptors_) {
    d3d12_texture_cache.ReleaseTextureDescriptor(descriptor_pair.second);
  }
  if (gv_pool_key_ && resource_) {
    d3d12_texture_cache.GvPoolGive(gv_pool_key_, {std::move(resource_), resource_state_, GetHostMemoryUsage(), gv_place_});
  }
}

// Game Vault: everything CreateTexture puts in the description, in one number.
uint64_t D3D12TextureCache::GvPoolKey(const D3D12_RESOURCE_DESC& desc) {
  return (uint64_t(desc.Format) & 0x3FF) | (uint64_t(desc.Dimension) << 10) | (uint64_t(desc.Width) << 14) |
         (uint64_t(desc.Height) << 30) | (uint64_t(desc.DepthOrArraySize) << 46) | (uint64_t(desc.MipLevels) << 58) |
         (uint64_t(1) << 63);
}

bool D3D12TextureCache::GvPoolTake(uint64_t pool_key, GvPooledResource& out) {
  if (gv_helper_made_count_.load(std::memory_order_acquire)) {
    std::vector<std::pair<uint64_t, GvPooledResource>> made;
    {
      std::lock_guard<std::mutex> lock(gv_helper_mutex_);
      made.swap(gv_helper_made_);
      gv_helper_made_count_.store(0, std::memory_order_relaxed);
    }
    for (auto& one : made) {
      gv_helper_making_.erase(one.first);
      if (one.second.resource) {
        gv_pool_bytes_ += one.second.bytes;
        gv_pool_[one.first].push_back(std::move(one.second));
      }
    }
  }
  auto it = gv_pool_.find(pool_key);
  if (it == gv_pool_.end() || it->second.empty()) {
    return false;
  }
  out = std::move(it->second.back());
  it->second.pop_back();
  gv_pool_bytes_ -= out.bytes;
  return true;
}

void D3D12TextureCache::GvPoolGive(uint64_t pool_key, GvPooledResource&& resource) {
  if (cvars::gv_texture_reuse_mb <= 0 ||
      gv_pool_bytes_ + resource.bytes > (uint64_t(cvars::gv_texture_reuse_mb) << 20)) {
    if (resource.place) {
      resource.resource.Reset();
      GvPlaceGive(resource.place, resource.bytes);
      return;
    }
    // Dropped: the driver frees it, which takes a while.
    if (cvars::gv_texture_reuse_mb > 0 && cvars::gv_texture_helper) {
      GvHelperAdd({std::move(resource.resource), 0, {}});
    }
    return;
  }
  gv_pool_bytes_ += resource.bytes;
  gv_pool_[pool_key].push_back(std::move(resource));
}

uint32_t D3D12TextureCache::GvPlaceTake(uint64_t bytes) {
  const uint32_t units =
      uint32_t((bytes + (UINT64_C(1) << GvBlock::kUnitLog2) - 1) >>
               GvBlock::kUnitLog2);
  if (!units || units > GvBlock::kUnits / 4) {
    return 0;
  }
  size_t unused_block = SIZE_MAX;
  for (size_t i = 0; i < gv_blocks_.size(); ++i) {
    GvBlock& block = gv_blocks_[i];
    if (!block.heap) {
      unused_block = i;
      continue;
    }
    if (block.largest_free < units) {
      continue;
    }
    uint32_t run = 0, largest = 0;
    for (uint32_t unit = 0; unit < GvBlock::kUnits; ++unit) {
      run = block.taken[unit] ? 0 : run + 1;
      largest = std::max(largest, run);
      if (run == units) {
        const uint32_t first = unit + 1 - units;
        for (uint32_t j = first; j <= unit; ++j) {
          block.taken.set(j);
        }
        block.used += units;
        return (uint32_t(i + 1) << 16) | first;
      }
    }
    block.largest_free = largest;
  }
  const ui::d3d12::D3D12Provider& provider =
      command_processor_.GetD3D12Provider();
  D3D12_HEAP_DESC desc = {};
  desc.SizeInBytes = UINT64_C(1) << (GvBlock::kUnitLog2 + 9);
  static_assert(GvBlock::kUnits == 1 << 9);
  desc.Properties = ui::d3d12::util::kHeapPropertiesDefault;
  desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES |
               provider.GetHeapFlagCreateNotZeroed();
  GvBlock block;
  if (FAILED(provider.GetDevice()->CreateHeap(&desc,
                                              IID_PPV_ARGS(&block.heap)))) {
    return 0;
  }
  for (uint32_t j = 0; j < units; ++j) {
    block.taken.set(j);
  }
  block.used = units;
  if (unused_block == SIZE_MAX) {
    unused_block = gv_blocks_.size();
    gv_blocks_.emplace_back();
  }
  gv_blocks_[unused_block] = std::move(block);
  return uint32_t(unused_block + 1) << 16;
}

void D3D12TextureCache::GvPlaceGive(uint32_t place, uint64_t bytes) {
  if (!place) {
    return;
  }
  GvBlock& block = gv_blocks_[(place >> 16) - 1];
  const uint32_t units =
      uint32_t((bytes + (UINT64_C(1) << GvBlock::kUnitLog2) - 1) >>
               GvBlock::kUnitLog2);
  const uint32_t first = place & 0xFFFF;
  for (uint32_t j = first; j < first + units; ++j) {
    block.taken.reset(j);
  }
  block.used -= units;
  block.largest_free = GvBlock::kUnits;
  if (block.used) {
    return;
  }
  // Keep one empty block for what comes next.
  for (GvBlock& other : gv_blocks_) {
    if (&other != &block && other.heap && !other.used) {
      block.heap.Reset();
      return;
    }
  }
}

void D3D12TextureCache::GvHelperAdd(GvHelperJob&& job) {
  {
    std::lock_guard<std::mutex> lock(gv_helper_mutex_);
    if (gv_helper_stop_) {
      return;
    }
    gv_helper_jobs_.push_back(std::move(job));
    if (!gv_helper_.joinable()) {
      gv_helper_ = std::thread([this] { GvHelperThread(); });
    }
  }
  gv_helper_wake_.notify_one();
}

void D3D12TextureCache::GvHelperStop() {
  {
    std::lock_guard<std::mutex> lock(gv_helper_mutex_);
    gv_helper_stop_ = true;
  }
  gv_helper_wake_.notify_one();
  if (gv_helper_.joinable()) {
    gv_helper_.join();
  }
  gv_helper_jobs_.clear();
  gv_helper_made_.clear();
}

void D3D12TextureCache::GvHelperThread() {
  SetThreadDescription(GetCurrentThread(), L"GV Texture Helper");
  const ui::d3d12::D3D12Provider& provider =
      command_processor_.GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();
  std::unique_lock<std::mutex> lock(gv_helper_mutex_);
  for (;;) {
    gv_helper_wake_.wait(
        lock, [this] { return gv_helper_stop_ || !gv_helper_jobs_.empty(); });
    if (gv_helper_stop_) {
      return;
    }
    GvHelperJob job = std::move(gv_helper_jobs_.front());
    gv_helper_jobs_.pop_front();
    lock.unlock();
    if (job.free) {
      job.free.Reset();
      lock.lock();
      continue;
    }
    GvPooledResource made = {nullptr, D3D12_RESOURCE_STATE_COPY_DEST, 0};
    if (SUCCEEDED(device->CreateCommittedResource(
            &ui::d3d12::util::kHeapPropertiesDefault,
            provider.GetHeapFlagCreateNotZeroed(), &job.desc, made.state,
            nullptr, IID_PPV_ARGS(&made.resource)))) {
      made.bytes =
          device->GetResourceAllocationInfo(0, 1, &job.desc).SizeInBytes;
    }
    lock.lock();
    gv_helper_made_.emplace_back(job.pool_key, std::move(made));
    gv_helper_made_count_.fetch_add(1, std::memory_order_release);
  }
}

bool D3D12TextureCache::IsDecompressionNeeded(xenos::TextureFormat format,
                                              uint32_t width,
                                              uint32_t height,
                                              bool is_cube) const {
  DXGI_FORMAT dxgi_format_uncompressed =
      host_formats_[uint32_t(format)].dxgi_format_uncompressed;
  if (dxgi_format_uncompressed == DXGI_FORMAT_UNKNOWN) {
    return false;
  }
  if (is_cube && cvars::gv_decompress_cubes) {
    return true;
  }
  const FormatInfo* format_info = FormatInfo::Get(format);
  if (!(width & (format_info->block_width - 1)) &&
      !(height & (format_info->block_height - 1))) {
    return false;
  }
  // UnalignedBlockTexturesSupported is for block-compressed textures with the
  // block size of 4x4, but not for 2x1 (4:2:2) subsampled formats.
  if (format_info->block_width == 4 && format_info->block_height == 4 &&
      command_processor_.GetD3D12Provider()
          .AreUnalignedBlockTexturesSupported()) {
    return false;
  }
  return true;
}

TextureCache::LoadShaderIndex D3D12TextureCache::GetLoadShaderIndex(
    TextureKey key) const {
  const HostFormat& host_format = host_formats_[uint32_t(key.format)];
  if (key.signed_separate) {
    return host_format.load_shader_signed;
  }
  if (IsDecompressionNeeded(key.format, key.GetWidth(), key.GetHeight(),
                            key.dimension == xenos::DataDimension::kCube)) {
    return host_format.load_shader_decompress;
  }
  return host_format.load_shader;
}

bool D3D12TextureCache::IsSignedVersionSeparateForFormat(TextureKey key) const {
  const HostFormat& host_format = host_formats_[uint32_t(key.format)];
  return host_format.load_shader_signed != kLoadShaderIndexUnknown &&
         host_format.load_shader_signed != host_format.load_shader;
}

bool D3D12TextureCache::IsScaledResolveSupportedForFormat(
    TextureKey key) const {
  LoadShaderIndex load_shader = GetLoadShaderIndex(key);
  return load_shader != kLoadShaderIndexUnknown &&
         load_pipelines_scaled_[load_shader] != nullptr;
}

uint32_t D3D12TextureCache::GetHostFormatSwizzle(TextureKey key) const {
  // return host_formats_[uint32_t(key.format)].swizzle;
  return xenos_swizzle_for_format[uint32_t(key.format)];
}

uint32_t D3D12TextureCache::GetMaxHostTextureWidthHeight(
    xenos::DataDimension dimension) const {
  switch (dimension) {
    case xenos::DataDimension::k1D:
    case xenos::DataDimension::k2DOrStacked:
      // 1D and 2D are emulated as 2D arrays.
      return D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    case xenos::DataDimension::k3D:
      return D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION;
    case xenos::DataDimension::kCube:
      return D3D12_REQ_TEXTURECUBE_DIMENSION;
    default:
      assert_unhandled_case(dimension);
      return 0;
  }
}

uint32_t D3D12TextureCache::GetMaxHostTextureDepthOrArraySize(
    xenos::DataDimension dimension) const {
  switch (dimension) {
    case xenos::DataDimension::k1D:
    case xenos::DataDimension::k2DOrStacked:
      // 1D and 2D are emulated as 2D arrays.
      return D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION;
    case xenos::DataDimension::k3D:
      return D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION;
    case xenos::DataDimension::kCube:
      return D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION / 6 * 6;
    default:
      assert_unhandled_case(dimension);
      return 0;
  }
}

std::unique_ptr<TextureCache::Texture> D3D12TextureCache::CreateTexture(
    TextureKey key) {
  D3D12_RESOURCE_DESC desc;
  desc.Format = GetDXGIResourceFormat(key);
  if (desc.Format == DXGI_FORMAT_UNKNOWN) {
    unsupported_format_features_used_[uint32_t(key.format)] |=
        kUnsupportedResourceBit;
    return nullptr;
  }
  if (key.dimension == xenos::DataDimension::k3D) {
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  } else {
    // 1D textures are treated as 2D for simplicity.
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  }
  desc.Alignment = 0;
  desc.Width = key.GetWidth();
  desc.Height = key.GetHeight();
  if (key.scaled_resolve) {
    desc.Width *= draw_resolution_scale_x();
    desc.Height *= draw_resolution_scale_y();
  }
  desc.DepthOrArraySize = key.GetDepthOrArraySize();
  desc.MipLevels = key.mip_max_level + 1;
  desc.SampleDesc.Count = 1;
  desc.SampleDesc.Quality = 0;
  desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  // Untiling through a buffer instead of using unordered access because copying
  // is not done that often.
  desc.Flags = D3D12_RESOURCE_FLAG_NONE;
  const ui::d3d12::D3D12Provider& provider =
      command_processor_.GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();
  // Assuming untiling will be the next operation.
  D3D12_RESOURCE_STATES resource_state = D3D12_RESOURCE_STATE_COPY_DEST;
  Microsoft::WRL::ComPtr<ID3D12Resource> resource;
  // Game Vault: one of the same kind from a destroyed texture, if there is one (its last use has finished on the GPU,
  // or it would not have been destroyed). It comes in the state it was left in; loading moves it on from there.
  const uint64_t gv_pool_key = GvPoolKey(desc);
  GvPooledResource gv_pooled;
  if (cvars::gv_texture_reuse_mb > 0 && GvPoolTake(gv_pool_key, gv_pooled)) {
    xe::gv_perf::tex_reused.fetch_add(1, std::memory_order_relaxed);
    auto* gv_texture = new D3D12Texture(*this, key, gv_pooled.resource.Get(), gv_pooled.state, true, gv_pooled.bytes);
    gv_texture->GvSetPoolKey(gv_pool_key, gv_pooled.place);
    return std::unique_ptr<Texture>(gv_texture);
  }
  uint64_t& gv_bytes = gv_kind_bytes_[gv_pool_key];
  if (cvars::gv_texture_blocks) {
    if (!gv_bytes) {
      const D3D12_RESOURCE_ALLOCATION_INFO gv_info =
          device->GetResourceAllocationInfo(0, 1, &desc);
      if (gv_info.SizeInBytes != UINT64_MAX &&
          gv_info.Alignment <= (UINT64_C(1) << GvBlock::kUnitLog2)) {
        gv_bytes = gv_info.SizeInBytes;
      }
    }
    if (const uint32_t place = GvPlaceTake(gv_bytes)) {
      if (SUCCEEDED(device->CreatePlacedResource(
              gv_blocks_[(place >> 16) - 1].heap.Get(),
              uint64_t(place & 0xFFFF) << GvBlock::kUnitLog2, &desc,
              resource_state, nullptr, IID_PPV_ARGS(&resource)))) {
        // Another texture may have been there before.
        command_processor_.PushAliasingBarrier(nullptr, resource.Get());
        auto* gv_placed = new D3D12Texture(*this, key, resource.Get(),
                                           resource_state, true, gv_bytes);
        gv_placed->GvSetPoolKey(gv_pool_key, place);
        return std::unique_ptr<Texture>(gv_placed);
      }
      GvPlaceGive(place, gv_bytes);
    }
  }
  if (FAILED(device->CreateCommittedResource(
          &ui::d3d12::util::kHeapPropertiesDefault,
          provider.GetHeapFlagCreateNotZeroed(), &desc, resource_state, nullptr,
          IID_PPV_ARGS(&resource)))) {
    return nullptr;
  }
  auto* gv_new_texture = new D3D12Texture(*this, key, resource.Get(), resource_state, true, gv_bytes);
  if (gv_bytes && cvars::gv_texture_reuse_mb > 0 && cvars::gv_texture_helper && gv_bytes <= (8u << 20) &&
      gv_pool_bytes_ + gv_bytes * (gv_helper_making_.size() + 1) <= (uint64_t(cvars::gv_texture_reuse_mb) << 20) &&
      gv_helper_making_.insert(gv_pool_key).second) {
    // Not the first of its kind: have the next one ready.
    GvHelperAdd({nullptr, gv_pool_key, desc});
  }
  gv_bytes = gv_new_texture->GetHostMemoryUsage();
  gv_new_texture->GvSetPoolKey(gv_pool_key);
  return std::unique_ptr<Texture>(gv_new_texture);
}

bool D3D12TextureCache::LoadTextureDataFromResidentMemoryImpl(Texture& texture,
                                                              bool load_base,
                                                              bool load_mips) {
  xe::gv_perf::Scope gv_scope(xe::gv_perf::texture_load);
  xe::spartan::GpuPhaseScope spartan_phase(xe::spartan::GpuPhase::kTexture);
  D3D12Texture& d3d12_texture = static_cast<D3D12Texture&>(texture);
  TextureKey texture_key = d3d12_texture.key();

  DeferredCommandList& command_list =
      command_processor_.GetDeferredCommandList();
  ID3D12Device* device = command_processor_.GetD3D12Provider().GetDevice();

  // Get the pipeline.
  LoadShaderIndex load_shader = GetLoadShaderIndex(texture_key);
  if (load_shader == kLoadShaderIndexUnknown) {
    return false;
  }
  bool texture_resolution_scaled = texture_key.scaled_resolve;
  ID3D12PipelineState* pipeline =
      texture_resolution_scaled ? load_pipelines_scaled_[load_shader].Get()
                                : load_pipelines_[load_shader].Get();
  if (pipeline == nullptr) {
    return false;
  }
  const LoadShaderInfo& load_shader_info = GetLoadShaderInfo(load_shader);

  // Get the guest layout.
  const texture_util::TextureGuestLayout& guest_layout =
      d3d12_texture.guest_layout();
  xenos::DataDimension dimension = texture_key.dimension;
  // Whether the host texture is 3D (determines depth vs array layer layout).
  bool is_3d = dimension == xenos::DataDimension::k3D;
  // Whether to use 3D tiling when reading from guest memory.
  // For 3D-as-2D wrappers, the host texture is 2D but we need 3D tiling.
  bool is_3d_tiling = is_3d || d3d12_texture.force_load_3d_tiling();
  uint32_t width = texture_key.GetWidth();
  uint32_t height = texture_key.GetHeight();
  uint32_t depth_or_array_size = texture_key.GetDepthOrArraySize();
  uint32_t depth = is_3d ? depth_or_array_size : 1;
  uint32_t array_size = is_3d ? 1 : depth_or_array_size;
  xenos::TextureFormat guest_format = texture_key.format;
  const FormatInfo* guest_format_info = FormatInfo::Get(guest_format);
  uint32_t block_width = guest_format_info->block_width;
  uint32_t block_height = guest_format_info->block_height;
  uint32_t bytes_per_block = guest_format_info->bytes_per_block();
  uint32_t level_first = load_base ? 0 : 1;
  uint32_t level_last = load_mips ? texture_key.mip_max_level : 0;
  assert_true(level_first <= level_last);
  uint32_t level_packed = guest_layout.packed_level;
  uint32_t level_stored_first = std::min(level_first, level_packed);
  uint32_t level_stored_last = std::min(level_last, level_packed);
  uint32_t texture_resolution_scale_x =
      texture_resolution_scaled ? draw_resolution_scale_x() : 1;
  uint32_t texture_resolution_scale_y =
      texture_resolution_scaled ? draw_resolution_scale_y() : 1;

  // The loop counter can mean two things depending on whether the packed mip
  // tail is stored as mip 0, because in this case, it would be ambiguous since
  // both the base and the mips would be on "level 0", but stored in separate
  // places.
  uint32_t loop_level_first, loop_level_last;
  if (level_packed == 0) {
    // Packed mip tail is the level 0 - may need to load mip tails for the base,
    // the mips, or both.
    // Loop iteration 0 - base packed mip tail.
    // Loop iteration 1 - mips packed mip tail.
    loop_level_first = uint32_t(level_first != 0);
    loop_level_last = uint32_t(level_last != 0);
  } else {
    // Packed mip tail is not the level 0.
    // Loop iteration is the actual level being loaded.
    loop_level_first = level_stored_first;
    loop_level_last = level_stored_last;
  }

  // Get the host layout and the buffer.
  bool host_block_compressed =
      host_formats_[uint32_t(guest_format)].is_block_compressed &&
      !IsDecompressionNeeded(guest_format, width, height,
                             dimension == xenos::DataDimension::kCube);
  uint32_t host_block_width = host_block_compressed ? block_width : 1;
  uint32_t host_block_height = host_block_compressed ? block_height : 1;
  uint32_t host_x_blocks_per_thread =
      UINT32_C(1) << load_shader_info.guest_x_blocks_per_thread_log2;
  if (!host_block_compressed) {
    // Decompressing guest blocks.
    host_x_blocks_per_thread *= block_width;
  }
  UINT64 copy_buffer_size = 0;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT host_slice_layout_base;
  UINT64 host_slice_size_base;
  // Indexing is the same as for guest stored mips:
  // 1...min(level_last, level_packed) if level_packed is not 0, or only 0 if
  // level_packed == 0.
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT
  host_slice_layouts_mips[xenos::kTextureMaxMips];
  UINT64 host_slice_sizes_mips[xenos::kTextureMaxMips];
  // Using custom calculations instead of GetCopyableFootprints because
  // shaders may unconditionally copy multiple blocks along X per thread for
  // simplicity, to make sure all rows (also including the last one -
  // GetCopyableFootprints aligns row offsets, but not the total size) are
  // properly padded to the number of blocks copied in an invocation without
  // implicit assumptions about D3D12_TEXTURE_DATA_PITCH_ALIGNMENT.
  DXGI_FORMAT host_copy_format =
      GetDXGIResourceFormat(guest_format, width, height,
                            dimension == xenos::DataDimension::kCube);
  for (uint32_t loop_level = loop_level_first; loop_level <= loop_level_last;
       ++loop_level) {
    bool is_base = loop_level == 0;
    uint32_t level = (level_packed == 0) ? 0 : loop_level;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT& level_host_slice_layout =
        is_base ? host_slice_layout_base : host_slice_layouts_mips[level];
    level_host_slice_layout.Offset = copy_buffer_size;
    level_host_slice_layout.Footprint.Format = host_copy_format;
    if (level == level_packed) {
      // Loading the packed tail for the base or the mips - load the whole tail
      // to copy regions out of it.
      const texture_util::TextureGuestLayout::Level& guest_layout_packed =
          is_base ? guest_layout.base : guest_layout.mips[level];
      level_host_slice_layout.Footprint.Width =
          guest_layout_packed.x_extent_blocks * block_width;
      level_host_slice_layout.Footprint.Height =
          guest_layout_packed.y_extent_blocks * block_height;
      level_host_slice_layout.Footprint.Depth = guest_layout_packed.z_extent;
    } else {
      level_host_slice_layout.Footprint.Width =
          std::max(width >> level, uint32_t(1));
      level_host_slice_layout.Footprint.Height =
          std::max(height >> level, uint32_t(1));
      level_host_slice_layout.Footprint.Depth =
          std::max(depth >> level, uint32_t(1));
    }
    level_host_slice_layout.Footprint.Width = xe::round_up(
        level_host_slice_layout.Footprint.Width * texture_resolution_scale_x,
        UINT(host_block_width));
    level_host_slice_layout.Footprint.Height = xe::round_up(
        level_host_slice_layout.Footprint.Height * texture_resolution_scale_y,
        UINT(host_block_height));
    level_host_slice_layout.Footprint.RowPitch = xe::align(
        xe::round_up(level_host_slice_layout.Footprint.Width / host_block_width,
                     host_x_blocks_per_thread) *
            load_shader_info.bytes_per_host_block,
        uint32_t(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
    UINT64 level_host_slice_size = xe::align(
        UINT64(level_host_slice_layout.Footprint.RowPitch) *
            (level_host_slice_layout.Footprint.Height / host_block_height) *
            level_host_slice_layout.Footprint.Depth,
        UINT64(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT));
    (is_base ? host_slice_size_base : host_slice_sizes_mips[level]) =
        level_host_slice_size;
    copy_buffer_size += level_host_slice_size * array_size;
  }
  D3D12_RESOURCE_STATES copy_buffer_state =
      D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  ID3D12Resource* copy_buffer = command_processor_.RequestScratchGPUBuffer(
      uint32_t(copy_buffer_size), copy_buffer_state);
  if (copy_buffer == nullptr) {
    return false;
  }

  command_processor_.SetExternalPipeline(pipeline);
  command_list.D3DSetComputeRootSignature(load_root_signature_.Get());
  command_list.D3DSetComputeRootUnorderedAccessView(
      2, copy_buffer->GetGPUVirtualAddress());
  // Set up the unscaled source binding (scaled may have the base and the mips
  // in different buffer resources).
  if (!texture_resolution_scaled) {
    D3D12SharedMemory& d3d12_shared_memory =
        static_cast<D3D12SharedMemory&>(shared_memory());
    d3d12_shared_memory.UseForReading();
    command_list.D3DSetComputeRootShaderResourceView(
        1, d3d12_shared_memory.GetGPUAddress());
  }

  // Submit the copy buffer population commands.

  auto& cbuffer_pool = command_processor_.GetConstantBufferPool();
  LoadConstants load_constants;
  // 3 bits for each.
  assert_true(texture_resolution_scale_x <= 7);
  assert_true(texture_resolution_scale_y <= 7);
  load_constants.is_tiled_3d_endian_scale =
      uint32_t(texture_key.tiled) | (uint32_t(is_3d_tiling) << 1) |
      (uint32_t(texture_key.endianness) << 2) |
      (texture_resolution_scale_x << 4) | (texture_resolution_scale_y << 7);

  // The loop is slices within levels because the base and the levels may need
  // different portions of the scaled resolve virtual address space to be
  // available through buffers, and to create a descriptor, the buffer start
  // address is required - which may be different for base and mips.
  bool scaled_mips_source_set_up = false;
  uint32_t guest_x_blocks_per_group_log2 =
      load_shader_info.GetGuestXBlocksPerGroupLog2();
  for (uint32_t loop_level = loop_level_first; loop_level <= loop_level_last;
       ++loop_level) {
    bool is_base = loop_level == 0;
    uint32_t level = (level_packed == 0) ? 0 : loop_level;

    uint32_t guest_address =
        (is_base ? texture_key.base_page : texture_key.mip_page) << 12;

    // Set up the base or mips source, also making it accessible if loading from
    // scaled resolve memory.
    if (texture_resolution_scaled && (is_base || !scaled_mips_source_set_up)) {
      uint32_t guest_size_unscaled = is_base ? d3d12_texture.GetGuestBaseSize()
                                             : d3d12_texture.GetGuestMipsSize();
      if (!MakeScaledResolveRangeCurrent(guest_address, guest_size_unscaled,
                                         4)) {
        command_processor_.ReleaseScratchGPUBuffer(copy_buffer,
                                                   copy_buffer_state);
        return false;
      }
      TransitionCurrentScaledResolveRange(
          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      command_list.D3DSetComputeRootShaderResourceView(
          1, GetCurrentScaledResolveRangeGPUAddress());
      if (!is_base) {
        scaled_mips_source_set_up = true;
      }
    }

    if (texture_resolution_scaled) {
      // Offset already applied in the buffer because more than 512 MB can't be
      // directly addresses as R32 on some hardware (above
      // 2^D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP).
      load_constants.guest_offset = 0;
    } else {
      load_constants.guest_offset = guest_address;
    }
    if (!is_base) {
      load_constants.guest_offset +=
          guest_layout.mip_offsets_bytes[level] *
          (texture_resolution_scale_x * texture_resolution_scale_y);
    }
    const texture_util::TextureGuestLayout::Level& level_guest_layout =
        is_base ? guest_layout.base : guest_layout.mips[level];
    load_constants.guest_pitch_aligned =
        level_guest_layout.row_pitch_bytes / bytes_per_block;
    load_constants.guest_z_stride_block_rows_aligned =
        level_guest_layout.z_slice_stride_block_rows;
    assert_true(dimension != xenos::DataDimension::k3D ||
                !(load_constants.guest_z_stride_block_rows_aligned &
                  (xenos::kTextureTileWidthHeight - 1)));

    uint32_t level_width, level_height, level_depth;
    if (level == level_packed) {
      // This is the packed mip tail, containing not only the specified level,
      // but also other levels at different offsets - load the entire needed
      // extents.
      level_width = level_guest_layout.x_extent_blocks * block_width;
      level_height = level_guest_layout.y_extent_blocks * block_height;
      level_depth = level_guest_layout.z_extent;
    } else {
      level_width = std::max(width >> level, uint32_t(1));
      level_height = std::max(height >> level, uint32_t(1));
      level_depth = std::max(depth >> level, uint32_t(1));
    }
    load_constants.size_blocks[0] = (level_width + (block_width - 1)) /
                                    block_width * texture_resolution_scale_x;
    load_constants.size_blocks[1] = (level_height + (block_height - 1)) /
                                    block_height * texture_resolution_scale_y;
    load_constants.size_blocks[2] = level_depth;
    load_constants.height_texels = level_height;

    uint32_t group_count_x =
        (load_constants.size_blocks[0] +
         ((UINT32_C(1) << guest_x_blocks_per_group_log2) - 1)) >>
        guest_x_blocks_per_group_log2;
    uint32_t group_count_y =
        (load_constants.size_blocks[1] +
         ((UINT32_C(1) << kLoadGuestYBlocksPerGroupLog2) - 1)) >>
        kLoadGuestYBlocksPerGroupLog2;

    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& level_host_slice_layout =
        is_base ? host_slice_layout_base : host_slice_layouts_mips[level];
    uint32_t host_slice_size =
        uint32_t(is_base ? host_slice_size_base : host_slice_sizes_mips[level]);
    load_constants.host_offset = uint32_t(level_host_slice_layout.Offset);
    load_constants.host_pitch = level_host_slice_layout.Footprint.RowPitch;

    command_list.D3DSetComputeRoot32BitConstants(
        0, sizeof(load_constants) / sizeof(uint32_t), &load_constants, 0);

    uint32_t level_array_slice_stride_bytes_scaled =
        level_guest_layout.array_slice_stride_bytes *
        (texture_resolution_scale_x * texture_resolution_scale_y);
    for (uint32_t slice = 0; slice < array_size; ++slice) {
      if (slice != 0) {
        command_list.D3DSetComputeRoot32BitConstants(
            0, sizeof(load_constants.guest_offset) / sizeof(uint32_t),
            &load_constants.guest_offset,
            offsetof(LoadConstants, guest_offset) / sizeof(uint32_t));
        command_list.D3DSetComputeRoot32BitConstants(
            0, sizeof(load_constants.host_offset) / sizeof(uint32_t),
            &load_constants.host_offset,
            offsetof(LoadConstants, host_offset) / sizeof(uint32_t));
      }
      assert_true(copy_buffer_state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      command_processor_.SubmitBarriers();
      command_list.D3DDispatch(group_count_x, group_count_y,
                               load_constants.size_blocks[2]);
      load_constants.guest_offset += level_array_slice_stride_bytes_scaled;
      load_constants.host_offset += host_slice_size;
    }
  }

  // Update LRU caching because the texture will be used by the command list.
  d3d12_texture.MarkAsUsed();

  // Submit copying from the copy buffer to the host texture.
  ID3D12Resource* texture_resource = d3d12_texture.resource();
  command_processor_.PushTransitionBarrier(
      texture_resource,
      d3d12_texture.SetResourceState(D3D12_RESOURCE_STATE_COPY_DEST),
      D3D12_RESOURCE_STATE_COPY_DEST);
  command_processor_.PushTransitionBarrier(copy_buffer, copy_buffer_state,
                                           D3D12_RESOURCE_STATE_COPY_SOURCE);
  copy_buffer_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
  command_processor_.SubmitBarriers();
  uint32_t texture_level_count = texture_key.mip_max_level + 1;
  D3D12_TEXTURE_COPY_LOCATION location_source, location_dest;
  location_source.pResource = copy_buffer;
  location_source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  location_dest.pResource = texture_resource;
  location_dest.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  for (uint32_t level = level_first; level <= level_last; ++level) {
    uint32_t guest_level = std::min(level, level_packed);
    location_source.PlacedFootprint =
        level ? host_slice_layouts_mips[guest_level] : host_slice_layout_base;
    location_dest.SubresourceIndex = level;
    UINT64 host_slice_size =
        level ? host_slice_sizes_mips[guest_level] : host_slice_size_base;
    D3D12_BOX source_box;
    const D3D12_BOX* source_box_ptr;
    if (level >= level_packed) {
      uint32_t level_offset_blocks_x, level_offset_blocks_y, level_offset_z;
      texture_util::GetPackedMipOffset(width, height, depth, guest_format,
                                       level, level_offset_blocks_x,
                                       level_offset_blocks_y, level_offset_z);
      source_box.left =
          level_offset_blocks_x * block_width * texture_resolution_scale_x;
      source_box.top =
          level_offset_blocks_y * block_height * texture_resolution_scale_y;
      source_box.front = level_offset_z;
      source_box.right =
          source_box.left +
          xe::align(std::max((width * texture_resolution_scale_x) >> level,
                             uint32_t(1)),
                    host_block_width);
      source_box.bottom =
          source_box.top +
          xe::align(std::max((height * texture_resolution_scale_y) >> level,
                             uint32_t(1)),
                    host_block_height);
      source_box.back =
          source_box.front + std::max(depth >> level, uint32_t(1));
      source_box_ptr = &source_box;
    } else {
      // Non-packed level: copy the whole footprint. The footprint is sized as
      // the guest mip reduced then scaled, while the host mip subresource is
      // the base scaled then reduced, so for the deepest mips of scaled
      // textures the footprint can be a row or column larger. Compressed dests
      // round up to the block and absorb it. For uncompressed dests clamp the
      // copy to the exact subresource with an explicit source box to avoid
      // overrunning. Clamp per axis to min(footprint, subresource) since a
      // non-power-of-two axis can be smaller than the subresource while another
      // axis is larger, and the box must not exceed the source footprint
      // either.
      source_box_ptr = nullptr;
      if (!host_block_compressed) {
        const D3D12_SUBRESOURCE_FOOTPRINT& footprint =
            location_source.PlacedFootprint.Footprint;
        uint32_t dst_width = std::max(
            (width * texture_resolution_scale_x) >> level, uint32_t(1));
        uint32_t dst_height = std::max(
            (height * texture_resolution_scale_y) >> level, uint32_t(1));
        uint32_t dst_depth = std::max(depth >> level, uint32_t(1));
        if (footprint.Width > dst_width || footprint.Height > dst_height ||
            footprint.Depth > dst_depth) {
          source_box.left = 0;
          source_box.top = 0;
          source_box.front = 0;
          source_box.right = std::min(footprint.Width, dst_width);
          source_box.bottom = std::min(footprint.Height, dst_height);
          source_box.back = std::min(footprint.Depth, dst_depth);
          source_box_ptr = &source_box;
        }
      }
    }
    for (uint32_t slice = 0; slice < array_size; ++slice) {
      command_list.D3DCopyTextureRegion(&location_dest, 0, 0, 0,
                                        &location_source, source_box_ptr);
      location_dest.SubresourceIndex += texture_level_count;
      location_source.PlacedFootprint.Offset += host_slice_size;
    }
  }

  command_processor_.ReleaseScratchGPUBuffer(copy_buffer, copy_buffer_state);

  return true;
}

void D3D12TextureCache::UpdateTextureBindingsImpl(
    uint32_t fetch_constant_mask) {
  uint32_t bindings_remaining = fetch_constant_mask;
  uint32_t binding_index;
  while (xe::bit_scan_forward(bindings_remaining, &binding_index)) {
    bindings_remaining &= ~(UINT32_C(1) << binding_index);
    D3D12TextureBinding& d3d12_binding = d3d12_texture_bindings_[binding_index];
    d3d12_binding.Reset();
    const TextureBinding* binding = GetValidTextureBinding(binding_index);
    if (!binding) {
      continue;
    }
    if (IsSignedVersionSeparateForFormat(binding->key)) {
      if (binding->texture &&
          texture_util::IsAnySignNotSigned(binding->swizzled_signs)) {
        d3d12_binding.descriptor_index = FindOrCreateTextureDescriptor(
            *static_cast<D3D12Texture*>(binding->texture),
            binding->key.dimension, false, binding->host_swizzle);
      }
      if (binding->texture_signed &&
          texture_util::IsAnySignSigned(binding->swizzled_signs)) {
        d3d12_binding.descriptor_index_signed = FindOrCreateTextureDescriptor(
            *static_cast<D3D12Texture*>(binding->texture_signed),
            binding->key.dimension, true, binding->host_swizzle);
      }
    } else {
      D3D12Texture* texture = static_cast<D3D12Texture*>(binding->texture);
      if (texture) {
        if (texture_util::IsAnySignNotSigned(binding->swizzled_signs)) {
          d3d12_binding.descriptor_index = FindOrCreateTextureDescriptor(
              *texture, binding->key.dimension, false, binding->host_swizzle);
        }
        if (texture_util::IsAnySignSigned(binding->swizzled_signs)) {
          d3d12_binding.descriptor_index_signed = FindOrCreateTextureDescriptor(
              *texture, binding->key.dimension, true, binding->host_swizzle);
        }
      }
    }
  }
}

ID3D12Resource* D3D12TextureCache::D3D12Texture::GetOrCreate3DAs2DResource(
    D3D12_RESOURCE_STATES end_state) {
  if (!cvars::gpu_3d_to_2d_texture) {
    return nullptr;
  }

  auto& d3d12_cache = static_cast<D3D12TextureCache&>(texture_cache());

  // If cached, transition and return.
  if (texture_3d_as_2d_) {
    d3d12_cache.command_processor_.PushTransitionBarrier(
        texture_3d_as_2d_->resource(),
        texture_3d_as_2d_->SetResourceState(end_state), end_state);
    return texture_3d_as_2d_->resource();
  }

  const ui::d3d12::D3D12Provider& provider =
      d3d12_cache.command_processor_.GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();

  // Build the 2D resource desc from scratch rather than copying from the 3D
  // resource's GetDesc(), as inherited internal state can cause issues with
  // VKD3D (D3D12 over Vulkan translation used by Wine).
  D3D12_RESOURCE_DESC desc = {};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = key().GetWidth();
  desc.Height = key().GetHeight();
  if (key().scaled_resolve) {
    desc.Width *= d3d12_cache.draw_resolution_scale_x();
    desc.Height *= d3d12_cache.draw_resolution_scale_y();
  }
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.Format = d3d12_cache.GetDXGIResourceFormat(key());
  if (desc.Format == DXGI_FORMAT_UNKNOWN) {
    return nullptr;
  }
  desc.SampleDesc.Count = 1;
  desc.SampleDesc.Quality = 0;
  desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  desc.Flags = D3D12_RESOURCE_FLAG_NONE;

  D3D12_RESOURCE_STATES initial_state = D3D12_RESOURCE_STATE_COPY_DEST;
  Microsoft::WRL::ComPtr<ID3D12Resource> resource_2d;

  if (FAILED(device->CreateCommittedResource(
          &ui::d3d12::util::kHeapPropertiesDefault,
          provider.GetHeapFlagCreateNotZeroed(), &desc, initial_state, nullptr,
          IID_PPV_ARGS(&resource_2d)))) {
    XELOGE("D3D12Texture: Failed to create 3D-as-2D resource");
    return nullptr;
  }

  // Create a modified key for the 2D wrapper with depth=1 and mip_max_level=0.
  // Keep dimension as k3D so guest layout uses 3D tiling math to correctly
  // read slice 0 from the 3D-tiled guest memory.
  TextureKey key_2d = key();
  key_2d.depth_or_array_size_minus_1 = 0;
  key_2d.mip_max_level = 0;

  texture_3d_as_2d_.reset(new D3D12Texture(
      d3d12_cache, key_2d, resource_2d.Get(), initial_state, false));

  if (!d3d12_cache.LoadTextureData(*texture_3d_as_2d_)) {
    XELOGE("D3D12Texture: Failed to load 3D-as-2D texture data");
    texture_3d_as_2d_.reset();
    return nullptr;
  }

  // Transition to requested state.
  d3d12_cache.command_processor_.PushTransitionBarrier(
      texture_3d_as_2d_->resource(),
      texture_3d_as_2d_->SetResourceState(end_state), end_state);

  return texture_3d_as_2d_->resource();
}

uint32_t D3D12TextureCache::FindOrCreateTextureDescriptor(
    D3D12Texture& texture, xenos::DataDimension dimension, bool is_signed,
    uint32_t host_swizzle) {
  D3D12Texture::SRVDescriptorKey descriptor_key;
  descriptor_key.key = 0;
  descriptor_key.is_signed = uint32_t(is_signed);
  descriptor_key.host_swizzle = host_swizzle;
  descriptor_key.dimension = uint32_t(dimension);

  // Try to find an existing descriptor.
  uint32_t existing_descriptor_index =
      texture.GetSRVDescriptorIndex(descriptor_key);
  if (existing_descriptor_index != UINT32_MAX) {
    return existing_descriptor_index;
  }

  TextureKey texture_key = texture.key();

  // Create a new bindless or cached descriptor if supported.
  D3D12_SHADER_RESOURCE_VIEW_DESC desc = {};  // Zero out struct

  if (IsSignedVersionSeparateForFormat(texture_key) &&
      texture_key.signed_separate != uint32_t(is_signed)) {
    // Not the version with the needed signedness.
    return UINT32_MAX;
  }
  xenos::TextureFormat format = texture_key.format;
  if (is_signed) {
    // Not supporting signed compressed textures - hopefully DXN and DXT5A are
    // not used as signed.
    desc.Format = host_formats_[uint32_t(format)].dxgi_format_signed;
  } else {
    desc.Format = GetDXGIUnormFormat(texture_key);
  }
  if (desc.Format == DXGI_FORMAT_UNKNOWN) {
    unsupported_format_features_used_[uint32_t(format)] |=
        is_signed ? kUnsupportedSnormBit : kUnsupportedUnormBit;
    return UINT32_MAX;
  }

  uint32_t mip_levels = texture_key.mip_max_level + 1;
  ID3D12Resource* resource_for_view = texture.resource();

  if (dimension == xenos::DataDimension::k3D) {
    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    desc.Texture3D.MostDetailedMip = 0;
    desc.Texture3D.MipLevels = mip_levels;
    desc.Texture3D.ResourceMinLODClamp = 0.0f;
  } else if (dimension == xenos::DataDimension::kCube) {
    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    desc.TextureCube.MostDetailedMip = 0;
    desc.TextureCube.MipLevels = mip_levels;
    desc.TextureCube.ResourceMinLODClamp = 0.0f;
  } else {
    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    if (texture_key.dimension == xenos::DataDimension::k3D) {
      resource_for_view = texture.GetOrCreate3DAs2DResource(
          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      if (!resource_for_view) {
        return UINT32_MAX;
      }

      // Configure SRV for the new 2D resource
      desc.Texture2DArray.MostDetailedMip = 0;
      desc.Texture2DArray.MipLevels = 1;
      desc.Texture2DArray.FirstArraySlice = 0;
      desc.Texture2DArray.ArraySize = 1;
      desc.Texture2DArray.PlaneSlice = 0;
      desc.Texture2DArray.ResourceMinLODClamp = 0.0f;
    } else {
      // Standard behavior
      desc.Texture2DArray.MostDetailedMip = 0;
      desc.Texture2DArray.MipLevels = mip_levels;
      desc.Texture2DArray.FirstArraySlice = 0;
      desc.Texture2DArray.ArraySize = texture_key.GetDepthOrArraySize();
      desc.Texture2DArray.PlaneSlice = 0;
      desc.Texture2DArray.ResourceMinLODClamp = 0.0f;
    }
  }
  desc.Shader4ComponentMapping =
      host_swizzle |
      D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES;

  ID3D12Device* device = command_processor_.GetD3D12Provider().GetDevice();
  uint32_t descriptor_index;
  if (bindless_resources_used_) {
    descriptor_index =
        command_processor_.RequestPersistentViewBindlessDescriptor();
    if (descriptor_index == UINT32_MAX) {
      XELOGE(
          "Failed to create a texture descriptor - no free bindless view "
          "descriptors");
      return UINT32_MAX;
    }
  } else {
    if (!srv_descriptor_cache_free_.empty()) {
      descriptor_index = srv_descriptor_cache_free_.back();
      srv_descriptor_cache_free_.pop_back();
    } else {
      // Allocated + 1 (including the descriptor that is being added), rounded
      // up to kSRVDescriptorCachePageSize, (allocated + 1 + size - 1).
      uint32_t cache_pages_needed =
          (srv_descriptor_cache_allocated_ + kSRVDescriptorCachePageSize) /
          kSRVDescriptorCachePageSize;
      if (srv_descriptor_cache_.size() < cache_pages_needed) {
        D3D12_DESCRIPTOR_HEAP_DESC cache_heap_desc;
        cache_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        cache_heap_desc.NumDescriptors = kSRVDescriptorCachePageSize;
        cache_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        cache_heap_desc.NodeMask = 0;
        while (srv_descriptor_cache_.size() < cache_pages_needed) {
          Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> cache_heap;
          if (FAILED(device->CreateDescriptorHeap(&cache_heap_desc,
                                                  IID_PPV_ARGS(&cache_heap)))) {
            XELOGE(
                "D3D12TextureCache: Failed to create a texture descriptor - "
                "couldn't create a descriptor cache heap");
            return UINT32_MAX;
          }
          srv_descriptor_cache_.emplace_back(cache_heap.Get());
        }
      }
      descriptor_index = srv_descriptor_cache_allocated_++;
    }
  }
  device->CreateShaderResourceView(
      resource_for_view, &desc,
      GetTextureDescriptorCPUHandle(descriptor_index));
  texture.AddSRVDescriptorIndex(descriptor_key, descriptor_index);
  return descriptor_index;
}

void D3D12TextureCache::ReleaseTextureDescriptor(uint32_t descriptor_index) {
  if (bindless_resources_used_) {
    command_processor_.ReleaseViewBindlessDescriptorImmediately(
        descriptor_index);
  } else {
    srv_descriptor_cache_free_.push_back(descriptor_index);
  }
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12TextureCache::GetTextureDescriptorCPUHandle(
    uint32_t descriptor_index) const {
  const ui::d3d12::D3D12Provider& provider =
      command_processor_.GetD3D12Provider();
  if (bindless_resources_used_) {
    return provider.OffsetViewDescriptor(
        command_processor_.GetViewBindlessHeapCPUStart(), descriptor_index);
  }
  D3D12_CPU_DESCRIPTOR_HANDLE heap_start =
      srv_descriptor_cache_[descriptor_index / kSRVDescriptorCachePageSize]
          .heap_start();
  uint32_t heap_offset = descriptor_index % kSRVDescriptorCachePageSize;
  return provider.OffsetViewDescriptor(heap_start, heap_offset);
}

xenos::ClampMode D3D12TextureCache::NormalizeClampMode(
    xenos::ClampMode clamp_mode) const {
  if (clamp_mode == xenos::ClampMode::kClampToHalfway) {
    // No GL_CLAMP (clamp to half edge, half border) equivalent in Direct3D 12,
    // but there's no Direct3D 9 equivalent anyway, and too weird to be suitable
    // for intentional real usage.
    return xenos::ClampMode::kClampToEdge;
  }
  if (clamp_mode == xenos::ClampMode::kMirrorClampToHalfway ||
      clamp_mode == xenos::ClampMode::kMirrorClampToBorder) {
    // No Direct3D 12 equivalents.
    return xenos::ClampMode::kMirrorClampToEdge;
  }
  return clamp_mode;
}

}  // namespace d3d12
}  // namespace gpu
}  // namespace xe
