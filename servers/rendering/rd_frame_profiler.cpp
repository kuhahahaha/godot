/**************************************************************************/
/*  rd_frame_profiler.cpp                                                 */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/

#include "rd_frame_profiler.h"

#ifdef RD_ENABLED

#include <algorithm>
#include <cstdio>
#include <unordered_map>

RdFrameGpuProfiler::~RdFrameGpuProfiler() {
	finalize();
}

void RdFrameGpuProfiler::initialize(RenderingDeviceDriver *p_driver, const std::string &p_device_name, const std::string &p_api_name, uint32_t p_timestamp_valid_bits) {
	driver_ = p_driver;
	device_name_ = p_device_name;
	api_name_ = p_api_name;
	timestamp_valid_bits_ = (p_timestamp_valid_bits == 0u || p_timestamp_valid_bits > 64u) ? 64u : p_timestamp_valid_bits;
}

void RdFrameGpuProfiler::finalize() {
	active_.store(false, std::memory_order_release);
	pending_readback_ = false;
	scopes_.clear();
	if (driver_ && query_pool_) {
		driver_->timestamp_query_pool_free(query_pool_);
		query_pool_ = RenderingDeviceDriver::QueryPoolID();
	}
	driver_ = nullptr;
}

const char *RdFrameGpuProfiler::category_name(ScopeCategory p_cat) {
	switch (p_cat) {
		case ScopeCategory::RenderPass:
			return "RenderPass";
		case ScopeCategory::ComputeDispatch:
			return "ComputeDispatch";
		case ScopeCategory::BufferTransfer:
			return "BufferTransfer";
		case ScopeCategory::BufferReadback:
			return "BufferReadback";
		case ScopeCategory::TextureCopy:
			return "TextureCopy";
		case ScopeCategory::TextureUpload:
			return "TextureUpload";
		case ScopeCategory::TextureReadback:
			return "TextureReadback";
		case ScopeCategory::TextureClear:
			return "TextureClear";
		case ScopeCategory::AccelStruct:
			return "AccelStruct";
		default:
			return "Other";
	}
}

uint64_t RdFrameGpuProfiler::safe_timestamp_delta_ticks(uint64_t p_t0, uint64_t p_t1, uint32_t p_valid_bits) {
	const uint32_t bits = (p_valid_bits == 0u || p_valid_bits > 64u) ? 64u : p_valid_bits;
	const uint64_t mask = (bits == 64u) ? ~0ull : ((1ull << bits) - 1ull);
	const uint64_t a = p_t0 & mask;
	const uint64_t b = p_t1 & mask;
	const uint64_t dt = (b - a) & mask;
	// Half-range reverse-jitter guard: discard 1-tick backward glitches.
	if (dt > (mask >> 1)) {
		return 0ull;
	}
	return dt;
}

bool RdFrameGpuProfiler::begin_frame(uint32_t p_frame_slot, uint64_t p_frame_index, RenderingDeviceDriver::CommandBufferID p_cmd_buffer, uint64_t p_abort_epoch) {
	if (!driver_ || !p_cmd_buffer) {
		return false;
	}
	// Lazily create QueryPool on first Frame F activation -> zero idle VRAM/overhead.
	if (!query_pool_) {
		query_pool_ = driver_->timestamp_query_pool_create(kQueryPoolCapacity);
		if (!query_pool_) {
			return false;
		}
	}
	scopes_.clear();
	scopes_.reserve(256);
	cpu_split_ = {};
	cpu_split_.frame_index = p_frame_index;
	pending_frame_slot_ = p_frame_slot;
	active_abort_epoch_ = p_abort_epoch;
	next_query_index_ = 2u;
	submitted_watermark_ = 0u;
	active_open_cb_id_ = 0u;
	active_open_scope_ = -1;
	frame_begin_written_ = false;
	frame_end_written_ = false;
	pending_readback_ = false;

	driver_->command_timestamp_query_pool_reset(p_cmd_buffer, query_pool_, kQueryPoolCapacity);
	driver_->command_timestamp_write(p_cmd_buffer, query_pool_, 0u);
	frame_begin_written_ = true;
	submitted_watermark_ = 1u;
	active_.store(true, std::memory_order_release);
	return true;
}

