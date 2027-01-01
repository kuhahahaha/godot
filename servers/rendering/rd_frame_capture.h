/**************************************************************************/
/*  rd_frame_capture.h                                                    */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Dual-Frame Coordinated Hardware Profiler (Frame F) + Self-Contained    */
/* Streaming RD Frame Capture (Frame F+1) + Triple Race-Free Abort.       */
/**************************************************************************/

#pragma once

#include "servers/rendering/rd_capture_cleanup.h"
#include "servers/rendering/rd_capture_format.h"
#include "servers/rendering/rd_frame_profiler.h"
#include "servers/rendering/rendering_device_commons.h"
#include "servers/rendering/rendering_device_driver.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

class RenderingDevice;

namespace rd_capture {

// Triple race-free lock-free global controls (zero setenv/unsetenv!).
extern std::atomic<bool> g_rd_cap_enabled;
extern std::atomic<bool> g_rd_cap_abort_req;
extern std::atomic<uint64_t> g_rd_cap_abort_epoch;

inline bool is_enabled_relaxed() noexcept {
	return g_rd_cap_enabled.load(std::memory_order_relaxed);
}

// Command opcodes serialized in CMDS chunks (canonical bidirectional codec).
enum CmdOpcode : uint8_t {
	CMD_LABEL_BEGIN = 1,
	CMD_LABEL_END = 2,
	CMD_BUFFER_UPDATE = 10,
	CMD_BUFFER_COPY = 11,
	CMD_BUFFER_CLEAR = 12,
	CMD_TEXTURE_UPDATE = 20,
	CMD_TEXTURE_COPY = 21,
	CMD_TEXTURE_CLEAR = 22,
	CMD_TEXTURE_RESOLVE = 23,
	CMD_COMPUTE_BEGIN = 30,
	CMD_COMPUTE_BIND_PIPELINE = 31,
	CMD_COMPUTE_BIND_UNIFORM_SET = 32,
	CMD_COMPUTE_SET_PUSH_CONSTANT = 33,
	CMD_COMPUTE_DISPATCH = 34,
	CMD_COMPUTE_DISPATCH_INDIRECT = 35,
	CMD_COMPUTE_BARRIER = 36,
	CMD_COMPUTE_END = 37,
	CMD_DRAW_BEGIN = 40,
	CMD_DRAW_BIND_PIPELINE = 41,
	CMD_DRAW_BIND_UNIFORM_SET = 42,
	CMD_DRAW_BIND_VERTEX_ARRAY = 43,
	CMD_DRAW_BIND_INDEX_ARRAY = 44,
	CMD_DRAW_SET_PUSH_CONSTANT = 45,
	CMD_DRAW_SET_VIEWPORT = 46,
	CMD_DRAW_SET_SCISSOR = 47,
	CMD_DRAW_SET_BLEND_CONSTANTS = 48,
	CMD_DRAW_SET_LINE_WIDTH = 49,
	CMD_DRAW_DRAW = 50,
	CMD_DRAW_DRAW_INDEXED = 51,
	CMD_DRAW_DRAW_INDIRECT = 52,
	CMD_DRAW_DRAW_INDEXED_INDIRECT = 53,
	CMD_DRAW_END = 54,
	CMD_DRAW_BIND_VERTEX_BUFFERS_FORMAT = 55,
	CMD_DRAW_CLEAR_DEPTH_RECTS = 56,
	CMD_DRAW_NEXT_PASS = 57,
};

enum BufferKind : uint8_t {
	BUF_VERTEX = 1,
	BUF_INDEX = 2,
	BUF_UNIFORM = 3,
	BUF_STORAGE = 4,
	BUF_TEXTURE = 5,
};

enum TextureCreateKind : uint8_t {
	TEX_CREATE_NORMAL = 1,
	TEX_CREATE_SHARED = 2,
	TEX_CREATE_SHARED_SLICE = 3,
};

enum class CapturePhase : uint8_t {
	IDLE = 0,
	WARMUP = 1,
	FRAME_F_ACTIVE = 2,
	FRAME_F_WAIT_READBACK = 3,
	FRAME_F1_ACTIVE = 4,
	FINALIZING = 5,
};

struct SnapshotRequest {
	std::string output_dir;
	std::string label = "snapshot";
	uint32_t warmup_frames = 0;
	bool profile_only = false; // true = only Frame F rd_prof_snap_*.txt; false = Frame F + Frame F+1 .rdcap
	uint64_t present_texture_rid = 0; // Optional explicit target texture RID for LPIX/PRES; 0 = auto-detect last drawn color attachment
	uint64_t texture_budget_bytes = 256ull * 1024ull * 1024ull; // 256 MiB cap for GPU texture readback
};

struct CaptureStatus {
	bool enabled = false;
	CapturePhase phase = CapturePhase::IDLE;
	uint64_t abort_epoch = 0;
	uint64_t completed_captures = 0;
	uint64_t aborted_captures = 0;
	std::string last_output_path;
	std::string last_prof_report;
	std::string last_error;
	std::string last_present_sha256;
	uint32_t last_present_width = 0;
	uint32_t last_present_height = 0;
};

// Lightweight creation-descriptor records captured ONLY when g_rd_cap_enabled is true.
struct RecordedBufferMeta {
	BufferKind kind = BUF_STORAGE;
	uint32_t size_bytes = 0;
	uint32_t usage_flags = 0; // StorageBufferUsage
	uint32_t creation_bits = 0; // BufferCreationBits
	uint32_t index_count = 0;
	uint32_t index_format = 0;
	bool use_restart_indices = false;
	uint32_t texture_buffer_elements = 0;
	uint32_t texture_buffer_format = 0;
};

struct RecordedTextureMeta {
	TextureCreateKind create_kind = TEX_CREATE_NORMAL;
	uint32_t format = 0;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t depth = 1;
	uint32_t array_layers = 1;
	uint32_t mipmaps = 1;
	uint32_t texture_type = 0;
	uint32_t samples = 0;
	uint32_t usage_bits = 0;
	std::vector<uint32_t> shareable_formats;
	bool is_resolve_buffer = false;
	bool is_discardable = false;
	bool can_readback = false;
	// View
	uint32_t view_format_override = 0;
	uint32_t swizzle_r = 0;
	uint32_t swizzle_g = 0;
	uint32_t swizzle_b = 0;
	uint32_t swizzle_a = 0;
	// Shared / slice parent
	uint64_t owner_texture_rid = 0;
	uint32_t slice_layer = 0;
	uint32_t slice_mipmap = 0;
	uint32_t slice_mipmaps = 1;
	uint32_t slice_type = 0;
	uint32_t slice_layers = 0;
};

struct RecordedSamplerMeta {
	uint32_t mag_filter = 0;
	uint32_t min_filter = 0;
	uint32_t mip_filter = 0;
	uint32_t repeat_u = 0;
	uint32_t repeat_v = 0;
	uint32_t repeat_w = 0;
	float lod_bias = 0.0f;
	bool use_anisotropy = false;
	float anisotropy_max = 1.0f;
	bool enable_compare = false;
	uint32_t compare_op = 0;
	float min_lod = 0.0f;
	float max_lod = 1e20f;
	uint32_t border_color = 0;
	bool unnormalized_uvw = false;
};

struct RecordedImmutableSampler {
	uint32_t uniform_type = 0;
	uint32_t binding = 0;
	std::vector<uint64_t> sampler_rids;
};

struct RecordedShaderMeta {
	std::string name;
	std::vector<uint8_t> bytecode;
	std::vector<RecordedImmutableSampler> immutable_samplers;
};

struct RecordedVertexAttr {
	uint32_t location = 0;
	uint32_t offset = 0;
	uint32_t format = 0;
	uint32_t stride = 0;
	uint32_t frequency = 0;
	uint32_t binding = UINT32_MAX;
};

struct RecordedVertexArrayMeta {
	uint32_t vertex_count = 0;
	std::vector<RecordedVertexAttr> attributes;
	std::vector<uint64_t> buffer_rids;
	std::vector<uint64_t> offsets;
};

struct RecordedIndexArrayMeta {
	uint64_t index_buffer_rid = 0;
	uint32_t index_offset = 0;
	uint32_t index_count = 0;
};

struct RecordedAttachmentFormat {
	uint32_t format = 0;
	uint32_t samples = 0;
	uint32_t usage_flags = 0;
};

struct RecordedFramebufferPass {
	std::vector<int32_t> color_attachments;
	std::vector<int32_t> input_attachments;
	std::vector<int32_t> resolve_attachments;
	std::vector<int32_t> preserve_attachments;
	int32_t depth_attachment = -1;
	int32_t depth_resolve_attachment = -1;
};

struct RecordedFramebufferMeta {
	bool is_empty = false;
	int32_t empty_width = 0;
	int32_t empty_height = 0;
	uint32_t empty_samples = 0;
	uint32_t view_count = 1;
	std::vector<uint64_t> texture_rids;
	std::vector<RecordedAttachmentFormat> attachments;
	std::vector<RecordedFramebufferPass> passes;
};

struct RecordedUniformBinding {
	uint32_t uniform_type = 0;
	uint32_t binding = 0;
	bool immutable_sampler = false;
	std::vector<uint64_t> ids;
};

struct RecordedUniformSetMeta {
	uint64_t shader_rid = 0;
	uint32_t shader_set = 0;
	std::vector<RecordedUniformBinding> bindings;
};

struct RecordedSpecConst {
	uint32_t type = 0;
	uint32_t constant_id = 0;
	uint32_t raw_value = 0;
};

struct RecordedBlendAttachment {
	bool enable_blend = false;
	uint32_t src_color = 0;
	uint32_t dst_color = 0;
	uint32_t color_op = 0;
	uint32_t src_alpha = 0;
	uint32_t dst_alpha = 0;
	uint32_t alpha_op = 0;
	bool write_r = true;
	bool write_g = true;
	bool write_b = true;
	bool write_a = true;
};

struct RecordedStencilOpState {
	uint32_t fail = 0;
	uint32_t pass = 0;
	uint32_t depth_fail = 0;
	uint32_t compare = 0;
	uint32_t compare_mask = 0;
	uint32_t write_mask = 0;
	uint32_t reference = 0;
};

struct RecordedRenderPipelineMeta {
	uint64_t shader_rid = 0;
	uint32_t render_primitive = 0;
	uint32_t dynamic_state_flags = 0;
	uint32_t for_render_pass = 0;
	std::vector<RecordedAttachmentFormat> fb_attachments;
	std::vector<RecordedFramebufferPass> fb_passes;
	uint32_t fb_view_count = 1;
	std::vector<RecordedVertexAttr> vertex_attributes;
	// Rasterization
	bool enable_depth_clamp = false;
	bool discard_primitives = false;
	bool wireframe = false;
	uint32_t cull_mode = 0;
	uint32_t front_face = 0;
	bool depth_bias_enabled = false;
	float depth_bias_constant = 0.0f;
	float depth_bias_clamp = 0.0f;
	float depth_bias_slope = 0.0f;
	float line_width = 1.0f;
	uint32_t patch_control_points = 1;
	// Multisample
	uint32_t sample_count = 0;
	bool enable_sample_shading = false;
	float min_sample_shading = 0.0f;
	bool enable_alpha_to_coverage = false;
	bool enable_alpha_to_one = false;
	std::vector<uint32_t> sample_mask;
	// Depth/Stencil
	bool enable_depth_test = false;
	bool enable_depth_write = false;
	uint32_t depth_compare_op = 0;
	bool enable_depth_range = false;
	float depth_range_min = 0.0f;
	float depth_range_max = 1.0f;
	bool enable_stencil = false;
	RecordedStencilOpState stencil_front{};
	RecordedStencilOpState stencil_back{};
	// Blend
	bool enable_logic_op = false;
	uint32_t logic_op = 0;
	float blend_const[4] = { 0, 0, 0, 0 };
	std::vector<RecordedBlendAttachment> blend_attachments;
	// Specialization constants
	std::vector<RecordedSpecConst> spec_constants;
};

struct RecordedComputePipelineMeta {
	uint64_t shader_rid = 0;
	std::vector<RecordedSpecConst> spec_constants;
};

// Descriptor & dual-frame capture coordinator attached to a RenderingDevice.
class RdFrameCaptureCoordinator {
public:
	RdFrameCaptureCoordinator() = default;
	~RdFrameCaptureCoordinator();

