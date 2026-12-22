/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2019 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/d3d12/deferred_command_list.h"

#include <algorithm>

#include "xenia/base/assert.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/profiling.h"
#include "xenia/gpu/d3d12/d3d12_command_processor.h"
#include "xenia/gpu/gpu_flags.h"

#include "xenia/base/gv_perf.h"
#include "xenia/base/memory.h"
#include "xenia/gpu/shared_memory.h"

namespace xe {
namespace gpu {
namespace d3d12 {

GvCrumbs gv_crumbs;

// Game Vault (gv_gpu_crumbs): which draw or dispatch the GPU started last and finished last, and the ones around them
void GvCrumbsDump(const char* why) {
  if (!gv_crumbs.cpu) return;
  static bool done = false;
  if (done) return;
  done = true;
  const uint32_t started = gv_crumbs.cpu[0], finished = gv_crumbs.cpu[1];
  XELOGE("Game Vault: GPU crumbs ({}): last started {}, last finished {}, recorded {}", why, started, finished,
         gv_crumbs.next);
  static const char* const kKinds[] = {"?", "draw", "indexed draw", "dispatch"};
  const uint32_t from = finished > 6 ? finished - 6 : 1;
  const uint32_t to = std::max(started, finished) + 4;
  for (uint32_t id = from; id <= to && id <= gv_crumbs.next; ++id) {
    const GvCrumbs::Op& op = gv_crumbs.ring[id % GvCrumbs::kRing];
    if (op.id != id) continue;
    const char* state = id <= finished ? "done" : (id <= started ? "STARTED, NOT DONE" : "not started");
    XELOGE("Game Vault: GPU crumb {} {}: {} of {}{}, VS {:016X} PS {:016X}", id, state,
           kKinds[op.kind < 4 ? op.kind : 0], op.count, (op.flags & 1) ? " (memexport)" : "", op.a, op.b);
  }
}

DeferredCommandList::DeferredCommandList(
    const D3D12CommandProcessor& command_processor, size_t initial_size)
    : command_processor_(command_processor) {
  command_stream_.reserve(initial_size / sizeof(uintmax_t));
}

DeferredCommandList::~DeferredCommandList() {
  GvReplayFinish();
  if (gv_replay_thread_.joinable()) {
    gv_replay_published_.store(UINT64_MAX, std::memory_order_release);
    gv_replay_published_.notify_one();
    gv_replay_thread_.join();
  }
}

void DeferredCommandList::Reset() {
  GvReplayFinish();
  command_stream_.clear();
}

void DeferredCommandList::GvReplayBegin(
    ID3D12GraphicsCommandList* command_list,
    ID3D12GraphicsCommandList1* command_list_1,
    ID3D12GraphicsCommandList2* command_list_2) {
  assert_false(gv_replay_active_);
  gv_replay_list_ = command_list;
  gv_replay_list_1_ = command_list_1;
  gv_replay_list_2_ = command_list_2;
  gv_replay_base_ = gv_replay_published_.load(std::memory_order_relaxed);
  gv_replay_published_size_ = 0;
  gv_replay_active_ = true;
  if (!gv_replay_thread_.joinable()) {
    gv_replay_thread_ = std::thread([this] { GvReplayThread(); });
  }
}

// The other thread is usually nearly there: look for a few microseconds before
// sleeping, which takes longer to wake up from.
static uint64_t GvAwaitChange(const std::atomic<uint64_t>& value,
                              uint64_t old) {
  uint64_t now;
  for (uint32_t i = 0; i < 1000; ++i) {
    if ((now = value.load(std::memory_order_acquire)) != old) {
      return now;
    }
    _mm_pause();
  }
  value.wait(old, std::memory_order_acquire);
  return value.load(std::memory_order_acquire);
}

void DeferredCommandList::GvReplayPublishAll() {
  gv_uploads_unpublished_ = false;
  gv_replay_published_size_ = command_stream_.size();
  gv_replay_published_.store(gv_replay_base_ + gv_replay_published_size_,
                             std::memory_order_release);
  gv_replay_published_.notify_one();
}

void DeferredCommandList::GvReplayFinish() {
  if (!gv_replay_active_) {
    return;
  }
  GvReplayPublishAll();
  const uint64_t end = gv_replay_published_.load(std::memory_order_relaxed);
  uint64_t done = gv_replay_done_.load(std::memory_order_acquire);
  while (done != end) {
    done = GvAwaitChange(gv_replay_done_, done);
  }
  gv_replay_active_ = false;
}

void DeferredCommandList::GvUploadsFinishNow() {
  xe::gv_perf::Scope scope(xe::gv_perf::upload_wait);
  if (gv_uploads_unpublished_) {
    GvReplayPublishAll();
  }
  uint64_t done = gv_uploads_done_.load(std::memory_order_acquire);
  while (done != gv_uploads_added_) {
    done = GvAwaitChange(gv_uploads_done_, done);
  }
}

void DeferredCommandList::GvReplayThread() {
  SetThreadDescription(GetCurrentThread(), L"GV D3D12 Replay");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  uint64_t done = 0;
  ID3D12PipelineState* pipeline = nullptr;
  for (;;) {
    const uint64_t published = GvAwaitChange(gv_replay_published_, done);
    if (published == UINT64_MAX) {
      return;
    }
    if (published == done) {
      continue;
    }
    if (done == gv_replay_base_) {
      // A new command list.
      pipeline = nullptr;
    }
    ExecuteRange(reinterpret_cast<const uintmax_t*>(command_stream_.data() +
                                                    (done - gv_replay_base_)),
                 size_t(published - done) / sizeof(uintmax_t), pipeline,
                 gv_replay_list_, gv_replay_list_1_, gv_replay_list_2_);
    done = published;
    gv_replay_done_.store(done, std::memory_order_release);
    gv_replay_done_.notify_one();
  }
}

void DeferredCommandList::Execute(ID3D12GraphicsCommandList* command_list,
                                  ID3D12GraphicsCommandList1* command_list_1,
                                  ID3D12GraphicsCommandList2* command_list_2) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES
  ID3D12PipelineState* current_pipeline_state = nullptr;
  ExecuteRange((const uintmax_t*)command_stream_.data(),
               command_stream_.size() / sizeof(uintmax_t),
               current_pipeline_state, command_list, command_list_1,
               command_list_2);
}

void DeferredCommandList::ExecuteRange(
    const uintmax_t* stream, size_t stream_remaining,
    ID3D12PipelineState*& current_pipeline_state,
    ID3D12GraphicsCommandList* command_list,
    ID3D12GraphicsCommandList1* command_list_1,
    ID3D12GraphicsCommandList2* command_list_2) {
  while (stream_remaining != 0) {
    const CommandHeader& header =
        *reinterpret_cast<const CommandHeader*>(stream);
    stream += kCommandHeaderSizeElements;
    stream_remaining -= kCommandHeaderSizeElements;
    switch (header.command) {
      case Command::kD3DClearDepthStencilView: {
        auto& args =
            *reinterpret_cast<const ClearDepthStencilViewHeader*>(stream);
        command_list->ClearDepthStencilView(
            args.depth_stencil_view, args.clear_flags, args.depth, args.stencil,
            args.num_rects,
            args.num_rects ? reinterpret_cast<const D3D12_RECT*>(&args + 1)
                           : nullptr);
      } break;
      case Command::kD3DClearRenderTargetView: {
        auto& args =
            *reinterpret_cast<const ClearRenderTargetViewHeader*>(stream);
        command_list->ClearRenderTargetView(
            args.render_target_view, args.color_rgba, args.num_rects,
            args.num_rects ? reinterpret_cast<const D3D12_RECT*>(&args + 1)
                           : nullptr);
      } break;
      case Command::kD3DClearUnorderedAccessViewUint: {
        auto& args =
            *reinterpret_cast<const ClearUnorderedAccessViewHeader*>(stream);
        command_list->ClearUnorderedAccessViewUint(
            args.view_gpu_handle_in_current_heap, args.view_cpu_handle,
            args.resource, args.values_uint, args.num_rects,
            args.num_rects ? reinterpret_cast<const D3D12_RECT*>(&args + 1)
                           : nullptr);
      } break;
      case Command::kD3DCopyBufferRegion: {
        auto& args =
            *reinterpret_cast<const D3DCopyBufferRegionArguments*>(stream);
        command_list->CopyBufferRegion(args.dst_buffer, args.dst_offset,
                                       args.src_buffer, args.src_offset,
                                       args.num_bytes);
      } break;
      case Command::kGvUploadMemory: {
        auto& args = *reinterpret_cast<const GvUploadMemoryArguments*>(stream);
        // The watch first: a write during the copy is then noticed.
        args.shared_memory->GvWatchRange(args.guest_start, args.length);
        if (args.length > 8192) {
          memory::vastcpy(
              reinterpret_cast<uint8_t*>(args.destination),
              reinterpret_cast<uint8_t*>(const_cast<void*>(args.source)),
              args.length);
          swcache::WriteFence();
        } else {
          std::memcpy(args.destination, args.source, args.length);
        }
        gv_uploads_done_.fetch_add(1, std::memory_order_release);
        gv_uploads_done_.notify_one();
      } break;
      case Command::kD3DCopyResource: {
        auto& args = *reinterpret_cast<const D3DCopyResourceArguments*>(stream);
        command_list->CopyResource(args.dst_resource, args.src_resource);
      } break;
      case Command::kCopyTexture: {
        auto& args = *reinterpret_cast<const CopyTextureArguments*>(stream);
        command_list->CopyTextureRegion(&args.dst, 0, 0, 0, &args.src, nullptr);
      } break;
      case Command::kD3DCopyTextureRegion: {
        auto& args =
            *reinterpret_cast<const D3DCopyTextureRegionArguments*>(stream);
        command_list->CopyTextureRegion(
            &args.dst, args.dst_x, args.dst_y, args.dst_z, &args.src,
            args.has_src_box ? &args.src_box : nullptr);
      } break;
      case Command::kD3DDispatch: {
        if (current_pipeline_state != nullptr) {
          auto& args = *reinterpret_cast<const D3DDispatchArguments*>(stream);
          command_list->Dispatch(args.thread_group_count_x,
                                 args.thread_group_count_y,
                                 args.thread_group_count_z);
        }
      } break;
      case Command::kD3DDrawIndexedInstanced: {
        if (current_pipeline_state != nullptr) {
          auto& args =
              *reinterpret_cast<const D3DDrawIndexedInstancedArguments*>(
                  stream);
          command_list->DrawIndexedInstanced(
              args.index_count_per_instance, args.instance_count,
              args.start_index_location, args.base_vertex_location,
              args.start_instance_location);
        }
      } break;
      case Command::kD3DDrawInstanced: {
        if (current_pipeline_state != nullptr) {
          auto& args =
              *reinterpret_cast<const D3DDrawInstancedArguments*>(stream);
          command_list->DrawInstanced(
              args.vertex_count_per_instance, args.instance_count,
              args.start_vertex_location, args.start_instance_location);
        }
      } break;
      case Command::kD3DBeginQuery: {
        auto& args = *reinterpret_cast<const D3DQueryArguments*>(stream);
        command_list->BeginQuery(args.query_heap, args.query_type,
                                 args.query_index);
      } break;
      case Command::kD3DEndQuery: {
        auto& args = *reinterpret_cast<const D3DQueryArguments*>(stream);
        command_list->EndQuery(args.query_heap, args.query_type,
                               args.query_index);
      } break;
      case Command::kD3DResolveQueryData: {
        auto& args =
            *reinterpret_cast<const D3DResolveQueryDataArguments*>(stream);
        command_list->ResolveQueryData(
            args.query_heap, args.query_type, args.start_index,
            args.query_count, args.destination_buffer, args.destination_offset);
      } break;
      case Command::kD3DIASetIndexBuffer: {
        auto view = reinterpret_cast<const D3D12_INDEX_BUFFER_VIEW*>(stream);
        command_list->IASetIndexBuffer(
            view->Format != DXGI_FORMAT_UNKNOWN ? view : nullptr);
      } break;
      case Command::kD3DIASetPrimitiveTopology: {
        command_list->IASetPrimitiveTopology(
            *reinterpret_cast<const D3D12_PRIMITIVE_TOPOLOGY*>(stream));
      } break;
      case Command::kD3DIASetVertexBuffers: {
        static_assert(alignof(D3D12_VERTEX_BUFFER_VIEW) <= alignof(uintmax_t));
        auto& args =
            *reinterpret_cast<const D3DIASetVertexBuffersHeader*>(stream);
        command_list->IASetVertexBuffers(
            args.start_slot, args.num_views,
            reinterpret_cast<const D3D12_VERTEX_BUFFER_VIEW*>(
                reinterpret_cast<const uint8_t*>(stream) +
                xe::align(sizeof(D3DIASetVertexBuffersHeader),
                          alignof(D3D12_VERTEX_BUFFER_VIEW))));
      } break;
      case Command::kD3DOMSetBlendFactor: {
        command_list->OMSetBlendFactor(reinterpret_cast<const FLOAT*>(stream));
      } break;
      case Command::kD3DOMSetRenderTargets: {
        auto& args =
            *reinterpret_cast<const D3DOMSetRenderTargetsArguments*>(stream);
        command_list->OMSetRenderTargets(
            args.num_render_target_descriptors, args.render_target_descriptors,
            args.rts_single_handle_to_descriptor_range ? true : false,
            args.depth_stencil ? &args.depth_stencil_descriptor : nullptr);
      } break;
      case Command::kD3DOMSetStencilRef: {
        command_list->OMSetStencilRef(*reinterpret_cast<const UINT*>(stream));
      } break;
      case Command::kD3DResourceBarrier: {
        static_assert(alignof(D3D12_RESOURCE_BARRIER) <= alignof(uintmax_t));
        command_list->ResourceBarrier(
            *reinterpret_cast<const UINT*>(stream),
            reinterpret_cast<const D3D12_RESOURCE_BARRIER*>(
                reinterpret_cast<const uint8_t*>(stream) +
                xe::align(sizeof(UINT), alignof(D3D12_RESOURCE_BARRIER))));
      } break;
      case Command::kRSSetScissorRect: {
        command_list->RSSetScissorRects(
            1, reinterpret_cast<const D3D12_RECT*>(stream));
      } break;
      case Command::kRSSetViewport: {
        command_list->RSSetViewports(
            1, reinterpret_cast<const D3D12_VIEWPORT*>(stream));
      } break;
      case Command::kD3DSetComputeRoot32BitConstants: {
        auto args =
            reinterpret_cast<const SetRoot32BitConstantsHeader*>(stream);
        command_list->SetComputeRoot32BitConstants(
            args->root_parameter_index, args->num_32bit_values_to_set, args + 1,
            args->dest_offset_in_32bit_values);
      } break;
      case Command::kD3DSetGraphicsRoot32BitConstants: {
        auto args =
            reinterpret_cast<const SetRoot32BitConstantsHeader*>(stream);
        command_list->SetGraphicsRoot32BitConstants(
            args->root_parameter_index, args->num_32bit_values_to_set, args + 1,
            args->dest_offset_in_32bit_values);
      } break;
      case Command::kD3DSetComputeRootConstantBufferView: {
        auto& args =
            *reinterpret_cast<const SetRootDescriptorArguments*>(stream);
        command_list->SetComputeRootConstantBufferView(
            args.root_parameter_index, args.buffer_location);
      } break;
      case Command::kD3DSetGraphicsRootConstantBufferView: {
        auto& args =
            *reinterpret_cast<const SetRootDescriptorArguments*>(stream);
        command_list->SetGraphicsRootConstantBufferView(
            args.root_parameter_index, args.buffer_location);
      } break;
      case Command::kD3DSetComputeRootDescriptorTable: {
        auto& args =
            *reinterpret_cast<const SetRootDescriptorTableArguments*>(stream);
        command_list->SetComputeRootDescriptorTable(args.root_parameter_index,
                                                    args.base_descriptor);
      } break;
      case Command::kD3DSetGraphicsRootDescriptorTable: {
        auto& args =
            *reinterpret_cast<const SetRootDescriptorTableArguments*>(stream);
        command_list->SetGraphicsRootDescriptorTable(args.root_parameter_index,
                                                     args.base_descriptor);
      } break;
      case Command::kD3DSetComputeRootShaderResourceView: {
        auto& args =
            *reinterpret_cast<const SetRootDescriptorArguments*>(stream);
        command_list->SetComputeRootShaderResourceView(
            args.root_parameter_index, args.buffer_location);
      } break;
      case Command::kD3DSetGraphicsRootShaderResourceView: {
        auto& args =
            *reinterpret_cast<const SetRootDescriptorArguments*>(stream);
        command_list->SetGraphicsRootShaderResourceView(
            args.root_parameter_index, args.buffer_location);
      } break;
      case Command::kD3DSetComputeRootSignature: {
        command_list->SetComputeRootSignature(
            *reinterpret_cast<ID3D12RootSignature* const*>(stream));
      } break;
      case Command::kD3DSetGraphicsRootSignature: {
        command_list->SetGraphicsRootSignature(
            *reinterpret_cast<ID3D12RootSignature* const*>(stream));
      } break;
      case Command::kD3DSetComputeRootUnorderedAccessView: {
        auto& args =
            *reinterpret_cast<const SetRootDescriptorArguments*>(stream);
        command_list->SetComputeRootUnorderedAccessView(
            args.root_parameter_index, args.buffer_location);
      } break;
      case Command::kD3DSetGraphicsRootUnorderedAccessView: {
        auto& args =
            *reinterpret_cast<const SetRootDescriptorArguments*>(stream);
        command_list->SetGraphicsRootUnorderedAccessView(
            args.root_parameter_index, args.buffer_location);
      } break;
      case Command::kSetDescriptorHeaps: {
        auto& args =
            *reinterpret_cast<const SetDescriptorHeapsArguments*>(stream);
        UINT num_descriptor_heaps = 0;
        ID3D12DescriptorHeap* descriptor_heaps[2];
        if (args.cbv_srv_uav_descriptor_heap != nullptr) {
          descriptor_heaps[num_descriptor_heaps++] =
              args.cbv_srv_uav_descriptor_heap;
        }
        if (args.sampler_descriptor_heap != nullptr) {
          descriptor_heaps[num_descriptor_heaps++] =
              args.sampler_descriptor_heap;
        }
        command_list->SetDescriptorHeaps(num_descriptor_heaps,
                                         descriptor_heaps);
      } break;
      case Command::kD3DSetPipelineState: {
        current_pipeline_state =
            *reinterpret_cast<ID3D12PipelineState* const*>(stream);
        if (current_pipeline_state) {
          command_list->SetPipelineState(current_pipeline_state);
        }
      } break;
      case Command::kSetPipelineStateHandle: {
        current_pipeline_state = command_processor_.GetD3D12PipelineByHandle(
            *reinterpret_cast<void* const*>(stream));
        if (current_pipeline_state) {
          command_list->SetPipelineState(current_pipeline_state);
        }
      } break;
      case Command::kD3DSetSamplePositions: {
        if (command_list_1 != nullptr) {
          auto& args =
              *reinterpret_cast<const D3DSetSamplePositionsArguments*>(stream);
          command_list_1->SetSamplePositions(
              args.num_samples_per_pixel, args.num_pixels,
              (args.num_samples_per_pixel && args.num_pixels)
                  ? const_cast<D3D12_SAMPLE_POSITION*>(args.sample_positions)
                  : nullptr);
        }
      } break;
      case Command::kD3DWriteBufferImmediate: {
        if (command_list_2 != nullptr) {
          auto& args =
              *reinterpret_cast<const D3DWriteBufferImmediateArguments*>(
                  stream);
          D3D12_WRITEBUFFERIMMEDIATE_PARAMETER param;
          param.Dest = args.dest;
          param.Value = args.value;
          D3D12_WRITEBUFFERIMMEDIATE_MODE mode = args.mode;
          command_list_2->WriteBufferImmediate(1, &param, &mode);
        }
      } break;
      default:
        assert_unhandled_case(header.command);
        break;
    }
    stream += header.arguments_size_elements;
    stream_remaining -= header.arguments_size_elements;
  }
}

void* DeferredCommandList::WriteCommand(Command command,
                                        size_t arguments_size_bytes) {
  size_t arguments_size_elements =
      round_up(arguments_size_bytes, sizeof(uintmax_t), false);

  size_t offset = command_stream_.size();
  constexpr size_t kCommandHeaderSizeBytes =
      kCommandHeaderSizeElements * sizeof(uintmax_t);
  command_stream_.resize(offset + kCommandHeaderSizeBytes +
                         arguments_size_elements);
  CommandHeader& header =
      *reinterpret_cast<CommandHeader*>(command_stream_.data() + offset);
  header.command = command;
  header.arguments_size_elements =
      uint32_t(arguments_size_elements) / sizeof(uintmax_t);
  return command_stream_.data() + (offset + kCommandHeaderSizeBytes);
}

}  // namespace d3d12
}  // namespace gpu
}  // namespace xe
