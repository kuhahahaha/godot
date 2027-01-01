/**************************************************************************/
/*  rd_frame_replay.h                                                     */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Phase 3 — Offline Host Deterministic Replayer, Multi-Iteration         */
/* Zero-Drift Benchmark Workbench, Mobile TBDR Clamp Audit & --self-check */
/**************************************************************************/

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rd_capture {

struct ReplayOptions {
	std::string input_path;
	bool info_only = false;
	bool self_check = false;
	std::string dump_ppm_path;
	bool verify_sha256 = false;
	uint32_t warmup_iters = 0;
	uint32_t bench_iters = 1;
	bool profile_host = false;
	std::string clamp_profile; // e.g. "mobile_tbdr"
};

struct BenchStats {
	double min_ms = 0.0;
	double p50_ms = 0.0;
	double avg_ms = 0.0;
	double p95_ms = 0.0;
	double max_ms = 0.0;
};

struct ReplayReport {
	bool ok = false;
	std::string error;
	std::string replayed_sha256;
	std::string expected_sha256;
	bool sha256_matched = false;
	uint32_t present_width = 0;
	uint32_t present_height = 0;
	BenchStats cpu_submit{};
	BenchStats total_wall{};
	BenchStats gpu_total{};
	std::string host_prof_report;
	std::string clamp_audit_report;
};

// Parse CLI args starting after "--rd-replay" and execute immediately (returns process exit code: 0 = pass).
int run_rd_replay_cli(const std::vector<std::string> &p_args);

// Programmatic entry point (used by CLI, --self-check, and unit tests).
ReplayReport run_rd_replay(const ReplayOptions &p_opts);

// Real-GPU end-to-end synthetic record -> disk -> --info -> offline replay -> bench -> SHA-256 -> abort & cleanup test.
bool run_rd_replay_self_check(std::string *r_summary = nullptr);

// Pure math helper for benchmark percentiles (exposed for unit tests).
BenchStats compute_bench_stats(std::vector<double> p_samples);

// Write RGB binary P6 PPM image from RGBA8 pixel buffer.
bool write_rgba8_to_ppm(const std::string &p_path, uint32_t p_width, uint32_t p_height, const uint8_t *p_rgba, size_t p_rgba_len);

} // namespace rd_capture