	RdFrameCaptureCoordinator(const RdFrameCaptureCoordinator &) = delete;
	RdFrameCaptureCoordinator &operator=(const RdFrameCaptureCoordinator &) = delete;

	void initialize(RenderingDevice *p_rd, RenderingDeviceDriver *p_driver, const std::string &p_device_name, const std::string &p_api_name, uint32_t p_timestamp_valid_bits = 64u);
	void finalize();

	// Public control API (thread-safe, zero setenv/unsetenv).
	void set_enabled(bool p_enabled);
	bool request_snapshot(const SnapshotRequest &p_req);
	void abort_and_wait(uint32_t p_timeout_ms = 250u);
	CaptureStatus get_status() const;

	// Fast steady-state hot-path checks (1 relaxed atomic load).
	bool is_profiler_active() const noexcept {
		return profiler_ && profiler_->is_active();
	}
	bool is_frame_f1_recording() const noexcept {
		return phase_.load(std::memory_order_relaxed) == CapturePhase::FRAME_F1_ACTIVE;
	}
	bool is_tracking_descriptors() const noexcept {
		return g_rd_cap_enabled.load(std::memory_order_relaxed);
	}

	// Scoped suppression for internal synthetic list splits (e.g. compute_list_add_barrier)
	// and swapchain-only screen draw lists (draw_list_begin_for_screen*).
	void push_record_suppress() noexcept { suppress_recording_depth_++; }
	void pop_record_suppress() noexcept {
		if (suppress_recording_depth_ > 0) {
			suppress_recording_depth_--;
		}
	}

