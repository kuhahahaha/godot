/**************************************************************************/
/*  test_rd_frame_capture_replay.cpp                                      */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Unit tests for Dual-Frame Hardware GPU/CPU Profiler (Frame F),         */
/* Self-Contained Streaming .rdcap v1 Container (Frame F+1),              */
/* Triple Race-Free Abort, Symlink-Immune Cleanup, and Bench Stats.       */
/**************************************************************************/

#include "tests/test_macros.h"

TEST_FORCE_LINK(test_rd_frame_capture_replay)

#ifdef RD_ENABLED

#include "servers/rendering/rd_capture_cleanup.h"
#include "servers/rendering/rd_capture_format.h"
#include "servers/rendering/rd_frame_capture.h"
#include "servers/rendering/rd_frame_profiler.h"
#include "servers/rendering/rd_frame_replay.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <direct.h>
#include <cstdlib>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace TestRdFrameCaptureReplay {

static std::string make_temp_test_dir(const char *p_suffix) {
	std::string root = "/tmp";
#if defined(_WIN32)
	if (const char *env_tmp = std::getenv("TEMP")) {
		root = env_tmp;
	} else {
		root = ".";
	}
#endif
	const std::string dir = root + "/" + p_suffix;
#if defined(_WIN32)
	_mkdir(dir.c_str());
#else
	::mkdir(dir.c_str(), 0755);
#endif
	return dir;
}

TEST_CASE("[RenderingDevice][Capture] Logical ID encoding/decoding and zero raw pointer separation") {
	const uint64_t b = rd_capture::encode_logical_id(rd_capture::KIND_BUFFER, 42u);
	const uint64_t t = rd_capture::encode_logical_id(rd_capture::KIND_TEXTURE, 7u);
	const uint64_t s = rd_capture::encode_logical_id(rd_capture::KIND_SHADER, 999u);

	CHECK(rd_capture::decode_logical_kind(b) == rd_capture::KIND_BUFFER);
	CHECK(rd_capture::decode_logical_index(b) == 42u);
	CHECK(rd_capture::decode_logical_kind(t) == rd_capture::KIND_TEXTURE);
	CHECK(rd_capture::decode_logical_index(t) == 7u);
	CHECK(rd_capture::decode_logical_kind(s) == rd_capture::KIND_SHADER);
	CHECK(rd_capture::decode_logical_index(s) == 999u);
	CHECK(b != t);
}

TEST_CASE("[RenderingDevice][Capture] 4-way unrolled hash_block_nz detects zero vs non-zero and tail bytes") {
	std::vector<uint8_t> zeros(4096u, 0u);
	bool nz = true;
	const uint64_t h0 = rd_capture::hash_block_nz(zeros.data(), zeros.size(), nz);
	CHECK_FALSE(nz);

	// Single bit flip in the middle must mark non-zero and change hash.
	zeros[2049] = 0x01u;
	nz = false;
	const uint64_t h1 = rd_capture::hash_block_nz(zeros.data(), zeros.size(), nz);
	CHECK(nz);
	CHECK(h1 != h0);

	// Non-32-byte-aligned tail byte must also be detected.
	std::vector<uint8_t> odd(37u, 0u);
	nz = true;
	(void)rd_capture::hash_block_nz(odd.data(), odd.size(), nz);
	CHECK_FALSE(nz);
	odd[36] = 0x80u;
	nz = false;
	(void)rd_capture::hash_block_nz(odd.data(), odd.size(), nz);
	CHECK(nz);
}

