/**************************************************************************/
/*  rd_frame_capture.cpp                                                  */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Dual-Frame Coordinated Hardware Profiler (Frame F) + Self-Contained    */
/* Streaming RD Frame Capture (Frame F+1) + Triple Race-Free Abort.       */
/**************************************************************************/

#include "servers/rendering/rd_frame_capture.h"

#ifdef RD_ENABLED

#include "core/os/os.h"
#include "servers/rendering/rendering_device.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>

#if defined(_WIN32)
#include <direct.h>
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace rd_capture {

// Triple race-free lock-free global controls (zero setenv/unsetenv!).
std::atomic<bool> g_rd_cap_enabled{ false };
std::atomic<bool> g_rd_cap_abort_req{ false };
std::atomic<uint64_t> g_rd_cap_abort_epoch{ 0u };

namespace {

static std::string sanitize_label(const std::string &p_raw) {
	std::string out;
	out.reserve(std::min<size_t>(p_raw.size(), 48u));
	for (char c : p_raw) {
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
			out.push_back(c);
			if (out.size() >= 48u) {
				break;
			}
		} else if (c == ' ' || c == '/' || c == '\\' || c == '.') {
			if (!out.empty() && out.back() != '_') {
				out.push_back('_');
			}
		}
	}
	if (out.empty()) {
		out = "snap";
	}
	return out;
}

static void ensure_dir_exists(const std::string &p_dir) {
	if (p_dir.empty()) {
		return;
	}
#if defined(_WIN32)
	::_mkdir(p_dir.c_str());
#else
	::mkdir(p_dir.c_str(), 0755);
#endif
}

static std::string format_timestamp_compact() {
	const auto now = std::chrono::system_clock::now();
	const std::time_t t = std::chrono::system_clock::to_time_t(now);
	std::tm tm_buf{};
#if defined(_WIN32)
	localtime_s(&tm_buf, &t);
#else
	localtime_r(&t, &tm_buf);
#endif
	const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d_%03d",
			tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
			tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec, int(ms));
	return std::string(buf);
}

static void write_attachment_formats(ByteWriter &w, const std::vector<RecordedAttachmentFormat> &p_atts) {
	w.write_u32(static_cast<uint32_t>(p_atts.size()));
	for (const auto &a : p_atts) {
		w.write_u32(a.format);
		w.write_u32(a.samples);
		w.write_u32(a.usage_flags);
	}
}

static void write_fb_passes(ByteWriter &w, const std::vector<RecordedFramebufferPass> &p_passes) {
	w.write_u32(static_cast<uint32_t>(p_passes.size()));
	for (const auto &p : p_passes) {
		w.write_u32(static_cast<uint32_t>(p.color_attachments.size()));
		for (int32_t idx : p.color_attachments) {
			w.write_i32(idx);
		}
		w.write_u32(static_cast<uint32_t>(p.input_attachments.size()));
		for (int32_t idx : p.input_attachments) {
			w.write_i32(idx);
		}
		w.write_u32(static_cast<uint32_t>(p.resolve_attachments.size()));
		for (int32_t idx : p.resolve_attachments) {
			w.write_i32(idx);
		}
		w.write_u32(static_cast<uint32_t>(p.preserve_attachments.size()));
		for (int32_t idx : p.preserve_attachments) {
			w.write_i32(idx);
		}
		w.write_i32(p.depth_attachment);
		w.write_i32(p.depth_resolve_attachment);
	}
}

static void write_vertex_attrs(ByteWriter &w, const std::vector<RecordedVertexAttr> &p_attrs) {
	w.write_u32(static_cast<uint32_t>(p_attrs.size()));
	for (const auto &a : p_attrs) {
		w.write_u32(a.location);
		w.write_u32(a.offset);
		w.write_u32(a.format);
		w.write_u32(a.stride);
		w.write_u32(a.frequency);
		w.write_u32(a.binding);
	}
}

static void write_spec_consts(ByteWriter &w, const std::vector<RecordedSpecConst> &p_sc) {
	w.write_u32(static_cast<uint32_t>(p_sc.size()));
	for (const auto &s : p_sc) {
		w.write_u32(s.type);
		w.write_u32(s.constant_id);
		w.write_u32(s.raw_value);
	}
}

static void write_stencil_op(ByteWriter &w, const RecordedStencilOpState &p_st) {
	w.write_u32(p_st.fail);
	w.write_u32(p_st.pass);
	w.write_u32(p_st.depth_fail);
	w.write_u32(p_st.compare);
	w.write_u32(p_st.compare_mask);
	w.write_u32(p_st.write_mask);
	w.write_u32(p_st.reference);
}

static bool is_color_readable_format(uint32_t p_fmt) {
	// Skip depth/stencil formats from color readback; they are cleared/written by draw passes.
	const auto fmt = static_cast<RDD::DataFormat>(p_fmt);
	switch (fmt) {
		case RDD::DATA_FORMAT_D16_UNORM:
		case RDD::DATA_FORMAT_X8_D24_UNORM_PACK32:
		case RDD::DATA_FORMAT_D32_SFLOAT:
		case RDD::DATA_FORMAT_S8_UINT:
		case RDD::DATA_FORMAT_D16_UNORM_S8_UINT:
		case RDD::DATA_FORMAT_D24_UNORM_S8_UINT:
		case RDD::DATA_FORMAT_D32_SFLOAT_S8_UINT:
			return false;
		default:
			return true;
	}
}

} // namespace

RdFrameCaptureCoordinator::~RdFrameCaptureCoordinator() {
	finalize();
}

void RdFrameCaptureCoordinator::initialize(RenderingDevice *p_rd, RenderingDeviceDriver *p_driver, const std::string &p_device_name, const std::string &p_api_name, uint32_t p_timestamp_valid_bits) {
	rd_ = p_rd;
	driver_ = p_driver;
	device_name_ = p_device_name;
	api_name_ = p_api_name;
	profiler_ = std::make_unique<RdFrameGpuProfiler>();
	profiler_->initialize(p_driver, p_device_name, p_api_name, p_timestamp_valid_bits);
	profiler_->set_shader_name_resolver([this](uint64_t p_driver_id) {
		return lookup_shader_name(p_driver_id);
	});
}

void RdFrameCaptureCoordinator::finalize() {
	abort_and_wait(250u);
	if (profiler_) {
		profiler_->finalize();
		profiler_.reset();
	}
	{
		std::lock_guard<std::mutex> lock(meta_mutex_);
		buffers_.clear();
		textures_.clear();
		samplers_.clear();
		shaders_.clear();
		vertex_arrays_.clear();
		index_arrays_.clear();
		framebuffers_.clear();
		uniform_sets_.clear();
		render_pipelines_.clear();
		compute_pipelines_.clear();
		shader_driver_names_.clear();
	}
	rd_ = nullptr;
	driver_ = nullptr;
}

void RdFrameCaptureCoordinator::set_enabled(bool p_enabled) {
	const bool prev = g_rd_cap_enabled.exchange(p_enabled, std::memory_order_seq_cst);
	if (!p_enabled && prev) {
		abort_and_wait(250u);
	} else if (p_enabled) {
		g_rd_cap_abort_req.store(false, std::memory_order_seq_cst);
	}
}

bool RdFrameCaptureCoordinator::request_snapshot(const SnapshotRequest &p_req) {
	if (p_req.output_dir.empty()) {
		std::lock_guard<std::mutex> lock(state_mutex_);
		last_error_ = "output_dir is empty";
		return false;
	}

	std::lock_guard<std::mutex> lock(state_mutex_);
	if (phase_.load(std::memory_order_acquire) != CapturePhase::IDLE || io_busy_ || rec_active_.load(std::memory_order_acquire) != 0u) {
		last_error_ = "capture already in progress";
		return false;
	}
	// P2-16: Only clear g_rd_cap_abort_req AFTER confirming IDLE && !io_busy_ under state_mutex_.
	if (!p_req.profile_only && !g_rd_cap_enabled.load(std::memory_order_acquire)) {
		g_rd_cap_enabled.store(true, std::memory_order_seq_cst);
	}
	g_rd_cap_abort_req.store(false, std::memory_order_seq_cst);

	active_req_ = p_req;
	armed_epoch_ = g_rd_cap_abort_epoch.load(std::memory_order_seq_cst);
	warmup_remaining_ = p_req.warmup_frames;
	frame_f_report_.clear();
	last_error_.clear();
	frame_f1_submitted_ = false;
	phase_.store(warmup_remaining_ > 0 ? CapturePhase::WARMUP : CapturePhase::FRAME_F_ACTIVE, std::memory_order_release);
	return true;
}

void RdFrameCaptureCoordinator::abort_and_wait(uint32_t p_timeout_ms) {
	g_rd_cap_abort_req.store(true, std::memory_order_seq_cst);
	g_rd_cap_abort_epoch.fetch_add(1u, std::memory_order_seq_cst);

	std::unique_lock<std::mutex> lock(state_mutex_);
	if (phase_.load(std::memory_order_acquire) != CapturePhase::IDLE || io_busy_ || rec_active_.load(std::memory_order_acquire) != 0u) {
		state_cv_.wait_for(lock, std::chrono::milliseconds(p_timeout_ms), [this]() {
			const CapturePhase cur = phase_.load(std::memory_order_acquire);
			return !io_busy_ && rec_active_.load(std::memory_order_acquire) == 0u && cur != CapturePhase::FRAME_F1_ACTIVE;
		});
		// P0-2: Never touch render-thread-owned writer_/logical_ while render thread is still inside
		// FRAME_F1_ACTIVE or an active rec_*() call; render thread will observe abort_epoch and discard safely.
		const CapturePhase cur = phase_.load(std::memory_order_acquire);
		if (!io_busy_ && rec_active_.load(std::memory_order_acquire) == 0u && cur != CapturePhase::FRAME_F1_ACTIVE) {
			abort_active_stream_locked("aborted by user");
		}
	}
}

CaptureStatus RdFrameCaptureCoordinator::get_status() const {
	std::lock_guard<std::mutex> lock(state_mutex_);
	CaptureStatus st{};
	st.enabled = g_rd_cap_enabled.load(std::memory_order_acquire);
	st.phase = phase_.load(std::memory_order_acquire);
	st.abort_epoch = g_rd_cap_abort_epoch.load(std::memory_order_acquire);
	st.completed_captures = completed_captures_;
	st.aborted_captures = aborted_captures_;
	st.last_output_path = last_output_path_;
	st.last_prof_report = last_prof_report_;
	st.last_error = last_error_;
	st.last_present_sha256 = last_present_sha256_;
	st.last_present_width = last_present_width_;
	st.last_present_height = last_present_height_;
	return st;
}

bool RdFrameCaptureCoordinator::is_aborted_for_epoch(uint64_t p_epoch) const noexcept {
	return g_rd_cap_abort_req.load(std::memory_order_acquire) ||
			g_rd_cap_abort_epoch.load(std::memory_order_acquire) != p_epoch;
}