	class ScopedRecordSuppress {
		RdFrameCaptureCoordinator *coord_ = nullptr;
	public:
		explicit ScopedRecordSuppress(RdFrameCaptureCoordinator *p_coord) :
				coord_(p_coord) {
			if (coord_) {
				coord_->push_record_suppress();
			}
		}
		~ScopedRecordSuppress() {
			if (coord_) {
				coord_->pop_record_suppress();
			}
		}
	};

	RdFrameGpuProfiler *get_profiler() const noexcept {
		return profiler_.get();
	}
	RenderingDeviceDriver *get_driver() const noexcept {
		return driver_;
	}

	// ---- Frame lifecycle hooks called by RenderingDevice on render thread ----
	void on_begin_frame(uint32_t p_frame_slot, uint64_t p_frame_index, RenderingDeviceDriver::CommandBufferID p_cmd_buffer);
	void on_end_frame(uint32_t p_frame_slot, RenderingDeviceDriver::CommandBufferID p_cmd_buffer, const RdFrameGpuProfiler::CpuSplit &p_cpu_split);
	void on_frame_submitted(uint32_t p_frame_slot, bool p_succeeded);

	// ---- Resource descriptor registration (only called when is_tracking_descriptors() == true) ----
	void register_buffer(uint64_t p_rid, const RecordedBufferMeta &p_meta, const uint8_t *p_init_data = nullptr, size_t p_init_size = 0);
	void register_texture(uint64_t p_rid, const RecordedTextureMeta &p_meta);
	void register_texture_init_layer(uint64_t p_rid, uint32_t p_layer, const uint8_t *p_data, size_t p_size);
	void add_texture_shareable_format(uint64_t p_rid, uint32_t p_format);
	void register_sampler(uint64_t p_rid, const RecordedSamplerMeta &p_meta);
	void register_shader(uint64_t p_rid, const RecordedShaderMeta &p_meta);
	void register_vertex_array(uint64_t p_rid, const RecordedVertexArrayMeta &p_meta);
	void register_index_array(uint64_t p_rid, const RecordedIndexArrayMeta &p_meta);
	void register_framebuffer(uint64_t p_rid, const RecordedFramebufferMeta &p_meta);
	void register_uniform_set(uint64_t p_rid, const RecordedUniformSetMeta &p_meta);
	void register_render_pipeline(uint64_t p_rid, const RecordedRenderPipelineMeta &p_meta);
	void register_compute_pipeline(uint64_t p_rid, const RecordedComputePipelineMeta &p_meta);
	void unregister_rid(uint64_t p_rid);