TEST_CASE("[RenderingDevice][Capture] Sparse 4 KiB RSPC streaming container round-trip and LAYT check") {
	const std::string dir = make_temp_test_dir("rd_capture_ut_format");
	const std::string path = dir + "/test_roundtrip.rdcap";
	std::remove(path.c_str());

	// 1 MiB buffer with 95% zeros and 3 sparse non-zero islands.
	std::vector<uint8_t> big(1024u * 1024u, 0u);
	for (size_t i = 0; i < 4096u; ++i) {
		big[4096u * 3u + i] = static_cast<uint8_t>((i * 17u + 3u) & 0xFFu);
		big[4096u * 120u + i] = static_cast<uint8_t>((i ^ 0xA5u) & 0xFFu);
	}
	big[big.size() - 1u] = 0xFEu;

	std::vector<uint64_t> page_hashes;
	{
		rd_capture::StreamWriter w;
		REQUIRE(w.open(path));
		const std::string head = "device=TestGPU\napi=Metal\n";
		REQUIRE(w.write_chunk(rd_capture::Tag::HEAD, rd_capture::CODEC_RAW, 0u, head.data(), head.size()));
		const std::string layt = rd_capture::compute_layout_fingerprint();
		REQUIRE(w.write_chunk(rd_capture::Tag::LAYT, rd_capture::CODEC_RAW, 0u, layt.data(), layt.size()));

		rd_capture::ByteWriter prefix;
		prefix.write_u8(uint8_t(rd_capture::KIND_BUFFER));
		prefix.write_u64(rd_capture::encode_logical_id(rd_capture::KIND_BUFFER, 1u));
		prefix.write_u32(0u);
		prefix.write_u64(uint64_t(big.size()));
		REQUIRE(w.write_sparse_resource_chunk(rd_capture::Tag::RSPC, 0u, prefix.data(), prefix.size(), big.data(), big.size(), &page_hashes));

		const std::string prof = "=== FRAME F HARDWARE PROFILE ===\nGPU_Total=1.234 ms\n";
		REQUIRE(w.write_chunk(rd_capture::Tag::PROF, rd_capture::CODEC_RAW, 0u, prof.data(), prof.size()));
		const char done[4] = { 'D', 'O', 'N', 'E' };
		REQUIRE(w.write_chunk(rd_capture::Tag::END_, rd_capture::CODEC_RAW, 0u, done, sizeof(done)));
		REQUIRE(w.finish_and_commit());
	}

	CHECK(page_hashes.size() == 256u);

	rd_capture::StreamReader r;
	rd_capture::FileSummary sum{};
	REQUIRE(r.open(path, sum));
	CHECK(sum.valid);
	CHECK(sum.version == rd_capture::kFormatVersion);
	CHECK(sum.layout_matches);
	CHECK(sum.sparse_chunks == 1u);
	CHECK(sum.prof_report.find("GPU_Total=1.234 ms") != std::string::npos);
	// Sparse + zlib compression on 1 MiB 95%-zero buffer must be dramatically smaller than 1 MiB.
	CHECK(sum.file_size < 32u * 1024u);

	// Reconstruct the 1 MiB buffer from the RSPC chunk and verify bit-exact equality!
	std::vector<uint8_t> restored(big.size(), 0u);
	for (const auto &entry : sum.chunks) {
		if (entry.header.tag == rd_capture::Tag::RSPC) {
			std::vector<uint8_t> payload;
			REQUIRE(r.read_chunk_payload(entry, payload));
			rd_capture::ByteReader br(payload.data(), payload.size());
			uint8_t kind = 0;
			uint64_t lid = 0, total = 0;
			uint32_t layer = 0;
			REQUIRE(br.read_u8(kind));
			REQUIRE(br.read_u64(lid));
			REQUIRE(br.read_u32(layer));
			REQUIRE(br.read_u64(total));
			CHECK(total == big.size());
			while (br.remaining() >= 16u) {
				uint64_t off = 0, len = 0;
				REQUIRE(br.read_u64(off));
				REQUIRE(br.read_u64(len));
				if (off == 0 && len == 0) {
					break;
				}
				REQUIRE(off + len <= restored.size());
				REQUIRE(br.read_bytes(restored.data() + off, size_t(len)));
			}
		}
	}
	CHECK(std::memcmp(restored.data(), big.data(), big.size()) == 0);
	std::remove(path.c_str());
}