void RdFrameCaptureCoordinator::abort_active_stream_locked(const std::string &p_reason) {
	if (writer_.is_open()) {
		writer_.abort_and_discard();
	}
	logical_.clear();
	if (profiler_ && profiler_->is_active()) {
		profiler_->on_command_buffers_aborted();
	}
	if (phase_.load(std::memory_order_acquire) != CapturePhase::IDLE) {
		aborted_captures_++;
		last_error_ = p_reason;
	}
	phase_.store(CapturePhase::IDLE, std::memory_order_release);
	frame_f1_submitted_ = false;
	state_cv_.notify_all();
}

std::string RdFrameCaptureCoordinator::make_output_filename(const std::string &p_dir, const std::string &p_prefix, const std::string &p_label, const std::string &p_ext) const {
	std::string dir = p_dir;
	while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) {
		dir.pop_back();
	}
	return dir + "/" + p_prefix + sanitize_label(p_label) + "_" + format_timestamp_compact() + p_ext;
}

bool RdFrameCaptureCoordinator::write_profile_only_file_unlocked(uint64_t p_epoch, const SnapshotRequest &p_req, const std::string &p_report, std::string &r_out_path, std::string &r_err) {
	if (is_aborted_for_epoch(p_epoch)) {
		r_err = "aborted before profile write";
		return false;
	}
	ensure_dir_exists(p_req.output_dir);
	const std::string final_path = make_output_filename(p_req.output_dir, "rd_prof_snap_", p_req.label, ".txt");
	const std::string tmp_path = final_path + ".tmp";

	std::FILE *fp = std::fopen(tmp_path.c_str(), "wb");
	if (!fp) {
		r_err = "failed to open profile temp file: " + tmp_path;
		return false;
	}
	const bool write_ok = p_report.empty() || (std::fwrite(p_report.data(), 1, p_report.size(), fp) == p_report.size());
	std::fflush(fp);
	std::fclose(fp);

	// Pre-rename abort check
	if (!write_ok || is_aborted_for_epoch(p_epoch)) {
		std::remove(tmp_path.c_str());
		r_err = "aborted before profile rename";
		return false;
	}
	if (std::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
		std::remove(tmp_path.c_str());
		r_err = "failed to rename profile snapshot";
		return false;
	}
	// Post-rename abort double-check (eliminates rename-window race!)
	if (is_aborted_for_epoch(p_epoch)) {
		std::remove(final_path.c_str());
		r_err = "aborted during profile rename";
		return false;
	}
	r_out_path = final_path;
	return true;
}

void RdFrameCaptureCoordinator::on_begin_frame(uint32_t p_frame_slot, uint64_t p_frame_index, RenderingDeviceDriver::CommandBufferID p_cmd_buffer) {
	// Zero-overhead steady-state fast path: 1 relaxed atomic load!
	if (in_lifecycle_hook_guard_) {
		return;
	}
	const CapturePhase cur_phase = phase_.load(std::memory_order_relaxed);
	if (cur_phase == CapturePhase::IDLE) {
		return;
	}

	struct HookGuard {
		bool &flag;
		explicit HookGuard(bool &f) : flag(f) { flag = true; }
		~HookGuard() { flag = false; }
	} hook_guard(in_lifecycle_hook_guard_);

	std::unique_lock<std::mutex> lock(state_mutex_);
	if (is_aborted_for_epoch(armed_epoch_)) {
		abort_active_stream_locked("aborted at begin_frame");
		return;
	}

	const CapturePhase p = phase_.load(std::memory_order_acquire);
	if (p == CapturePhase::WARMUP) {
		if (warmup_remaining_ > 0) {
			warmup_remaining_--;
		}
		if (warmup_remaining_ == 0) {
			phase_.store(CapturePhase::FRAME_F_ACTIVE, std::memory_order_release);
			frame_f_slot_ = p_frame_slot;
			frame_begin_us_ = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : 0u;
			if (profiler_) {
				profiler_->begin_frame(p_frame_slot, p_frame_index, p_cmd_buffer, armed_epoch_);
			}
		}
		return;
	}

	if (p == CapturePhase::FRAME_F_ACTIVE) {
		if (profiler_ && !profiler_->is_active() && !profiler_->has_pending_readback()) {
			frame_f_slot_ = p_frame_slot;
			frame_begin_us_ = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : 0u;
			profiler_->begin_frame(p_frame_slot, p_frame_index, p_cmd_buffer, armed_epoch_);
		}
		return;
	}

	if (p == CapturePhase::FRAME_F_WAIT_READBACK) {
		if (profiler_ && profiler_->has_pending_readback() && profiler_->pending_frame_slot() == p_frame_slot) {
			io_busy_ = true;
			const uint64_t expected_epoch = armed_epoch_;
			lock.unlock();

			// Fence for p_frame_slot has just completed in _begin_frame() -> safe GPU timestamp readback!
			std::string report = profiler_->finish_and_format_report();

			lock.lock();
			io_busy_ = false;
			if (is_aborted_for_epoch(expected_epoch)) {
				abort_active_stream_locked("aborted after Frame F readback");
				return;
			}
			frame_f_report_ = std::move(report);
			last_prof_report_ = frame_f_report_;

			if (active_req_.profile_only) {
				io_busy_ = true;
				const SnapshotRequest req_copy = active_req_;
				const std::string report_copy = frame_f_report_;
				lock.unlock();

				std::string out_path, write_err;
				const bool wrote = write_profile_only_file_unlocked(expected_epoch, req_copy, report_copy, out_path, write_err);

				lock.lock();
				io_busy_ = false;
				if (!wrote || is_aborted_for_epoch(expected_epoch)) {
					abort_active_stream_locked(write_err.empty() ? "aborted profile write" : write_err);
				} else {
					last_output_path_ = out_path;
					last_prof_report_ = report_copy;
					last_error_.clear();
					completed_captures_++;
					phase_.store(CapturePhase::IDLE, std::memory_order_release);
					if (auto_log_on_complete_) {
						std::printf("[RD-CAPTURE] AUTO-PROFILE COMPLETE: path=%s\n", out_path.c_str());
						std::fflush(stdout);
						if (auto_quit_on_complete_) {
							lock.unlock();
							std::_Exit(0);
						}
					}
				}
				state_cv_.notify_all();
				return;
			}

			// Transition seamlessly to Frame F+1 self-contained capture!
			frame_f1_slot_ = p_frame_slot;
			frame_f1_submitted_ = false;
			io_busy_ = true;
			const SnapshotRequest req_copy = active_req_;
			lock.unlock();

			const bool started = begin_f1_stream_unlocked(expected_epoch, req_copy);

			lock.lock();
			io_busy_ = false;
			if (!started || is_aborted_for_epoch(expected_epoch)) {
				abort_active_stream_locked("failed to open .rdcap stream for Frame F+1");
				return;
			}
			phase_.store(CapturePhase::FRAME_F1_ACTIVE, std::memory_order_release);
			state_cv_.notify_all();
		}
		return;
	}

	if (p == CapturePhase::FINALIZING && frame_f1_submitted_ && p_frame_slot == frame_f1_slot_) {
		// Frame F+1 fence has now completed! Capture final present pixels read-only and commit .rdcap!
		io_busy_ = true;
		const uint64_t expected_epoch = armed_epoch_;
		const uint64_t target_rid = active_req_.present_texture_rid != 0 ? active_req_.present_texture_rid : logical_.last_drawn_color_tex_rid;
		lock.unlock();

		std::vector<uint8_t> pixels;
		uint32_t pw = 0, ph = 0, pfmt = 0;
		if (rd_ && target_rid != 0 && !is_aborted_for_epoch(expected_epoch)) {
			RecordedTextureMeta tm{};
			bool has_tm = false;
			{
				std::lock_guard<std::mutex> ml(meta_mutex_);
				auto it = textures_.find(target_rid);
				if (it != textures_.end()) {
					tm = it->second;
					has_tm = true;
				}
			}
			if (has_tm && tm.can_readback && !tm.is_discardable && is_color_readable_format(tm.format) && tm.samples == uint32_t(RD::TEXTURE_SAMPLES_1)) {
				struct FinalizeLifecycleGuard {
					bool &flag;
					bool prev;
					explicit FinalizeLifecycleGuard(bool &f) : flag(f), prev(f) { flag = true; }
					~FinalizeLifecycleGuard() { flag = prev; }
				} lg(in_lifecycle_hook_guard_);
				internal_readback_guard_ = true;
				Vector<uint8_t> data = rd_->texture_get_data(RID::from_uint64(target_rid), 0);
				internal_readback_guard_ = false;
				if (!data.is_empty()) {
					pixels.assign(data.ptr(), data.ptr() + data.size());
					pw = tm.width;
					ph = tm.height;
					pfmt = tm.format;
				}
			}
		}

		// P2-16: Perform zlib/SHA-256/disk commit WITHOUT holding state_mutex_!
		std::string out_path, out_sha, fin_err;
		const bool committed = finalize_f1_stream_unlocked(expected_epoch, target_rid, pw, ph, pfmt, pixels.data(), pixels.size(), out_path, out_sha, fin_err);

		lock.lock();
		io_busy_ = false;
		if (!committed || is_aborted_for_epoch(expected_epoch)) {
			abort_active_stream_locked(fin_err.empty() ? "aborted during Frame F+1 finalization" : fin_err);
		} else {
			last_output_path_ = out_path;
			last_present_sha256_ = out_sha;
			last_present_width_ = pw;
			last_present_height_ = ph;
			last_error_.clear();
			completed_captures_++;
			logical_.clear();
			frame_f1_submitted_ = false;
			phase_.store(CapturePhase::IDLE, std::memory_order_release);
			if (auto_log_on_complete_) {
				std::printf("[RD-CAPTURE] AUTO-CAPTURE COMPLETE: path=%s present=%ux%u sha256=%s\n",
						out_path.c_str(), pw, ph, out_sha.c_str());
				std::fflush(stdout);
				if (auto_quit_on_complete_) {
					lock.unlock();
					std::_Exit(0);
				}
			}
		}
		state_cv_.notify_all();
	}
}