	// Optional shader-name lookup for Frame F profiler reports (works even when descriptor tracking was off).
	void register_shader_name(uint64_t p_driver_id, const std::string &p_name);
	std::string lookup_shader_name(uint64_t p_driver_id) const;

	// ---- Frame F+1 command recording hooks (only called when is_frame_f1_recording() == true) ----
	void rec_label_begin(const std::string &p_name);
	void rec_label_end();
	void rec_buffer_update(uint64_t p_buf_rid, uint32_t p_offset, uint32_t p_size, const uint8_t *p_data);
	void rec_buffer_persistent_map(uint64_t p_buf_rid, const uint8_t *p_ptr, uint32_t p_size);
	void rec_buffer_flush(uint64_t p_buf_rid);
	void rec_buffer_copy(uint64_t p_src_rid, uint64_t p_dst_rid, uint32_t p_src_off, uint32_t p_dst_off, uint32_t p_size);
	void rec_buffer_clear(uint64_t p_buf_rid, uint32_t p_offset, uint32_t p_size);
	void rec_texture_update(uint64_t p_tex_rid, uint32_t p_layer, const uint8_t *p_data, size_t p_len);
	void rec_texture_copy(uint64_t p_src_rid, uint64_t p_dst_rid, float p_sx, float p_sy, float p_sz, float p_dx, float p_dy, float p_dz, float p_w, float p_h, float p_d, uint32_t p_src_mip, uint32_t p_dst_mip, uint32_t p_src_layer, uint32_t p_dst_layer);
	void rec_texture_clear(uint64_t p_tex_rid, float r, float g, float b, float a, uint32_t p_base_mip, uint32_t p_mips, uint32_t p_base_layer, uint32_t p_layers);
	void rec_texture_resolve(uint64_t p_src_rid, uint64_t p_dst_rid);