TEST_CASE("[RenderingDevice][Capture] Pre-rename and post-rename abort leaves zero residual files") {
	const std::string dir = make_temp_test_dir("rd_capture_ut_abort");
	const std::string path = dir + "/aborted_cap.rdcap";
	std::remove(path.c_str());
	std::remove((path + ".tmp").c_str());

	// Trigger abort specifically inside the post-rename check (2nd check inside finish_and_commit).
	std::atomic<bool> arm_post_rename_abort{ false };
	std::atomic<int> commit_checks{ 0 };
	rd_capture::StreamWriter w;
	REQUIRE(w.open(path, [&]() -> bool {
		if (!arm_post_rename_abort.load()) {
			return false;
		}
		// 1st check inside finish_and_commit is pre-rename (return false -> rename executes),
		// 2nd check is post-rename (return true -> must immediately unlink final_path!).
		return (++commit_checks) >= 2;
	}));
	const char data[16] = "hello_rdcap_v1!";
	REQUIRE(w.write_chunk(rd_capture::Tag::HEAD, rd_capture::CODEC_RAW, 0u, data, sizeof(data)));
	arm_post_rename_abort.store(true);
	CHECK_FALSE(w.finish_and_commit());
	CHECK(w.aborted());

	// Neither .rdcap nor .rdcap.tmp may survive!
	CHECK(std::fopen(path.c_str(), "rb") == nullptr);
	CHECK(std::fopen((path + ".tmp").c_str(), "rb") == nullptr);
}

TEST_CASE("[RenderingDevice][Profiler] Timestamp wrap-around, reverse jitter, and TBDR report formatting") {
	// 32-bit hardware counter wrap-around: t0 = 0xFFFF_FF00, t1 = 0x0000_0100 -> delta = 0x200.
	CHECK(RdFrameGpuProfiler::safe_timestamp_delta_ticks(0xFFFFFF00ull, 0x00000100ull, 32u) == 0x200ull);

	// Reverse jitter (> half-range of 32-bit counter): t0 = 0x1000, t1 = 0x0F00 -> clamped to 0.
	CHECK(RdFrameGpuProfiler::safe_timestamp_delta_ticks(0x1000ull, 0x0F00ull, 32u) == 0ull);

	// 64-bit reverse jitter: t0 = 5000, t1 = 4900 -> clamped to 0.
	CHECK(RdFrameGpuProfiler::safe_timestamp_delta_ticks(5000ull, 4900ull, 64u) == 0ull);

	// 64-bit normal forward delta.
	CHECK(RdFrameGpuProfiler::safe_timestamp_delta_ticks(1000ull, 2500ull, 64u) == 1500ull);

	// Report formatting & TBDR audit check.
	RdFrameGpuProfiler::CpuSplit cpu{};
	cpu.frame_index = 42;
	cpu.frame_wall_us = 16600;
	cpu.graph_compile_us = 420;
	cpu.submit_count = 1;
	cpu.cmd_buffer_count = 1;
	cpu.total_passes = 2;
	cpu.total_draws = 120;
	cpu.total_dispatches = 16;

	std::vector<RdFrameGpuProfiler::ResolvedScope> scopes;
	{
		RdFrameGpuProfiler::ResolvedScope s{};
		s.meta.category = RdFrameGpuProfiler::ScopeCategory::RenderPass;
		s.meta.pass_name = "OpaquePass";
		s.meta.shader_name = "scene_forward_clustered";
		s.meta.width = 1179;
		s.meta.height = 2556;
		s.meta.mrt_count = 2;
		s.meta.has_depth = true;
		s.meta.draw_count = 120;
		s.meta.has_color_load = true;
		s.meta.has_depth_store = true;
		s.gpu_ms = 5.25;
		scopes.push_back(s);
	}
	{
		RdFrameGpuProfiler::ResolvedScope s{};
		s.meta.category = RdFrameGpuProfiler::ScopeCategory::ComputeDispatch;
		s.meta.pass_name = "ParticlesSim";
		s.meta.shader_name = "particles_sim_v2";
		s.meta.dispatch_count = 16;
		s.gpu_ms = 1.75;
		scopes.push_back(s);
	}

	const std::string rep = RdFrameGpuProfiler::format_report("Apple A19 Pro", "Metal", cpu, 7.10, scopes);
	CHECK(rep.find("[HW_PROFILE_HEADER]") != std::string::npos);
	CHECK(rep.find("gpu_total=7.100ms") != std::string::npos);
	CHECK(rep.find("OpaquePass") != std::string::npos);
	CHECK(rep.find("scene_forward_clustered") != std::string::npos);
	CHECK(rep.find("[HW_TBDR_AUDIT]") != std::string::npos);
	CHECK(rep.find("color_load=1") != std::string::npos);
	CHECK(rep.find("depth_store=1") != std::string::npos);
}