void RdFrameCaptureCoordinator::on_end_frame(uint32_t p_frame_slot, RenderingDeviceDriver::CommandBufferID p_cmd_buffer, const RdFrameGpuProfiler::CpuSplit &p_cpu_split) {
	if (in_lifecycle_hook_guard_) {
		return;
	}
	const CapturePhase cur_phase = phase_.load(std::memory_order_relaxed);
	// P0-5: Standalone local GPU profiling (--prof / --self-check) arms profiler_ directly while phase_ == IDLE.
	if (cur_phase == CapturePhase::IDLE) {
		if (profiler_ != nullptr && profiler_->is_active()) {
			profiler_->end_frame(p_cmd_buffer, p_cpu_split);
		}
		return;
	}

	std::lock_guard<std::mutex> lock(state_mutex_);
	if (is_aborted_for_epoch(armed_epoch_)) {
		abort_active_stream_locked("aborted at end_frame");
		return;
	}

	const CapturePhase p = phase_.load(std::memory_order_acquire);
	if (p == CapturePhase::FRAME_F_ACTIVE && profiler_ && profiler_->is_active() && p_frame_slot == frame_f_slot_) {
		RdFrameGpuProfiler::CpuSplit split = p_cpu_split;
		if (frame_begin_us_ > 0 && OS::get_singleton()) {
			const uint64_t now_us = OS::get_singleton()->get_ticks_usec();
			if (now_us >= frame_begin_us_) {
				split.frame_wall_us = now_us - frame_begin_us_;
			}
		}
		profiler_->end_frame(p_cmd_buffer, split);
		phase_.store(CapturePhase::FRAME_F_WAIT_READBACK, std::memory_order_release);
		return;
	}

	if (p == CapturePhase::FRAME_F1_ACTIVE && p_frame_slot == frame_f1_slot_) {
		// Flush any trailing persistent-mapped CPU buffer writes before sealing CMDS.
		flush_all_mapped_persistent_buffers();
		// Seal CMDS chunk before GPU submit; LPIX/PRES + commit happens once fence signals in FINALIZING!
		phase_.store(CapturePhase::FINALIZING, std::memory_order_release);
		frame_f1_submitted_ = true;
		state_cv_.notify_all();
	}
}

void RdFrameCaptureCoordinator::on_frame_submitted(uint32_t p_frame_slot, bool p_succeeded) {
	const CapturePhase cur_phase = phase_.load(std::memory_order_relaxed);
	if (cur_phase == CapturePhase::IDLE || p_succeeded) {
		return;
	}
	std::lock_guard<std::mutex> lock(state_mutex_);
	if (profiler_ && profiler_->pending_frame_slot() == p_frame_slot) {
		profiler_->on_command_buffers_aborted();
	}
	abort_active_stream_locked("command buffer submission failed");
}

bool RdFrameCaptureCoordinator::begin_f1_stream_unlocked(uint64_t p_epoch, const SnapshotRequest &p_req) {
	if (is_aborted_for_epoch(p_epoch)) {
		return false;
	}
	ensure_dir_exists(p_req.output_dir);
	const std::string final_path = make_output_filename(p_req.output_dir, "rd_cap_", p_req.label, ".rdcap");
	logical_.clear();

	auto abort_pred = [this, p_epoch]() -> bool {
		return is_aborted_for_epoch(p_epoch);
	};
	if (!writer_.open(final_path, abort_pred)) {
		std::lock_guard<std::mutex> lock(state_mutex_);
		last_error_ = "failed to open stream writer: " + final_path;
		return false;
	}

	// 1. Write HEAD chunk (human-readable metadata KV).
	std::string head;
	head += "device=" + device_name_ + "\n";
	head += "api=" + api_name_ + "\n";
	head += "label=" + p_req.label + "\n";
	head += "timestamp=" + format_timestamp_compact() + "\n";
	head += "format_version=1\n";
	if (!writer_.write_chunk(Tag::HEAD, CODEC_RAW, 0u, head.data(), head.size())) {
		return false;
	}

	// 2. Write LAYT chunk (ABI layout fingerprint).
	const std::string layt = compute_layout_fingerprint();
	if (!writer_.write_chunk(Tag::LAYT, CODEC_RAW, 0u, layt.data(), layt.size())) {
		return false;
	}

	// 3. Snapshot pre-existing tracked buffers & persistent textures read-only BEFORE Frame F+1 mutates them!
	// P0-3: Guard lifecycle hooks while performing empty-graph boundary readbacks so nested _begin_frame/_end_frame
	// inside buffer_get_data/texture_get_data never re-enter the dual-frame state machine.
	if (rd_ && !internal_readback_guard_) {
		struct LifecycleGuard {
			bool &flag;
			bool prev;
			explicit LifecycleGuard(bool &f) : flag(f), prev(f) { flag = true; }
			~LifecycleGuard() { flag = prev; }
		} lg(in_lifecycle_hook_guard_);

		std::vector<uint64_t> buf_rids;
		std::vector<uint64_t> tex_rids;
		{
			std::lock_guard<std::mutex> ml(meta_mutex_);
			buf_rids.reserve(buffers_.size());
			for (const auto &kv : buffers_) {
				buf_rids.push_back(kv.first);
			}
			tex_rids.reserve(textures_.size());
			for (const auto &kv : textures_) {
				tex_rids.push_back(kv.first);
			}
		}
		std::sort(buf_rids.begin(), buf_rids.end());
		std::sort(tex_rids.begin(), tex_rids.end());
		for (uint64_t rid : buf_rids) {
			if (is_aborted_for_epoch(p_epoch)) {
				return false;
			}
			ensure_buffer_serialized(rid, true);
		}
		for (uint64_t rid : tex_rids) {
			if (is_aborted_for_epoch(p_epoch)) {
				return false;
			}
			ensure_texture_serialized(rid, true);
		}
	}

	return !writer_.aborted();
}

bool RdFrameCaptureCoordinator::finalize_f1_stream_unlocked(uint64_t p_epoch, uint64_t p_present_tex_rid, uint32_t p_w, uint32_t p_h, uint32_t p_fmt, const uint8_t *p_pixels, size_t p_pixel_len, std::string &r_out_path, std::string &r_out_sha, std::string &r_err) {
	if (is_aborted_for_epoch(p_epoch) || !writer_.is_open()) {
		r_err = "aborted before finalizing Frame F+1";
		return false;
	}

	// 1. Write CMDS chunk (compressed with zlib level-1).
	if (logical_.cmd_stream.size() > 0) {
		if (!writer_.write_chunk(Tag::CMDS, CODEC_ZLIB, 0u, logical_.cmd_stream.data(), logical_.cmd_stream.size())) {
			r_err = "failed writing CMDS chunk";
			return false;
		}
	}

	// 2. Write LPIX + PRES (final present pixels + SHA-256 verification metadata).
	uint64_t logical_present_tex = 0;
	if (p_present_tex_rid != 0) {
		auto it = logical_.rid_to_logical.find(p_present_tex_rid);
		if (it != logical_.rid_to_logical.end()) {
			logical_present_tex = it->second;
		}
	}
	std::string pixel_sha;
	if (p_pixels != nullptr && p_pixel_len > 0 && p_w > 0 && p_h > 0) {
		pixel_sha = sha256_hex(p_pixels, p_pixel_len);
		ByteWriter lpix;
		lpix.write_u64(logical_present_tex);
		lpix.write_u32(p_w);
		lpix.write_u32(p_h);
		lpix.write_u32(p_fmt);
		lpix.write_u64(static_cast<uint64_t>(p_pixel_len));
		lpix.write_bytes(p_pixels, p_pixel_len);
		if (!writer_.write_chunk(Tag::LPIX, CODEC_ZLIB, 0u, lpix.data(), lpix.size())) {
			r_err = "failed writing LPIX chunk";
			return false;
		}
	}

	std::string pres;
	pres += "target_logical_id=" + std::to_string(logical_present_tex) + "\n";
	pres += "width=" + std::to_string(p_w) + "\n";
	pres += "height=" + std::to_string(p_h) + "\n";
	pres += "format=" + std::to_string(p_fmt) + "\n";
	pres += "byte_size=" + std::to_string(p_pixel_len) + "\n";
	pres += "sha256=" + pixel_sha + "\n";
	pres += "cmd_count=" + std::to_string(logical_.cmd_count) + "\n";
	pres += "pdif_count=" + std::to_string(logical_.pdif_count) + "\n";
	if (!writer_.write_chunk(Tag::PRES, CODEC_RAW, 0u, pres.data(), pres.size())) {
		r_err = "failed writing PRES chunk";
		return false;
	}

	// 3. Embed Frame F hardware GPU/CPU profiler report (PROF chunk).
	if (!frame_f_report_.empty()) {
		if (!writer_.write_chunk(Tag::PROF, CODEC_RAW, 0u, frame_f_report_.data(), frame_f_report_.size())) {
			r_err = "failed writing PROF chunk";
			return false;
		}
	}

	// 4. Write END  sentinel chunk.
	const char end_marker[4] = { 'D', 'O', 'N', 'E' };
	if (!writer_.write_chunk(Tag::END_, CODEC_RAW, 0u, end_marker, sizeof(end_marker))) {
		r_err = "failed writing END chunk";
		return false;
	}

	// 5. Commit atomically with pre/post rename abort double-check!
	const std::string out_path = writer_.final_path();
	if (!writer_.finish_and_commit()) {
		r_err = "aborted during finish_and_commit";
		return false;
	}

	r_out_path = out_path;
	r_out_sha = pixel_sha;
	return true;
}

bool RdFrameCaptureCoordinator::start_frame_f1_capture_now(const SnapshotRequest &p_req, const std::string &p_embedded_prof_report) {
	std::unique_lock<std::mutex> lock(state_mutex_);
	if (phase_.load(std::memory_order_acquire) != CapturePhase::IDLE || io_busy_) {
		last_error_ = "capture already active";
		return false;
	}
	g_rd_cap_abort_req.store(false, std::memory_order_seq_cst);
	active_req_ = p_req;
	armed_epoch_ = g_rd_cap_abort_epoch.load(std::memory_order_seq_cst);
	const uint64_t epoch = armed_epoch_;
	frame_f_report_ = p_embedded_prof_report;
	last_prof_report_ = p_embedded_prof_report;
	io_busy_ = true;
	lock.unlock();

	const bool ok = begin_f1_stream_unlocked(epoch, p_req);

	lock.lock();
	io_busy_ = false;
	if (!ok || is_aborted_for_epoch(epoch)) {
		abort_active_stream_locked("start_frame_f1_capture_now failed");
		return false;
	}
	phase_.store(CapturePhase::FRAME_F1_ACTIVE, std::memory_order_release);
	state_cv_.notify_all();
	return true;
}

bool RdFrameCaptureCoordinator::finish_frame_f1_capture_now(uint64_t p_present_tex_rid, uint32_t p_present_width, uint32_t p_present_height, uint32_t p_present_format, const uint8_t *p_present_rgba_bytes, size_t p_present_bytes_len) {
	std::unique_lock<std::mutex> lock(state_mutex_);
	if (phase_.load(std::memory_order_acquire) != CapturePhase::FRAME_F1_ACTIVE) {
		return false;
	}
	const uint64_t epoch = armed_epoch_;
	io_busy_ = true;
	lock.unlock();

	std::string out_path, out_sha, fin_err;
	const bool ok = finalize_f1_stream_unlocked(epoch, p_present_tex_rid, p_present_width, p_present_height, p_present_format, p_present_rgba_bytes, p_present_bytes_len, out_path, out_sha, fin_err);

	lock.lock();
	io_busy_ = false;
	if (!ok || is_aborted_for_epoch(epoch)) {
		abort_active_stream_locked(fin_err.empty() ? "finish_frame_f1_capture_now aborted" : fin_err);
		return false;
	}
	last_output_path_ = out_path;
	last_present_sha256_ = out_sha;
	last_present_width_ = p_present_width;
	last_present_height_ = p_present_height;
	last_error_.clear();
	completed_captures_++;
	logical_.clear();
	frame_f1_submitted_ = false;
	phase_.store(CapturePhase::IDLE, std::memory_order_release);
	state_cv_.notify_all();
	return true;
}