int32_t RdFrameGpuProfiler::begin_scope(RenderingDeviceDriver::CommandBufferID p_cmd_buffer, const ScopeMeta &p_meta) {
	if (!active_.load(std::memory_order_relaxed) || !driver_ || !query_pool_ || !p_cmd_buffer) {
		return -1;
	}
	// Same-CB nesting guard: ignore nested implicit passes on the same command buffer.
	if (active_open_scope_ >= 0 && active_open_cb_id_ == p_cmd_buffer.id) {
		return -1;
	}
	if (scopes_.size() >= kMaxScopes || next_query_index_ + 2u > kQueryPoolCapacity) {
		return -1;
	}

	const uint32_t q_begin = next_query_index_++;
	const uint32_t q_end = next_query_index_++;
	driver_->command_timestamp_write(p_cmd_buffer, query_pool_, q_begin);

	RecordedScope rec{};
	rec.meta = p_meta;
	rec.q_begin = q_begin;
	rec.q_end = q_end;
	rec.cb_id = p_cmd_buffer.id;
	rec.closed = false;

	const int32_t idx = static_cast<int32_t>(scopes_.size());
	scopes_.push_back(std::move(rec));
	active_open_scope_ = idx;
	active_open_cb_id_ = p_cmd_buffer.id;
	return idx;
}

void RdFrameGpuProfiler::end_scope(RenderingDeviceDriver::CommandBufferID p_cmd_buffer, int32_t p_scope_index) {
	if (p_scope_index < 0 || !active_.load(std::memory_order_relaxed) || !driver_ || !query_pool_ || !p_cmd_buffer) {
		return;
	}
	const size_t u = static_cast<size_t>(p_scope_index);
	if (u >= scopes_.size() || scopes_[u].closed) {
		return;
	}
	driver_->command_timestamp_write(p_cmd_buffer, query_pool_, scopes_[u].q_end);
	scopes_[u].closed = true;
	if (scopes_[u].q_end + 1u > submitted_watermark_) {
		submitted_watermark_ = scopes_[u].q_end + 1u;
	}
	if (active_open_scope_ == p_scope_index) {
		active_open_scope_ = -1;
		active_open_cb_id_ = 0u;
	}
}

void RdFrameGpuProfiler::end_frame(RenderingDeviceDriver::CommandBufferID p_cmd_buffer, const CpuSplit &p_cpu_split) {
	if (!active_.load(std::memory_order_relaxed)) {
		return;
	}
	cpu_split_ = p_cpu_split;
	if (driver_ && query_pool_ && p_cmd_buffer && frame_begin_written_) {
		driver_->command_timestamp_write(p_cmd_buffer, query_pool_, 1u);
		frame_end_written_ = true;
		if (submitted_watermark_ < 2u) {
			submitted_watermark_ = 2u;
		}
	}
	active_.store(false, std::memory_order_release);
	pending_readback_ = true;
}

void RdFrameGpuProfiler::on_command_buffers_aborted() {
	active_.store(false, std::memory_order_release);
	pending_readback_ = false;
	frame_begin_written_ = false;
	frame_end_written_ = false;
	submitted_watermark_ = 0u;
	active_open_scope_ = -1;
	active_open_cb_id_ = 0u;
	scopes_.clear();
}

std::string RdFrameGpuProfiler::finish_and_format_report() {
	if (!pending_readback_ || !driver_ || !query_pool_ || submitted_watermark_ < 2u) {
		pending_readback_ = false;
		return std::string();
	}
	pending_readback_ = false;

	const uint32_t query_count = std::min<uint32_t>(submitted_watermark_, kQueryPoolCapacity);
	std::vector<uint64_t> raw(query_count, 0ull);
	driver_->timestamp_query_pool_get_results(query_pool_, query_count, raw.data());

	auto ticks_to_ms = [&](uint64_t t0, uint64_t t1) -> double {
		const uint64_t dt_ticks = safe_timestamp_delta_ticks(t0, t1, timestamp_valid_bits_);
		if (dt_ticks == 0ull) {
			return 0.0;
		}
		const uint64_t ns = driver_->timestamp_query_result_to_time(dt_ticks);
		// 10-second outlier filter (driver clock glitch guard).
		if (ns > 10000000000ull) {
			return 0.0;
		}
		return static_cast<double>(ns) * 1e-6;
	};

	const double gpu_total_ms = (frame_begin_written_ && frame_end_written_) ? ticks_to_ms(raw[0], raw[1]) : 0.0;

	std::vector<ResolvedScope> resolved;
	resolved.reserve(scopes_.size());
	for (const RecordedScope &s : scopes_) {
		if (!s.closed || s.q_end >= query_count || s.q_begin >= query_count) {
			continue;
		}
		ResolvedScope r{};
		r.meta = s.meta;
		if (r.meta.shader_name.empty() && r.meta.shader_id != 0 && shader_name_resolver_) {
			r.meta.shader_name = shader_name_resolver_(r.meta.shader_id);
		}
		r.gpu_ms = ticks_to_ms(raw[s.q_begin], raw[s.q_end]);
		resolved.push_back(std::move(r));
	}

	return format_report(device_name_, api_name_, cpu_split_, gpu_total_ms, resolved);
}

