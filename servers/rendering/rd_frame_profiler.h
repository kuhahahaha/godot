/**************************************************************************/
/*  rd_frame_profiler.h                                                   */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Phase 1 — Frame F: Zero-Perturbation Hardware GPU/CPU Frame Profiler.  */
/*                                                                        */
/* - Steady-state idle cost: 1 relaxed atomic load (zero locks/allocs).   */
/* - Strictly inserts hardware GPU timestamps OUTSIDE RenderPasses        */
/*   (Vulkan BOTTOM_OF_PIPE + Metal MTLCounterSampleBuffer) for 100%      */
/*   TBDR & VVL compliance.                                               */
/* - Guards against 32-bit wrap-around, reverse jitter, aborted CBs, and  */
/*   same-CB nesting.                                                     */
/**************************************************************************/

#pragma once

#include "servers/rendering/rendering_device_driver.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

class RdFrameGpuProfiler {
public:
	static constexpr uint32_t kMaxScopes = 1024u;
	static constexpr uint32_t kQueryPoolCapacity = kMaxScopes * 2u + 2u; // +2 for frame begin/end

	enum class ScopeCategory : uint8_t {
		RenderPass = 0,
		ComputeDispatch = 1,
		BufferTransfer = 2,
		BufferReadback = 3,
		TextureCopy = 4,
		TextureUpload = 5,
		TextureReadback = 6,
		TextureClear = 7,
		AccelStruct = 8,
		Count = 9,
	};

	struct ScopeMeta {
		ScopeCategory category = ScopeCategory::RenderPass;
		std::string pass_name;
		std::string shader_name;
		uint64_t shader_id = 0;
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t msaa_samples = 1;
		uint32_t mrt_count = 0;
		bool has_depth = false;
		uint32_t draw_count = 0;
		uint32_t dispatch_count = 0;
		// TBDR Load/Store bandwidth audit flags
		bool has_color_load = false;
		bool has_depth_load = false;
		bool has_depth_store = false;
		bool has_msaa_store = false;
	};

	struct CpuSplit {
		uint64_t frame_index = 0;
		uint64_t frame_wall_us = 0;
		uint64_t graph_compile_us = 0;
		uint64_t transfer_cpu_us = 0;
		uint64_t submit_cpu_us = 0;
		uint64_t fence_wait_us = 0;
		uint32_t submit_count = 0;
		uint32_t cmd_buffer_count = 0;
		uint32_t barrier_count = 0;
		uint32_t total_passes = 0;
		uint32_t total_draws = 0;
		uint32_t total_dispatches = 0;
	};

	RdFrameGpuProfiler() = default;
	~RdFrameGpuProfiler();

	RdFrameGpuProfiler(const RdFrameGpuProfiler &) = delete;
	RdFrameGpuProfiler &operator=(const RdFrameGpuProfiler &) = delete;

	void initialize(RenderingDeviceDriver *p_driver, const std::string &p_device_name, const std::string &p_api_name, uint32_t p_timestamp_valid_bits = 64u);
	void finalize();
	void set_shader_name_resolver(std::function<std::string(uint64_t)> p_resolver) {
		shader_name_resolver_ = std::move(p_resolver);
	}

	// Steady-state hot path: single relaxed atomic load.
	bool is_active() const noexcept {
		return active_.load(std::memory_order_relaxed);
	}

	bool has_pending_readback() const noexcept {
		return pending_readback_;
	}

	uint32_t pending_frame_slot() const noexcept {
		return pending_frame_slot_;
	}

	uint64_t active_abort_epoch() const noexcept {
		return active_abort_epoch_;
	}

	// Begin profiling Frame F on the current frame slot and command buffer.
	bool begin_frame(uint32_t p_frame_slot, uint64_t p_frame_index, RenderingDeviceDriver::CommandBufferID p_cmd_buffer, uint64_t p_abort_epoch);

	// Called around each top-level RDG command OUTSIDE RenderPass.
	// Returns scope index (>= 0) if active & recorded, or -1 if skipped/nested/full.
	int32_t begin_scope(RenderingDeviceDriver::CommandBufferID p_cmd_buffer, const ScopeMeta &p_meta);
	void end_scope(RenderingDeviceDriver::CommandBufferID p_cmd_buffer, int32_t p_scope_index);

	// Mark frame end timestamp on final command buffer and seal watermark.
	void end_frame(RenderingDeviceDriver::CommandBufferID p_cmd_buffer, const CpuSplit &p_cpu_split);

	// Called if recording/submit failed or CB was aborted so unwritten queries are never resolved.
	void on_command_buffers_aborted();

	// Must be called after Frame F's fence has completed. Resolves GPU queries and formats CAP_PROF UTF-8 report.
	std::string finish_and_format_report();

	// Pure math helper (exposed for unit tests): compute safe delta with wrap-around & jitter guards.
	static uint64_t safe_timestamp_delta_ticks(uint64_t p_t0, uint64_t p_t1, uint32_t p_valid_bits);

	// Pure report formatter (exposed for unit tests / offline self-check).
	struct ResolvedScope {
		ScopeMeta meta;
		double gpu_ms = 0.0;
	};
	static std::string format_report(const std::string &p_device_name, const std::string &p_api_name,
			const CpuSplit &p_cpu, double p_gpu_total_ms, const std::vector<ResolvedScope> &p_scopes);

	static const char *category_name(ScopeCategory p_cat);

private:
	struct RecordedScope {
		ScopeMeta meta;
		uint32_t q_begin = 0;
		uint32_t q_end = 0;
		uint64_t cb_id = 0;
		bool closed = false;
	};

	RenderingDeviceDriver *driver_ = nullptr;
	std::string device_name_;
	std::string api_name_;
	uint32_t timestamp_valid_bits_ = 64u;

	RenderingDeviceDriver::QueryPoolID query_pool_;
	std::atomic<bool> active_{ false };
	bool pending_readback_ = false;
	uint32_t pending_frame_slot_ = 0;
	uint64_t active_abort_epoch_ = 0;
	bool frame_begin_written_ = false;
	bool frame_end_written_ = false;
	uint32_t next_query_index_ = 2u; // 0 = frame begin, 1 = frame end
	uint32_t submitted_watermark_ = 0u;
	uint64_t active_open_cb_id_ = 0u; // Same-CB nesting guard
	int32_t active_open_scope_ = -1;

	CpuSplit cpu_split_{};
	std::vector<RecordedScope> scopes_;
	std::function<std::string(uint64_t)> shader_name_resolver_;
};