// =========================================================================
// Descriptor Registration (called ONLY when g_rd_cap_enabled == true)
// =========================================================================

void RdFrameCaptureCoordinator::register_buffer(uint64_t p_rid, const RecordedBufferMeta &p_meta, const uint8_t *p_init_data, size_t p_init_size) {
	if (p_rid == 0) {
		return;
	}
	{
		std::lock_guard<std::mutex> lock(meta_mutex_);
		buffers_[p_rid] = p_meta;
	}
	// If created mid-Frame-F+1 with initial CPU data (_buffer_initialize bypasses buffer_update),
	// stream its initial RSPC snapshot immediately with zero GPU readback so mid-frame dynamic
	// vertex/index/uniform/storage buffers (e.g. StyleBoxFlat / CanvasItem polygons) replay identically.
	if (unlikely(p_init_data != nullptr && p_init_size > 0 && p_meta.kind != BUF_TEXTURE && is_frame_f1_recording())) {
		std::lock_guard<std::mutex> sl(state_mutex_);
		if (phase_.load(std::memory_order_acquire) == CapturePhase::FRAME_F1_ACTIVE && !in_lifecycle_hook_guard_ && !internal_readback_guard_) {
			const uint64_t lid = ensure_buffer_serialized(p_rid, false);
			if (lid != 0) {
				ByteWriter prefix;
				prefix.write_u8(uint8_t(KIND_BUFFER));
				prefix.write_u64(lid);
				prefix.write_u32(0u); // layer = 0
				prefix.write_u64(uint64_t(p_init_size));
				std::vector<uint64_t> page_hashes;
				writer_.write_sparse_resource_chunk(Tag::RSPC, 0u, prefix.data(), prefix.size(), p_init_data, p_init_size, &page_hashes);
				logical_.buffer_page_hashes[lid] = std::move(page_hashes);
			}
		}
	}
}

void RdFrameCaptureCoordinator::register_texture(uint64_t p_rid, const RecordedTextureMeta &p_meta) {
	if (p_rid == 0) {
		return;
	}
	std::lock_guard<std::mutex> lock(meta_mutex_);
	textures_[p_rid] = p_meta;
}

void RdFrameCaptureCoordinator::register_texture_init_layer(uint64_t p_rid, uint32_t p_layer, const uint8_t *p_data, size_t p_size) {
	if (p_rid == 0 || p_data == nullptr || p_size == 0 || !is_frame_f1_recording()) {
		return;
	}
	std::lock_guard<std::mutex> sl(state_mutex_);
	if (phase_.load(std::memory_order_acquire) != CapturePhase::FRAME_F1_ACTIVE || in_lifecycle_hook_guard_ || internal_readback_guard_) {
		return;
	}
	const uint64_t lid = ensure_texture_serialized(p_rid, false);
	if (lid == 0) {
		return;
	}
	ByteWriter prefix;
	prefix.write_u8(uint8_t(KIND_TEXTURE));
	prefix.write_u64(lid);
	prefix.write_u32(p_layer);
	prefix.write_u64(uint64_t(p_size));
	writer_.write_sparse_resource_chunk(Tag::RSPC, 0u, prefix.data(), prefix.size(), p_data, p_size, nullptr);
}

void RdFrameCaptureCoordinator::add_texture_shareable_format(uint64_t p_rid, uint32_t p_format) {
	if (p_rid == 0) {
		return;
	}
	std::lock_guard<std::mutex> lock(meta_mutex_);
	auto it = textures_.find(p_rid);
	if (it == textures_.end()) {
		return;
	}
	auto &sfs = it->second.shareable_formats;
	if (std::find(sfs.begin(), sfs.end(), it->second.format) == sfs.end()) {
		sfs.push_back(it->second.format);
	}
	if (std::find(sfs.begin(), sfs.end(), p_format) == sfs.end()) {
		sfs.push_back(p_format);
	}
}

void RdFrameCaptureCoordinator::register_sampler(uint64_t p_rid, const RecordedSamplerMeta &p_meta) {
	if (p_rid == 0) {
		return;
	}
	std::lock_guard<std::mutex> lock(meta_mutex_);
	samplers_[p_rid] = p_meta;
}

void RdFrameCaptureCoordinator::register_shader(uint64_t p_rid, const RecordedShaderMeta &p_meta) {
	if (p_rid == 0) {
		return;
	}
	std::lock_guard<std::mutex> lock(meta_mutex_);
	shaders_[p_rid] = p_meta;
}

void RdFrameCaptureCoordinator::register_vertex_array(uint64_t p_rid, const RecordedVertexArrayMeta &p_meta) {
	if (p_rid == 0) {
		return;
	}
	std::lock_guard<std::mutex> lock(meta_mutex_);
	vertex_arrays_[p_rid] = p_meta;
}

void RdFrameCaptureCoordinator::register_index_array(uint64_t p_rid, const RecordedIndexArrayMeta &p_meta) {
	if (p_rid == 0) {
		return;
	}
	std::lock_guard<std::mutex> lock(meta_mutex_);
	index_arrays_[p_rid] = p_meta;
}

void RdFrameCaptureCoordinator::register_framebuffer(uint64_t p_rid, const RecordedFramebufferMeta &p_meta) {
	if (p_rid == 0) {
		return;
	}
	std::lock_guard<std::mutex> lock(meta_mutex_);
	framebuffers_[p_rid] = p_meta;
}

void RdFrameCaptureCoordinator::register_uniform_set(uint64_t p_rid, const RecordedUniformSetMeta &p_meta) {
	if (p_rid == 0) {
		return;
	}
	std::lock_guard<std::mutex> lock(meta_mutex_);
	uniform_sets_[p_rid] = p_meta;
}

void RdFrameCaptureCoordinator::register_render_pipeline(uint64_t p_rid, const RecordedRenderPipelineMeta &p_meta) {
	if (p_rid == 0) {
		return;
	}
	std::lock_guard<std::mutex> lock(meta_mutex_);
	render_pipelines_[p_rid] = p_meta;
}

void RdFrameCaptureCoordinator::register_compute_pipeline(uint64_t p_rid, const RecordedComputePipelineMeta &p_meta) {
	if (p_rid == 0) {
		return;
	}
	std::lock_guard<std::mutex> lock(meta_mutex_);
	compute_pipelines_[p_rid] = p_meta;
}

void RdFrameCaptureCoordinator::unregister_rid(uint64_t p_rid) {
	if (p_rid == 0) {
		return;
	}
	{
		std::lock_guard<std::mutex> lock(meta_mutex_);
		buffers_.erase(p_rid);
		textures_.erase(p_rid);
		samplers_.erase(p_rid);
		shaders_.erase(p_rid);
		vertex_arrays_.erase(p_rid);
		index_arrays_.erase(p_rid);
		framebuffers_.erase(p_rid);
		uniform_sets_.erase(p_rid);
		render_pipelines_.erase(p_rid);
		compute_pipelines_.erase(p_rid);
	}
	if (is_frame_f1_recording()) {
		logical_.mapped_persistent_buffers.erase(p_rid);
	}
}

void RdFrameCaptureCoordinator::register_shader_name(uint64_t p_driver_id, const std::string &p_name) {
	if (p_driver_id == 0 || p_name.empty()) {
		return;
	}
	std::lock_guard<std::mutex> lock(meta_mutex_);
	shader_driver_names_[p_driver_id] = p_name;
}

std::string RdFrameCaptureCoordinator::lookup_shader_name(uint64_t p_driver_id) const {
	if (p_driver_id == 0) {
		return {};
	}
	std::lock_guard<std::mutex> lock(meta_mutex_);
	auto it = shader_driver_names_.find(p_driver_id);
	return it != shader_driver_names_.end() ? it->second : std::string();
}

// =========================================================================
// Transitive Logical Handle Relocation & Streaming Serialization
// (ZERO Raw Host Pointers / RIDs ever written to disk!)
// =========================================================================

uint64_t RdFrameCaptureCoordinator::ensure_buffer_serialized(uint64_t p_rid, bool p_allow_gpu_readback) {
	if (p_rid == 0) {
		return 0;
	}
	auto it = logical_.rid_to_logical.find(p_rid);
	if (it != logical_.rid_to_logical.end()) {
		return it->second;
	}
	RecordedBufferMeta meta{};
	{
		std::lock_guard<std::mutex> ml(meta_mutex_);
		auto mit = buffers_.find(p_rid);
		if (mit == buffers_.end()) {
			return 0;
		}
		meta = mit->second;
	}

	const uint64_t lid = encode_logical_id(KIND_BUFFER, logical_.next_buf_idx++);
	logical_.rid_to_logical[p_rid] = lid;

	ByteWriter desc;
	desc.write_u8(uint8_t(KIND_BUFFER));
	desc.write_u64(lid);
	desc.write_u8(uint8_t(meta.kind));
	desc.write_u32(meta.size_bytes);
	desc.write_u32(meta.usage_flags);
	desc.write_u32(meta.creation_bits);
	desc.write_u32(meta.index_count);
	desc.write_u32(meta.index_format);
	desc.write_u8(meta.use_restart_indices ? 1u : 0u);
	desc.write_u32(meta.texture_buffer_elements);
	desc.write_u32(meta.texture_buffer_format);
	writer_.write_chunk(Tag::RSRC, CODEC_RAW, 0u, desc.data(), desc.size());

	// Stream initial read-only GPU buffer contents via 4 KiB sparse zero-page RSPC chunk
	// STRICTLY when p_allow_gpu_readback == true (empty-graph pre-frame boundary, never mid-pass!).
	// Skip BUF_TEXTURE since Godot's _get_buffer_from_owner() does not support texture buffer readback.
	if (p_allow_gpu_readback && rd_ && meta.kind != BUF_TEXTURE && meta.size_bytes > 0 && !internal_readback_guard_) {
		internal_readback_guard_ = true;
		Vector<uint8_t> data = rd_->buffer_get_data(RID::from_uint64(p_rid), 0, meta.size_bytes);
		internal_readback_guard_ = false;
		if (!data.is_empty()) {
			ByteWriter prefix;
			prefix.write_u8(uint8_t(KIND_BUFFER));
			prefix.write_u64(lid);
			prefix.write_u32(0u); // layer = 0
			prefix.write_u64(uint64_t(data.size()));
			std::vector<uint64_t> page_hashes;
			writer_.write_sparse_resource_chunk(Tag::RSPC, 0u, prefix.data(), prefix.size(), data.ptr(), size_t(data.size()), &page_hashes);
			logical_.buffer_page_hashes[lid] = std::move(page_hashes);
		}
	}
	return lid;
}