TEST_CASE("[RenderingDevice][Capture] Symlink-immune sandbox cleanup honors strict whitelist") {
	const std::string dir = make_temp_test_dir("rd_capture_ut_cleanup");
	auto write_file = [](const std::string &p, const char *s) {
		if (std::FILE *fp = std::fopen(p.c_str(), "wb")) {
			std::fwrite(s, 1, std::strlen(s), fp);
			std::fclose(fp);
		}
	};

	const std::string f_cap = dir + "/rd_cap_1.rdcap";
	const std::string f_tmp = dir + "/rd_cap_2.rdcap.tmp";
	const std::string f_prof = dir + "/rd_prof_snap_1.txt";
	const std::string f_ppm = dir + "/rd_replay_out.ppm";
	const std::string f_keep = dir + "/save_game.json";
	write_file(f_cap, "RDCAP_BYTES_12345");
	write_file(f_tmp, "TMP_BYTES");
	write_file(f_prof, "PROF_BYTES");
	write_file(f_ppm, "PPM_BYTES");
	write_file(f_keep, "{\"keep\":true}");

#if !defined(_WIN32)
	const std::string f_symlink = dir + "/symlink_trap.rdcap";
	::unlink(f_symlink.c_str());
	REQUIRE(::symlink(f_keep.c_str(), f_symlink.c_str()) == 0);
#endif

	const auto stats_before = rd_capture_cleanup::scan_capture_dir(dir);
	CHECK(stats_before.file_count == 4u);
	CHECK(stats_before.total_bytes > 0u);

	const auto res = rd_capture_cleanup::cleanup_capture_dir(dir);
	CHECK(res.files_removed == 4u);
	CHECK(res.errors == 0u);

	const auto stats_after = rd_capture_cleanup::scan_capture_dir(dir);
	CHECK(stats_after.file_count == 0u);

	// Protected file must survive intact!
	std::FILE *fp = std::fopen(f_keep.c_str(), "rb");
	REQUIRE(fp != nullptr);
	std::fclose(fp);
	std::remove(f_keep.c_str());
#if !defined(_WIN32)
	::unlink((dir + "/symlink_trap.rdcap").c_str());
#endif
}

TEST_CASE("[RenderingDevice][Replay] Benchmark percentile math") {
	const auto st = rd_capture::compute_bench_stats({ 5.0, 1.0, 3.0, 4.0, 2.0 });
	CHECK(st.min_ms == doctest::Approx(1.0));
	CHECK(st.p50_ms == doctest::Approx(3.0));
	CHECK(st.avg_ms == doctest::Approx(3.0));
	CHECK(st.p95_ms == doctest::Approx(5.0));
	CHECK(st.max_ms == doctest::Approx(5.0));
}

TEST_CASE("[RenderingDevice][Capture] Abort epoch cancels armed request and prevents stale resurrection") {
	rd_capture::RdFrameCaptureCoordinator coord;
	const uint64_t epoch_before = rd_capture::g_rd_cap_abort_epoch.load(std::memory_order_acquire);

	rd_capture::SnapshotRequest req{};
	req.output_dir = make_temp_test_dir("rd_capture_ut_epoch");
	req.label = "abort_epoch_test";
	req.profile_only = true;
	req.warmup_frames = 2u;

	REQUIRE(coord.request_snapshot(req));
	auto st_armed = coord.get_status();
	CHECK(st_armed.phase == rd_capture::CapturePhase::WARMUP);
	CHECK(st_armed.completed_captures == 0u);

	// Aborting must monotonically bump g_rd_cap_abort_epoch and return to IDLE cleanly.
	coord.abort_and_wait(100u);
	const uint64_t epoch_after = rd_capture::g_rd_cap_abort_epoch.load(std::memory_order_acquire);
	CHECK(epoch_after > epoch_before);

	auto st_aborted = coord.get_status();
	CHECK(st_aborted.phase == rd_capture::CapturePhase::IDLE);
	CHECK(st_aborted.completed_captures == 0u);
	CHECK(st_aborted.aborted_captures == 1u);
	CHECK(st_aborted.last_output_path.empty());
}

} // namespace TestRdFrameCaptureReplay

#endif // RD_ENABLED