	void rec_compute_begin();
	void rec_compute_bind_pipeline(uint64_t p_pipe_rid);
	void rec_compute_bind_uniform_set(uint64_t p_uset_rid, uint32_t p_set_index);
	void rec_compute_set_push_constant(const void *p_data, uint32_t p_size);
	void rec_compute_dispatch(uint32_t p_x, uint32_t p_y, uint32_t p_z);
	void rec_compute_dispatch_indirect(uint64_t p_buf_rid, uint32_t p_offset);
	void rec_compute_barrier();
	void rec_compute_end();

	void rec_draw_begin(uint64_t p_fb_rid, uint32_t p_draw_flags, const std::vector<float> &p_clear_colors_rgba, float p_clear_depth, uint32_t p_clear_stencil, float p_rx, float p_ry, float p_rw, float p_rh);
	void rec_draw_bind_pipeline(uint64_t p_pipe_rid);
	void rec_draw_bind_uniform_set(uint64_t p_uset_rid, uint32_t p_set_index);
	void rec_draw_bind_vertex_array(uint64_t p_va_rid);
	void rec_draw_bind_vertex_buffers_format(uint32_t p_vertex_count, const std::vector<RecordedVertexAttr> &p_attrs, const std::vector<uint64_t> &p_buf_rids, const std::vector<uint64_t> &p_offsets);
	void rec_draw_bind_index_array(uint64_t p_ia_rid);
	void rec_draw_set_push_constant(const void *p_data, uint32_t p_size);
	void rec_draw_set_viewport(float x, float y, float w, float h);
	void rec_draw_set_scissor(float x, float y, float w, float h);
	void rec_draw_clear_depth_rects(float p_depth_value, const std::vector<int32_t> &p_rects_xywh);
	void rec_draw_next_pass();
	void rec_draw_set_blend_constants(float r, float g, float b, float a);
	void rec_draw_set_line_width(float w);
	void rec_draw_draw(bool p_use_indices, uint32_t p_instances, uint32_t p_procedural_vertices);
	void rec_draw_draw_indirect(bool p_use_indices, uint64_t p_buf_rid, uint32_t p_offset, uint32_t p_draw_count, uint32_t p_stride);
	void rec_draw_end();

	// Explicit standalone capture helper (used by --self-check and local RD capture).
	bool start_frame_f1_capture_now(const SnapshotRequest &p_req, const std::string &p_embedded_prof_report);
	bool finish_frame_f1_capture_now(uint64_t p_present_tex_rid, uint32_t p_present_width, uint32_t p_present_height, uint32_t p_present_format, const uint8_t *p_present_rgba_bytes, size_t p_present_bytes_len);

	// Boot-time CLI/env automated capture flags (read once at initialize).
	void configure_auto_capture(bool p_log_on_complete, bool p_quit_on_complete) noexcept {
		auto_log_on_complete_ = p_log_on_complete;
		auto_quit_on_complete_ = p_quit_on_complete;
	}