uint64_t RdFrameCaptureCoordinator::ensure_texture_serialized(uint64_t p_rid, bool p_allow_gpu_readback) {
	if (p_rid == 0) {
		return 0;
	}
	auto it = logical_.rid_to_logical.find(p_rid);
	if (it != logical_.rid_to_logical.end()) {
		return it->second;
	}
	RecordedTextureMeta meta{};
	{
		std::lock_guard<std::mutex> ml(meta_mutex_);
		auto mit = textures_.find(p_rid);
		if (mit == textures_.end()) {
			return 0;
		}
		meta = mit->second;
	}

	// Ensure shared/slice owner texture is serialized first!
	uint64_t owner_lid = 0;
	if (meta.create_kind != TEX_CREATE_NORMAL && meta.owner_texture_rid != 0) {
		owner_lid = ensure_texture_serialized(meta.owner_texture_rid, p_allow_gpu_readback);
	}

	const uint64_t lid = encode_logical_id(KIND_TEXTURE, logical_.next_tex_idx++);
	logical_.rid_to_logical[p_rid] = lid;

	ByteWriter desc;
	desc.write_u8(uint8_t(KIND_TEXTURE));
	desc.write_u64(lid);
	desc.write_u8(uint8_t(meta.create_kind));
	desc.write_u32(meta.format);
	desc.write_u32(meta.width);
	desc.write_u32(meta.height);
	desc.write_u32(meta.depth);
	desc.write_u32(meta.array_layers);
	desc.write_u32(meta.mipmaps);
	desc.write_u32(meta.texture_type);
	desc.write_u32(meta.samples);
	desc.write_u32(meta.usage_bits);
	desc.write_u32(static_cast<uint32_t>(meta.shareable_formats.size()));
	for (uint32_t sf : meta.shareable_formats) {
		desc.write_u32(sf);
	}
	desc.write_u8(meta.is_resolve_buffer ? 1u : 0u);
	desc.write_u8(meta.is_discardable ? 1u : 0u);
	desc.write_u32(meta.view_format_override);
	desc.write_u32(meta.swizzle_r);
	desc.write_u32(meta.swizzle_g);
	desc.write_u32(meta.swizzle_b);
	desc.write_u32(meta.swizzle_a);
	desc.write_u64(owner_lid);
	desc.write_u32(meta.slice_layer);
	desc.write_u32(meta.slice_mipmap);
	desc.write_u32(meta.slice_mipmaps);
	desc.write_u32(meta.slice_type);
	desc.write_u32(meta.slice_layers);
	writer_.write_chunk(Tag::RSRC, CODEC_RAW, 0u, desc.data(), desc.size());

	// Stream initial GPU texture contents (read-only, capped by texture_budget_bytes, strictly at pre-frame boundary!).
	const bool can_readback = p_allow_gpu_readback &&
			meta.can_readback &&
			(meta.create_kind == TEX_CREATE_NORMAL) &&
			!meta.is_discardable &&
			(meta.samples == uint32_t(RD::TEXTURE_SAMPLES_1)) &&
			is_color_readable_format(meta.format);

	if (rd_ && can_readback && !internal_readback_guard_ &&
			logical_.texture_readback_bytes_used < active_req_.texture_budget_bytes) {
		const uint32_t layers = std::max<uint32_t>(1u, meta.array_layers);
		for (uint32_t layer = 0; layer < layers; ++layer) {
			if (logical_.texture_readback_bytes_used >= active_req_.texture_budget_bytes) {
				break;
			}
			internal_readback_guard_ = true;
			Vector<uint8_t> data = rd_->texture_get_data(RID::from_uint64(p_rid), layer);
			internal_readback_guard_ = false;
			if (!data.is_empty()) {
				logical_.texture_readback_bytes_used += uint64_t(data.size());
				ByteWriter prefix;
				prefix.write_u8(uint8_t(KIND_TEXTURE));
				prefix.write_u64(lid);
				prefix.write_u32(layer);
				prefix.write_u64(uint64_t(data.size()));
				writer_.write_sparse_resource_chunk(Tag::RSPC, 0u, prefix.data(), prefix.size(), data.ptr(), size_t(data.size()), nullptr);
			}
		}
	}
	return lid;
}

uint64_t RdFrameCaptureCoordinator::ensure_sampler_serialized(uint64_t p_rid) {
	if (p_rid == 0) {
		return 0;
	}
	auto it = logical_.rid_to_logical.find(p_rid);
	if (it != logical_.rid_to_logical.end()) {
		return it->second;
	}
	RecordedSamplerMeta meta{};
	{
		std::lock_guard<std::mutex> ml(meta_mutex_);
		auto mit = samplers_.find(p_rid);
		if (mit == samplers_.end()) {
			return 0;
		}
		meta = mit->second;
	}
	const uint64_t lid = encode_logical_id(KIND_SAMPLER, logical_.next_smp_idx++);
	logical_.rid_to_logical[p_rid] = lid;

	ByteWriter desc;
	desc.write_u8(uint8_t(KIND_SAMPLER));
	desc.write_u64(lid);
	desc.write_u32(meta.mag_filter);
	desc.write_u32(meta.min_filter);
	desc.write_u32(meta.mip_filter);
	desc.write_u32(meta.repeat_u);
	desc.write_u32(meta.repeat_v);
	desc.write_u32(meta.repeat_w);
	desc.write_f32(meta.lod_bias);
	desc.write_u8(meta.use_anisotropy ? 1u : 0u);
	desc.write_f32(meta.anisotropy_max);
	desc.write_u8(meta.enable_compare ? 1u : 0u);
	desc.write_u32(meta.compare_op);
	desc.write_f32(meta.min_lod);
	desc.write_f32(meta.max_lod);
	desc.write_u32(meta.border_color);
	desc.write_u8(meta.unnormalized_uvw ? 1u : 0u);
	writer_.write_chunk(Tag::RSRC, CODEC_RAW, 0u, desc.data(), desc.size());
	return lid;
}

uint64_t RdFrameCaptureCoordinator::ensure_shader_serialized(uint64_t p_rid) {
	if (p_rid == 0) {
		return 0;
	}
	auto it = logical_.rid_to_logical.find(p_rid);
	if (it != logical_.rid_to_logical.end()) {
		return it->second;
	}
	RecordedShaderMeta meta{};
	{
		std::lock_guard<std::mutex> ml(meta_mutex_);
		auto mit = shaders_.find(p_rid);
		if (mit == shaders_.end()) {
			return 0;
		}
		meta = mit->second;
	}
	// Ensure any immutable samplers attached to this shader are serialized first.
	struct ResolvedImmSampler {
		uint32_t uniform_type = 0;
		uint32_t binding = 0;
		std::vector<uint64_t> logical_samplers;
	};
	std::vector<ResolvedImmSampler> resolved_imm;
	resolved_imm.reserve(meta.immutable_samplers.size());
	for (const auto &is : meta.immutable_samplers) {
		ResolvedImmSampler r{};
		r.uniform_type = is.uniform_type;
		r.binding = is.binding;
		r.logical_samplers.reserve(is.sampler_rids.size());
		for (uint64_t srid : is.sampler_rids) {
			r.logical_samplers.push_back(ensure_sampler_serialized(srid));
		}
		resolved_imm.push_back(std::move(r));
	}

	const uint64_t lid = encode_logical_id(KIND_SHADER, logical_.next_shd_idx++);
	logical_.rid_to_logical[p_rid] = lid;

	ByteWriter desc;
	desc.write_u64(lid);
	desc.write_string(meta.name);
	desc.write_u64(uint64_t(meta.bytecode.size()));
	if (!meta.bytecode.empty()) {
		desc.write_bytes(meta.bytecode.data(), meta.bytecode.size());
	}
	desc.write_u32(static_cast<uint32_t>(resolved_imm.size()));
	for (const auto &r : resolved_imm) {
		desc.write_u32(r.uniform_type);
		desc.write_u32(r.binding);
		desc.write_u32(static_cast<uint32_t>(r.logical_samplers.size()));
		for (uint64_t slid : r.logical_samplers) {
			desc.write_u64(slid);
		}
	}
	writer_.write_chunk(Tag::SHDR, CODEC_ZLIB, 0u, desc.data(), desc.size());
	return lid;
}

uint64_t RdFrameCaptureCoordinator::ensure_vertex_array_serialized(uint64_t p_rid) {
	if (p_rid == 0) {
		return 0;
	}
	auto it = logical_.rid_to_logical.find(p_rid);
	if (it != logical_.rid_to_logical.end()) {
		return it->second;
	}
	RecordedVertexArrayMeta meta{};
	{
		std::lock_guard<std::mutex> ml(meta_mutex_);
		auto mit = vertex_arrays_.find(p_rid);
		if (mit == vertex_arrays_.end()) {
			return 0;
		}
		meta = mit->second;
	}
	std::vector<uint64_t> buf_lids;
	buf_lids.reserve(meta.buffer_rids.size());
	for (uint64_t br : meta.buffer_rids) {
		buf_lids.push_back(ensure_buffer_serialized(br));
	}
	const uint64_t lid = encode_logical_id(KIND_VERTEX_ARRAY, logical_.next_va_idx++);
	logical_.rid_to_logical[p_rid] = lid;

	ByteWriter desc;
	desc.write_u8(uint8_t(KIND_VERTEX_ARRAY));
	desc.write_u64(lid);
	desc.write_u32(meta.vertex_count);
	write_vertex_attrs(desc, meta.attributes);
	desc.write_u32(static_cast<uint32_t>(buf_lids.size()));
	for (uint64_t bl : buf_lids) {
		desc.write_u64(bl);
	}
	desc.write_u32(static_cast<uint32_t>(meta.offsets.size()));
	for (uint64_t off : meta.offsets) {
		desc.write_u64(off);
	}
	writer_.write_chunk(Tag::RSRC, CODEC_RAW, 0u, desc.data(), desc.size());
	return lid;
}

uint64_t RdFrameCaptureCoordinator::ensure_index_array_serialized(uint64_t p_rid) {
	if (p_rid == 0) {
		return 0;
	}
	auto it = logical_.rid_to_logical.find(p_rid);
	if (it != logical_.rid_to_logical.end()) {
		return it->second;
	}
	RecordedIndexArrayMeta meta{};
	{
		std::lock_guard<std::mutex> ml(meta_mutex_);
		auto mit = index_arrays_.find(p_rid);
		if (mit == index_arrays_.end()) {
			return 0;
		}
		meta = mit->second;
	}
	const uint64_t buf_lid = ensure_buffer_serialized(meta.index_buffer_rid);
	const uint64_t lid = encode_logical_id(KIND_INDEX_ARRAY, logical_.next_ia_idx++);
	logical_.rid_to_logical[p_rid] = lid;

	ByteWriter desc;
	desc.write_u8(uint8_t(KIND_INDEX_ARRAY));
	desc.write_u64(lid);
	desc.write_u64(buf_lid);
	desc.write_u32(meta.index_offset);
	desc.write_u32(meta.index_count);
	writer_.write_chunk(Tag::RSRC, CODEC_RAW, 0u, desc.data(), desc.size());
	return lid;
}