std::string RdFrameGpuProfiler::format_report(const std::string &p_device_name, const std::string &p_api_name,
		const CpuSplit &p_cpu, double p_gpu_total_ms, const std::vector<ResolvedScope> &p_scopes) {
	std::string out;
	out.reserve(8192);
	char line[512];

	double cat_ms[static_cast<size_t>(ScopeCategory::Count)] = {};
	uint32_t cat_cnt[static_cast<size_t>(ScopeCategory::Count)] = {};
	double gpu_scoped_sum_ms = 0.0;

	struct ShaderAgg {
		std::string name;
		double total_ms = 0.0;
		uint32_t calls = 0;
		uint32_t draws = 0;
		uint32_t dispatches = 0;
	};
	std::unordered_map<std::string, ShaderAgg> shader_map;

	for (const ResolvedScope &rs : p_scopes) {
		const size_t ci = static_cast<size_t>(rs.meta.category);
		if (ci < static_cast<size_t>(ScopeCategory::Count)) {
			cat_ms[ci] += rs.gpu_ms;
			cat_cnt[ci] += 1u;
		}
		gpu_scoped_sum_ms += rs.gpu_ms;
		if (!rs.meta.shader_name.empty() || rs.meta.shader_id != 0u) {
			const std::string key = !rs.meta.shader_name.empty()
					? rs.meta.shader_name
					: ("shader_0x" + std::to_string(rs.meta.shader_id));
			auto &agg = shader_map[key];
			if (agg.name.empty()) {
				agg.name = key;
			}
			agg.total_ms += rs.gpu_ms;
			agg.calls += 1u;
			agg.draws += rs.meta.draw_count;
			agg.dispatches += rs.meta.dispatch_count;
		}
	}

	const double denom_ms = (p_gpu_total_ms > 0.0001) ? p_gpu_total_ms : (gpu_scoped_sum_ms > 0.0001 ? gpu_scoped_sum_ms : 1.0);

	std::snprintf(line, sizeof(line),
			"[HW_PROFILE_HEADER] device=\"%s\" api=\"%s\" frame=%llu scopes=%zu\n",
			p_device_name.c_str(), p_api_name.c_str(),
			static_cast<unsigned long long>(p_cpu.frame_index), p_scopes.size());
	out += line;

	std::snprintf(line, sizeof(line),
			"[HW_FRAME_SPLIT] wall=%.3fms graph_compile=%.3fms transfer_cpu=%.3fms submit_cpu=%.3fms fence_wait=%.3fms gpu_total=%.3fms gpu_scoped_sum=%.3fms submits=%u cbs=%u passes=%u draws=%u dispatches=%u barriers=%u\n",
			static_cast<double>(p_cpu.frame_wall_us) * 1e-3,
			static_cast<double>(p_cpu.graph_compile_us) * 1e-3,
			static_cast<double>(p_cpu.transfer_cpu_us) * 1e-3,
			static_cast<double>(p_cpu.submit_cpu_us) * 1e-3,
			static_cast<double>(p_cpu.fence_wait_us) * 1e-3,
			p_gpu_total_ms,
			gpu_scoped_sum_ms,
			p_cpu.submit_count,
			p_cpu.cmd_buffer_count,
			p_cpu.total_passes,
			p_cpu.total_draws,
			p_cpu.total_dispatches,
			p_cpu.barrier_count);
	out += line;

	out += "[HW_GPU_CATEGORIES]\n";
	for (size_t i = 0; i < static_cast<size_t>(ScopeCategory::Count); ++i) {
		if (cat_cnt[i] == 0u) {
			continue;
		}
		std::snprintf(line, sizeof(line),
				"  %-16s %8.3f ms (%5.1f%%) count=%u\n",
				category_name(static_cast<ScopeCategory>(i)),
				cat_ms[i], (cat_ms[i] * 100.0) / denom_ms, cat_cnt[i]);
		out += line;
	}

	// Top-20 slow scopes.
	std::vector<size_t> order(p_scopes.size());
	for (size_t i = 0; i < p_scopes.size(); ++i) {
		order[i] = i;
	}
	std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
		return p_scopes[a].gpu_ms > p_scopes[b].gpu_ms;
	});
	const size_t top_n = std::min<size_t>(20u, order.size());
	for (size_t rank = 0; rank < top_n; ++rank) {
		const ResolvedScope &rs = p_scopes[order[rank]];
		const char *pname = rs.meta.pass_name.empty() ? "<unnamed>" : rs.meta.pass_name.c_str();
		const char *sname = rs.meta.shader_name.empty() ? "-" : rs.meta.shader_name.c_str();
		std::snprintf(line, sizeof(line),
				"[HW_GPU_TOP%02zu] %7.3f ms (%5.1f%%) cat=%s pass=\"%s\" res=%ux%u msaa=%ux mrt=%u depth=%u draws=%u disp=%u shader=\"%s\"\n",
				rank + 1, rs.gpu_ms, (rs.gpu_ms * 100.0) / denom_ms,
				category_name(rs.meta.category), pname,
				rs.meta.width, rs.meta.height, rs.meta.msaa_samples, rs.meta.mrt_count,
				rs.meta.has_depth ? 1u : 0u, rs.meta.draw_count, rs.meta.dispatch_count, sname);
		out += line;
	}

	// Top-15 slow shaders.
	std::vector<ShaderAgg> shaders;
	shaders.reserve(shader_map.size());
	for (const auto &kv : shader_map) {
		shaders.push_back(kv.second);
	}
	std::stable_sort(shaders.begin(), shaders.end(), [](const ShaderAgg &a, const ShaderAgg &b) {
		return a.total_ms > b.total_ms;
	});
	const size_t top_sh = std::min<size_t>(15u, shaders.size());
	for (size_t rank = 0; rank < top_sh; ++rank) {
		const ShaderAgg &sh = shaders[rank];
		std::snprintf(line, sizeof(line),
				"[HW_GPU_SH%02zu] %7.3f ms (%5.1f%%) calls=%u draws=%u disp=%u shader=\"%s\"\n",
				rank + 1, sh.total_ms, (sh.total_ms * 100.0) / denom_ms,
				sh.calls, sh.draws, sh.dispatches, sh.name.c_str());
		out += line;
	}

	// TBDR bandwidth audit (flag RenderPasses with LOAD or MSAA/Depth STORE).
	uint32_t tbdr_flags = 0u;
	for (size_t rank = 0; rank < order.size() && tbdr_flags < 10u; ++rank) {
		const ResolvedScope &rs = p_scopes[order[rank]];
		if (rs.meta.category != ScopeCategory::RenderPass) {
			continue;
		}
		if (rs.meta.has_color_load || rs.meta.has_depth_load || rs.meta.has_msaa_store) {
			if (tbdr_flags == 0u) {
				out += "[HW_TBDR_AUDIT]\n";
			}
			std::snprintf(line, sizeof(line),
					"  WARN pass=\"%s\" %7.3f ms res=%ux%u msaa=%ux color_load=%u depth_load=%u depth_store=%u msaa_store=%u\n",
					rs.meta.pass_name.empty() ? "<unnamed>" : rs.meta.pass_name.c_str(),
					rs.gpu_ms, rs.meta.width, rs.meta.height, rs.meta.msaa_samples,
					rs.meta.has_color_load ? 1u : 0u,
					rs.meta.has_depth_load ? 1u : 0u,
					rs.meta.has_depth_store ? 1u : 0u,
					rs.meta.has_msaa_store ? 1u : 0u);
			out += line;
			++tbdr_flags;
		}
	}

	return out;
}

#endif // RD_ENABLED