	// Called by RenderingDevice::swap_buffers immediately after submitting Frame F+1
	// so multi-buffered targets are read back before Frame F+2 overwrites them.
	bool is_frame_f1_pending_readback(uint32_t p_slot) const noexcept {
		return phase_.load(std::memory_order_acquire) == CapturePhase::FINALIZING && frame_f1_submitted_ && p_slot == frame_f1_slot_;
	}

private:
	struct LogicalState {
		std::unordered_map<uint64_t, uint64_t> rid_to_logical; // raw RID -> encoded CAP_RID
		uint32_t next_buf_idx = 1;
		uint32_t next_tex_idx = 1;
		uint32_t next_smp_idx = 1;
		uint32_t next_shd_idx = 1;
		uint32_t next_rpipe_idx = 1;
		uint32_t next_cpipe_idx = 1;
		uint32_t next_fb_idx = 1;
		uint32_t next_uset_idx = 1;
		uint32_t next_va_idx = 1;
		uint32_t next_ia_idx = 1;

		// Track per-resource 4 KiB page hashes for mid-frame PDIF & post-submit refresh.
		std::unordered_map<uint64_t, std::vector<uint64_t>> buffer_page_hashes;
		struct MappedPersistentBuf {
			const uint8_t *ptr = nullptr;
			uint32_t size = 0;
		};
		std::unordered_map<uint64_t, MappedPersistentBuf> mapped_persistent_buffers;
		uint64_t texture_readback_bytes_used = 0;
		uint64_t last_drawn_color_tex_rid = 0;
		uint32_t cmd_count = 0;
		uint32_t pdif_count = 0;
		ByteWriter cmd_stream;

		void clear() {
			rid_to_logical.clear();
			next_buf_idx = next_tex_idx = next_smp_idx = next_shd_idx = 1;
			next_rpipe_idx = next_cpipe_idx = next_fb_idx = next_uset_idx = next_va_idx = next_ia_idx = 1;
			buffer_page_hashes.clear();
			mapped_persistent_buffers.clear();
			texture_readback_bytes_used = 0;
			last_drawn_color_tex_rid = 0;
			cmd_count = 0;
			pdif_count = 0;
			cmd_stream.clear();
		}
	};

	bool is_aborted_for_epoch(uint64_t p_epoch) const noexcept;
	bool begin_f1_stream_unlocked(uint64_t p_epoch, const SnapshotRequest &p_req);
	bool finalize_f1_stream_unlocked(uint64_t p_epoch, uint64_t p_present_tex_rid, uint32_t p_w, uint32_t p_h, uint32_t p_fmt, const uint8_t *p_pixels, size_t p_pixel_len, std::string &r_out_path, std::string &r_out_sha, std::string &r_err);
	void abort_active_stream_locked(const std::string &p_reason);
	bool write_profile_only_file_unlocked(uint64_t p_epoch, const SnapshotRequest &p_req, const std::string &p_report, std::string &r_out_path, std::string &r_err);

	// Ensure a resource and all its transitive dependencies have been serialized into the stream.
	// P0-3: p_allow_gpu_readback MUST only be true at the clean empty-graph pre-frame boundary!
	uint64_t ensure_buffer_serialized(uint64_t p_rid, bool p_allow_gpu_readback = false);
	uint64_t ensure_texture_serialized(uint64_t p_rid, bool p_allow_gpu_readback = false);
	uint64_t ensure_sampler_serialized(uint64_t p_rid);
	uint64_t ensure_shader_serialized(uint64_t p_rid);
	uint64_t ensure_vertex_array_serialized(uint64_t p_rid);
	uint64_t ensure_index_array_serialized(uint64_t p_rid);
	uint64_t ensure_framebuffer_serialized(uint64_t p_rid);
	uint64_t ensure_uniform_set_serialized(uint64_t p_rid);
	uint64_t ensure_render_pipeline_serialized(uint64_t p_rid);
	uint64_t ensure_compute_pipeline_serialized(uint64_t p_rid);

	// Emit mid-frame sparse PDIF chunk and refresh page hashes.
	void emit_buffer_pdif(uint64_t p_logical_buf_id, uint32_t p_offset, const uint8_t *p_data, uint32_t p_size);
	void flush_mapped_persistent_buffer(uint64_t p_buf_rid);
	void flush_all_mapped_persistent_buffers();