uint64_t RdFrameCaptureCoordinator::ensure_framebuffer_serialized(uint64_t p_rid) {
	if (p_rid == 0) {
		return 0;
	}
	auto it = logical_.rid_to_logical.find(p_rid);
	if (it != logical_.rid_to_logical.end()) {
		return it->second;
	}
	RecordedFramebufferMeta meta{};
	{
		std::lock_guard<std::mutex> ml(meta_mutex_);
		auto mit = framebuffers_.find(p_rid);
		if (mit == framebuffers_.end()) {
			return 0;
		}
		meta = mit->second;
	}
	std::vector<uint64_t> tex_lids;
	tex_lids.reserve(meta.texture_rids.size());
	for (uint64_t tr : meta.texture_rids) {
		tex_lids.push_back(ensure_texture_serialized(tr));
	}
	const uint64_t lid = encode_logical_id(KIND_FRAMEBUFFER, logical_.next_fb_idx++);
	logical_.rid_to_logical[p_rid] = lid;

	ByteWriter desc;
	desc.write_u8(uint8_t(KIND_FRAMEBUFFER));
	desc.write_u64(lid);
	desc.write_u8(meta.is_empty ? 1u : 0u);
	desc.write_i32(meta.empty_width);
	desc.write_i32(meta.empty_height);
	desc.write_u32(meta.empty_samples);
	desc.write_u32(meta.view_count);
	desc.write_u32(static_cast<uint32_t>(tex_lids.size()));
	for (uint64_t tl : tex_lids) {
		desc.write_u64(tl);
	}
	write_attachment_formats(desc, meta.attachments);
	write_fb_passes(desc, meta.passes);
	writer_.write_chunk(Tag::RSRC, CODEC_RAW, 0u, desc.data(), desc.size());
	return lid;
}

uint64_t RdFrameCaptureCoordinator::ensure_uniform_set_serialized(uint64_t p_rid) {
	if (p_rid == 0) {
		return 0;
	}
	auto it = logical_.rid_to_logical.find(p_rid);
	if (it != logical_.rid_to_logical.end()) {
		return it->second;
	}
	RecordedUniformSetMeta meta{};
	{
		std::lock_guard<std::mutex> ml(meta_mutex_);
		auto mit = uniform_sets_.find(p_rid);
		if (mit == uniform_sets_.end()) {
			return 0;
		}
		meta = mit->second;
	}
	const uint64_t shd_lid = ensure_shader_serialized(meta.shader_rid);

	// Resolve every bound RID into its logical handle before emitting USET.
	struct ResolvedBinding {
		uint32_t uniform_type = 0;
		uint32_t binding = 0;
		bool immutable_sampler = false;
		std::vector<uint64_t> logical_ids;
	};
	std::vector<ResolvedBinding> resolved;
	resolved.reserve(meta.bindings.size());
	for (const auto &b : meta.bindings) {
		ResolvedBinding rb;
		rb.uniform_type = b.uniform_type;
		rb.binding = b.binding;
		rb.immutable_sampler = b.immutable_sampler;
		rb.logical_ids.reserve(b.ids.size());
		const auto utype = static_cast<RD::UniformType>(b.uniform_type);
		for (size_t i = 0; i < b.ids.size(); ++i) {
			uint64_t raw_id = b.ids[i];
			uint64_t mapped = 0;
			switch (utype) {
				case RD::UNIFORM_TYPE_SAMPLER:
					mapped = ensure_sampler_serialized(raw_id);
					break;
				case RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE:
				case RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER:
					// When immutable_sampler == true, ids contains ONLY textures/buffers (samplers are baked in the shader).
					// Otherwise ids contains pairs of (sampler, texture/buffer).
					if (!b.immutable_sampler && (i % 2) == 0) {
						mapped = ensure_sampler_serialized(raw_id);
					} else if (utype == RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE) {
						mapped = ensure_texture_serialized(raw_id);
					} else {
						mapped = ensure_buffer_serialized(raw_id);
					}
					break;
				case RD::UNIFORM_TYPE_TEXTURE:
				case RD::UNIFORM_TYPE_IMAGE:
				case RD::UNIFORM_TYPE_INPUT_ATTACHMENT:
					mapped = ensure_texture_serialized(raw_id);
					break;
				case RD::UNIFORM_TYPE_TEXTURE_BUFFER:
				case RD::UNIFORM_TYPE_IMAGE_BUFFER:
				case RD::UNIFORM_TYPE_UNIFORM_BUFFER:
				case RD::UNIFORM_TYPE_STORAGE_BUFFER:
				case RD::UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC:
				case RD::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC:
					mapped = ensure_buffer_serialized(raw_id);
					break;
				default:
					mapped = 0;
					break;
			}
			rb.logical_ids.push_back(mapped);
		}
		resolved.push_back(std::move(rb));
	}

	const uint64_t lid = encode_logical_id(KIND_UNIFORM_SET, logical_.next_uset_idx++);
	logical_.rid_to_logical[p_rid] = lid;

	ByteWriter desc;
	desc.write_u64(lid);
	desc.write_u64(shd_lid);
	desc.write_u32(meta.shader_set);
	desc.write_u32(static_cast<uint32_t>(resolved.size()));
	for (const auto &rb : resolved) {
		desc.write_u32(rb.uniform_type);
		desc.write_u32(rb.binding);
		desc.write_u8(rb.immutable_sampler ? 1u : 0u);
		desc.write_u32(static_cast<uint32_t>(rb.logical_ids.size()));
		for (uint64_t mlid : rb.logical_ids) {
			desc.write_u64(mlid);
		}
	}
	writer_.write_chunk(Tag::USET, CODEC_RAW, 0u, desc.data(), desc.size());
	return lid;
}

uint64_t RdFrameCaptureCoordinator::ensure_render_pipeline_serialized(uint64_t p_rid) {
	if (p_rid == 0) {
		return 0;
	}
	auto it = logical_.rid_to_logical.find(p_rid);
	if (it != logical_.rid_to_logical.end()) {
		return it->second;
	}
	RecordedRenderPipelineMeta meta{};
	{
		std::lock_guard<std::mutex> ml(meta_mutex_);
		auto mit = render_pipelines_.find(p_rid);
		if (mit == render_pipelines_.end()) {
			return 0;
		}
		meta = mit->second;
	}
	const uint64_t shd_lid = ensure_shader_serialized(meta.shader_rid);
	const uint64_t lid = encode_logical_id(KIND_RENDER_PIPELINE, logical_.next_rpipe_idx++);
	logical_.rid_to_logical[p_rid] = lid;

	ByteWriter desc;
	desc.write_u8(uint8_t(KIND_RENDER_PIPELINE));
	desc.write_u64(lid);
	desc.write_u64(shd_lid);
	desc.write_u32(meta.render_primitive);
	desc.write_u32(meta.dynamic_state_flags);
	desc.write_u32(meta.for_render_pass);
	write_attachment_formats(desc, meta.fb_attachments);
	write_fb_passes(desc, meta.fb_passes);
	desc.write_u32(meta.fb_view_count);
	write_vertex_attrs(desc, meta.vertex_attributes);
	// Raster
	desc.write_u8(meta.enable_depth_clamp ? 1u : 0u);
	desc.write_u8(meta.discard_primitives ? 1u : 0u);
	desc.write_u8(meta.wireframe ? 1u : 0u);
	desc.write_u32(meta.cull_mode);
	desc.write_u32(meta.front_face);
	desc.write_u8(meta.depth_bias_enabled ? 1u : 0u);
	desc.write_f32(meta.depth_bias_constant);
	desc.write_f32(meta.depth_bias_clamp);
	desc.write_f32(meta.depth_bias_slope);
	desc.write_f32(meta.line_width);
	desc.write_u32(meta.patch_control_points);
	// MSAA
	desc.write_u32(meta.sample_count);
	desc.write_u8(meta.enable_sample_shading ? 1u : 0u);
	desc.write_f32(meta.min_sample_shading);
	desc.write_u8(meta.enable_alpha_to_coverage ? 1u : 0u);
	desc.write_u8(meta.enable_alpha_to_one ? 1u : 0u);
	desc.write_u32(static_cast<uint32_t>(meta.sample_mask.size()));
	for (uint32_t m : meta.sample_mask) {
		desc.write_u32(m);
	}
	// Depth/Stencil
	desc.write_u8(meta.enable_depth_test ? 1u : 0u);
	desc.write_u8(meta.enable_depth_write ? 1u : 0u);
	desc.write_u32(meta.depth_compare_op);
	desc.write_u8(meta.enable_depth_range ? 1u : 0u);
	desc.write_f32(meta.depth_range_min);
	desc.write_f32(meta.depth_range_max);
	desc.write_u8(meta.enable_stencil ? 1u : 0u);
	write_stencil_op(desc, meta.stencil_front);
	write_stencil_op(desc, meta.stencil_back);
	// Blend
	desc.write_u8(meta.enable_logic_op ? 1u : 0u);
	desc.write_u32(meta.logic_op);
	for (int i = 0; i < 4; ++i) {
		desc.write_f32(meta.blend_const[i]);
	}
	desc.write_u32(static_cast<uint32_t>(meta.blend_attachments.size()));
	for (const auto &ba : meta.blend_attachments) {
		desc.write_u8(ba.enable_blend ? 1u : 0u);
		desc.write_u32(ba.src_color);
		desc.write_u32(ba.dst_color);
		desc.write_u32(ba.color_op);
		desc.write_u32(ba.src_alpha);
		desc.write_u32(ba.dst_alpha);
		desc.write_u32(ba.alpha_op);
		desc.write_u8(ba.write_r ? 1u : 0u);
		desc.write_u8(ba.write_g ? 1u : 0u);
		desc.write_u8(ba.write_b ? 1u : 0u);
		desc.write_u8(ba.write_a ? 1u : 0u);
	}
	write_spec_consts(desc, meta.spec_constants);
	writer_.write_chunk(Tag::PIPE, CODEC_ZLIB, 0u, desc.data(), desc.size());
	return lid;
}

uint64_t RdFrameCaptureCoordinator::ensure_compute_pipeline_serialized(uint64_t p_rid) {
	if (p_rid == 0) {
		return 0;
	}
	auto it = logical_.rid_to_logical.find(p_rid);
	if (it != logical_.rid_to_logical.end()) {
		return it->second;
	}
	RecordedComputePipelineMeta meta{};
	{
		std::lock_guard<std::mutex> ml(meta_mutex_);
		auto mit = compute_pipelines_.find(p_rid);
		if (mit == compute_pipelines_.end()) {
			return 0;
		}
		meta = mit->second;
	}
	const uint64_t shd_lid = ensure_shader_serialized(meta.shader_rid);
	const uint64_t lid = encode_logical_id(KIND_COMPUTE_PIPELINE, logical_.next_cpipe_idx++);
	logical_.rid_to_logical[p_rid] = lid;

	ByteWriter desc;
	desc.write_u8(uint8_t(KIND_COMPUTE_PIPELINE));
	desc.write_u64(lid);
	desc.write_u64(shd_lid);
	write_spec_consts(desc, meta.spec_constants);
	writer_.write_chunk(Tag::PIPE, CODEC_RAW, 0u, desc.data(), desc.size());
	return lid;
}

void RdFrameCaptureCoordinator::emit_buffer_pdif(uint64_t p_logical_buf_id, uint32_t p_offset, const uint8_t *p_data, uint32_t p_size) {
	if (!p_data || p_size == 0 || p_logical_buf_id == 0) {
		return;
	}
	// Compare 4 KiB page hashes against baseline and refresh hashes immediately (post-submit baseline refresh!).
	auto &hashes = logical_.buffer_page_hashes[p_logical_buf_id];
	const uint32_t first_page = p_offset / kPageSize;
	const uint32_t last_page = (p_offset + p_size - 1u) / kPageSize;
	if (hashes.size() <= last_page) {
		hashes.resize(last_page + 1u, 0u);
	}
	// Compute fresh page-span hash to detect redundant identical writes when page-aligned.
	bool changed = false;
	if ((p_offset % kPageSize) == 0 && (p_size % kPageSize) == 0) {
		for (uint32_t pg = first_page; pg <= last_page; ++pg) {
			const size_t rel = size_t(pg - first_page) * kPageSize;
			bool nz = false;
			const uint64_t h = hash_block_nz(p_data + rel, kPageSize, nz);
			if (hashes[pg] != h) {
				hashes[pg] = h;
				changed = true;
			}
		}
	} else {
		// Sub-page write: always record exact range and mix hash baseline so later writes stay consistent.
		bool nz = false;
		const uint64_t h = hash_block_nz(p_data, p_size, nz);
		for (uint32_t pg = first_page; pg <= last_page; ++pg) {
			hashes[pg] ^= (h + 0x9e3779b97f4a7c15ull + uint64_t(p_offset));
		}
		changed = true;
	}

	if (!changed) {
		return;
	}

	const uint32_t pdif_id = ++logical_.pdif_count;
	ByteWriter pdif;
	pdif.write_u32(pdif_id);
	pdif.write_u64(p_logical_buf_id);
	pdif.write_u32(p_offset);
	pdif.write_u32(p_size);
	pdif.write_bytes(p_data, p_size);
	writer_.write_chunk(Tag::PDIF, CODEC_ZLIB, pdif_id, pdif.data(), pdif.size());

	// Emit command referencing this exact PDIF sequence ID.
	logical_.cmd_stream.write_u8(uint8_t(CMD_BUFFER_UPDATE));
	logical_.cmd_stream.write_u32(pdif_id);
	logical_.cmd_stream.write_u64(p_logical_buf_id);
	logical_.cmd_stream.write_u32(p_offset);
	logical_.cmd_stream.write_u32(p_size);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::flush_mapped_persistent_buffer(uint64_t p_buf_rid) {
	auto it = logical_.mapped_persistent_buffers.find(p_buf_rid);
	if (it == logical_.mapped_persistent_buffers.end() || !it->second.ptr || it->second.size == 0) {
		return;
	}
	const uint8_t *ptr = it->second.ptr;
	const uint32_t total_size = it->second.size;
	const uint64_t lid = ensure_buffer_serialized(p_buf_rid);
	if (lid == 0) {
		return;
	}
	auto &hashes = logical_.buffer_page_hashes[lid];
	const uint32_t page_count = (total_size + kPageSize - 1u) / kPageSize;
	if (hashes.size() < page_count) {
		hashes.resize(page_count, 0u);
	}
	// Diff 4 KiB pages in CPU-mapped RAM with 4-way unrolled hash_block_nz and emit only dirty runs.
	uint32_t run_start = 0;
	uint32_t run_end = 0;
	bool in_run = false;
	auto emit_run = [&]() {
		if (!in_run || run_end <= run_start) {
			return;
		}
		const uint32_t byte_off = run_start * kPageSize;
		const uint32_t byte_end = std::min<uint32_t>(total_size, run_end * kPageSize);
		const uint32_t byte_len = byte_end - byte_off;
		if (byte_len > 0) {
			const uint32_t pdif_id = ++logical_.pdif_count;
			ByteWriter pdif;
			pdif.write_u32(pdif_id);
			pdif.write_u64(lid);
			pdif.write_u32(byte_off);
			pdif.write_u32(byte_len);
			pdif.write_bytes(ptr + byte_off, byte_len);
			writer_.write_chunk(Tag::PDIF, CODEC_ZLIB, pdif_id, pdif.data(), pdif.size());

			logical_.cmd_stream.write_u8(uint8_t(CMD_BUFFER_UPDATE));
			logical_.cmd_stream.write_u32(pdif_id);
			logical_.cmd_stream.write_u64(lid);
			logical_.cmd_stream.write_u32(byte_off);
			logical_.cmd_stream.write_u32(byte_len);
			logical_.cmd_count++;
		}
		in_run = false;
	};

	for (uint32_t pg = 0; pg < page_count; ++pg) {
		const uint32_t off = pg * kPageSize;
		const uint32_t len = std::min<uint32_t>(kPageSize, total_size - off);
		bool nz = false;
		const uint64_t h = hash_block_nz(ptr + off, len, nz);
		if (hashes[pg] != h) {
			hashes[pg] = h;
			if (!in_run) {
				run_start = pg;
				run_end = pg + 1u;
				in_run = true;
			} else {
				run_end = pg + 1u;
			}
		} else {
			emit_run();
		}
	}
	emit_run();
}

void RdFrameCaptureCoordinator::flush_all_mapped_persistent_buffers() {
	if (logical_.mapped_persistent_buffers.empty()) {
		return;
	}
	std::vector<uint64_t> rids;
	rids.reserve(logical_.mapped_persistent_buffers.size());
	for (const auto &kv : logical_.mapped_persistent_buffers) {
		rids.push_back(kv.first);
	}
	std::sort(rids.begin(), rids.end());
	for (uint64_t rid : rids) {
		flush_mapped_persistent_buffer(rid);
	}
}

// =========================================================================
// Frame F+1 Command Recording Hooks
// =========================================================================

void RdFrameCaptureCoordinator::rec_label_begin(const std::string &p_name) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_LABEL_BEGIN));
	logical_.cmd_stream.write_string(p_name);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_label_end() {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_LABEL_END));
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_buffer_update(uint64_t p_buf_rid, uint32_t p_offset, uint32_t p_size, const uint8_t *p_data) {
	RecScopeGuard guard(this);
	if (!guard || !p_data || p_size == 0) {
		return;
	}
	const uint64_t lid = ensure_buffer_serialized(p_buf_rid);
	if (lid == 0) {
		return;
	}
	emit_buffer_pdif(lid, p_offset, p_data, p_size);
}

void RdFrameCaptureCoordinator::rec_buffer_persistent_map(uint64_t p_buf_rid, const uint8_t *p_ptr, uint32_t p_size) {
	RecScopeGuard guard(this);
	if (!guard || !p_ptr || p_size == 0 || p_buf_rid == 0) {
		return;
	}
	// If this buffer was already mapped earlier in Frame F+1, flush any pending writes before slot advance.
	if (logical_.mapped_persistent_buffers.count(p_buf_rid)) {
		flush_mapped_persistent_buffer(p_buf_rid);
	}
	ensure_buffer_serialized(p_buf_rid);
	logical_.mapped_persistent_buffers[p_buf_rid] = { p_ptr, p_size };
}

void RdFrameCaptureCoordinator::rec_buffer_flush(uint64_t p_buf_rid) {
	RecScopeGuard guard(this);
	if (!guard || p_buf_rid == 0) {
		return;
	}
	flush_mapped_persistent_buffer(p_buf_rid);
}

void RdFrameCaptureCoordinator::rec_buffer_copy(uint64_t p_src_rid, uint64_t p_dst_rid, uint32_t p_src_off, uint32_t p_dst_off, uint32_t p_size) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	flush_mapped_persistent_buffer(p_src_rid);
	const uint64_t src_lid = ensure_buffer_serialized(p_src_rid);
	const uint64_t dst_lid = ensure_buffer_serialized(p_dst_rid);
	if (src_lid == 0 || dst_lid == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_BUFFER_COPY));
	logical_.cmd_stream.write_u64(src_lid);
	logical_.cmd_stream.write_u64(dst_lid);
	logical_.cmd_stream.write_u32(p_src_off);
	logical_.cmd_stream.write_u32(p_dst_off);
	logical_.cmd_stream.write_u32(p_size);
	logical_.cmd_count++;
	// P1-14: Invalidate destination page hashes after GPU copy so subsequent CPU updates are never skipped.
	logical_.buffer_page_hashes.erase(dst_lid);
}

void RdFrameCaptureCoordinator::rec_buffer_clear(uint64_t p_buf_rid, uint32_t p_offset, uint32_t p_size) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	const uint64_t lid = ensure_buffer_serialized(p_buf_rid);
	if (lid == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_BUFFER_CLEAR));
	logical_.cmd_stream.write_u64(lid);
	logical_.cmd_stream.write_u32(p_offset);
	logical_.cmd_stream.write_u32(p_size);
	logical_.cmd_count++;
	// P1-14: Invalidate page hashes after GPU clear.
	logical_.buffer_page_hashes.erase(lid);
}