	std::string make_output_filename(const std::string &p_dir, const std::string &p_prefix, const std::string &p_label, const std::string &p_ext) const;

	RenderingDevice *rd_ = nullptr;
	RenderingDeviceDriver *driver_ = nullptr;
	std::string device_name_;
	std::string api_name_;
	std::unique_ptr<RdFrameGpuProfiler> profiler_;

	mutable std::mutex state_mutex_;
	std::condition_variable state_cv_;
	std::atomic<CapturePhase> phase_{ CapturePhase::IDLE };
	bool io_busy_ = false;
	std::atomic<uint32_t> rec_active_{ 0u }; // P0-2: Refcount of active render-thread rec_*() calls.
	uint64_t armed_epoch_ = 0;
	uint32_t warmup_remaining_ = 0;
	uint32_t frame_f_slot_ = 0;
	uint32_t frame_f1_slot_ = 0;
	bool frame_f1_submitted_ = false;
	SnapshotRequest active_req_{};
	std::string frame_f_report_;
	uint64_t frame_begin_us_ = 0;

	// Status fields protected by state_mutex_.
	uint64_t completed_captures_ = 0;
	uint64_t aborted_captures_ = 0;
	std::string last_output_path_;
	std::string last_prof_report_;
	std::string last_error_;
	std::string last_present_sha256_;
	uint32_t last_present_width_ = 0;
	uint32_t last_present_height_ = 0;

	// Streaming writer & logical handle relocation state (render thread during FRAME_F1_ACTIVE).
	StreamWriter writer_;
	LogicalState logical_;
	bool internal_readback_guard_ = false; // Re-entrancy guard during read-only initial snapshot readbacks.
	bool in_lifecycle_hook_guard_ = false; // Prevents recursive _begin_frame/_end_frame during synchronous readback.
	uint32_t suppress_recording_depth_ = 0; // Suppresses nested rec_* during internal list splits / screen blit passes.
	bool auto_log_on_complete_ = false;
	bool auto_quit_on_complete_ = false;

	// RAII scope guard for render-thread rec_*() calls so abort_and_wait() never races with recording.
	class RecScopeGuard {
		RdFrameCaptureCoordinator *coord_ = nullptr;
		bool active_ = false;
	public:
		explicit RecScopeGuard(RdFrameCaptureCoordinator *p_coord) :
				coord_(p_coord) {
			if (!coord_ || coord_->internal_readback_guard_ || coord_->suppress_recording_depth_ > 0) {
				return;
			}
			coord_->rec_active_.fetch_add(1u, std::memory_order_acq_rel);
			if (coord_->phase_.load(std::memory_order_acquire) == CapturePhase::FRAME_F1_ACTIVE &&
					!g_rd_cap_abort_req.load(std::memory_order_acquire)) {
				active_ = true;
			} else {
				if (coord_->rec_active_.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
					coord_->state_cv_.notify_all();
				}
			}
		}
		~RecScopeGuard() {
			if (active_ && coord_) {
				if (coord_->rec_active_.fetch_sub(1u, std::memory_order_acq_rel) == 1u &&
						g_rd_cap_abort_req.load(std::memory_order_acquire)) {
					coord_->state_cv_.notify_all();
				}
			}
		}
		explicit operator bool() const noexcept { return active_; }
	};

	// Resource metadata bank (protected by meta_mutex_).
	mutable std::mutex meta_mutex_;
	std::unordered_map<uint64_t, RecordedBufferMeta> buffers_;
	std::unordered_map<uint64_t, RecordedTextureMeta> textures_;
	std::unordered_map<uint64_t, RecordedSamplerMeta> samplers_;
	std::unordered_map<uint64_t, RecordedShaderMeta> shaders_;
	std::unordered_map<uint64_t, RecordedVertexArrayMeta> vertex_arrays_;
	std::unordered_map<uint64_t, RecordedIndexArrayMeta> index_arrays_;
	std::unordered_map<uint64_t, RecordedFramebufferMeta> framebuffers_;
	std::unordered_map<uint64_t, RecordedUniformSetMeta> uniform_sets_;
	std::unordered_map<uint64_t, RecordedRenderPipelineMeta> render_pipelines_;
	std::unordered_map<uint64_t, RecordedComputePipelineMeta> compute_pipelines_;
	std::unordered_map<uint64_t, std::string> shader_driver_names_;
};

} // namespace rd_capture