void RdFrameCaptureCoordinator::rec_texture_update(uint64_t p_tex_rid, uint32_t p_layer, const uint8_t *p_data, size_t p_len) {
	RecScopeGuard guard(this);
	if (!guard || !p_data || p_len == 0) {
		return;
	}
	const uint64_t lid = ensure_texture_serialized(p_tex_rid);
	if (lid == 0) {
		return;
	}
	const uint32_t pdif_id = ++logical_.pdif_count;
	ByteWriter pdif;
	pdif.write_u32(pdif_id);
	pdif.write_u64(lid);
	pdif.write_u32(p_layer);
	pdif.write_u32(static_cast<uint32_t>(p_len));
	pdif.write_bytes(p_data, p_len);
	writer_.write_chunk(Tag::PDIF, CODEC_ZLIB, pdif_id, pdif.data(), pdif.size());

	logical_.cmd_stream.write_u8(uint8_t(CMD_TEXTURE_UPDATE));
	logical_.cmd_stream.write_u32(pdif_id);
	logical_.cmd_stream.write_u64(lid);
	logical_.cmd_stream.write_u32(p_layer);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_texture_copy(uint64_t p_src_rid, uint64_t p_dst_rid, float p_sx, float p_sy, float p_sz, float p_dx, float p_dy, float p_dz, float p_w, float p_h, float p_d, uint32_t p_src_mip, uint32_t p_dst_mip, uint32_t p_src_layer, uint32_t p_dst_layer) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	const uint64_t src_lid = ensure_texture_serialized(p_src_rid);
	const uint64_t dst_lid = ensure_texture_serialized(p_dst_rid);
	if (src_lid == 0 || dst_lid == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_TEXTURE_COPY));
	logical_.cmd_stream.write_u64(src_lid);
	logical_.cmd_stream.write_u64(dst_lid);
	logical_.cmd_stream.write_f32(p_sx);
	logical_.cmd_stream.write_f32(p_sy);
	logical_.cmd_stream.write_f32(p_sz);
	logical_.cmd_stream.write_f32(p_dx);
	logical_.cmd_stream.write_f32(p_dy);
	logical_.cmd_stream.write_f32(p_dz);
	logical_.cmd_stream.write_f32(p_w);
	logical_.cmd_stream.write_f32(p_h);
	logical_.cmd_stream.write_f32(p_d);
	logical_.cmd_stream.write_u32(p_src_mip);
	logical_.cmd_stream.write_u32(p_dst_mip);
	logical_.cmd_stream.write_u32(p_src_layer);
	logical_.cmd_stream.write_u32(p_dst_layer);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_texture_clear(uint64_t p_tex_rid, float r, float g, float b, float a, uint32_t p_base_mip, uint32_t p_mips, uint32_t p_base_layer, uint32_t p_layers) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	const uint64_t lid = ensure_texture_serialized(p_tex_rid);
	if (lid == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_TEXTURE_CLEAR));
	logical_.cmd_stream.write_u64(lid);
	logical_.cmd_stream.write_f32(r);
	logical_.cmd_stream.write_f32(g);
	logical_.cmd_stream.write_f32(b);
	logical_.cmd_stream.write_f32(a);
	logical_.cmd_stream.write_u32(p_base_mip);
	logical_.cmd_stream.write_u32(p_mips);
	logical_.cmd_stream.write_u32(p_base_layer);
	logical_.cmd_stream.write_u32(p_layers);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_texture_resolve(uint64_t p_src_rid, uint64_t p_dst_rid) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	const uint64_t src_lid = ensure_texture_serialized(p_src_rid);
	const uint64_t dst_lid = ensure_texture_serialized(p_dst_rid);
	if (src_lid == 0 || dst_lid == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_TEXTURE_RESOLVE));
	logical_.cmd_stream.write_u64(src_lid);
	logical_.cmd_stream.write_u64(dst_lid);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_compute_begin() {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	flush_all_mapped_persistent_buffers();
	logical_.cmd_stream.write_u8(uint8_t(CMD_COMPUTE_BEGIN));
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_compute_bind_pipeline(uint64_t p_pipe_rid) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	const uint64_t lid = ensure_compute_pipeline_serialized(p_pipe_rid);
	if (lid == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_COMPUTE_BIND_PIPELINE));
	logical_.cmd_stream.write_u64(lid);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_compute_bind_uniform_set(uint64_t p_uset_rid, uint32_t p_set_index) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	const uint64_t lid = ensure_uniform_set_serialized(p_uset_rid);
	if (lid == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_COMPUTE_BIND_UNIFORM_SET));
	logical_.cmd_stream.write_u64(lid);
	logical_.cmd_stream.write_u32(p_set_index);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_compute_set_push_constant(const void *p_data, uint32_t p_size) {
	RecScopeGuard guard(this);
	if (!guard || !p_data || p_size == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_COMPUTE_SET_PUSH_CONSTANT));
	logical_.cmd_stream.write_u32(p_size);
	logical_.cmd_stream.write_bytes(p_data, p_size);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_compute_dispatch(uint32_t p_x, uint32_t p_y, uint32_t p_z) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_COMPUTE_DISPATCH));
	logical_.cmd_stream.write_u32(p_x);
	logical_.cmd_stream.write_u32(p_y);
	logical_.cmd_stream.write_u32(p_z);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_compute_dispatch_indirect(uint64_t p_buf_rid, uint32_t p_offset) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	const uint64_t lid = ensure_buffer_serialized(p_buf_rid);
	if (lid == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_COMPUTE_DISPATCH_INDIRECT));
	logical_.cmd_stream.write_u64(lid);
	logical_.cmd_stream.write_u32(p_offset);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_compute_barrier() {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_COMPUTE_BARRIER));
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_compute_end() {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_COMPUTE_END));
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_begin(uint64_t p_fb_rid, uint32_t p_draw_flags, const std::vector<float> &p_clear_colors_rgba, float p_clear_depth, uint32_t p_clear_stencil, float p_rx, float p_ry, float p_rw, float p_rh) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	flush_all_mapped_persistent_buffers();
	const uint64_t fb_lid = ensure_framebuffer_serialized(p_fb_rid);
	if (fb_lid == 0) {
		return;
	}
	// Track last drawn non-MSAA non-discardable color attachment across all slots as default auto-present target (P2-21).
	{
		std::lock_guard<std::mutex> ml(meta_mutex_);
		auto fbit = framebuffers_.find(p_fb_rid);
		if (fbit != framebuffers_.end()) {
			for (uint64_t tex_rid : fbit->second.texture_rids) {
				if (tex_rid == 0) {
					continue;
				}
				auto tit = textures_.find(tex_rid);
				if (tit != textures_.end() && !tit->second.is_discardable &&
						tit->second.samples == uint32_t(RD::TEXTURE_SAMPLES_1) &&
						is_color_readable_format(tit->second.format)) {
					logical_.last_drawn_color_tex_rid = tex_rid;
					break;
				}
			}
		}
	}

	logical_.cmd_stream.write_u8(uint8_t(CMD_DRAW_BEGIN));
	logical_.cmd_stream.write_u64(fb_lid);
	logical_.cmd_stream.write_u32(p_draw_flags);
	logical_.cmd_stream.write_u32(static_cast<uint32_t>(p_clear_colors_rgba.size()));
	for (float c : p_clear_colors_rgba) {
		logical_.cmd_stream.write_f32(c);
	}
	logical_.cmd_stream.write_f32(p_clear_depth);
	logical_.cmd_stream.write_u32(p_clear_stencil);
	logical_.cmd_stream.write_f32(p_rx);
	logical_.cmd_stream.write_f32(p_ry);
	logical_.cmd_stream.write_f32(p_rw);
	logical_.cmd_stream.write_f32(p_rh);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_bind_pipeline(uint64_t p_pipe_rid) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	const uint64_t lid = ensure_render_pipeline_serialized(p_pipe_rid);
	if (lid == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_DRAW_BIND_PIPELINE));
	logical_.cmd_stream.write_u64(lid);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_bind_uniform_set(uint64_t p_uset_rid, uint32_t p_set_index) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	const uint64_t lid = ensure_uniform_set_serialized(p_uset_rid);
	if (lid == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_DRAW_BIND_UNIFORM_SET));
	logical_.cmd_stream.write_u64(lid);
	logical_.cmd_stream.write_u32(p_set_index);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_bind_vertex_array(uint64_t p_va_rid) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	const uint64_t lid = ensure_vertex_array_serialized(p_va_rid);
	if (lid == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_DRAW_BIND_VERTEX_ARRAY));
	logical_.cmd_stream.write_u64(lid);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_bind_vertex_buffers_format(uint32_t p_vertex_count, const std::vector<RecordedVertexAttr> &p_attrs, const std::vector<uint64_t> &p_buf_rids, const std::vector<uint64_t> &p_offsets) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	std::vector<uint64_t> buf_lids;
	buf_lids.reserve(p_buf_rids.size());
	for (uint64_t br : p_buf_rids) {
		buf_lids.push_back(br != 0 ? ensure_buffer_serialized(br) : 0u);
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_DRAW_BIND_VERTEX_BUFFERS_FORMAT));
	logical_.cmd_stream.write_u32(p_vertex_count);
	write_vertex_attrs(logical_.cmd_stream, p_attrs);
	logical_.cmd_stream.write_u32(static_cast<uint32_t>(buf_lids.size()));
	for (uint64_t bl : buf_lids) {
		logical_.cmd_stream.write_u64(bl);
	}
	logical_.cmd_stream.write_u32(static_cast<uint32_t>(p_offsets.size()));
	for (uint64_t off : p_offsets) {
		logical_.cmd_stream.write_u64(off);
	}
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_clear_depth_rects(float p_depth_value, const std::vector<int32_t> &p_rects_xywh) {
	RecScopeGuard guard(this);
	if (!guard || p_rects_xywh.empty()) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_DRAW_CLEAR_DEPTH_RECTS));
	logical_.cmd_stream.write_f32(p_depth_value);
	logical_.cmd_stream.write_u32(static_cast<uint32_t>(p_rects_xywh.size() / 4u));
	for (int32_t v : p_rects_xywh) {
		logical_.cmd_stream.write_i32(v);
	}
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_next_pass() {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_DRAW_NEXT_PASS));
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_bind_index_array(uint64_t p_ia_rid) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	const uint64_t lid = ensure_index_array_serialized(p_ia_rid);
	if (lid == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_DRAW_BIND_INDEX_ARRAY));
	logical_.cmd_stream.write_u64(lid);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_set_push_constant(const void *p_data, uint32_t p_size) {
	RecScopeGuard guard(this);
	if (!guard || !p_data || p_size == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_DRAW_SET_PUSH_CONSTANT));
	logical_.cmd_stream.write_u32(p_size);
	logical_.cmd_stream.write_bytes(p_data, p_size);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_set_viewport(float x, float y, float w, float h) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_DRAW_SET_VIEWPORT));
	logical_.cmd_stream.write_f32(x);
	logical_.cmd_stream.write_f32(y);
	logical_.cmd_stream.write_f32(w);
	logical_.cmd_stream.write_f32(h);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_set_scissor(float x, float y, float w, float h) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_DRAW_SET_SCISSOR));
	logical_.cmd_stream.write_f32(x);
	logical_.cmd_stream.write_f32(y);
	logical_.cmd_stream.write_f32(w);
	logical_.cmd_stream.write_f32(h);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_set_blend_constants(float r, float g, float b, float a) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_DRAW_SET_BLEND_CONSTANTS));
	logical_.cmd_stream.write_f32(r);
	logical_.cmd_stream.write_f32(g);
	logical_.cmd_stream.write_f32(b);
	logical_.cmd_stream.write_f32(a);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_set_line_width(float w) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_DRAW_SET_LINE_WIDTH));
	logical_.cmd_stream.write_f32(w);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_draw(bool p_use_indices, uint32_t p_instances, uint32_t p_procedural_vertices) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(p_use_indices ? CMD_DRAW_DRAW_INDEXED : CMD_DRAW_DRAW));
	logical_.cmd_stream.write_u32(p_instances);
	logical_.cmd_stream.write_u32(p_procedural_vertices);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_draw_indirect(bool p_use_indices, uint64_t p_buf_rid, uint32_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	const uint64_t lid = ensure_buffer_serialized(p_buf_rid);
	if (lid == 0) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(p_use_indices ? CMD_DRAW_DRAW_INDEXED_INDIRECT : CMD_DRAW_DRAW_INDIRECT));
	logical_.cmd_stream.write_u64(lid);
	logical_.cmd_stream.write_u32(p_offset);
	logical_.cmd_stream.write_u32(p_draw_count);
	logical_.cmd_stream.write_u32(p_stride);
	logical_.cmd_count++;
}

void RdFrameCaptureCoordinator::rec_draw_end() {
	RecScopeGuard guard(this);
	if (!guard) {
		return;
	}
	logical_.cmd_stream.write_u8(uint8_t(CMD_DRAW_END));
	logical_.cmd_count++;
}

} // namespace rd_capture

#endif // RD_ENABLED
